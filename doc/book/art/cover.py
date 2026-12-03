#!/usr/bin/python3 -I
# Draw the picture on the cover, without its text, as SVG: a shoal of small
# fish in sunlit water, swimming together in the shape of a sea star.
# The build (tools/build.py) uses the committed cover.svg, made with
#   cover.py > cover.svg
# and puts the title and the author on it, in the book's fonts, for each size
# of cover. The build doesn't run this script, so the picture can't change by
# accident (a newer Python could change the random numbers); run it only to
# make a new version deliberately, and commit the result. To move or recolor
# a single fish, edit its line in cover.svg.
#
# The picture is drawn in a frame of 1760 x 2500, a B5 page in tenths of a
# millimeter. The water extends far beyond the frame, so that a cover of
# another shape, or with bleed for printing, shows more water around it.
# The frame leaves room for text above y=750 and below y=2150.

import math
import random

W, H = 1760, 2500
rng = random.Random(1)

def star_polygon(cx, cy, R, r, n=5):
    points = []
    for i in range(2 * n):
        a = math.radians(-90 + i * 180 / n)
        rr = R if i % 2 == 0 else r
        points.append((cx + rr * math.cos(a), cy + rr * math.sin(a)))
    return points

def inside(poly, x, y):
    c = False
    j = len(poly) - 1
    for i in range(len(poly)):
        xi, yi = poly[i]
        xj, yj = poly[j]
        if (yi > y) != (yj > y) and x < (xj - xi) * (y - yi) / (yj - yi) + xi:
            c = not c
        j = i
    return c

def fish(x, y, angle, length, color, opacity=1.0):
    op = '' if opacity == 1.0 else f' opacity="{opacity:.2f}"'
    return (f'<use href="#fish" fill="{color}"{op} transform="translate({x:.1f} {y:.1f}) '
            f'rotate({angle:.1f}) scale({length / 100:.3f})"/>')

out = []
# Sunbeams from above the surface, fading as they go down.
cx, cy = W * 0.6, -200
out.append('<g filter="url(#blur)" fill="url(#beam)">')
for _ in range(14):
    a = math.radians(rng.uniform(60, 120))
    w = math.radians(rng.uniform(1.5, 4))
    p1 = (cx + 2600 * math.cos(a - w), cy + 2600 * math.sin(a - w))
    p2 = (cx + 2600 * math.cos(a + w), cy + 2600 * math.sin(a + w))
    out.append(f'<polygon points="{cx:.0f},{cy} {p1[0]:.0f},{p1[1]:.0f} {p2[0]:.0f},{p2[1]:.0f}" '
               f'opacity="{rng.uniform(0.5, 1.4) / 1.4:.3f}"/>')
out.append('</g>')

# The shoal: fish in staggered rows, all swimming the same way, kept where
# they fall inside the star.
WARM = ['#ffc845', '#ffb03b', '#ff8a3d', '#ff6b4a', '#ffd76e']
poly = star_polygon(W / 2, 1500, 640, 290)
L, angle = 62, -18
dx, dy = L * 1.05, L * 0.55
row, y = 0, 800
while y < 2200:
    x = 200 + (row % 2) * dx / 2
    while x < 1560:
        px = x + rng.uniform(-0.25, 0.25) * L
        py = y + rng.uniform(-0.25, 0.25) * L * 0.5
        if inside(poly, px, py):
            out.append(fish(px, py, angle + rng.uniform(-6, 6),
                            L * rng.uniform(0.85, 1.1), rng.choice(WARM)))
        x += dx
    y += dy
    row += 1
# A few strays.
for _ in range(9):
    out.append(fish(rng.uniform(150, 1600), rng.uniform(850, 2250), angle + rng.uniform(-10, 10),
                    60, rng.choice(WARM), opacity=0.8))
# Bubbles.
for _ in range(25):
    out.append(f'<circle cx="{rng.uniform(100, 1660):.0f}" cy="{rng.uniform(700, 2300):.0f}" '
               f'r="{rng.uniform(4, 14):.1f}" fill="none" stroke="#ffffff" stroke-width="2.5" '
               f'opacity="{rng.uniform(0.25, 0.6):.2f}"/>')

# The back of the printed cover, in a frame of its own, which the build
# places beside the spine (it is in <defs>, so the front alone doesn't show
# it). Its own random numbers keep the front as it was.
rng = random.Random(2)
back = ['<g id="back">', '<g filter="url(#blur)" fill="url(#beam)">']
cx = W * 0.45
for _ in range(9):
    a = math.radians(rng.uniform(65, 115))
    w = math.radians(rng.uniform(1.5, 3.5))
    p1 = (cx + 2600 * math.cos(a - w), cy + 2600 * math.sin(a - w))
    p2 = (cx + 2600 * math.cos(a + w), cy + 2600 * math.sin(a + w))
    back.append(f'<polygon points="{cx:.0f},{cy} {p1[0]:.0f},{p1[1]:.0f} '
                f'{p2[0]:.0f},{p2[1]:.0f}" opacity="{rng.uniform(0.3, 0.8):.3f}"/>')
back.append('</g>')
# Bubbles, outside the text: between the main text and the line at the
# bottom, and along the edge by the spine.
for x0, x1, y0, y1, n in ((250, 1500, 1800, 2080, 7), (1600, 1700, 300, 1400, 4)):
    for _ in range(n):
        back.append(f'<circle cx="{rng.uniform(x0, x1):.0f}" cy="{rng.uniform(y0, y1):.0f}" '
                    f'r="{rng.uniform(4, 12):.1f}" fill="none" stroke="#ffffff" '
                    f'stroke-width="2.5" opacity="{rng.uniform(0.2, 0.45):.2f}"/>')
# A few late fish, between the text and the bottom line, swimming toward
# the spine to join the shoal on the front.
for x, y in ((480, 1990), (690, 1900), (830, 2050), (1040, 1870), (1180, 2000), (1390, 1920)):
    back.append(fish(x + rng.uniform(-40, 40), y + rng.uniform(-20, 20), angle + rng.uniform(-8, 8),
                     62 * rng.uniform(0.9, 1.1), rng.choice(WARM)))
back.append('</g>')

print(f'''<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 {W} {H}" width="{W}" height="{H}">
<defs>
<linearGradient id="sea" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="0" y2="{H}">
<stop offset="0" stop-color="#3cc6cf"/><stop offset="0.35" stop-color="#127aa3"/>
<stop offset="1" stop-color="#071f3d"/></linearGradient>
<linearGradient id="beam" gradientUnits="userSpaceOnUse" x1="0" y1="0" x2="0" y2="{H}">
<stop offset="0" stop-color="#ffffff" stop-opacity="0.1"/>
<stop offset="1" stop-color="#ffffff" stop-opacity="0"/></linearGradient>
<filter id="blur" x="-1" y="-1" width="3" height="3"><feGaussianBlur stdDeviation="12"/></filter>
<g id="fish">
<path d="M50,0 Q5,-32 -38,0 Q5,32 50,0Z"/>
<path d="M-32,0 L-62,-22 L-54,0 L-62,22Z"/>
<circle cx="30" cy="-4" r="4.5" fill="#1a2238"/>
</g>
{chr(10).join(back)}
</defs>
<rect x="-{4 * W}" y="-{4 * H}" width="{9 * W}" height="{9 * H}" fill="url(#sea)"/>''')
print('\n'.join(out))
print('</svg>')
