#!/usr/bin/env python3
"""Classify a screenshot: prints "off" (display dark), "locked" (the lock
screen's slide-to-unlock bar), "spotlight" (SpringBoard's search page),
"home" (first home screen page), "settings" (the Settings app's top
page), "poweroff" (the slide-to-power-off prompt) or "on" (anything else).
Usage: screen.py FILE.png"""
import json
import os
import sys

from PIL import Image, ImageStat

im = Image.open(sys.argv[1]).convert('RGB')
grey = im.convert('L')
with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'screens.json')) as f:
    SCREENS = json.load(f)


def looks_like(name):
    """Each screen is told apart by brightness alone: the mean and spread of
    a region's cells (16 x 6), against the numbers in screens.json."""
    s = SCREENS[name]
    x0, y0, x1, y1 = s['box']
    w, h, (nx, ny) = x1 - x0, y1 - y0, SCREENS['grid']
    got = []
    for y in range(ny):
        for x in range(nx):
            c = ImageStat.Stat(grey.crop((x0 + x * w // nx, y0 + y * h // ny,
                                          x0 + (x + 1) * w // nx, y0 + (y + 1) * h // ny)))
            got += [c.mean[0], c.stddev[0]]
    return sum(abs(a - b) for a, b in zip(got, s['cells'])) / len(got) < s['limit']


def settings_title():
    """The navigation bar's title is as wide as "Settings" (white text)."""
    bar = grey.crop((160, 50, 480, 115)).point(lambda v: 255 if v > 225 else 0)
    px = bar.load()
    lit = [x for x in range(320) if sum(px[x, y] > 0 for y in range(65)) >= 2]
    return bool(lit) and abs(lit[0] - 81) <= 3 and abs(lit[-1] - 234) <= 3


def white(x, y):
    return min(im.getpixel((x, y))) > 220


def first_page_dot():
    """The page indicator's current-page dot (white, 12 px round, on row
    770) is page 1's: no other page's dot (grey) to its left, just the
    Spotlight magnifier, which is darker. Any number of pages (the dots
    move as pages are added); independent of the wallpaper behind."""
    lit = [x for x in range(230, 420) if white(x, 770)]
    if not lit or lit[-1] - lit[0] > 13:
        return False
    c = (lit[0] + lit[-1]) // 2
    dots = [x for x in range(230, lit[0] - 3) if sum(im.getpixel((x, 770))) / 3 > 110]
    return (not dots and white(c, 765) and white(c, 775)
            and not white(c, 761) and not white(c, 779))


if max(ImageStat.Stat(im).mean) < 3:
    print('off')
elif looks_like('poweroff'):
    print('poweroff')
elif looks_like('locked'):
    print('locked')
elif looks_like('spotlight'):
    print('spotlight')
elif first_page_dot():
    print('home')
elif settings_title():
    print('settings')
else:
    print('on')
