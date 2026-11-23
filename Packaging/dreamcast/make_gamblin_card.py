# make_gamblin_card.py - the Gamblin Games card shown once at boot, after Blizzard's logo
# movie and before the title screen (Source/DiabloUI/title.cpp, UiGamblinCard).
#
# Black field; a white die seen from its corner (the one-pip face up, red); GAMBLIN in
# slanted gold block capitals; GAMES spaced out between two red rules. The same card as on
# the Revenge of Death Adder disc, drawn here at 640x480 for the menus' 8-bit screen.
#
# Writes assets/ui_art/gamblin.clx (one full-screen frame) and gamblin.pal (256 x RGB):
#   python Packaging/dreamcast/make_gamblin_card.py [preview.png]
# Needs Pillow + numpy and Windows' Arial Black. The two output files are committed, so the
# build itself needs none of this.
import math, os, struct, sys
import numpy as np
from PIL import Image, ImageDraw, ImageFont

ROOT = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
FONT = r'C:\Windows\Fonts\ariblk.ttf'
W, H = 320, 240          # the design grid
OUT = 2                  # output pixels per grid unit (640x480)
GK = 12                  # drawn this many times larger than the grid, then box-filtered down


def die(d, cx, cy, s):
    c30 = math.cos(math.radians(30))
    P = lambda x, y: ((cx + x * s) * GK, (cy + y * s) * GK)
    T, R, L, C, B, BR, BL = (0, -1), (c30, -.5), (-c30, -.5), (0, 0), (0, 1), (c30, .5), (-c30, .5)
    faces = [((L, T, R, C), (255, 255, 255)), ((L, C, B, BL), (214, 216, 224)), ((C, R, BR, B), (150, 154, 168))]
    for pts, col in faces:
        d.polygon([P(*q) for q in pts], fill=col)
    for a, b in ((L, T), (T, R), (R, BR), (BR, B), (B, BL), (BL, L)):
        d.line([P(*a), P(*b)], fill=(72, 76, 92), width=GK)
    for a, b in ((C, L), (C, R), (C, B)):                    # the three near edges catch the light
        d.line([P(*a), P(*b)], fill=(255, 255, 255), width=GK)

    def pips(o, u, v, spots, col, r):
        for a, b in spots:
            ring = []
            for k in range(48):
                ca, sa = math.cos(k * math.pi / 24) * r, math.sin(k * math.pi / 24) * r
                ring.append(P(o[0] + u[0] * (a + ca) + v[0] * (b + sa), o[1] + u[1] * (a + ca) + v[1] * (b + sa)))
            d.polygon(ring, fill=col)
    pips(L, (c30, -.5), (c30, .5), [(.5, .5)], (216, 0, 0), .2)                                   # top: one
    pips(L, (c30, .5), (0, 1), [(.24, .24), (.5, .5), (.76, .76)], (16, 16, 24), .12)              # left: three
    pips(C, (c30, -.5), (0, 1), [(.27, .27), (.73, .73)], (16, 16, 24), .12)                       # right: two


def word(txt, cap, pitch=0, slant=0.0):
    """a word as a smooth mask (0..255) at GK scale, cap = capital height in grid units"""
    f = ImageFont.truetype(FONT, 200)
    capf = f.getbbox('E')[3] - f.getbbox('E')[1]
    f = ImageFont.truetype(FONT, int(200 * cap * GK / capf))
    ws = [f.getlength(c) + pitch * GK for c in txt]
    m = Image.new('L', (int(sum(ws)) + 4 * cap * GK, 3 * cap * GK), 0)
    d = ImageDraw.Draw(m)
    x = cap * GK
    for c, w in zip(txt, ws):
        d.text((x, 2 * cap * GK), c, font=f, fill=255, anchor='ls')
        x += w
    if slant:
        m = m.transform(m.size, Image.AFFINE, (1, slant, -slant * 2 * cap * GK, 0, 1, 0), Image.BILINEAR)
    return m.crop(m.getbbox())


def card():
    big = Image.new('RGB', (W * GK, H * GK), (0, 0, 0))
    d = ImageDraw.Draw(big)
    die(d, 160, 74, 30)
    # GAMBLIN: gold, pale at the top, a white horizon, deep orange below it rising back to gold
    m = word('GAMBLIN', 30, 1, 0.22)
    h = m.height
    y = np.arange(h)[:, None] / (h - 1.0)
    top = np.array([255, 240, 150]) + (np.array([255, 255, 236]) - np.array([255, 240, 150])) * np.clip(y / .5, 0, 1)
    bot = np.array([120, 52, 0]) + (np.array([255, 200, 40]) - np.array([120, 52, 0])) * np.clip((y - .54) / .46, 0, 1)
    row = np.where(y < .52, top, bot)
    face = Image.fromarray(np.broadcast_to(row[:, None, :], (h, m.width, 3)).astype(np.uint8))
    x0, y0 = (W * GK - m.width) // 2, 118 * GK
    edge = Image.new('RGB', m.size, (96, 36, 0))
    for k in range(1, 3 * GK + 1):                            # the block's side: three units down and right
        big.paste(edge, (x0 + k, y0 + k), m)
    big.paste(face, (x0, y0), m)
    # GAMES: spaced capitals between two rules
    g = word('GAMES', 11, 9)
    gy = 166 * GK
    gx = (W * GK - g.width) // 2 + 4 * GK
    big.paste(Image.new('RGB', g.size, (236, 236, 236)), (gx, gy), g)
    mid = gy + g.height // 2
    for xa, xb in ((x0 + 2 * GK, gx - 12 * GK), (gx + g.width + 8 * GK, x0 + m.width)):
        d.rectangle([xa, mid - GK, xb, mid + GK - 1], fill=(200, 0, 0))
    return big.resize((W * OUT, H * OUT), Image.BOX)


# ---- CLX, as Source/utils/clx_encode.hpp writes it (no transparency) ----
def fill_run(out, color, width):
    while width >= 0x3F:
        out += bytes((0x80, color))
        width -= 0x3F
    if width:
        out += bytes((0xBF - width, color))


def pixels_run(out, src):
    while len(src) >= 0x41:
        out.append(0xBF)
        out += src[:0x41]
        src = src[0x41:]
    if len(src):
        out.append(256 - len(src))
        out += src


def line_runs(out, src):
    begin = prev_begin = 0
    run = 1
    for i in range(1, len(src)):
        if src[i] == src[i - 1]:
            run += 1
            continue
        if run >= 3:
            pixels_run(out, src[begin:prev_begin])
            fill_run(out, src[prev_begin], run)
            begin = i
        prev_begin = i
        run = 1
    if run >= 2:
        pixels_run(out, src[begin:prev_begin])
        fill_run(out, src[prev_begin], run)
    else:
        pixels_run(out, src[begin:])


def clx(indexed):
    h, w = indexed.shape
    body = bytearray(struct.pack('<HHH', 6, w, h))
    for yy in range(h - 1, -1, -1):                           # bottom line first
        line_runs(body, indexed[yy].tobytes())
    return struct.pack('<III', 1, 12, 12 + len(body)) + bytes(body)


def unclx(data):
    """decode, to check the file against the picture"""
    n, a, b = struct.unpack_from('<III', data)
    hs, w, h = struct.unpack_from('<HHH', data, a)
    p, px = a + hs, bytearray()
    while p < b:
        v = data[p]; p += 1
        if v < 0x80:
            raise ValueError('transparent run in an opaque picture')
        if v <= 0xBE:
            px += bytes([data[p]]) * (0xBF - v); p += 1
        else:
            k = 256 - v
            px += data[p:p + k]; p += k
    return np.frombuffer(bytes(px), np.uint8).reshape(h, w)[::-1]


def main():
    im = card()
    q = im.quantize(255, method=Image.MEDIANCUT, dither=Image.NONE)
    pal = q.getpalette()[:255 * 3]
    idx = np.asarray(q).astype(np.uint8) + 1                  # colour 0 stays pure black for the border
    pal = [0, 0, 0] + pal
    black = [i for i in range(1, 256) if pal[i * 3:i * 3 + 3] == [0, 0, 0]]
    for i in black:
        idx[idx == i] = 0
    data = clx(idx)
    assert (unclx(data) == idx).all()
    out = os.path.join(ROOT, 'assets', 'ui_art')
    open(os.path.join(out, 'gamblin.clx'), 'wb').write(data)
    open(os.path.join(out, 'gamblin.pal'), 'wb').write(bytes(pal))
    print('gamblin.clx %d bytes, %dx%d, %d colours' % (len(data), idx.shape[1], idx.shape[0], len(np.unique(idx))))
    if len(sys.argv) > 1:
        rgb = np.array(pal, np.uint8).reshape(256, 3)[idx]
        Image.fromarray(rgb).save(sys.argv[1])


main()
