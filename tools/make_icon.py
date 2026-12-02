#!/usr/bin/env python3
"""Generate app/linklock.ico (16x16 + 32x32, 32 bpp).

The mark is two panels: a filled one (the real display) and an outlined one overlapping it on the
right (the virtual mirror LinkLock keeps ready). Pure stdlib so the build needs no image library.
"""
import struct
import sys

def canvas(size):
    return [[(0, 0, 0, 0) for _ in range(size)] for _ in range(size)]

def put(img, x, y, rgba):
    n = len(img)
    if 0 <= x < n and 0 <= y < n:
        img[y][x] = rgba

def rect(img, x0, y0, x1, y1, rgba):
    for y in range(y0, y1 + 1):
        for x in range(x0, x1 + 1):
            put(img, x, y, rgba)

def frame(img, x0, y0, x1, y1, rgba):
    rect(img, x0, y0, x1, y0, rgba)
    rect(img, x0, y1, x1, y1, rgba)
    rect(img, x0, y0, x0, y1, rgba)
    rect(img, x1, y0, x1, y1, rgba)

DARK = (24, 28, 38, 255)
LIGHT = (232, 236, 244, 255)
BLUE = (72, 140, 255, 255)

def draw(size):
    img = canvas(size)
    s = size / 32.0

    def p(v):
        return int(round(v * s))

    # Real panel: filled body, dark bezel, light screen.
    rect(img, p(2), p(5), p(19), p(19), DARK)
    rect(img, p(3), p(6), p(18), p(17), LIGHT)
    rect(img, p(5), p(8), p(16), p(14), (120, 132, 152, 255))
    # Stand.
    rect(img, p(9), p(19), p(12), p(22), DARK)
    rect(img, p(6), p(22), p(15), p(24), DARK)

    # Virtual mirror: outlined body with a blue screen, overlapping to the right.
    frame(img, p(17), p(9), p(30), p(25), DARK)
    frame(img, p(18), p(10), p(29), p(24), BLUE)
    rect(img, p(19), p(11), p(28), p(23), (36, 68, 140, 255))
    frame(img, p(19), p(11), p(28), p(23), BLUE)
    # Stand.
    rect(img, p(22), p(25), p(25), p(27), DARK)
    rect(img, p(20), p(27), p(27), p(28), DARK)
    return img

def encode(img):
    n = len(img)
    rows = b''.join(
        b''.join(struct.pack('<BBBB', px[2], px[1], px[0], px[3]) for px in row)
        for row in reversed(img))
    mask = b'\x00' * (((n + 31) // 32) * 4 * n)
    header = struct.pack('<IiiHHIIiiII', 40, n, n * 2, 1, 32, 0, len(rows) + len(mask), 0, 0, 0, 0)
    return header + rows + mask

def main():
    out = sys.argv[1] if len(sys.argv) > 1 else 'app/linklock.ico'
    sizes = [16, 32]
    images = [encode(draw(s)) for s in sizes]
    dir_header = struct.pack('<HHH', 0, 1, len(sizes))
    entries, data = b'', b''
    offset = len(dir_header) + 16 * len(sizes)
    for size, blob in zip(sizes, images):
        w = 0 if size >= 256 else size
        h = 0 if size >= 256 else size
        entries += struct.pack('<BBBBHHII', w, h, 0, 0, 1, 32, len(blob), offset)
        data += blob
        offset += len(blob)
    with open(out, 'wb') as fh:
        fh.write(dir_header + entries + data)
    print('wrote', out, '+'.join(str(s) for s in sizes), 'px')

if __name__ == '__main__':
    main()
