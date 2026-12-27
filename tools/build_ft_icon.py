#!/usr/bin/env python3
"""Build Fish Tycoon Android launcher icons from retail icon1.ico + Assets/ft.dat artwork.

Writes mipmap resources into gitignored inputs/res/ so zero retail artwork is committed to git.
"""
from __future__ import annotations

import argparse
import io
import zipfile
from pathlib import Path
from PIL import Image, ImageDraw, ImageFilter

ADAPTIVE_DENSITIES = {
    "mipmap-mdpi": 108,
    "mipmap-hdpi": 162,
    "mipmap-xhdpi": 216,
    "mipmap-xxhdpi": 324,
    "mipmap-xxxhdpi": 432,
}

LEGACY_DENSITIES = {
    "mipmap-mdpi": 48,
    "mipmap-hdpi": 72,
    "mipmap-xhdpi": 96,
    "mipmap-xxhdpi": 144,
    "mipmap-xxxhdpi": 192,
}


def render_ocean_bg(size: int) -> Image.Image:
    """Deep aquatic teal-to-navy radial gradient background."""
    img = Image.new("RGBA", (size, size))
    px = img.load()
    cx, cy = size * 0.5, size * 0.32
    max_r = size * 0.85
    for y in range(size):
        dy = y - cy
        for x in range(size):
            dx = x - cx
            t = min(1.0, ((dx * dx + dy * dy) ** 0.5) / max_r)
            # Vibrant tropical reef cyan -> deep ocean navy
            r = int(20 * (1 - t) + 6 * t)
            g = int(168 * (1 - t) + 34 * t)
            b = int(214 * (1 - t) + 68 * t)
            px[x, y] = (r, g, b, 255)
    # Subtle water caustic bubbles
    draw = ImageDraw.Draw(img, "RGBA")
    for bx, by, br in [(0.22, 0.28, 0.045), (0.78, 0.22, 0.035), (0.72, 0.72, 0.028), (0.28, 0.76, 0.032)]:
        x0, y0, rad = int(bx * size), int(by * size), max(2, int(br * size))
        draw.ellipse((x0 - rad, y0 - rad, x0 + rad, y0 + rad), fill=(180, 245, 255, 55), outline=(220, 252, 255, 110), width=max(1, size // 96))
    return img


def load_foreground_sprite(game_dir: Path) -> Image.Image:
    """Extract a crisp iconic fish/title sprite from Assets/ft.dat or fallback to icon1.ico."""
    ft_dat = None
    for cand in (game_dir / "Assets" / "ft.dat", game_dir / "assets" / "ft.dat"):
        if cand.is_file():
            ft_dat = cand
            break
    if ft_dat is not None:
        with zipfile.ZipFile(ft_dat, "r") as zf:
            names = {n.lower(): n for n in zf.namelist()}
            # Use golden guppy / magic fish decal or icon if present
            for preferred in ("ui_magicfish_decal.png", "item_seahorse.png", "options_fishtycoon_title.bmp"):
                if preferred in names:
                    raw = zf.read(names[preferred])
                    im = Image.open(io.BytesIO(raw)).convert("RGBA")
                    bbox = im.getbbox()
                    if bbox:
                        im = im.crop(bbox)
                    if im.width >= 32 and im.height >= 32:
                        return im
    for cand in (game_dir / "icon1.ico", game_dir / "icon.bmp"):
        if cand.is_file():
            im = Image.open(cand).convert("RGBA")
            bbox = im.getbbox()
            return im.crop(bbox) if bbox else im
    raise FileNotFoundError(f"No icon source found in {game_dir}")


def compose_foreground(sprite: Image.Image, size: int) -> Image.Image:
    canvas = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    # Keep within Android adaptive safe zone (62% of 108dp)
    max_dim = int(size * 0.58)
    scale = min(max_dim / max(1, sprite.width), max_dim / max(1, sprite.height))
    nw = max(1, int(round(sprite.width * scale)))
    nh = max(1, int(round(sprite.height * scale)))
    resized = sprite.resize((nw, nh), Image.LANCZOS)

    # Soft drop shadow for depth
    alpha = resized.getchannel("A")
    shadow = Image.new("RGBA", (nw, nh), (0, 18, 36, 150))
    shadow.putalpha(alpha)
    ox = (size - nw) // 2
    oy = (size - nh) // 2
    sh_layer = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    sh_layer.paste(shadow, (ox, oy + max(1, size // 36)))
    sh_layer = sh_layer.filter(ImageFilter.GaussianBlur(radius=max(1.0, size / 48.0)))

    canvas = Image.alpha_composite(canvas, sh_layer)
    canvas.paste(resized, (ox, oy), resized)
    return canvas


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("game_dir", type=Path)
    ap.add_argument("out_res_dir", type=Path)
    args = ap.parse_args()

    sprite = load_foreground_sprite(args.game_dir)
    for folder, sz in ADAPTIVE_DENSITIES.items():
        d = args.out_res_dir / folder
        d.mkdir(parents=True, exist_ok=True)
        render_ocean_bg(sz).save(d / "ic_ft_bg.png")
        compose_foreground(sprite, sz).save(d / "ic_ft_fg.png")

    for folder, sz in LEGACY_DENSITIES.items():
        d = args.out_res_dir / folder
        d.mkdir(parents=True, exist_ok=True)
        bg = render_ocean_bg(sz)
        fg = compose_foreground(sprite, int(sz * 1.35))
        crop_off = (fg.width - sz) // 2
        fg_c = fg.crop((crop_off, crop_off, crop_off + sz, crop_off + sz))
        legacy = Image.alpha_composite(bg, fg_c)
        legacy.save(d / "ic_launcher.png")
        legacy.save(d / "ic_launcher_round.png")

    v26 = args.out_res_dir / "mipmap-anydpi-v26"
    v26.mkdir(parents=True, exist_ok=True)
    xml = (
        '<?xml version="1.0" encoding="utf-8"?>\n'
        '<adaptive-icon xmlns:android="http://schemas.android.com/apk/res/android">\n'
        '    <background android:drawable="@mipmap/ic_ft_bg" />\n'
        '    <foreground android:drawable="@mipmap/ic_ft_fg" />\n'
        '</adaptive-icon>\n'
    )
    (v26 / "ic_launcher.xml").write_text(xml, encoding="utf-8")
    (v26 / "ic_launcher_round.xml").write_text(xml, encoding="utf-8")
    print(f"[build_ft_icon] Generated adaptive & legacy icons in {args.out_res_dir}")


if __name__ == "__main__":
    main()
