"""Exercise the runner's shader compiler install with minimal PE machine headers."""
import runpy
import struct
import sys
import tempfile
from pathlib import Path

runner = runpy.run_path(sys.argv[1])
install = runner["install_compilers"]


def pe(path, machine, payload):
    data = bytearray(160)
    data[:2] = b"MZ"
    struct.pack_into("<I", data, 0x3C, 128)
    struct.pack_into("<4sH", data, 128, b"PE\0\0", machine)
    path.parent.mkdir(exist_ok=True, parents=True)
    path.write_bytes(data + payload)


with tempfile.TemporaryDirectory() as tmp:
    root = Path(tmp)
    source, wine, prefix = root / "source", root / "wine", root / "prefix"
    windows = prefix / "drive_c/windows"
    native = windows / "system32"
    native.mkdir(parents=True)
    for arch, machine in [("x64", 0x8664), ("x86", 0x14C)]:
        for name in ["dxcompiler.dll", "dxil.dll"]:
            pe(source / arch / name, machine, arch.encode())

    install(source, wine, prefix, replace=False)
    for dll in (source / "x64").iterdir():
        assert (native / dll.name).read_bytes() == dll.read_bytes(), dll.name

    # Repair a prefix from an older run with a compiler but no validator.
    (native / "dxil.dll").unlink()
    pe(native / "dxcompiler.dll", 0x8664, b"existing")
    (windows / "syswow64").mkdir()
    install(source, wine, prefix, replace=False)
    assert (native / "dxcompiler.dll").read_bytes().endswith(b"existing")
    assert (native / "dxil.dll").read_bytes() == (source / "x64/dxil.dll").read_bytes()
    for dll in (source / "x86").iterdir():
        assert (windows / "syswow64" / dll.name).read_bytes() == dll.read_bytes()

    install(source, wine, prefix, replace=True)
    assert (native / "dxcompiler.dll").read_bytes() == (source / "x64/dxcompiler.dll").read_bytes()

    prefix32 = root / "32-bit-prefix"
    system32 = prefix32 / "drive_c/windows/system32"
    pe(system32 / "ntdll.dll", 0x14C, b"")
    # an empty syswow64 left by another Wine does not make this a 64-bit prefix
    (system32.parent / "syswow64").mkdir()
    install(source, wine, prefix32, replace=True)
    for dll in (source / "x86").iterdir():
        assert (system32 / dll.name).read_bytes() == dll.read_bytes()
    assert not list((system32.parent / "syswow64").iterdir())
    (system32 / "ntdll.dll").unlink()
    (prefix32 / "system.reg").write_text("WINE REGISTRY Version 2\n#arch=win32\n")
    assert runner["system"](prefix32, "i386") == system32

    # neither a missing or aliased WoW64 directory nor a mismatched native DLL may overwrite system32
    for label, machine, guest, kind in [("arm", 0xAA64, 0x14C, "i386"), ("alias", 0xAA64, 0x14C, "i386"),
                                        ("x86", 0x14C, 0xAA64, "aarch64")]:
        target = root / label
        native = target / "drive_c/windows/system32"
        pe(native / "ntdll.dll", machine, b"")
        if label == "alias":
            (native.parent / "syswow64").symlink_to(native, target_is_directory=True)
        (native / "d3d11.dll").write_bytes(b"original")
        dll = source / "d3d11.dll"
        pe(dll, guest, b"")
        try:
            runner["install"](wine, target, {}, {dll: kind})
        except SystemExit as error:
            assert str(target) in str(error), error
        else:
            raise AssertionError(f"installed {kind} into {label} system32")
        assert (native / "d3d11.dll").read_bytes() == b"original"
    # the shell installer and the runner must select the same directory
    target = root / "headers"
    native = target / "drive_c/windows/system32"
    ntdll = native / "ntdll.dll"
    pe(native / "kernel32.dll", 0x14C, b"")
    names = []
    for code in (0xAA64, 0xA641, 0xA64E, 0x8664):
        pe(ntdll, code, b"")
        names.append(runner["prefix_machine"](target))
    pe(ntdll, 0xAA64, b"")
    ntdll.write_bytes(ntdll.read_bytes().replace(b"PE\0\0", b"NE\0\0"))
    names.append(runner["prefix_machine"](target))
    assert names == ["aarch64", "aarch64", "aarch64", "x86_64", "i386"], names
    pe(ntdll, 0x1C4, b"")
    try:
        runner["prefix_machine"](target)
    except SystemExit as error:
        assert str(target) in str(error), error
    else:
        raise AssertionError("an unsupported native machine fell back to the other DLL")
print("passed: shader compiler installation")
