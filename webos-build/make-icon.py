#!/usr/bin/env python3
"""Draw the app icon: a phone sending its screen to a TV.

usage: make-icon.py <out-dir>   (needs Pillow)

Writes icon.png (80x80, the launcher's size on webOS 2) and largeIcon.png
(130x130) into out-dir. Drawn at 8x and scaled down for smooth edges.
"""
import sys

from PIL import Image, ImageDraw

SS = 8                      # supersampling factor
BASE = 160                  # design grid, in px at 1x
TOP = (32, 110, 220)        # gradient, top-left
BOTTOM = (108, 58, 200)     # gradient, bottom-right
WHITE = (255, 255, 255, 255)


def draw(size):
    n = BASE * SS
    s = n / BASE            # design px -> canvas px

    grad = Image.new("RGBA", (n, n))
    px = grad.load()
    for y in range(n):
        for x in range(n):
            t = (x + y) / (2.0 * n)
            px[x, y] = tuple(int(a + (b - a) * t) for a, b in zip(TOP, BOTTOM)) + (255,)
    mask = Image.new("L", (n, n), 0)
    ImageDraw.Draw(mask).rounded_rectangle([0, 0, n - 1, n - 1], radius=int(34 * s), fill=255)
    img = Image.new("RGBA", (n, n), (0, 0, 0, 0))
    img.paste(grad, (0, 0), mask)

    d = ImageDraw.Draw(img)
    w = int(7 * s)          # stroke width

    def glow(rect, radius):
        # a translucent white fill, blended over what is already drawn
        layer = Image.new("RGBA", img.size, (0, 0, 0, 0))
        ImageDraw.Draw(layer).rounded_rectangle(rect, radius=radius, fill=(255, 255, 255, 120))
        img.alpha_composite(layer)

    def box(x0, y0, x1, y1):
        return [int(x0 * s), int(y0 * s), int(x1 * s), int(y1 * s)]

    # TV: screen outline and stand
    d.rounded_rectangle(box(50, 34, 134, 92), radius=int(7 * s), outline=WHITE, width=w)
    d.rounded_rectangle(box(80, 98, 104, 104), radius=int(3 * s), fill=WHITE)
    # what the phone shows, mirrored on the TV
    glow(box(80, 48, 104, 78), int(3 * s))

    # phone, overlapping the TV's lower-left corner
    d.rounded_rectangle(box(24, 70, 60, 132), radius=int(7 * s), fill=(42, 86, 200, 255))
    d.rounded_rectangle(box(24, 70, 60, 132), radius=int(7 * s), outline=WHITE, width=w)
    glow(box(33, 80, 51, 112), int(2 * s))
    d.ellipse(box(39, 118, 45, 124), fill=WHITE)

    # signal arcs from the phone towards the TV
    for r in (14, 25):
        d.arc(box(62 - r, 66 - r, 62 + r, 66 + r), start=270, end=360, fill=WHITE, width=int(6 * s))

    return img.resize((size, size), Image.LANCZOS)


def main():
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    out = sys.argv[1]
    draw(80).save(out + "/icon.png", optimize=True)
    draw(130).save(out + "/largeIcon.png", optimize=True)


main()
