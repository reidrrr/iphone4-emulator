/* Apple's LZSS variant, as used by the 'complzss' kernelcache wrapper. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <arpa/inet.h>

#define N 4096
#define F 18
#define THRESHOLD 2

static long decompress_lzss(uint8_t *dst, const uint8_t *src, long srclen)
{
    uint8_t text_buf[N + F - 1];
    uint8_t *dststart = dst;
    const uint8_t *srcend = src + srclen;
    int i, j, k, r, c;
    unsigned int flags;

    memset(text_buf, ' ', N - F);
    r = N - F;
    flags = 0;
    for (;;) {
        if (((flags >>= 1) & 0x100) == 0) {
            if (src < srcend) c = *src++; else break;
            flags = c | 0xFF00;
        }
        if (flags & 1) {
            if (src < srcend) c = *src++; else break;
            *dst++ = c;
            text_buf[r++] = c;
            r &= (N - 1);
        } else {
            if (src < srcend) i = *src++; else break;
            if (src < srcend) j = *src++; else break;
            i |= ((j & 0xF0) << 4);
            j = (j & 0x0F) + THRESHOLD;
            for (k = 0; k <= j; k++) {
                c = text_buf[(i + k) & (N - 1)];
                *dst++ = c;
                text_buf[r++] = c;
                r &= (N - 1);
            }
        }
    }
    return dst - dststart;
}

int main(int argc, char **argv)
{
    FILE *f = fopen(argv[1], "rb");
    if (!f) { perror("open"); return 1; }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc(sz);
    if (fread(buf, 1, sz, f) != (size_t)sz) { perror("read"); return 1; }
    fclose(f);

    if (memcmp(buf, "complzss", 8)) { fprintf(stderr, "not complzss\n"); return 1; }
    uint32_t declen  = ntohl(*(uint32_t *)(buf + 0x0c));
    uint32_t complen = ntohl(*(uint32_t *)(buf + 0x10));

    uint8_t *out = malloc(declen + 64);
    long got = decompress_lzss(out, buf + 0x180, complen);
    printf("decompressed %ld bytes (header said %u)\n", got, declen);

    FILE *o = fopen(argv[2], "wb");
    fwrite(out, 1, got, o);
    fclose(o);
    printf("wrote %s\n", argv[2]);
    return got == declen ? 0 : 2;
}
