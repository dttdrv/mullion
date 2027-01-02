#!/usr/bin/env python3
"""Check both Causeway guest architectures against an installed Mullion package."""
import argparse
import filecmp
import os
from pathlib import Path, PureWindowsPath
import re
import shutil
import subprocess
import sys

import run


GUESTS = {"x86_64": "causeway.dll", "i386": "causeway32.dll"}
DRAWS = {
    "d3d9_draw_contract": ({"d3d9.dll"}, "0 wrong of 65 checks"),
    "d3d10_draw": ({"d3d10core.dll"}, "0 wrong results"),
    "d3d11_ia_draws": ({"d3d11.dll"}, "0 wrong results"),
    "d3d12_draws": ({"d3d12.dll", "d3d12core.dll"}, "0 wrong values over 4 views and 6 draws"),
}
SHARED = {"mullion.dll", "winemetal.dll", "dxgi.dll"}


def same(source, installed):
    if not source.is_file() or not installed.is_file() or not filecmp.cmp(source, installed, shallow=False):
        sys.exit(f"{installed} missing or differs from {source}")


def build(out, kind):
    folder = out / kind
    folder.mkdir(parents=True, exist_ok=True)
    compiler = ("i686" if kind == "i386" else kind) + "-w64-mingw32-g++"
    if not shutil.which(compiler):
        sys.exit(f"add LLVM-MinGW to PATH ({compiler} missing)")
    for name in DRAWS:
        source = Path(__file__).parent / name.split("_")[0] / (name + ".cpp")
        guest = folder / (name + ".exe")
        subprocess.run([compiler, "-std=c++20", "-O2", "-static", "-DNOMINMAX", "-D_WIN32_WINNT=0xa00",
                        source, "-o", guest, "-ld3d9", "-ld3d11", "-ld3d12", "-ldxgi", "-ld3dcompiler_47",
                        "-lpsapi"], check=True)
        if run.machine(guest) != kind:
            sys.exit(f"{guest} is not a {kind} guest")


def loaded(log, guest, cpu, libraries, bridges):
    # wineboot and other clients can appear in the same trace. use the thread that loaded the executable.
    modules = {}
    images = {}
    for line in log.read_text(errors="replace").splitlines():
        if match := re.match(r'^(\w+):trace:loaddll:\w+ Loaded L"([^"]+)" at \w+: (native|builtin)$', line):
            modules.setdefault(match[1], set()).add((PureWindowsPath(match[2]), match[3]))
        if match := re.match(r"^dyld\[(\d+)\]: <[^>]+> (.*)$", line):
            images.setdefault(match[1], set()).add(Path(match[2]))
    program = PureWindowsPath("Z:" + str(guest))
    groups = [files for files in modules.values() if (program, "native") in files]
    if len(groups) != 1:
        sys.exit(f"{log}: expected one load of {guest.name}")
    files = groups[0]
    translators = set(GUESTS.values()) | {"libcrossarchitecture.dll", "libarm64ecfex.dll", "libwow64fex.dll",
                                         "xtajit.dll", "xtajit64.dll"}
    windows = PureWindowsPath(r"C:\windows\system32")
    if {(file, mode) for file, mode in files if file.name.lower() in translators} != {(windows / cpu, "native")}:
        sys.exit(f"{log}: expected {cpu} in {guest.name}")
    missing = {name for name in SHARED | libraries if (windows / name, "builtin") not in files}
    if missing:
        sys.exit(f"{log}: missing builtin modules {sorted(missing)}")
    if not any(bridges <= paths for paths in images.values()):
        sys.exit(f"{log}: missing Causeway or Mullion bridge in the same process")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--wine", type=Path, required=True, help="dedicated ARM64 Wine installation")
    parser.add_argument("--prefix", type=Path, required=True, help="dedicated prefix configured for both CPUs")
    parser.add_argument("--causeway", type=Path, required=True, help="unpacked dual package")
    parser.add_argument("--mullion", type=Path, required=True, help="unpacked ARM64 package")
    parser.add_argument("--compilers", type=Path, required=True, help="Microsoft x64 and x86 shader compilers")
    parser.add_argument("--out", type=Path, required=True, help="directory for Windows programs and their logs")
    args = parser.parse_args()
    for key in ("wine", "prefix", "causeway", "mullion", "compilers"):
        if not getattr(args, key).is_dir():
            parser.error(f"--{key} needs an existing directory")
    args.prefix = args.prefix.resolve()
    lib = args.wine.resolve() / "lib/wine"
    if args.prefix == (Path.home() / ".wine").resolve() or run.prefix_machine(args.prefix) != "aarch64":
        parser.error("use a separate, populated ARM64 Wine prefix")
    system = run.system(args.prefix, "aarch64")
    for name in [*GUESTS.values(), "causeway.so"]:
        same(args.causeway / name, system / name)
    bridge = Path("aarch64-unix/winemetal.so")
    same(args.mullion / bridge, lib / bridge)
    out = args.out.resolve()
    for kind in GUESTS:
        arch = "i386-windows" if kind == "i386" else "aarch64-windows"
        for name in SHARED.union(*(libs for libs, _ in DRAWS.values())):
            same(args.mullion / arch / name, lib / arch / name)
            same(args.mullion / arch / name, run.system(args.prefix, kind) / name)
        build(out, kind)

    for name in ("WINELOADER", "WINESERVER", "WINEDLLPATH", "WINEARCH"):
        os.environ.pop(name, None)
    args.build, args.programs = [out], set(GUESTS)
    args.no_install, args.validate, args.validate_shaders = True, False, False
    with run.session(args) as (_, binary, env):
        if not binary:
            sys.exit("Wine did not start")
        cpus = run.machines(binary, env, GUESTS)
        env.update(WINEDEBUG="-all,+loaddll", DYLD_PRINT_LIBRARIES="1", MULLION_DIAG_PATH=str(out))
        for kind, cpu in GUESTS.items():
            if not {"d3dcompiler_47.dll", "dxcompiler.dll"} <= run.compilers(args.prefix, kind, True):
                sys.exit(f"missing Microsoft shader compilers for {kind}")
            if cpus.get(kind) != system / cpu:
                sys.exit(f"expected {cpu} for {kind}, found {cpus.get(kind)}")
            for name, (libraries, expected) in DRAWS.items():
                guest = out / kind / (name + ".exe")
                for front in (run.FRONT_ENDS if name == "d3d12_draws" else ("",)):
                    log = guest.with_suffix(f".{front}.log" if front else ".log")
                    cmd = [binary, guest, front] if front else [binary, guest]
                    verdict, said, _ = run.run(cmd, env, 600, log)
                    if verdict != "passed" or said != "passed: " + expected:
                        sys.exit(f"{log}: {said}")
                    loaded(log, guest, cpu, libraries, {system / "causeway.so", lib / bridge})
                    print(f"{kind} {log.stem} with {cpu}: {said}", flush=True)


if __name__ == "__main__":
    main()
