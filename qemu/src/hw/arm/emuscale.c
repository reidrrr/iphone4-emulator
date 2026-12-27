/*
 * The A4's M2 scaler (AppleM2ScalerCSC), for the guest, on the host.
 *
 * The emulator doesn't model the scaler; its driver starts, and the first
 * request waits forever (VideoToolbox's VTPixelTransferSession hangs: the
 * camera's preview never appears). libemuload interposes the two
 * IOSurfaceAccelerator calls VideoToolbox makes and helpers/emuscale.c
 * hands both surfaces here (EMU_SCALE, a[0] = the request, a[1] = its
 * size): a rectangle of the source is scaled into a rectangle of the
 * destination, with color conversion between the formats and an optional
 * rotation or flip.
 *
 * Formats: '420v', '420f' (biplanar 4:2:0, video and full range), 'BGRA',
 * '2vuy' and 'yuvs' (packed 4:2:2). Y'CbCr is BT.601, as the camera's
 * frames are. Shrinking averages a box of source pixels; enlarging is
 * bilinear. Returns 0, or ~0 for what isn't supported (logged once).
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */
#include "qemu/osdep.h"
#include "qemu/log.h"
#include "target/arm/cpu.h"
#include "hw/arm/emuscale.h"

#define FMT_420V    0x34323076
#define FMT_420F    0x34323066
#define FMT_BGRA    0x42475241
#define FMT_2VUY    0x32767579
#define FMT_YUVS    0x79757673

#define SCALE_MAX   8192

typedef struct {
    uint32_t format, width, height, planes;
    uint32_t va[3], bpr[3];
    uint32_t x, y, w, h;
} ScaleSurface;

typedef struct {
    ScaleSurface src, dst;
    uint32_t transform;
} ScaleRequest;

/* a surface's rectangle rows on the host: plane p's row r at row[p] + r * bpr */
typedef struct {
    const ScaleSurface *s;
    uint8_t *buf[2];
    uint32_t bpr[2];
    uint32_t y0[2];                     /* first row held, per plane */
    int space;                          /* 0 Y'CbCr video, 1 full, 2 RGB */
} Image;

static bool supported(uint32_t f)
{
    return f == FMT_420V || f == FMT_420F || f == FMT_BGRA || f == FMT_2VUY ||
           f == FMT_YUVS;
}

static int space_of(uint32_t f)
{
    return f == FMT_BGRA ? 2 : f == FMT_420F ? 1 : 0;
}

static bool biplanar(uint32_t f)
{
    return f == FMT_420V || f == FMT_420F;
}

/* bytes a row of the rectangle spans in plane p, from its first byte */
static void plane_span(const ScaleSurface *s, int p, uint32_t *off, uint32_t *len,
                       uint32_t *row0, uint32_t *rows)
{
    uint32_t x = s->x & ~1u, w = (s->w + (s->x & 1) + 1) & ~1u;

    if (biplanar(s->format)) {
        *off = x;                       /* Y: 1 byte, CbCr: 2 bytes per 2 px */
        *len = w;
        *row0 = p ? s->y / 2 : s->y;
        *rows = p ? (s->y + s->h + 1) / 2 - s->y / 2 : s->h;
    } else {
        uint32_t bpp = s->format == FMT_BGRA ? 4 : 2;

        *off = x * bpp;
        *len = w * bpp;
        *row0 = s->y;
        *rows = s->h;
    }
}

static bool rect_ok(const ScaleSurface *s)
{
    return supported(s->format) && s->width && s->height &&
           s->width <= SCALE_MAX && s->height <= SCALE_MAX &&
           s->w && s->h && s->x < s->width && s->y < s->height &&
           s->w <= s->width - s->x && s->h <= s->height - s->y &&
           s->planes == (biplanar(s->format) ? 2u : 1u);
}

/* one source pixel's three channels, in the source's space */
static inline void fetch(const Image *im, int x, int y, int *c)
{
    const ScaleSurface *s = im->s;
    int ax = x + s->x, ay = y + s->y;
    uint32_t xo = s->x & ~1u;

    switch (s->format) {
    case FMT_420V:
    case FMT_420F: {
        const uint8_t *yp = im->buf[0] + (ay - im->y0[0]) * im->bpr[0];
        const uint8_t *uv = im->buf[1] + (ay / 2 - im->y0[1]) * im->bpr[1];
        int cx = (ax & ~1) - xo;

        c[0] = yp[ax - xo];
        c[1] = uv[cx];
        c[2] = uv[cx + 1];
        break;
    }
    case FMT_BGRA: {
        const uint8_t *p = im->buf[0] + (ay - im->y0[0]) * im->bpr[0] + (ax - xo) * 4;

        c[0] = p[2];
        c[1] = p[1];
        c[2] = p[0];
        break;
    }
    default: {                          /* 2vuy: Cb Y0 Cr Y1, yuvs: Y0 Cb Y1 Cr */
        const uint8_t *p = im->buf[0] + (ay - im->y0[0]) * im->bpr[0] +
                           ((ax & ~1) - xo) * 2;

        if (s->format == FMT_2VUY) {
            c[0] = p[(ax & 1) ? 3 : 1];
            c[1] = p[0];
            c[2] = p[2];
        } else {
            c[0] = p[(ax & 1) ? 2 : 0];
            c[1] = p[1];
            c[2] = p[3];
        }
        break;
    }
    }
}

/*
 * The source at (fx, fy) (pixel units of its rectangle, centers at .5),
 * covering kx by ky source pixels per destination pixel.
 */
static void sample(const Image *im, float fx, float fy, float kx, float ky, float *out)
{
    int w = im->s->w, h = im->s->h, c[3];

    if (kx > 1.25f || ky > 1.25f) {     /* shrinking: the box it covers */
        int x0 = (int)(fx - kx / 2 + 0.5f), x1 = (int)(fx + kx / 2 + 0.5f);
        int y0 = (int)(fy - ky / 2 + 0.5f), y1 = (int)(fy + ky / 2 + 0.5f);
        int n = 0, sum[3] = { 0, 0, 0 };

        x0 = MAX(x0, 0);
        y0 = MAX(y0, 0);
        x1 = MIN(MAX(x1, x0 + 1), w);
        y1 = MIN(MAX(y1, y0 + 1), h);
        for (int y = y0; y < y1; y++) {
            for (int x = x0; x < x1; x++) {
                fetch(im, x, y, c);
                sum[0] += c[0];
                sum[1] += c[1];
                sum[2] += c[2];
                n++;
            }
        }
        for (int i = 0; i < 3; i++) {
            out[i] = n ? (float)sum[i] / n : 0;
        }
    } else {                            /* bilinear */
        float x = fx - 0.5f, y = fy - 0.5f, ax, ay;
        int xi, yi, c00[3], c10[3], c01[3], c11[3];

        x = MIN(MAX(x, 0), w - 1);
        y = MIN(MAX(y, 0), h - 1);
        xi = MIN((int)x, w - 2 < 0 ? 0 : w - 2);
        yi = MIN((int)y, h - 2 < 0 ? 0 : h - 2);
        ax = w > 1 ? x - xi : 0;
        ay = h > 1 ? y - yi : 0;
        fetch(im, xi, yi, c00);
        fetch(im, MIN(xi + 1, w - 1), yi, c10);
        fetch(im, xi, MIN(yi + 1, h - 1), c01);
        fetch(im, MIN(xi + 1, w - 1), MIN(yi + 1, h - 1), c11);
        for (int i = 0; i < 3; i++) {
            out[i] = (c00[i] * (1 - ax) + c10[i] * ax) * (1 - ay) +
                     (c01[i] * (1 - ax) + c11[i] * ax) * ay;
        }
    }
}

/* between spaces, through full-range BT.601 Y'CbCr */
static void convert(int from, int to, const float *in, float *out)
{
    float y, cb, cr;

    if (from == to) {
        out[0] = in[0];
        out[1] = in[1];
        out[2] = in[2];
        return;
    }
    if (from == 2) {
        y = 0.299f * in[0] + 0.587f * in[1] + 0.114f * in[2];
        cb = 128 - 0.168736f * in[0] - 0.331264f * in[1] + 0.5f * in[2];
        cr = 128 + 0.5f * in[0] - 0.418688f * in[1] - 0.081312f * in[2];
    } else if (from == 0) {
        y = (in[0] - 16) * (255.0f / 219);
        cb = (in[1] - 128) * (255.0f / 224) + 128;
        cr = (in[2] - 128) * (255.0f / 224) + 128;
    } else {
        y = in[0];
        cb = in[1];
        cr = in[2];
    }
    if (to == 2) {
        out[0] = y + 1.402f * (cr - 128);
        out[1] = y - 0.344136f * (cb - 128) - 0.714136f * (cr - 128);
        out[2] = y + 1.772f * (cb - 128);
    } else if (to == 0) {
        out[0] = 16 + y * (219.0f / 255);
        out[1] = 128 + (cb - 128) * (224.0f / 255);
        out[2] = 128 + (cr - 128) * (224.0f / 255);
    } else {
        out[0] = y;
        out[1] = cb;
        out[2] = cr;
    }
}

static inline uint8_t clamp8(float v)
{
    return v <= 0 ? 0 : v >= 255 ? 255 : (uint8_t)(v + 0.5f);
}

/*
 * Destination pixel (u, v) of its rectangle (dw x dh) to the source
 * rectangle's coordinates, under the transform: a rotation (8, 0x10, 0x20:
 * 90, 180, 270 degrees clockwise) after flips of the source (1 across,
 * 2 up and down). The flips belong to the source: Celestial mirrors the
 * front camera's portrait preview with 2 and 8, the landscape sensor's
 * frame flipped up and down, then turned.
 */
static void map(uint32_t t, float u, float v, float dw, float dh, float sw, float sh,
                float *fx, float *fy)
{
    float s = u / dw, r = v / dh, x, y;

    if (t & 8) {                        /* 90: dst (u, v) <- src (v, H - u) */
        x = r;
        y = 1 - s;
    } else if (t & 0x10) {
        x = 1 - s;
        y = 1 - r;
    } else if (t & 0x20) {
        x = 1 - r;
        y = s;
    } else {
        x = s;
        y = r;
    }
    if (t & 1) {
        x = 1 - x;
    }
    if (t & 2) {
        y = 1 - y;
    }
    *fx = x * sw;
    *fy = y * sh;
}

/* the destination's rows writable (else *fault is set): repeat after a fault */
static bool dest_writable(CPUARMState *env, const ScaleSurface *dst, uintptr_t ra,
                          uint32_t *fault)
{
    for (uint32_t p = 0; p < dst->planes; p++) {
        uint32_t off, len, row0, rows;

        plane_span(dst, p, &off, &len, &row0, &rows);
        if (!arm_guest_writable(env, dst->va[p] + row0 * dst->bpr[p] + off,
                                dst->bpr[p] * (rows - 1) + len, ra, fault)) {
            return false;
        }
    }
    return true;
}

/* the destination rectangle from @in (all of its rectangle), into the guest */
static void write_dest(CPUARMState *env, const Image *in, const ScaleSurface *dst,
                       uint32_t transform, uintptr_t ra)
{
    const ScaleSurface *src = in->s;
    g_autofree uint8_t *obuf0 = NULL, *obuf1 = NULL;
    uint32_t off[2], len[2], row0[2], rows[2], dnp, dw, dh, dx0;
    bool rot;
    float kx, ky;
    int dspace;

    dnp = dst->planes;
    for (uint32_t p = 0; p < dnp; p++) {
        plane_span(dst, p, &off[p], &len[p], &row0[p], &rows[p]);
    }
    dspace = space_of(dst->format);
    dw = dst->w;
    dh = dst->h;
    dx0 = dst->x & 1;                   /* the rectangle within its even span */
    rot = transform & 0x28;
    kx = (float)src->w / (rot ? dh : dw);
    ky = (float)src->h / (rot ? dw : dh);
    obuf0 = g_malloc0(len[0] * rows[0]);
    if (dnp > 1) {
        obuf1 = g_malloc0(len[1] * rows[1]);
    }
    for (uint32_t v = 0; v < dh; v++) {
        for (uint32_t u = 0; u < dw; u++) {
            float fx, fy, c[3], o[3];
            uint32_t ox = u + dx0, oy = v;

            map(transform, u + 0.5f, v + 0.5f, dw, dh, src->w, src->h, &fx, &fy);
            sample(in, fx, fy, rot ? ky : kx, rot ? kx : ky, c);
            convert(in->space, dspace, c, o);
            switch (dst->format) {
            case FMT_420V:
            case FMT_420F: {
                obuf0[oy * len[0] + ox] = clamp8(o[0]);
                if (!((dst->y + v) & 1) || v == 0) {
                    /* chroma from the pixel at each pair's top left */
                    uint8_t *uvp = obuf1 + ((dst->y + v) / 2 - row0[1]) * len[1] +
                                   (ox & ~1u);

                    if (!(ox & 1) || u == 0) {
                        uvp[0] = clamp8(o[1]);
                        uvp[1] = clamp8(o[2]);
                    }
                }
                break;
            }
            case FMT_BGRA: {
                uint8_t *p = obuf0 + oy * len[0] + ox * 4;

                p[0] = clamp8(o[2]);
                p[1] = clamp8(o[1]);
                p[2] = clamp8(o[0]);
                p[3] = 255;
                break;
            }
            default: {
                uint8_t *p = obuf0 + oy * len[0] + (ox & ~1u) * 2;

                if (dst->format == FMT_2VUY) {
                    p[(ox & 1) ? 3 : 1] = clamp8(o[0]);
                    if (!(ox & 1)) {
                        p[0] = clamp8(o[1]);
                        p[2] = clamp8(o[2]);
                    }
                } else {
                    p[(ox & 1) ? 2 : 0] = clamp8(o[0]);
                    if (!(ox & 1)) {
                        p[1] = clamp8(o[1]);
                        p[3] = clamp8(o[2]);
                    }
                }
                break;
            }
            }
        }
    }

    /* out: only the rectangle's bytes of each row */
    for (uint32_t p = 0; p < dnp; p++) {
        uint8_t *b = p ? obuf1 : obuf0;
        uint32_t bpp = biplanar(dst->format) ? 1 : dst->format == FMT_BGRA ? 4 : 2;
        uint32_t first = biplanar(dst->format) && p ? 0 : dx0 * bpp;
        uint32_t n = biplanar(dst->format) && p ? len[p] : dw * bpp;

        for (uint32_t r = 0; r < rows[p]; r++) {
            arm_guest_write(env, dst->va[p] + (row0[p] + r) * dst->bpr[p] + off[p] + first,
                            b + r * len[p] + first, n, ra);
        }
    }
}

/*
 * A host image (its planes, 4:2:0 biplanar or BGRA; the rectangle x, y, w,
 * h of it) into the guest's surface described at @dst_va (a ScaleSurface:
 * all of it), under @transform. Returns 0, or ~0 with *fault set to an
 * address to touch first, or ~0 for what isn't supported.
 */
uint32_t emuscale_host_image(CPUARMState *env, uint32_t dst_va, uint32_t dst_len,
                             const uint8_t *const planes[2], const uint32_t bpr[2],
                             uint32_t format, uint32_t width, uint32_t height,
                             uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                             uint32_t transform, uintptr_t ra, uint32_t *fault)
{
    ScaleSurface src = {
        .format = format, .width = width, .height = height,
        .planes = biplanar(format) ? 2 : 1, .x = x, .y = y, .w = w, .h = h,
    }, dst;
    Image in = { .s = &src, .space = space_of(format) };

    if (dst_len != sizeof(dst)) {
        return ~0u;
    }
    arm_guest_read(env, dst_va, &dst, sizeof(dst), ra);
    dst.x = dst.y = 0;
    dst.w = dst.width;
    dst.h = dst.height;
    if (!rect_ok(&src) || !rect_ok(&dst) || (transform & ~0x3bu)) {
        return ~0u;
    }
    if (!dest_writable(env, &dst, ra, fault)) {
        return ~0u;
    }
    for (uint32_t p = 0; p < src.planes; p++) {
        uint32_t o, l, r0, n;

        plane_span(&src, p, &o, &l, &r0, &n);
        in.buf[p] = (uint8_t *)planes[p] + r0 * bpr[p] + o;
        in.bpr[p] = bpr[p];
        in.y0[p] = r0;
    }
    write_dest(env, &in, &dst, transform, ra);
    return 0;
}

uint32_t emuscale_hypercall(CPUARMState *env, const uint32_t *a, uintptr_t ra,
                            uint32_t *fault)
{
    ScaleRequest q;
    ScaleSurface *src = &q.src, *dst = &q.dst;
    Image in = { 0 };
    uint32_t np;

    if (a[1] != sizeof(q)) {
        return ~0u;
    }
    arm_guest_read(env, a[0], &q, sizeof(q), ra);
    if (!rect_ok(src) || !rect_ok(dst) || (q.transform & ~0x3bu)) {
        static int logged;

        if (logged++ < 8) {
            qemu_log("emuscale: unsupported: %.4s %ux%u (%u,%u %ux%u) -> "
                     "%.4s %ux%u (%u,%u %ux%u), transform %#x\n",
                     (char *)&(uint32_t){ bswap32(src->format) }, src->width,
                     src->height, src->x, src->y, src->w, src->h,
                     (char *)&(uint32_t){ bswap32(dst->format) }, dst->width,
                     dst->height, dst->x, dst->y, dst->w, dst->h, q.transform);
        }
        return ~0u;
    }

    if (!dest_writable(env, dst, ra, fault)) {
        return ~0u;
    }

    /* the source's rows in */
    in.s = src;
    in.space = space_of(src->format);
    np = src->planes;
    for (uint32_t p = 0; p < np; p++) {
        uint32_t o, l, r0, n;

        plane_span(src, p, &o, &l, &r0, &n);
        in.buf[p] = g_malloc(l * n);
        in.bpr[p] = l;
        in.y0[p] = r0;
        for (uint32_t r = 0; r < n; r++) {
            arm_guest_read(env, src->va[p] + (r0 + r) * src->bpr[p] + o,
                           in.buf[p] + r * l, l, ra);
        }
    }
    write_dest(env, &in, dst, q.transform, ra);
    g_free(in.buf[0]);
    g_free(in.buf[1]);
    return 0;
}
