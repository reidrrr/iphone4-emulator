/*
 * An iPhone 4 around the Cocoa display (QEMU_SKIN=iphone4): the black
 * glass front, the stainless steel band, earpiece, front camera, Home
 * button, and the Sleep/Wake, volume and ring/silent controls on the band.
 * Everything is drawn with Core Graphics, to the phone's proportions: at the
 * display's 326 pixels per inch the body is 752 x 1478 pixels (58.6 x
 * 115.2 mm) around the 640 x 960 screen.
 *
 * Geometry is in "device space": the portrait phone, y down, in guest
 * pixels, including a margin for the controls that stand off the band.
 * When the guest display is turned (landscape, the R key of the iPhone 4
 * machine), the whole phone is drawn turned the same way.
 *
 * Included by cocoa.m.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#define SKIN_MARGIN     14.0                    /* for the side controls */
#define SKIN_BODY_W     752.0
#define SKIN_BODY_H     1478.0
#define SKIN_RADIUS     100.0                   /* the body's corners */
#define SKIN_BAND       13.0                    /* the steel band, seen from the front */
#define SKIN_SCREEN_X   56.0                    /* screen within the body */
#define SKIN_SCREEN_Y   259.0
#define SKIN_SCREEN_W   640.0
#define SKIN_SCREEN_H   960.0
#define SKIN_W          (SKIN_BODY_W + 2 * SKIN_MARGIN)
#define SKIN_H          (SKIN_BODY_H + 2 * SKIN_MARGIN)

/* the controls that can be clicked */
typedef enum {
    SKIN_NONE,
    SKIN_HOME,
    SKIN_SLEEP,
    SKIN_VOLUP,
    SKIN_VOLDOWN,
    SKIN_RINGER,
} SkinPart;

static bool skin_enabled(void)
{
    static int on = -1;

    if (on < 0) {
        const char *s = getenv("QEMU_SKIN");

        on = s && !strcmp(s, "iphone4");
    }
    return on;
}

/* which way a landscape display is turned: 1 clockwise, 3 anticlockwise */
extern int s5l8930x_rotation;

static CGRect skin_body(void)
{
    return CGRectMake(SKIN_MARGIN, SKIN_MARGIN, SKIN_BODY_W, SKIN_BODY_H);
}

static CGRect skin_screen(void)
{
    return CGRectMake(SKIN_MARGIN + SKIN_SCREEN_X, SKIN_MARGIN + SKIN_SCREEN_Y,
                      SKIN_SCREEN_W, SKIN_SCREEN_H);
}

static CGPoint skin_home_centre(void)
{
    return CGPointMake(SKIN_MARGIN + SKIN_BODY_W / 2,
                       SKIN_MARGIN + SKIN_BODY_H - SKIN_SCREEN_Y / 2);
}

#define SKIN_HOME_R 70.0

static CGRect skin_sleep_rect(void)
{
    return CGRectMake(SKIN_MARGIN + SKIN_BODY_W - 206, SKIN_MARGIN - 9, 100, 22);
}

static CGRect skin_ringer_rect(void)
{
    return CGRectMake(SKIN_MARGIN - 9, SKIN_MARGIN + 196, 22, 66);
}

static CGRect skin_volup_rect(void)
{
    return CGRectMake(SKIN_MARGIN - 9, SKIN_MARGIN + 340, 22, 80);
}

static CGRect skin_voldown_rect(void)
{
    return CGRectMake(SKIN_MARGIN - 9, SKIN_MARGIN + 470, 22, 80);
}

/*
 * Device space to the view's canvas, both y down: the identity for
 * portrait; turned a quarter for landscape, as the guest's display is.
 */
static CGAffineTransform skin_transform(bool landscape)
{
    if (!landscape) {
        return CGAffineTransformIdentity;
    }
    if (s5l8930x_rotation == 3) {   /* the phone's top at the left */
        return CGAffineTransformMake(0, -1, 1, 0, 0, SKIN_W);
    }
    return CGAffineTransformMake(0, 1, -1, 0, SKIN_H, 0);  /* top at the right */
}

static CGSize skin_canvas(bool landscape)
{
    return landscape ? CGSizeMake(SKIN_H, SKIN_W) : CGSizeMake(SKIN_W, SKIN_H);
}

/* what device-space point @p is on */
static SkinPart skin_hit(CGPoint p)
{
    CGPoint h = skin_home_centre();
    CGFloat dx = p.x - h.x, dy = p.y - h.y;

    if (dx * dx + dy * dy <= SKIN_HOME_R * SKIN_HOME_R) {
        return SKIN_HOME;
    }
    if (CGRectContainsPoint(CGRectInset(skin_sleep_rect(), -6, -8), p)) {
        return SKIN_SLEEP;
    }
    if (CGRectContainsPoint(CGRectInset(skin_ringer_rect(), -8, -4), p)) {
        return SKIN_RINGER;
    }
    if (CGRectContainsPoint(CGRectInset(skin_volup_rect(), -8, -4), p)) {
        return SKIN_VOLUP;
    }
    if (CGRectContainsPoint(CGRectInset(skin_voldown_rect(), -8, -4), p)) {
        return SKIN_VOLDOWN;
    }
    return SKIN_NONE;
}

/* ------------------------------------------------------------------ */
/* Drawing                                                            */

static CGGradientRef skin_gradient(CGColorSpaceRef cs, const CGFloat *rgba,
                                   const CGFloat *locs, size_t n)
{
    return CGGradientCreateWithColorComponents(cs, rgba, locs, n);
}

static void skin_fill_linear(CGContextRef c, CGPathRef clip, CGColorSpaceRef cs,
                             const CGFloat *rgba, const CGFloat *locs, size_t n,
                             CGPoint from, CGPoint to)
{
    CGGradientRef g = skin_gradient(cs, rgba, locs, n);

    CGContextSaveGState(c);
    CGContextAddPath(c, clip);
    CGContextClip(c);
    CGContextDrawLinearGradient(c, g, from, to,
                                kCGGradientDrawsBeforeStartLocation |
                                kCGGradientDrawsAfterEndLocation);
    CGContextRestoreGState(c);
    CGGradientRelease(g);
}

/* polished stainless steel, lit from the upper left */
static void skin_steel(CGContextRef c, CGPathRef path, CGRect r, CGColorSpaceRef cs,
                       bool vertical)
{
    static const CGFloat rgba[] = {
        0.62, 0.63, 0.65, 1,
        0.93, 0.94, 0.95, 1,
        0.99, 0.99, 1.00, 1,
        0.70, 0.71, 0.73, 1,
        0.84, 0.85, 0.86, 1,
        0.55, 0.56, 0.58, 1,
        0.90, 0.91, 0.92, 1,
        0.66, 0.67, 0.69, 1,
    };
    static const CGFloat locs[] = { 0, 0.06, 0.14, 0.34, 0.55, 0.78, 0.93, 1 };

    skin_fill_linear(c, path, cs, rgba, locs, 8,
                     CGPointMake(CGRectGetMinX(r), CGRectGetMinY(r)),
                     vertical ? CGPointMake(CGRectGetMinX(r), CGRectGetMaxY(r))
                              : CGPointMake(CGRectGetMaxX(r), CGRectGetMinY(r)));
}

static void skin_stroke(CGContextRef c, CGPathRef path, CGFloat w,
                        CGFloat r, CGFloat g, CGFloat b, CGFloat a)
{
    CGContextSaveGState(c);
    CGContextAddPath(c, path);
    CGContextSetRGBStrokeColor(c, r, g, b, a);
    CGContextSetLineWidth(c, w);
    CGContextStrokePath(c);
    CGContextRestoreGState(c);
}

/* one of the controls standing off the band */
static void skin_side_control(CGContextRef c, CGRect r, CGColorSpaceRef cs,
                              bool pressed)
{
    CGFloat rad = MIN(r.size.width, r.size.height) / 2 - 1;
    CGPathRef p = CGPathCreateWithRoundedRect(r, rad, rad, NULL);
    bool vertical = r.size.height < r.size.width;

    skin_steel(c, p, r, cs, vertical);
    if (pressed) {
        CGContextSaveGState(c);
        CGContextAddPath(c, p);
        CGContextSetRGBFillColor(c, 0, 0, 0, 0.22);
        CGContextFillPath(c);
        CGContextRestoreGState(c);
    }
    skin_stroke(c, p, 1.2, 0.30, 0.31, 0.33, 0.9);
    CGPathRelease(p);
}

/*
 * The phone, in device space (y down). @pressed: the control held down,
 * drawn in; @silent: the ring/silent switch's position.
 */
static void skin_draw(CGContextRef c, CGColorSpaceRef cs, SkinPart pressed,
                      bool silent)
{
    CGRect body = skin_body(), screen = skin_screen();
    CGRect glass = CGRectInset(body, SKIN_BAND, SKIN_BAND);
    CGPathRef bodyp, glassp, p;
    CGPoint home = skin_home_centre();
    CGFloat cx = CGRectGetMidX(body);
    CGFloat ear_y = SKIN_MARGIN + 118;

    CGContextSetShouldAntialias(c, YES);
    CGContextSetAllowsAntialiasing(c, YES);

    /* the controls on the band, under the body's edge */
    skin_side_control(c, skin_sleep_rect(), cs, pressed == SKIN_SLEEP);
    skin_side_control(c, skin_volup_rect(), cs, pressed == SKIN_VOLUP);
    skin_side_control(c, skin_voldown_rect(), cs, pressed == SKIN_VOLDOWN);
    {
        /* ring/silent: a slot in the band, the toggle up (ring) or down */
        CGRect slot = skin_ringer_rect();
        CGRect knob = CGRectMake(slot.origin.x, slot.origin.y + (silent ? 30 : 4),
                                 slot.size.width, 32);

        p = CGPathCreateWithRoundedRect(slot, 6, 6, NULL);
        CGContextAddPath(c, p);
        CGContextSetRGBFillColor(c, 0.20, 0.21, 0.22, 1);
        CGContextFillPath(c);
        CGPathRelease(p);
        if (silent) {                   /* the orange mark shows when silent */
            CGContextSetRGBFillColor(c, 0.98, 0.45, 0.10, 1);
            CGContextFillRect(c, CGRectMake(slot.origin.x + 2, slot.origin.y + 8,
                                            8, 16));
        }
        skin_side_control(c, knob, cs, pressed == SKIN_RINGER);
    }

    /* the band */
    bodyp = CGPathCreateWithRoundedRect(body, SKIN_RADIUS, SKIN_RADIUS, NULL);
    skin_steel(c, bodyp, body, cs, false);
    {
        /* soft light from above, shade below */
        static const CGFloat rgba[] = {
            1, 1, 1, 0.35,
            1, 1, 1, 0.0,
            0, 0, 0, 0.0,
            0, 0, 0, 0.25,
        };
        static const CGFloat locs[] = { 0, 0.12, 0.85, 1 };

        skin_fill_linear(c, bodyp, cs, rgba, locs, 4,
                         CGPointMake(0, body.origin.y),
                         CGPointMake(0, CGRectGetMaxY(body)));
    }
    {
        /*
         * The antenna gaps: black breaks across the band, on the top edge
         * left of centre and on each side near the bottom.
         */
        CGRect gaps[] = {
            CGRectMake(body.origin.x + 196, body.origin.y - 1, 7, SKIN_BAND + 2),
            CGRectMake(body.origin.x - 1, CGRectGetMaxY(body) - 176, SKIN_BAND + 2, 7),
            CGRectMake(CGRectGetMaxX(body) - SKIN_BAND - 1, CGRectGetMaxY(body) - 176,
                       SKIN_BAND + 2, 7),
        };

        CGContextSaveGState(c);
        CGContextAddPath(c, bodyp);
        CGContextClip(c);
        CGContextSetRGBFillColor(c, 0.05, 0.05, 0.06, 1);
        CGContextFillRects(c, gaps, 3);
        CGContextRestoreGState(c);
    }
    skin_stroke(c, bodyp, 2.0, 0.27, 0.28, 0.30, 1);
    p = CGPathCreateWithRoundedRect(CGRectInset(body, 2.5, 2.5), SKIN_RADIUS - 2.5,
                                    SKIN_RADIUS - 2.5, NULL);
    skin_stroke(c, p, 1.4, 1, 1, 1, 0.55);
    CGPathRelease(p);

    /* the glass front */
    glassp = CGPathCreateWithRoundedRect(glass, SKIN_RADIUS - SKIN_BAND,
                                         SKIN_RADIUS - SKIN_BAND, NULL);
    {
        static const CGFloat rgba[] = {
            0.060, 0.060, 0.068, 1,
            0.022, 0.022, 0.026, 1,
            0.012, 0.012, 0.015, 1,
            0.040, 0.040, 0.046, 1,
        };
        static const CGFloat locs[] = { 0, 0.3, 0.75, 1 };

        skin_fill_linear(c, glassp, cs, rgba, locs, 4,
                         CGPointMake(0, glass.origin.y),
                         CGPointMake(0, CGRectGetMaxY(glass)));
    }
    skin_stroke(c, glassp, 3.0, 0, 0, 0, 1);            /* where glass meets steel */
    p = CGPathCreateWithRoundedRect(CGRectInset(glass, 2.5, 2.5),
                                    SKIN_RADIUS - SKIN_BAND - 2.5,
                                    SKIN_RADIUS - SKIN_BAND - 2.5, NULL);
    skin_stroke(c, p, 1.0, 1, 1, 1, 0.10);              /* the glass's bevel */
    CGPathRelease(p);

    /* the display's black border under the glass */
    p = CGPathCreateWithRect(CGRectInset(screen, -7, -7), NULL);
    CGContextAddPath(c, p);
    CGContextSetRGBFillColor(c, 0.004, 0.004, 0.006, 1);
    CGContextFillPath(c);
    skin_stroke(c, p, 1.0, 0.16, 0.16, 0.18, 0.6);
    CGPathRelease(p);

    /* earpiece */
    {
        CGRect ear = CGRectMake(cx - 64, ear_y - 8.5, 128, 17);
        static const CGFloat rgba[] = {
            0.02, 0.02, 0.02, 1,
            0.13, 0.13, 0.14, 1,
        };
        static const CGFloat locs[] = { 0, 1 };

        p = CGPathCreateWithRoundedRect(ear, 8.5, 8.5, NULL);
        skin_fill_linear(c, p, cs, rgba, locs, 2,
                         CGPointMake(0, ear.origin.y), CGPointMake(0, CGRectGetMaxY(ear)));
        CGContextSaveGState(c);
        CGContextAddPath(c, p);
        CGContextClip(c);
        CGContextSetRGBFillColor(c, 0.28, 0.28, 0.30, 0.55);     /* the grille */
        for (CGFloat y = ear.origin.y + 4; y < CGRectGetMaxY(ear) - 2; y += 4.5) {
            for (CGFloat x = ear.origin.x + 6 + fmod(y, 9) / 2; x < CGRectGetMaxX(ear) - 4;
                 x += 5) {
                CGContextFillEllipseInRect(c, CGRectMake(x, y, 1.6, 1.6));
            }
        }
        CGContextRestoreGState(c);
        skin_stroke(c, p, 1.2, 0.30, 0.30, 0.32, 0.9);
        CGPathRelease(p);
    }

    /* front camera, left of the earpiece */
    {
        CGPoint cam = CGPointMake(cx - 118, ear_y - 2);
        CGGradientRef g;
        static const CGFloat lens[] = {
            0.20, 0.30, 0.52, 1,
            0.06, 0.08, 0.16, 1,
            0.01, 0.01, 0.03, 1,
        };
        static const CGFloat locs[] = { 0, 0.55, 1 };

        CGContextSetRGBFillColor(c, 0.07, 0.07, 0.08, 1);
        CGContextFillEllipseInRect(c, CGRectMake(cam.x - 15, cam.y - 15, 30, 30));
        p = CGPathCreateWithEllipseInRect(CGRectMake(cam.x - 15, cam.y - 15, 30, 30), NULL);
        skin_stroke(c, p, 1.2, 0.24, 0.24, 0.26, 1);
        CGPathRelease(p);
        g = skin_gradient(cs, lens, locs, 3);
        CGContextSaveGState(c);
        CGContextAddEllipseInRect(c, CGRectMake(cam.x - 9, cam.y - 9, 18, 18));
        CGContextClip(c);
        CGContextDrawRadialGradient(c, g, CGPointMake(cam.x - 2, cam.y - 2), 0,
                                    cam, 9, kCGGradientDrawsAfterEndLocation);
        CGContextRestoreGState(c);
        CGGradientRelease(g);
        CGContextSetRGBFillColor(c, 1, 1, 1, 0.55);
        CGContextFillEllipseInRect(c, CGRectMake(cam.x - 5, cam.y - 5, 3.5, 3.5));
    }

    /* the Home button: a concave disc with its rounded square */
    {
        CGRect disc = CGRectMake(home.x - SKIN_HOME_R, home.y - SKIN_HOME_R,
                                 2 * SKIN_HOME_R, 2 * SKIN_HOME_R);
        CGGradientRef g;
        static const CGFloat fill[] = {
            0.045, 0.045, 0.050, 1,
            0.075, 0.075, 0.082, 1,
            0.120, 0.120, 0.128, 1,
        };
        static const CGFloat locs[] = { 0, 0.7, 1 };
        bool in = pressed == SKIN_HOME;

        g = skin_gradient(cs, fill, locs, 3);
        CGContextSaveGState(c);
        CGContextAddEllipseInRect(c, disc);
        CGContextClip(c);
        CGContextDrawRadialGradient(c, g, CGPointMake(home.x, home.y - 12), 0,
                                    home, SKIN_HOME_R,
                                    kCGGradientDrawsAfterEndLocation);
        {
            /* concave: shadowed at the top, catching light at the bottom */
            static const CGFloat rim[] = {
                0, 0, 0, 0.55,
                0, 0, 0, 0.0,
                1, 1, 1, 0.0,
                1, 1, 1, 0.10,
            };
            static const CGFloat rl[] = { 0, 0.35, 0.8, 1 };
            CGGradientRef rg = skin_gradient(cs, rim, rl, 4);

            CGContextDrawLinearGradient(c, rg, CGPointMake(0, disc.origin.y),
                                        CGPointMake(0, CGRectGetMaxY(disc)), 0);
            CGGradientRelease(rg);
        }
        if (in) {
            CGContextSetRGBFillColor(c, 0, 0, 0, 0.35);
            CGContextFillRect(c, disc);
        }
        CGContextRestoreGState(c);
        CGGradientRelease(g);
        p = CGPathCreateWithEllipseInRect(disc, NULL);
        skin_stroke(c, p, 2.4, 0.00, 0.00, 0.00, 1);
        CGPathRelease(p);
        p = CGPathCreateWithEllipseInRect(CGRectInset(disc, 2, 2), NULL);
        skin_stroke(c, p, 1.2, 0.26, 0.26, 0.28, 0.9);
        CGPathRelease(p);
        p = CGPathCreateWithRoundedRect(CGRectMake(home.x - 22, home.y - 22, 44, 44),
                                        10, 10, NULL);
        skin_stroke(c, p, 3.0, 0.48, 0.48, 0.50, in ? 0.6 : 0.9);
        CGPathRelease(p);
    }

    /* a faint reflection across the glass, not over the display */
    {
        CGMutablePathRef clip = CGPathCreateMutable();
        static const CGFloat rgba[] = {
            1, 1, 1, 0.11,
            1, 1, 1, 0.035,
            1, 1, 1, 0.0,
        };
        static const CGFloat locs[] = { 0, 0.45, 0.62 };
        CGGradientRef g = skin_gradient(cs, rgba, locs, 3);

        CGPathAddPath(clip, NULL, glassp);
        CGPathAddRect(clip, NULL, CGRectInset(screen, -7, -7));
        CGContextSaveGState(c);
        CGContextAddPath(c, clip);
        CGContextEOClip(c);
        CGContextDrawLinearGradient(c, g, glass.origin,
                                    CGPointMake(CGRectGetMaxX(glass),
                                                CGRectGetMidY(glass)), 0);
        CGContextRestoreGState(c);
        CGGradientRelease(g);
        CGPathRelease(clip);
    }
    CGPathRelease(glassp);
    CGPathRelease(bodyp);
}
