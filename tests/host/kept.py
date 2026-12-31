# contract: run.py keeps a test's pass under a key that changes with everything the result depends on and with nothing
# else (kept, outside): the program, the settings by name and value (MULLION_, the DXMT_ names they had, MTL_), the
# build's libraries the program reaches, also through Wine's own (Wine's d3d10_1.dll loads the build's d3d10core.dll)
# and by a UTF-16 name, the Wine but for the build's libraries installed in it, and the configuration file of the
# directory the tests run in. the files are made here: PE headers that name the libraries they load.
import fcntl
import importlib.util
import os
import subprocess
import sys
import tempfile
from pathlib import Path
from types import SimpleNamespace
from unittest.mock import patch


def pe(*names, utf16=()):
    """a PE file of x86_64 that names the libraries"""
    header = b"MZ" + bytes(0x3A) + (0x40).to_bytes(4, "little") + b"PE\0\0" + (0x8664).to_bytes(2, "little") + bytes(18)
    # each string ends in a null, a wide one in two
    return header + b"\0".join(name.encode() for name in names) + b"\0\0\0" + b"\0\0".join(n.encode("utf-16-le") for n in utf16)


def main():
    spec = importlib.util.spec_from_file_location('run', Path(sys.argv[1]).resolve())
    run = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(run)
    failures = []
    with tempfile.TemporaryDirectory() as temporary:
        root = Path(temporary)
        os.chdir(root)
        build, wine, prefix = root / "build", root / "wine", root / "prefix"
        files = {
            build / "src/d3d10/d3d10core.dll": pe("d3d11.dll"),
            build / "src/d3d11/d3d11.dll": pe("dxgi.dll"),
            build / "src/dxgi/dxgi.dll": pe("winemetal.dll"),
            build / "src/winemetal/winemetal.dll": pe(),
            build / "src/d3d12/d3d12.dll": pe(),
            build / "src/winemetal/unix/winemetal.so": b"unix",
            # AppleDouble metadata on external drives has the library's extension, too.
            build / "src/d3d11/._d3d11.dll": b"metadata",
            build / "src/winemetal/unix/._winemetal.so": b"metadata",
            build / "tests/d3d10.exe": pe("d3d10_1.dll"),
            build / "tests/d3d11.exe": pe("kernel32.dll", utf16=["d3d11.dll"]),
            wine / "bin/wine": b"wine",
            wine / "lib/wine/x86_64-windows/d3d10_1.dll": pe("d3d10core.dll"),
            wine / "lib/wine/x86_64-windows/kernel32.dll": pe("ntdll.dll"),
            wine / "lib/wine/x86_64-windows/ntdll.dll": pe(),
            prefix / "drive_c/windows/system32/.keep": b"",
        }
        for path, data in files.items():
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_bytes(data)
        unix, libraries = run.libraries([build])
        installed = set(unix) | {path.name for path in libraries.values()}
        if any(name.startswith("._") for name in installed):
            failures.append("AppleDouble metadata selected for installation into Wine")

        issue = 'MTLResourceUsage flags mismatch or missing for texture executing kernel function: "cs_main"'
        if not run.faults([issue]):
            failures.append("Metal shader resource usage failure ignored")

        # A single runtime can ship Intel and ARM bridges side by side. Only replace the matching one.
        (wine / "lib/wine/x86_64-unix").mkdir()
        for arch in ("aarch64", "x86_64"):
            bridge = wine / f"lib/dxmt/{arch}-unix/winemetal.so"
            bridge.parent.mkdir(parents=True)
            bridge.write_bytes(arch.encode())
        run.install(wine, prefix, unix, {libraries["winemetal.dll"]: "x86_64"})
        if (wine / "lib/dxmt/aarch64-unix/winemetal.so").read_bytes() != b"aarch64":
            failures.append("an Intel test replaced the ARM bridge")
        if (wine / "lib/dxmt/x86_64-unix/winemetal.so").read_bytes() != b"unix":
            failures.append("the Intel runtime still holds its old bridge")

        # an error in the last Unix directory must also undo a replaced link and a newly installed DLL.
        original_run, replace, hardlink = subprocess.run, Path.replace, os.link
        image = libraries["winemetal.dll"]
        for fault in ("copy", "rename", "interrupt"):
            target = root / fault
            system = target / "drive_c/windows/system32"
            system.mkdir(parents=True)
            (system / image.name).symlink_to("old.dll")
            host = target / "lib/wine/x86_64-unix"
            host.mkdir(parents=True)
            bridge = host / "winemetal.so"
            bridge.write_bytes(b"old")

            def copy(command, **kwargs):
                if fault == "copy" and unix["winemetal.so"] in command:
                    raise subprocess.CalledProcessError(1, command)
                return original_run(command, **kwargs)

            def backup(*args, **kwargs):
                if fault == "rename":
                    raise OSError("no hard links")
                return hardlink(*args, **kwargs)

            def publish(source, destination):
                if destination == bridge and bridge.read_bytes() == b"old":
                    if fault == "rename":
                        raise OSError("rename failed")
                    replace(source, destination)
                    raise KeyboardInterrupt()
                return replace(source, destination)

            expected = {"copy": subprocess.CalledProcessError, "rename": OSError, "interrupt": KeyboardInterrupt}[fault]
            with patch.object(subprocess, "run", copy), patch.object(Path, "replace", publish), patch.object(os, "link", backup):
                try:
                    run.install(target, target, unix, {image: "x86_64", libraries["d3d11.dll"]: "x86_64"})
                    failures.append(f"{fault} did not fail")
                except expected as error:
                    if fault == "rename" and str(error) != "rename failed":
                        failures.append(f"unexpected install failure before rename: {error}")
            link = system / image.name
            if list(system.iterdir()) != [link] or not link.is_symlink() or os.readlink(link) != "old.dll":
                failures.append(f"{fault} left the prefix changed")
            if list(host.iterdir()) != [bridge] or bridge.read_bytes() != b"old":
                failures.append(f"{fault} left the Unix bridge changed")

        # The same Wine can be reached through different paths and temporary directories.
        alias = root / "alias"
        alias.symlink_to(wine, target_is_directory=True)
        fd = os.open(alias, os.O_RDONLY)
        try:
            with patch.object(run, 'environment', return_value=([], None, {})), run.session(SimpleNamespace(wine=wine)):
                try:
                    fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
                    failures.append("Wine installation is unlocked during a test session")
                except BlockingIOError:
                    pass
            fcntl.flock(fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        finally:
            os.close(fd)

        def key(program, env=None):
            run.digest.cache_clear()
            run.held.cache_clear()
            beyond = run.outside(wine / "bin/wine", 1, installed)
            return run.kept({"cmd": [str(build / "tests" / program)], "name": program}, env or {}, libraries, unix,
                            prefix, wine, beyond)

        def check(case, before, after, same):
            if (before == after) != same:
                failures.append(f"{case}: the key {'changed' if same else 'stayed'}")

        d3d10, d3d11 = key("d3d10.exe"), key("d3d11.exe")
        reached = run.loaded(build / "tests/d3d10.exe", libraries, wine)
        if reached != {"d3d10core.dll", "d3d11.dll", "dxgi.dll", "winemetal.dll"}:
            failures.append(f"d3d10.exe reaches {sorted(reached)}, not the build's libraries through Wine's d3d10_1.dll")
        if run.loaded(build / "tests/d3d11.exe", libraries, wine) != {"d3d11.dll", "dxgi.dll", "winemetal.dll"}:
            failures.append("d3d11.exe does not reach d3d11.dll by its UTF-16 name")
        check("two settings of the same value", key("d3d11.exe", {"MULLION_A": "1"}), key("d3d11.exe", {"MULLION_B": "1"}), False)
        check("a setting by its DXMT_ name", key("d3d11.exe", {"DXMT_GPU_FAMILY": "7"}), d3d11, False)
        check("a setting of Metal's", key("d3d11.exe", {"MTL_DEBUG_LAYER": "1"}), d3d11, False)
        check("where a test writes its log", key("d3d11.exe", {"MULLION_LOG_PATH": "x"}), d3d11, True)
        check("a setting of no library", key("d3d11.exe", {"HOME": "x"}), d3d11, True)
        if key("d3d11.exe", {"MULLION_CONFIG_FILE": str(root / "none.conf")}) is not None:
            failures.append("a setting that names a file that is not there is kept")

        (build / "src/d3d12/d3d12.dll").write_bytes(pe("other.dll"))
        check("a library no test loads changed", key("d3d10.exe"), d3d10, True)
        (build / "src/d3d10/d3d10core.dll").write_bytes(pe("d3d11.dll", "changed.dll"))
        check("d3d10core.dll changed, for a test through Wine's d3d10_1.dll", key("d3d10.exe"), d3d10, False)
        check("d3d10core.dll changed, for a test that does not load it", key("d3d11.exe"), d3d11, True)
        d3d10 = key("d3d10.exe")
        (unix["winemetal.so"]).write_bytes(b"unix changed")
        check("a unix side changed", key("d3d10.exe"), d3d10, False)
        d3d10, d3d11 = key("d3d10.exe"), key("d3d11.exe")

        # run.py installs the build into the Wine: its copies there are the build's, which the keys hold already
        (wine / "lib/wine/x86_64-windows/d3d11.dll").write_bytes(pe("installed.dll"))
        check("the build installed into the Wine", key("d3d11.exe"), d3d11, True)
        (wine / "lib/wine/x86_64-windows/kernel32.dll").write_bytes(pe("ntdll.dll", "changed.dll"))
        check("a library of the Wine's own changed", key("d3d11.exe"), d3d11, False)
        d3d11 = key("d3d11.exe")
        Path("mullion.conf").write_text("d3d11.option = 1\n")
        check("a configuration file where the tests run", key("d3d11.exe"), d3d11, False)
    print(*failures, sep="\n")
    print(f"{'passed' if not failures else 'failed'}: {len(failures)} wrong results")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
