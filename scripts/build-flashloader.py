#!/usr/bin/env python3
"""Build the KittyFlash STM32F4 SRAM flashloader and regenerate its C++ header.

Usage: python scripts/build-flashloader.py [--gcc-dir DIR]

The loader is position-independent Thumb-2 code linked at 0x20000080; the ESP32-S3
KittyFlash service copies the raw bytes to that SRAM address and starts the core at
0x20000080, so the linker script puts kitty_flashloader_entry first in the image.
"""
import argparse
import os
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SRC = os.path.join(ROOT, "firmware", "common", "flash", "stm32f4_flashloader.c")
LD = os.path.join(ROOT, "firmware", "common", "flash", "stm32f4_flashloader.ld")
OUT = os.path.join(
    ROOT, "firmware", "common", "flash", "stm32f4_flashloader_bin.hpp"
)
CODE_ADDR = 0x20000080
CODE_BUDGET = 0x20000800 - CODE_ADDR  # keep clear of the 2 KB stack at 0x20000800..0x20000FFF


def find_tool(gcc_dir, name):
    if gcc_dir:
        cand = os.path.join(gcc_dir, name + (".exe" if os.name == "nt" else ""))
        if os.path.exists(cand):
            return cand
    found = shutil.which(name)
    if not found:
        raise SystemExit(f"missing toolchain program: {name}")
    return found


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--gcc-dir", default=os.environ.get("ARM_GCC_DIR", ""))
    args = ap.parse_args()

    gcc = find_tool(args.gcc_dir, "arm-none-eabi-gcc")
    ld = find_tool(args.gcc_dir, "arm-none-eabi-ld")
    objcopy = find_tool(args.gcc_dir, "arm-none-eabi-objcopy")
    nm = find_tool(args.gcc_dir, "arm-none-eabi-nm")

    with tempfile.TemporaryDirectory() as tmp:
        obj = os.path.join(tmp, "loader.o")
        elf = os.path.join(tmp, "loader.elf")
        raw = os.path.join(tmp, "loader.bin")

        subprocess.run(
            [
                gcc, "-mcpu=cortex-m4", "-mthumb", "-Os", "-fPIC", "-ffreestanding",
                "-fno-builtin", "-nostdlib", "-c", SRC, "-o", obj,
            ],
            check=True,
        )
        subprocess.run([ld, "-T", LD, obj, "-o", elf], check=True)
        subprocess.run([objcopy, "-O", "binary", elf, raw], check=True)

        syms = subprocess.run([nm, elf], check=True, capture_output=True, text=True).stdout
        m = re.search(r"^([0-9a-fA-F]+)\s+T\s+kitty_flashloader_entry$", syms, re.M)
        if not m:
            raise SystemExit("kitty_flashloader_entry symbol not found")
        entry = int(m.group(1), 16)
        if entry != CODE_ADDR:
            raise SystemExit(
                f"entry at 0x{entry:08X}, expected 0x{CODE_ADDR:08X}; check linker script"
            )
        with open(raw, "rb") as f:
            data = f.read()
        if len(data) > CODE_BUDGET:
            raise SystemExit(f"loader is {len(data)} bytes, budget is {CODE_BUDGET}")
        if len(data) % 4 != 0:
            raise SystemExit("loader length must be 4-byte aligned")

    lines = []
    lines.append("// Auto-generated from stm32f4_flashloader.c by scripts/build-flashloader.py")
    lines.append(f"// (Cortex-M4 Thumb-2, entry 0x{entry:08X}, {len(data)} bytes)")
    lines.append("#pragma once")
    lines.append("#include <cstddef>")
    lines.append("#include <cstdint>")
    lines.append("")
    lines.append("namespace KittyFlash {")
    lines.append("inline constexpr uint32_t kCtrlAddr = 0x20000000U;")
    lines.append(f"inline constexpr uint32_t kCodeAddr = 0x{entry:08X}U;")
    lines.append("inline constexpr uint32_t kStackTop = 0x20001000U;")
    lines.append("inline constexpr uint32_t kPingAddr = 0x20001000U;")
    lines.append("inline constexpr uint32_t kPongAddr = 0x20003000U;")
    lines.append("inline constexpr uint32_t kSlotSize = 8192U;")
    lines.append(f"inline constexpr uint8_t kStm32F4Loader[{len(data)}] = {{")
    for i in range(0, len(data), 12):
        chunk = ", ".join(f"0x{b:02X}U" for b in data[i : i + 12])
        lines.append(f"    {chunk},")
    lines.append("};")
    lines.append("}  // namespace KittyFlash")
    lines.append("")
    with open(OUT, "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines))
    print(f"wrote {OUT}: entry=0x{entry:08X} size={len(data)} bytes (budget {CODE_BUDGET})")


if __name__ == "__main__":
    main()
