#!/usr/bin/env python3
"""
Pack Fish Tycoon (Windows Retail v1.6.2) assets for Android APK bundling:
- Copies Assets/ft.dat, Sounds/* (all 21 WAVs + TANKED.XM), and icon.bmp
- Excludes Windows executables, DLLs, NSIS plugins, and DRM promotional HTML/images
- Copies generated/exe/image.bin -> <out>/exe/image.bin
- Generates <out>/dir_index.txt for O(1) case-insensitive AAssetManager VFS lookup.
"""
import argparse
import os
import shutil
from pathlib import Path

KEEP_TOP_DIRS = {"assets", "sounds"}
KEEP_ROOT_FILES = {"icon.bmp"}


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("game_dir", type=Path, help="Path to unpacked Fish Tycoon Windows directory")
    ap.add_argument("out_dir", type=Path, help="Output Android assets/ft directory")
    ap.add_argument("--image-bin", type=Path, required=True, help="Path to generated/exe/image.bin")
    args = ap.parse_args()

    game_dir = args.game_dir.resolve()
    out_dir = args.out_dir.resolve()
    assets_root = out_dir / "assets"
    exe_out = out_dir / "exe" / "image.bin"

    if out_dir.exists():
        shutil.rmtree(out_dir)
    assets_root.mkdir(parents=True, exist_ok=True)
    exe_out.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(args.image_bin, exe_out)

    copied_files = 0
    copied_bytes = 0

    for item in sorted(game_dir.iterdir(), key=lambda p: p.name.lower()):
        low = item.name.lower()
        if item.is_file() and low in KEEP_ROOT_FILES:
            shutil.copy2(item, assets_root / item.name)
            copied_files += 1
            copied_bytes += item.stat().st_size
        elif item.is_dir() and low in KEEP_TOP_DIRS:
            for root, dirs, files in os.walk(item):
                rel_dir = Path(root).relative_to(game_dir)
                dst_dir = assets_root / rel_dir
                dst_dir.mkdir(parents=True, exist_ok=True)
                for fname in files:
                    if fname.lower().endswith((".exe", ".dll")):
                        continue
                    src = Path(root) / fname
                    dst = dst_dir / fname
                    shutil.copy2(src, dst)
                    copied_files += 1
                    copied_bytes += src.stat().st_size

    lines = []
    for root, dirs, files in os.walk(assets_root):
        dirs.sort(key=str.lower)
        files.sort(key=str.lower)
        rel_dir = Path(root).relative_to(assets_root)
        parent_str = "" if str(rel_dir) == "." else rel_dir.as_posix()
        for d in dirs:
            lines.append(f"D\t{parent_str}\t{d}")
        for f in files:
            sz = (Path(root) / f).stat().st_size
            lines.append(f"F\t{parent_str}\t{f}\t{sz}")

    (out_dir / "dir_index.txt").write_text("\n".join(lines) + "\n", encoding="utf-8")
    print(
        f"[pack_android_assets] Packed {copied_files} files ({copied_bytes / (1024*1024):.2f} MB) "
        f"+ image.bin ({exe_out.stat().st_size // 1024} KB), {len(lines)} index entries."
    )


if __name__ == "__main__":
    main()
