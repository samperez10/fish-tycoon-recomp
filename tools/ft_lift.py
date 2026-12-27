#!/usr/bin/env python3
"""Fish Tycoon (Windows Retail v1.6.2, PE32) static lifter."""
from __future__ import annotations

import argparse
import hashlib
import struct
import sys
from pathlib import Path

TOOLS_DIR = Path(__file__).resolve().parent
sys.path.insert(0, str(TOOLS_DIR))

import pefile
from lift import lift_module

FT_EXE_NAME = "Fish Tycoon.exe"
FT_EXE_SHA256 = "9f15f13537ad0978d1e3aa2f94a64992fb7d968648bf265810087bdc88edbdcd"
FT_NUM_TUS = 4

# Runtime observation & gated-cheat hooks intercepted by runtime/ft_hooks.c (recomp_cheat_hook)
FT_HOOK_VAS: set[int] = {
    0x00401D00,  # ldwDialog::DoModal (track modal dialog nesting depth)
    0x00407D60,  # ldwGameWindowImpl::DrawImage (suppress idle software hand cursor on touch when ret==0x4086FB)
    0x0040B9F0,  # ldwTextControlImpl::StartEdit (click-to-edit -> activate Android IME)
    0x0040BA30,  # ldwTextControlImpl::EndEdit (dismiss Android IME)
    0x0040BC40,  # ldwTextControl::SetText (append native bottom-left credit to Main Menu Version 1.6.2)
    0x0040BCC0,  # ldwTextControl::StartEdit (inlined programmatic StartEdit -> activate Android IME)
    0x0040BD00,  # ldwTextControl::EndEdit (inlined programmatic EndEdit -> dismiss Android IME)
    0x0040C0B0,  # ldwTextControlImpl::HandleMessage (dismiss Android IME on focus loss 0x0A)
    0x0040C0F0,  # ldwTextControlImpl::~ldwTextControlImpl (clear active_edit_ctrl on destroy)
    0x00418990,  # ftGameState::SetCurrentScene (track active scene ID)
    0x004220A0,  # ftMainTankSceneImpl::UpdateScene (track drag state)
}


def _collect_rtti_vtable_targets(pe: pefile.PE) -> set[int]:
    """Collect every function pointer inside MSVC RTTI vtables in .rdata."""
    img_base = pe.OPTIONAL_HEADER.ImageBase
    img = bytearray(pe.OPTIONAL_HEADER.SizeOfImage)
    for s in pe.sections:
        raw = s.get_data()
        img[s.VirtualAddress : s.VirtualAddress + len(raw)] = raw

    text_sec = next(s for s in pe.sections if s.Name.startswith(b".text"))
    text_lo = img_base + text_sec.VirtualAddress
    text_hi = text_lo + text_sec.Misc_VirtualSize

    rdata_sec = next((s for s in pe.sections if s.Name.startswith(b".rdata")), None)
    data_sec = next((s for s in pe.sections if s.Name.startswith(b".data")), None)
    if not rdata_sec or not data_sec:
        return set()

    # Locate TypeDescriptors in .data
    td_vas: set[int] = set()
    d_lo = data_sec.VirtualAddress
    d_hi = d_lo + data_sec.Misc_VirtualSize
    for off in range(d_lo, d_hi - 8):
        if img[off : off + 4] in (b".?AV", b".?AU"):
            td_vas.add(img_base + off - 8)

    # Locate CompleteObjectLocators in .rdata
    r_lo = rdata_sec.VirtualAddress
    r_hi = r_lo + rdata_sec.Misc_VirtualSize
    col_vas: set[int] = set()
    for off in range(r_lo, r_hi - 20, 4):
        sig, offset, _cd, p_td, _p_cd = struct.unpack_from("<IIIII", img, off)
        if sig == 0 and offset < 0x1000 and p_td in td_vas:
            col_vas.add(img_base + off)

    # Collect vtable entries immediately following COL pointers
    targets: set[int] = set()
    for off in range(r_lo, r_hi - 8, 4):
        if struct.unpack_from("<I", img, off)[0] in col_vas:
            p = off + 4
            while p <= r_hi - 4:
                fn = struct.unpack_from("<I", img, p)[0]
                if text_lo <= fn < text_hi:
                    targets.add(fn)
                    p += 4
                else:
                    break
    return targets


def _find_case_insensitive(directory: Path, target: str) -> Path:
    exact = directory / target
    if exact.is_file():
        return exact
    low = target.lower()
    for p in directory.iterdir():
        if p.is_file() and p.name.lower() == low:
            return p
    raise FileNotFoundError(f"Expected {target} in {directory}")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "gamefiles",
        type=Path,
        help="Directory containing Fish Tycoon.exe, Assets/ft.dat, and Sounds/",
    )
    parser.add_argument("-o", "--out", type=Path, required=True, help="Output directory for generated C")
    args = parser.parse_args()

    exe_path = _find_case_insensitive(args.gamefiles, FT_EXE_NAME)
    digest = hashlib.sha256(exe_path.read_bytes()).hexdigest()
    if digest != FT_EXE_SHA256:
        raise ValueError(f"Unexpected Fish Tycoon.exe SHA-256: {digest} (expected {FT_EXE_SHA256})")

    args.out.mkdir(parents=True, exist_ok=True)
    pe = pefile.PE(str(exe_path))

    extra_entries = _collect_rtti_vtable_targets(pe) | set(FT_HOOK_VAS)
    res = lift_module(
        pe,
        "exe",
        args.out / "exe",
        extra_entries,
        {},
        FT_NUM_TUS,
        prefix="ft",
        fn_prefix="",
        static_setjmp_va=0,
        static_longjmp_va=0,
        hook_vas=FT_HOOK_VAS,
    )

    if res["unhandled_mnemonics"]:
        raise RuntimeError(f"Unhandled mnemonics: {res['unhandled_mnemonics']}")

    header = [
        "#pragma once",
        f"#define FT_EXE_IMAGE_BASE 0x{res['image_base']:08x}u",
        f"#define FT_EXE_IMAGE_SIZE 0x{res['image_size']:08x}u",
        f"#define FT_EXE_ENTRY {res['oep']}u",
    ]
    (args.out / "ft_images.h").write_text("\n".join(header) + "\n", encoding="utf-8")
    print(
        f"ft exe: {res['functions']} functions, {res['emitted_instructions']} instructions, "
        f"{sum(res['simd_emitted'].values())} vector operations, "
        f"{len(res['unhandled_mnemonics'])} unhandled",
        flush=True,
    )


if __name__ == "__main__":
    main()
