"""LinkLock logo master: rebuilds the mark from the glyph in app/linklock.ico, writes PNG masters
at every size, writes SVG masters, and rewrites app/linklock.ico with a full size ladder.

    python build/make_logo.py            # all variants into assets/, rewrites app/linklock.ico
    python build/make_logo.py --noship   # assets only, leave app/linklock.ico alone

Three variants are produced:

  linklock-mark-pixel  - the existing tray glyph (it is a two-display mark: a grey-screen monitor
                         on the left, a blue display in front of it on the right, both on feet),
                         read out of app/linklock.ico and redrawn as vectors, so it can be blown up
                         without the blur a resample gives. This is what ships.
  linklock-mark-B      - the same mark snapped to whole units on a 32-unit grid.
  linklock-mark-C      - B with a shackle on the right display, so the "lock" reads at tray size.

app/linklock.ico is what the installer copies next to lktray.exe, and lktray.exe uses it for the
tray icon, the window title bar, the taskbar and Alt+Tab - so it needs every size Windows may ask
for (16..256), not just the 16x16 + 32x32 it used to hold. The original file is kept once in
assets/linklock-original.ico, since this tree has no version control.
"""

import math
import os
import shutil
import struct
import sys

from PIL import Image, ImageDraw

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ASSETS = os.path.join(ROOT, "assets")
SRC_ICO = os.path.join(ROOT, "app", "linklock.ico")
ORIG_ICO = os.path.join(ASSETS, "linklock-original.ico")
# The glyph we reproduce: the untouched original once it has been backed up, otherwise app's file.
GLYPH_ICO = ORIG_ICO if os.path.exists(ORIG_ICO) else SRC_ICO

# The palette the tray glyph already uses, measured out of app/linklock.ico.
NAVY = (0x18, 0x1C, 0x26, 255)      # monitor body
GREY = (0x78, 0x84, 0x98, 255)      # screen
LIGHT = (0xE8, 0xEC, 0xF4, 255)     # content bars
BLUE = (0x48, 0x8C, 0xFF, 255)      # lock frame
DEEP = (0x24, 0x44, 0x8C, 255)      # lock body
SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256, 512, 1024]


# ---------------------------------------------------------------- variant A: pixel-faithful
def read_ico_images(path):
    """Every image inside an .ico, as {size: PIL RGBA image}. (ICONDIR count lives at offset 4;
    the 2-byte field before it is the type, which is why a naive read reports '1 image'.)"""
    data = open(path, "rb").read()
    count = struct.unpack_from("<H", data, 4)[0]
    out = {}
    for i in range(count):
        w, h, _, _, _, _, size, off = struct.unpack_from("<BBBBHHII", data, 6 + 16 * i)
        if data[off:off + 8] == b"\x89PNG\r\n\x1a\n":
            from io import BytesIO
            img = Image.open(BytesIO(data[off:off + size])).convert("RGBA")
        else:
            dib = data[off:off + size]
            w = w or struct.unpack_from("<i", dib, 4)[0]
            h_double = struct.unpack_from("<i", dib, 8)[0]
            h = abs(h_double) // 2
            px = dib[40:40 + w * h * 4]
            rows = [px[(h - 1 - y) * w * 4:(h - y) * w * 4] for y in range(h)]
            # A 32-bit DIB stores its pixels as BGRA. Feeding the bytes to PIL as RGBA swaps red for
            # blue, which is how the rebuilt .ico ended up with a brown mark and an orange screen:
            # assets/linklock-original.ico is fine and reads as navy #181C26, blue #488CFF, grey
            # #788498 and off-white #E8ECF4 - the palette the NAVY/BLUE/GREY/LIGHT constants below
            # were taken from.
            img = Image.new("RGBA", (w, h))
            img.putdata([(b, g, r, a)
                         for row in rows
                         for (r, g, b, a) in [tuple(row[k:k + 4]) for k in range(0, w * 4, 4)]])
        out[w] = img
        print("    %s: %dx%d %s" % (os.path.basename(path), w, h,
                                    "PNG" if data[off:off + 8] == b"\x89PNG\r\n\x1a\n" else "DIB"))
    return out


def ico_master(path):
    """The biggest image in the file - that is the glyph we reproduce."""
    imgs = read_ico_images(path)
    if not imgs:
        raise SystemExit("%s holds no images" % path)
    return imgs[max(imgs)]


def rects_from_grid(img):
    """Run-length merge per row: one rectangle per horizontal run of identical pixels. The master
    is 32x32, so this stays a small file and stays exactly true to the bitmap."""
    w, h = img.size
    px = img.load()
    out = []
    for y in range(h):
        x = 0
        while x < w:
            c = px[x, y]
            x2 = x + 1
            while x2 < w and px[x2, y] == c:
                x2 += 1
            if c[3] != 0:
                out.append((x, y, x2, y + 1, c))
            x = x2
    return out


_master = None


def pixel_master():
    global _master
    if _master is None:
        # Always derive from the original glyph, never from the file this script rewrites: the
        # rewritten linklock.ico holds a 256 image, and reading that back would make each run
        # resample its own output instead of the mark it started from.
        _master = ico_master(GLYPH_ICO)
    return _master


def render_pixel(target, recolour=None):
    """The existing glyph at `target` px. Whole factors of the source stay hard-edged; anything
    between them is nearest-upscaled first and then downsampled, so the shapes stay square.
    `recolour` edits a copy of the master in place (see darken_master)."""
    m = pixel_master()
    if recolour is not None:
        m = m.copy()
        recolour(m)
    n = m.size[0]
    up = max(1, int(math.ceil(target / float(n))))
    big = m.resize((n * up, n * up), Image.NEAREST)
    return big if big.size[0] == target else big.resize((target, target), Image.LANCZOS)


# Windows' dark mode puts the mark on a near-black taskbar and window, and there the navy monitor
# bodies are the same value as the background - the glyph collapses into a blue outline. Swapping
# navy for the off-white keeps every shape and every stroke of the original, only the plate flips:
# light frame, dark screen, grey content. assets/linklock-mark-pixel-dark.ico.
def darken_master(img):
    px = img.load()
    for y in range(img.size[1]):
        for x in range(img.size[0]):
            c = px[x, y][:3]
            if c == NAVY[:3]:
                px[x, y] = LIGHT
            elif c == LIGHT[:3]:
                px[x, y] = NAVY
    return img


def render_pixel_dark(target):
    return render_pixel(target, darken_master)


def svg_pixel():
    img = pixel_master()
    n = img.size[0]
    parts = ['<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 %d %d" shape-rendering="crispEdges">' % (n, n)]
    for x1, y1, x2, y2, c in rects_from_grid(img):
        parts.append('  <rect x="%d" y="%d" width="%d" height="%d" fill="#%02X%02X%02X" fill-opacity="%.2f"/>'
                     % (x1, y1, x2 - x1, y2 - y1, c[0], c[1], c[2], c[3] / 255.0))
    parts.append("</svg>")
    return "\n".join(parts)


# ---------------------------------------------------------------- variants B and C: redrawn on a grid
# The existing glyph, measured out of the 32x32 image in app/linklock.ico, is: a monitor on the
# left (navy frame, off-white bezel, grey screen, neck + base) overlapping a second, blue display
# on the right, which also stands on a neck and a base - i.e. the real panel and the LinkLock
# display side by side. There is no shackle and no keyhole in it. B keeps that composition and
# snaps it to whole units so it survives 16 px; C is B with the right display wearing a shackle,
# so the "lock" in the name reads at tray size.
G = {
    "B": {
        "monitor_frame": (2, 5, 20, 20),
        "monitor_bezel": (3, 6, 19, 19),
        "monitor_screen": (5, 8, 17, 16),
        "monitor_band": (3, 16, 19, 19),          # the off-white chin under the screen
        "monitor_neck": (9, 20, 13, 22),
        "monitor_base": (6, 22, 16, 24),
        "lock_frame": (18, 9, 30, 24),
        "lock_body": (20, 11, 28, 22),
        "lock_neck": (22, 24, 26, 26),
        "lock_base": (19, 26, 29, 28),
        "shackle": None,
    },
    "C": {
        "monitor_frame": (2, 7, 20, 20),
        "monitor_bezel": (3, 8, 19, 19),
        "monitor_screen": (5, 10, 17, 16),
        "monitor_band": (3, 16, 19, 19),
        "monitor_neck": (9, 20, 13, 22),
        "monitor_base": (6, 22, 16, 24),
        "lock_frame": (18, 11, 30, 24),
        "lock_body": (20, 13, 28, 22),
        "lock_neck": (22, 24, 26, 26),
        "lock_base": (19, 26, 29, 28),
        "shackle": (21, 4, 27, 14),               # blue arch behind the top of the lock
    },
}


def mark(variant, target):
    """Render one variant at `target` pixels on a side, drawn 4x and downsampled for clean edges."""
    g = G[variant]
    s = 32.0
    scale = target * 4.0 / s
    px = lambda v: v * scale                                        # noqa: E731
    img = Image.new("RGBA", (target * 4, target * 4), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)
    box = lambda r, col: d.rectangle([px(r[0]), px(r[1]), px(r[2]) - 1, px(r[3]) - 1], fill=col)  # noqa: E731
    if g["shackle"]:
        x1, y1, x2, y2 = g["shackle"]
        d.arc([px(x1), px(y1), px(x2) - 1, px(y2) - 1], 180, 360, fill=BLUE, width=int(px(2)))
        d.rectangle([px(x1), px((y1 + y2) / 2), px(x1 + 2) - 1, px(y2) - 1], fill=BLUE)
        d.rectangle([px(x2 - 2), px((y1 + y2) / 2), px(x2) - 1, px(y2) - 1], fill=BLUE)
    box(g["monitor_frame"], NAVY)
    box(g["monitor_bezel"], LIGHT)
    box(g["monitor_screen"], GREY)
    box(g["monitor_band"], LIGHT)
    box(g["monitor_neck"], NAVY)
    box(g["monitor_base"], NAVY)
    box(g["lock_frame"], BLUE)
    box(g["lock_body"], DEEP)
    box(g["lock_neck"], BLUE)
    box(g["lock_base"], BLUE)
    return img.resize((target, target), Image.LANCZOS)


def svg_mark(variant):
    g = G[variant]
    u = 100.0 / 32.0
    def rc(r, col):
        return ('  <rect x="%.2f" y="%.2f" width="%.2f" height="%.2f" fill="#%02X%02X%02X"/>'
                % (r[0] * u, r[1] * u, (r[2] - r[0]) * u, (r[3] - r[1]) * u, col[0], col[1], col[2]))
    out = ['<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 100 100">', '  <title>LinkLock</title>']
    if g["shackle"]:
        x1, y1, x2, y2 = g["shackle"]
        out.append('  <path d="M%.2f %.2f v-%.2f a%.2f %.2f 0 0 1 %.2f 0 v%.2f" fill="none" stroke="#%02X%02X%02X" stroke-width="%.2f"/>'
                   % ((x1 + 2) * u, (y1 + 5) * u, 5 * u, (x2 - x1) / 2 * u, (y2 - y1) / 2 * u,
                      (x2 - x1) * u, 5 * u, BLUE[0], BLUE[1], BLUE[2], 2 * u))
    for key, col in (("monitor_frame", NAVY), ("monitor_bezel", LIGHT), ("monitor_screen", GREY),
                     ("monitor_band", LIGHT), ("monitor_neck", NAVY), ("monitor_base", NAVY),
                     ("lock_frame", BLUE), ("lock_body", DEEP), ("lock_neck", BLUE), ("lock_base", BLUE)):
        out.append(rc(g[key], col))
    out.append("</svg>")
    return "\n".join(out)


# ---------------------------------------------------------------- output
def write_master(img, name):
    img.save(os.path.join(ASSETS, name + ".png"))
    print("  %-28s %dx%d png" % (name, img.size[0], img.size[1]))


def write_sizes(render, stem):
    for s in SIZES:
        img = render(s)
        if img.size != (s, s):
            img = img.resize((s, s), Image.LANCZOS)
        img.save(os.path.join(ASSETS, "%s_%d.png" % (stem, s)))
    ico_sizes = [16, 20, 24, 32, 40, 48, 64, 128, 256]
    largest = render(256)
    if largest.size != (256, 256):
        largest = largest.resize((256, 256), Image.LANCZOS)
    largest.save(os.path.join(ASSETS, stem + ".ico"), sizes=[(s, s) for s in ico_sizes])
    print("  %-28s ico with %s" % (stem + ".ico", ", ".join(str(s) for s in ico_sizes)))


def contact_sheet(rows, path):
    """rows = [(label, image_at_1024)]; lays out 1024 / 128 / 64 / 32 / 24 / 16 on light and dark."""
    cells = []
    for label, big in rows:
        line = [big.resize((256, 256), Image.LANCZOS)]
        for s in (128, 64, 32, 24, 16):
            line.append(big.resize((s, s), Image.LANCZOS))
        cells.append((label, line))
    pad, cell = 18, 288
    w = pad + cell * 6 + pad
    h = pad + (cell + 26) * len(cells) + pad
    sheet = Image.new("RGBA", (w, h), (24, 28, 38, 255))
    d = ImageDraw.Draw(sheet)
    y = pad
    for label, line in cells:
        x = pad
        for i, img in enumerate(line):
            box_fill = (232, 236, 244, 255) if i == 0 else (24, 28, 38, 255)
            d.rectangle([x, y, x + cell, y + cell], fill=box_fill)
            ox, oy = x + (cell - img.size[0]) // 2, y + (cell - img.size[1]) // 2
            sheet.alpha_composite(img.convert("RGBA"), (ox, oy))
            d.text((x + 2, y + cell + 6), str(img.size[0]), fill=(150, 160, 180, 255))
            x += cell
        d.text((pad - 6, y - 16), label, fill=(200, 210, 230, 255))
        y += cell + 26
    sheet.save(path)
    print("sheet ->", path)


def ship_icon():
    """app/linklock.ico = the shipped mark with the whole size ladder. The old file only carried
    16x16 and 32x32, so every other tray/taskbar size was a Windows resample of those."""
    src = os.path.join(ASSETS, "linklock-mark-pixel.ico")
    if not os.path.exists(src):
        raise SystemExit("run the pixel variant first")
    backup = os.path.join(ASSETS, "linklock-original.ico")
    if not os.path.exists(backup):
        shutil.copyfile(SRC_ICO, backup)
        print("  original kept at", backup)
    shutil.copyfile(src, SRC_ICO)
    print("  %s -> %s (%d bytes, sizes 16..256)"
          % (os.path.relpath(src, ROOT), os.path.relpath(SRC_ICO, ROOT), os.path.getsize(SRC_ICO)))
    src_dark = os.path.join(ASSETS, "linklock-mark-pixel-dark.ico")
    if os.path.exists(src_dark):
        dst_dark = os.path.join(ROOT, "app", "linklock-dark.ico")
        shutil.copyfile(src_dark, dst_dark)
        print("  %s -> %s (%d bytes, the dark-mode mark)"
              % (os.path.relpath(src_dark, ROOT), os.path.relpath(dst_dark, ROOT),
                 os.path.getsize(dst_dark)))


def main():
    os.makedirs(ASSETS, exist_ok=True)
    args = sys.argv[1:]
    ship = "--noship" not in args
    want = [a for a in args if not a.startswith("--")] or ["pixel", "B", "C"]
    sheet_rows = []
    if "pixel" in want:
        print("pixel-faithful (from app/linklock.ico):")
        write_master(render_pixel(1024), "linklock-mark-pixel_1024")
        write_sizes(render_pixel, "linklock-mark-pixel")
        open(os.path.join(ASSETS, "linklock-mark-pixel.svg"), "w").write(svg_pixel())
        sheet_rows.append(("A  the current glyph, vectorised, no resample", render_pixel(1024)))
        # Same glyph, navy plate swapped for off-white, for dark mode. No SVG: the swap is a pixel
        # remap of the source glyph, and lkui.cpp only ever asks for the .ico.
        write_master(render_pixel_dark(1024), "linklock-mark-pixel-dark_1024")
        write_sizes(render_pixel_dark, "linklock-mark-pixel-dark")
        sheet_rows.append(("A2  the same glyph for Windows' dark mode", render_pixel_dark(1024)))
    for v, label in (("B", "B  same mark, snapped to whole units"), ("C", "C  B with a shackle on the right display")):
        if v in want:
            print("variant %s:" % v)
            write_master(mark(v, 1024), "linklock-mark-%s_1024" % v)
            write_sizes(lambda s, v=v: mark(v, s), "linklock-mark-%s" % v)
            open(os.path.join(ASSETS, "linklock-mark-%s.svg" % v), "w").write(svg_mark(v))
            sheet_rows.append((label, mark(v, 1024)))
    if sheet_rows:
        contact_sheet(sheet_rows, os.path.join(ASSETS, "linklock-logo_sheet.png"))
    if ship and "pixel" in want:
        print("shipped icon:")
        ship_icon()


if __name__ == "__main__":
    main()
