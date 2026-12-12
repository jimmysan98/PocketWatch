#!/usr/bin/env python3
"""Packs ESP-IDF build artifacts (firmware/build/flash_args) into docs/firmware/firmware.js."""
import base64
import json
import pathlib
import re
import sys
import time


def main() -> int:
    root = pathlib.Path(__file__).resolve().parent.parent
    build_dir = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else root / "firmware" / "build"
    flash_args_path = build_dir / "flash_args"

    if not flash_args_path.is_file():
        print(f"Error: {flash_args_path} not found.", file=sys.stderr)
        print("Build firmware first: cd firmware && idf.py set-target esp32s3 && idf.py build", file=sys.stderr)
        return 1

    tokens = flash_args_path.read_text(encoding="utf-8").split()
    parts = []
    total_bytes = 0
    i = 0
    while i < len(tokens):
        tok = tokens[i]
        if tok.startswith("--"):
            i += 2
            continue
        if tok.lower().startswith("0x") and i + 1 < len(tokens):
            addr = int(tok, 16)
            rel_file = tokens[i + 1]
            bin_path = build_dir / rel_file
            if not bin_path.is_file():
                print(f"Error: missing binary {bin_path}", file=sys.stderr)
                return 1
            raw = bin_path.read_bytes()
            if not raw:
                print(f"Error: empty binary {bin_path}", file=sys.stderr)
                return 1
            total_bytes += len(raw)
            parts.append({
                "address": addr,
                "data": base64.b64encode(raw).decode("ascii"),
            })
            i += 2
        else:
            i += 1

    if not parts:
        print(f"Error: no flash parts parsed from {flash_args_path}", file=sys.stderr)
        return 1

    parts.sort(key=lambda p: p["address"])

    cmake_txt = (root / "firmware" / "CMakeLists.txt").read_text(encoding="utf-8")
    m = re.search(r'PROJECT_VER\s+"([^"]+)"', cmake_txt)
    ver = m.group(1) if m else "2.0.0"

    info = {
        "version": ver,
        "built": time.strftime("%Y-%m-%d"),
        "parts": parts,
    }

    out_dir = root / "docs" / "firmware"
    out_dir.mkdir(parents=True, exist_ok=True)
    out_file = out_dir / "firmware.js"
    # A failed write must not leave the panel with a partial firmware image.
    temp = out_file.with_suffix(".js.tmp")
    try:
        with temp.open("w", encoding="utf-8", newline="\n") as f:
            f.write("/* PocketWatch firmware for the web panel: made by tools/pack_web.py, do not edit */\n")
            f.write("window.PIP_FIRMWARE = ")
            json.dump(info, f)
            f.write(";\n")
        temp.replace(out_file)
    finally:
        temp.unlink(missing_ok=True)

    total_kb = total_bytes // 1024
    addrs = ", ".join(hex(p["address"]) for p in parts)
    print(f"{out_file}: v{ver}, {len(parts)} parts ({addrs}), {total_kb} KB")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
