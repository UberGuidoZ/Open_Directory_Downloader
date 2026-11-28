"""Generates app.ico (a globe with a download badge) for Open Directory Downloader.

Each icon size is drawn separately at 8x resolution and then scaled down, so the
small sizes stay crisp. Requires Pillow:  pip install pillow
"""
from PIL import Image, ImageDraw

SIZES = [16, 20, 24, 32, 40, 48, 64, 128, 256]
SS = 8  # supersampling factor


def draw_icon(size):
    S = size * SS
    img = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    d = ImageDraw.Draw(img)

    # --- globe -----------------------------------------------------------
    pad = S * 0.04
    gx0, gy0, gx1, gy1 = pad, pad, S * 0.86, S * 0.86
    cx, cy = (gx0 + gx1) / 2, (gy0 + gy1) / 2
    r = (gx1 - gx0) / 2
    outline_w = max(SS, int(S * 0.035))
    d.ellipse([gx0, gy0, gx1, gy1], fill=(33, 118, 214, 255), outline=(16, 72, 150, 255), width=outline_w)

    # soft highlight in the upper-left
    hl = Image.new("RGBA", (S, S), (0, 0, 0, 0))
    hd = ImageDraw.Draw(hl)
    hd.ellipse([cx - r * 0.85, cy - r * 0.92, cx + r * 0.35, cy + r * 0.1], fill=(255, 255, 255, 45))
    mask = Image.new("L", (S, S), 0)
    ImageDraw.Draw(mask).ellipse([gx0, gy0, gx1, gy1], fill=255)
    img.paste(Image.alpha_composite(img, hl), (0, 0), mask)
    d = ImageDraw.Draw(img)

    # grid lines (fewer on tiny sizes)
    lw = max(SS, int(S * (0.045 if size <= 24 else 0.03)))
    line = (220, 236, 255, 235)
    inset = outline_w * 0.6
    # meridians
    d.line([cx, gy0 + inset, cx, gy1 - inset], fill=line, width=lw)
    d.ellipse([cx - r * 0.48, gy0 + inset, cx + r * 0.48, gy1 - inset], outline=line, width=lw)
    if size >= 32:
        d.ellipse([cx - r * 0.82, gy0 + inset, cx + r * 0.82, gy1 - inset], outline=line, width=lw)
    # parallels
    d.line([gx0 + inset, cy, gx1 - inset, cy], fill=line, width=lw)
    if size >= 20:
        for k in (-0.52, 0.52):
            y = cy + r * k
            half = (r * r - (r * k) ** 2) ** 0.5 - inset
            d.line([cx - half, y, cx + half, y], fill=line, width=lw)

    # --- download badge ---------------------------------------------------
    br = S * (0.27 if size <= 24 else 0.24)
    bx, by = S - br - S * 0.01, S - br - S * 0.01
    ring = max(SS, int(S * 0.035))
    d.ellipse([bx - br - ring, by - br - ring, bx + br + ring, by + br + ring], fill=(255, 255, 255, 255))
    d.ellipse([bx - br, by - br, bx + br, by + br], fill=(32, 160, 80, 255))
    # white down arrow
    sw = br * 0.36           # shaft width
    top = by - br * 0.62
    mid = by + br * 0.02
    tip = by + br * 0.62
    hw = br * 0.62           # arrow head half-width
    d.rectangle([bx - sw / 2, top, bx + sw / 2, mid + SS], fill=(255, 255, 255, 255))
    d.polygon([(bx - hw, mid), (bx + hw, mid), (bx, tip)], fill=(255, 255, 255, 255))

    return img.resize((size, size), Image.LANCZOS)


if __name__ == "__main__":
    images = [draw_icon(s) for s in SIZES]
    big = images[-1]
    big.save("app.ico", format="ICO", sizes=[(s, s) for s in SIZES],
             append_images=images[:-1])
    big.save("icon_preview.png")
    print("wrote app.ico")
