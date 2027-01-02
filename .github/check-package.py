#!/usr/bin/env python3
"""Check the libraries that will be signed and installed together."""
from pathlib import Path
import runpy
import struct
import sys

arm64x = runpy.run_path(str(Path(__file__).with_name("check-arm64x.py")))["is_arm64x"]
shared = {"d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll", "mullion.dll", "winemetal.dll"}
libraries = {
    "aarch64-windows": shared | {"d3d12.dll", "d3d12core.dll", "nvapi64.dll", "nvngx.dll"},
    "i386-windows": shared,
    "aarch64-unix": {"winemetal.so"},
}


def matches(path):
    with path.open("rb") as file:
        if path.suffix == ".so":
            # mach_header_64: MH_MAGIC_64, CPU_TYPE_ARM64 and MH_DYLIB
            return struct.unpack("<II4xI", file.read(16)) == (0xfeedfacf, 0x0100000c, 6)
        if file.read(2) != b"MZ":
            return False
        file.seek(0x3c)
        file.seek(struct.unpack("<I", file.read(4))[0])
        signature, machine, flags, magic = struct.unpack("<4sH16xHH", file.read(26))
        if signature != b"PE\0\0" or not flags & 0x2000:  # IMAGE_FILE_DLL
            return False
        if path.parent.name == "i386-windows":
            return machine == 0x14c and magic == 0x10b
        return magic == 0x20b and arm64x(path)


root = Path(sys.argv[1])
folders = {p.name for p in root.iterdir() if p.name.endswith(("-windows", "-unix"))}
if folders != libraries.keys():
    sys.exit(f"unexpected or missing architectures: {sorted(folders ^ libraries.keys())}")
for folder, required in libraries.items():
    # tar excludes import libraries. every other file reaches the installer.
    files = {p.name for p in (root / folder).iterdir() if not p.name.endswith(".a")}
    if files != required:
        sys.exit(f"{folder}: unexpected or missing libraries: {sorted(files ^ required)}")
    for name in sorted(files):
        path = root / folder / name
        try:
            if path.is_file() and not path.is_symlink() and matches(path):
                continue
        except struct.error:
            pass
        sys.exit(f"{path}: invalid library for {folder}")
print("checked ARM64X, WoW64 and the native Unix bridge")
