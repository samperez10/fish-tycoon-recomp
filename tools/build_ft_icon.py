#!/usr/bin/env python3
"""Build a crisp, authentic Fish Tycoon Android adaptive + legacy launcher icon from Assets/ft.dat.

Background layer: Center-cropped retail Tank 1 aquarium (maintank1_bg_png.png) with lush
underwater color enhancement and subtle vignette.
Foreground layer: Full composite adult Golden Tiger Fish (fish_03 body + top/bottom fins),
translucent glossy air bubbles, and the retail gold-framed FISH TYCOON plaque centered
within Android's 66% adaptive safe zone.

Writes mipmap resources into gitignored inputs/res/ so zero retail artwork is committed to git.
"""
from __future__ import annotations

import argparse
import io
import zipfile
from pathlib import Path
from PIL import Image, ImageDraw, ImageEnhance, ImageFilter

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


def open_ft_dat(game_dir: Path) -> zipfile.ZipFile:
    for cand in (game_dir / "Assets" / "ft.dat", game_dir / "assets" / "ft.dat"):
        if cand.is_file():
            return zipfile.ZipFile(cand, "r")
    raise FileNotFoundError(f"Could not find Assets/ft.dat under {game_dir}")


def load_zip_img(zf: zipfile.ZipFile, names: dict[str, str], filename: str) -> Image.Image:
    key = filename.lower()
    if key not in names:
        raise FileNotFoundError(f"{filename} not found inside ft.dat")
    return Image.open(io.BytesIO(zf.read(names[key]))).convert("RGBA")


def build_tank_background(zf: zipfile.ZipFile, names: dict[str, str], size: int) -> Image.Image:
    tank = load_zip_img(zf, names, "maintank1_bg_png.png")
    tw, th = tank.size
    # Square crop centered horizontally, slightly biased toward upper water & lush plants
    side = min(tw, th)
    x0 = (tw - side) // 2
    crop = tank.crop((x0, 0, x0 + side, side)).resize((size, size), Image.LANCZOS)
    crop = ImageEnhance.Color(crop).enhance(1.18)
    crop = ImageEnhance.Contrast(crop).enhance(1.08)

    # Subtle radial vignette so foreground fish & plaque pop sharply
    vig = Image.new("RGBA", (size, size), (0, 0, 0, 0))
    px = vig.load()
    cx = size * 0.5
    cy = size * 0.44
    max_r = size * 0.75
    for y in range(size):
        dy = y - cy
        for x in range(size):
            dx = x - cx
            t = min(1.0, ((dx * dx + dy * dy) ** 0.5) / max_r)
            a = int(max(0.0, (t - 0.35) / 0.65) ** 1.7 * 135)
            px[x, y] = (3, 18, 42, a)
    return Image.alpha_composite(crop, vig)


def build_composite_fish(zf: zipfile.ZipFile, names: dict[str, str]) -> Image.Image:
    """Assemble full adult Fish #03 (vibrant gold/orange/black) from body + single top/bottom fin."""
    # Body grid is 770x150 = 7 cols x 3 rows (110x50 per frame)
    body_grid = load_zip_img(zf, names, "fish_03_body_grid.png")
    bw = body_grid.width // 7
    bh = body_grid.height // 3
    body = body_grid.crop((0, 0, bw, bh))

    # Top/bottom fin grids are 780x70 = 13 cols x 2 rows (60x35 per frame)
    top_grid = load_zip_img(zf, names, "fish_03_top_grid.png")
    bot_grid = load_zip_img(zf, names, "fish_03_bot_grid.png")
    tw, th = top_grid.width // 13, top_grid.height // 2
    top_fin = top_grid.crop((0, 0, tw, th))
    bot_fin = bot_grid.crop((0, 0, tw, th))

    # Trim each piece cleanly and align dorsal/ventral fins flush onto the back & belly
    tb = top_fin.getbbox()
    if tb:
        top_fin = top_fin.crop(tb)
    bb = bot_fin.getbbox()
    if bb:
        bot_fin = bot_fin.crop(bb)
    mb = body.getbbox()
    if mb:
        body = body.crop(mb)

    cw, ch = 160, 120
    canvas = Image.new("RGBA", (cw, ch), (0, 0, 0, 0))
    bx, by = (cw - body.width) // 2, (ch - body.height) // 2
    # Fish faces left before flip: head on left, tail on right; mount fins slightly aft of mid-body
    canvas.alpha_composite(top_fin, (bx + int(body.width * 0.34), by - top_fin.height + 7))
    canvas.alpha_composite(bot_fin, (bx + int(body.width * 0.38), by + body.height - 8))
    canvas.alpha_composite(body, (bx, by))

    bbox = canvas.getbbox()
    fish = canvas.crop(bbox) if bbox else canvas
    # Mirror horizontally so fish swims proudly left-to-right
    fish = fish.transpose(Image.FLIP_LEFT_RIGHT)
    fish = ImageEnhance.Color(fish).enhance(1.18)
    fish = ImageEnhance.Sharpness(fish).enhance(1.3)
    return fish


def draw_glossy_bubble(canvas: Image.Image, cx: int, cy: int, rad: int) -> None:
    if rad < 2:
        return
    d = rad * 2 + 4
    bub = Image.new("RGBA", (d, d), (0, 0, 0, 0))
    draw = ImageDraw.Draw(bub, "RGBA")
    # Translucent aqua glass sphere
    draw.ellipse((2, 2, d - 3, d - 3), fill=(175, 240, 255, 64), outline=(225, 252, 255, 175), width=max(1, rad // 7))
    # Specular top-left highlight dot
    hr = max(1, int(rad * 0.28))
    hx = 2 + int(rad * 0.55)
    hy = 2 + int(rad * 0.45)
    draw.ellipse((hx - hr, hy - hr, hx + hr, hy + hr), fill=(255, 255, 255, 210))
    canvas.alpha_composite(bub, (cx - d // 2, cy - d // 2))


def add_shadow(sprite: Image.Image, blur: float, offset_y: int, alpha_scale: int = 165) -> Image.Image:
    w, h = sprite.size
    pad = int(blur * 3) + abs(offset_y) + 4
    layer = Image.new("RGBA", (w + pad * 2, h + pad * 2), (0, 0, 0, 0))
    sh = Image.new("RGBA", (w, h), (0, 14, 30, alpha_scale))
    sh.putalpha(sprite.getchannel("A").point(lambda a: (a * alpha_scale) // 255))
    layer.paste(sh, (pad, pad + offset_y))
    layer = layer.filter(ImageFilter.GaussianBlur(radius=blur))
    layer.paste(sprite, (pad, pad), sprite)
    return layer


def build_foreground(fish: Image.Image, title: Image.Image, size: int) -> Image.Image:
    canvas = Image.new("RGBA", (size, size), (0, 0, 0, 0))

    # Glossy bubbles rising in upper-right safe zone
    draw_glossy_bubble(canvas, int(size * 0.72), int(size * 0.27), max(2, int(size * 0.036)))
    draw_glossy_bubble(canvas, int(size * 0.66), int(size * 0.34), max(2, int(size * 0.022)))
    draw_glossy_bubble(canvas, int(size * 0.28), int(size * 0.31), max(2, int(size * 0.025)))

    # Iconic golden-tiger fish prominently centered in upper-middle safe zone
    fish_target_w = int(size * 0.52)
    f_scale = fish_target_w / max(1, fish.width)
    fish_resized = fish.resize((fish_target_w, max(1, int(round(fish.height * f_scale)))), Image.LANCZOS)
    fish_rot = fish_resized.rotate(9, resample=Image.BICUBIC, expand=True)
    fish_sh = add_shadow(fish_rot, blur=max(1.2, size / 44.0), offset_y=max(1, size // 40), alpha_scale=175)
    fx = (size - fish_sh.width) // 2
    fy = int(size * 0.43) - fish_sh.height // 2
    canvas.alpha_composite(fish_sh, (fx, fy))

    # Retail gold-framed FISH TYCOON plaque neatly underneath inside safe zone
    title_target_w = int(size * 0.60)
    t_scale = title_target_w / max(1, title.width)
    title_resized = title.resize((title_target_w, max(1, int(round(title.height * t_scale)))), Image.LANCZOS)
    title_sh = add_shadow(title_resized, blur=max(1.0, size / 54.0), offset_y=max(1, size // 50), alpha_scale=190)
    tx = (size - title_sh.width) // 2
    ty = int(size * 0.66) - title_sh.height // 2
    canvas.alpha_composite(title_sh, (tx, ty))

    return canvas


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("game_dir", type=Path)
    ap.add_argument("out_res_dir", type=Path)
    args = ap.parse_args()

    with open_ft_dat(args.game_dir) as zf:
        names = {n.lower(): n for n in zf.namelist()}
        fish = build_composite_fish(zf, names)
        title = load_zip_img(zf, names, "options_fishtycoon_title.bmp")

        for folder, sz in ADAPTIVE_DENSITIES.items():
            d = args.out_res_dir / folder
            d.mkdir(parents=True, exist_ok=True)
            build_tank_background(zf, names, sz).save(d / "ic_ft_bg.png")
            build_foreground(fish, title, sz).save(d / "ic_ft_fg.png")

        for folder, sz in LEGACY_DENSITIES.items():
            d = args.out_res_dir / folder
            d.mkdir(parents=True, exist_ok=True)
            # Composite adaptive safe-zone (center 72/108) into legacy square icon
            ad_sz = int(round(sz * 1.38))
            bg = build_tank_background(zf, names, ad_sz)
            fg = build_foreground(fish, title, ad_sz)
            comp = Image.alpha_composite(bg, fg)
            off = (ad_sz - sz) // 2
            cropped = comp.crop((off, off, off + sz, off + sz))
            cropped.save(d / "ic_launcher.png")
            cropped.save(d / "ic_launcher_round.png")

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
    print(f"[build_ft_icon] Generated polished Fish Tycoon icons in {args.out_res_dir}")


if __name__ == "__main__":
    main()
