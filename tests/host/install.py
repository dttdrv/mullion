# contract: install.sh --crossover <bottle> [app] gives the bottle a root of its own, links to CrossOver's files with
# the release's libraries as lib/dxmt, names that root in the bottle's environment with DXMT chosen, and keeps the
# bottle's first configuration beside it. what it does not find, the bottle or a CrossOver with DXMT, it names, and
# then changes nothing; a name that is a path it refuses, and a copy that fails leaves the root it had.
# install.sh <wine> [prefix ...] puts each architecture's libraries where a Wine that has the architecture keeps its
# own, the prefix's own architecture (ntdll.dll or kernel32.dll) into each prefix's system32 and the 32-bit ones into
# a 64-bit prefix's syswow64, and nothing of an architecture the Wine does not run
import fcntl
from hashlib import sha256
import os
import shutil
import subprocess
import sys
import tempfile
import time
import unittest
from pathlib import Path

SCRIPT = Path(sys.argv.pop())


class Install(unittest.TestCase):
    def setUp(self):
        self.home = Path(tempfile.mkdtemp(dir=os.environ.get("TMPDIR", SCRIPT.resolve().parent))).resolve()
        self.addCleanup(shutil.rmtree, self.home)
        self.env = {"HOME": str(self.home), "TMPDIR": str(self.home), "PATH": "/usr/bin:/bin"}
        self.cx = self.home / "CrossOver.app/Contents/SharedSupport/CrossOver"
        for path in ["bin/wine", "share/note", "lib/wine/ntdll.so", "lib/dxmt/x86_64-windows/d3d11.dll"]:
            (self.cx / path).parent.mkdir(parents=True, exist_ok=True)
            (self.cx / path).write_text("CrossOver's")
        self.release = self.home / "release"
        for path in ["x86_64-windows/d3d12.dll", "x86_64-unix/winemetal.so", "aarch64-windows/d3d12.dll",
                     "i386-windows/d3d11.dll"]:
            (self.release / path).parent.mkdir(parents=True, exist_ok=True)
            (self.release / path).write_text("Mullion's")
        shutil.copy(SCRIPT, self.release / "install.sh")
        self.bottles = self.home / "Library/Application Support/CrossOver/Bottles"

    def bottle(self, name, text):
        conf = self.bottles / name / "cxbottle.conf"
        conf.parent.mkdir(parents=True)
        conf.write_text(text)
        return conf

    def install(self, *arguments, **locations):
        return subprocess.run(["sh", self.release / "install.sh", "--crossover", *arguments], capture_output=True,
                              text=True, cwd=self.home, env={**self.env, **locations})

    def test_relative_app(self):
        self.bottle("Steam", "[Bottle]\n")
        app = self.home / "My Apps/CrossOver Beta.app"
        app.parent.mkdir()
        (self.home / "CrossOver.app").rename(app)
        done = self.install("Steam", app.relative_to(self.home))
        self.assertEqual(done.returncode, 0, done.stderr)
        for entry in ["bin/wine", "share/note", "lib/wine/ntdll.so"]:
            link = self.home / "Library/Mullion/Bottles/Steam" / entry
            self.assertEqual(link.resolve(), app / "Contents/SharedSupport/CrossOver" / entry)

    def test_external_locations(self):
        self.bottles = self.home / "External Drive/My Bottles"
        roots = self.home / "External Drive/My Roots"
        conf = self.bottle("My Games", "[Bottle]\n")
        root = roots / "Bottles/My Games"
        for version in ["first", "second"]:
            (self.release / "x86_64-windows/d3d12.dll").write_text(version)
            done = self.install("My Games", "CrossOver.app", MULLION_CX_BOTTLES=self.bottles, MULLION_CX_ROOTS=roots)
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertIn(f'"CX_ROOT" = "{root}"', conf.read_text().splitlines())
            self.assertEqual((root / "lib/dxmt/x86_64-windows/d3d12.dll").read_text(), version)
            self.assertEqual((conf.parent / "cxbottle.conf.before-mullion").read_text(), "[Bottle]\n")
            self.assertEqual(list((roots / "Staging").iterdir()), [])
            self.assertFalse((self.home / "Library").exists())

    def test_unmarked_root_is_preserved(self):
        conf = self.bottle("Steam", "[Bottle]\n")
        root = self.home / "Library/Mullion/Bottles/Steam"
        (root / "lib/dxmt").mkdir(parents=True)
        (root / "bin").symlink_to(self.cx / "bin")
        kept = root / "lib/dxmt/kept"
        kept.write_text("unrelated or legacy")
        done = self.install("Steam", "CrossOver.app")
        self.assertNotEqual(done.returncode, 0)
        self.assertEqual(kept.read_text(), "unrelated or legacy")
        self.assertEqual(conf.read_text(), "[Bottle]\n")
        self.assertFalse((conf.parent / "cxbottle.conf.before-mullion").exists())

    def test_shared_roots_identify_the_physical_bottle(self):
        first = self.bottle("Steam", "[Bottle]\n")
        alias = self.home / "Alias"
        alias.symlink_to(self.bottles)
        for bottles in [alias, self.bottles]:
            done = self.install("Steam", "CrossOver.app", MULLION_CX_BOTTLES=bottles)
            self.assertEqual(done.returncode, 0, done.stderr)
        self.bottles = self.home / "Other Bottles"
        second = self.bottle("Steam", first.read_text())
        (self.release / "x86_64-windows/d3d12.dll").write_text("other")
        done = self.install("Steam", "CrossOver.app", MULLION_CX_BOTTLES=self.bottles)
        self.assertNotEqual(done.returncode, 0)
        root = self.home / "Library/Mullion/Bottles/Steam"
        self.assertEqual((root / "lib/dxmt/x86_64-windows/d3d12.dll").read_text(), "Mullion's")
        self.assertFalse((second.parent / "cxbottle.conf.before-mullion").exists())

    def test_failed_swap_and_config(self):
        # Fail only the selected rename; real mv handles all other operations, including recovery.
        shim = self.home / "mv"
        shim.write_text('''#!/bin/sh
case "$FAIL:$1:$2" in
  publish:*/root:*|config:*:*/cxbottle.conf|restore:*/root:*|restore:*/old:*)
    echo "injected failure" >&2; exit 1 ;;
esac
exec /bin/mv "$@"
''')
        shim.chmod(0o755)
        for failure, existing in [("publish", True), ("config", True), ("config", False), ("restore", True)]:
            name = failure + str(existing)
            with self.subTest(name):
                conf = self.bottle(name, "[Bottle]\n")
                root = self.home / "Library/Mullion/Bottles" / name
                if existing:
                    self.assertEqual(self.install(name, "CrossOver.app").returncode, 0)
                    (root / "kept").write_text("old")
                before = conf.read_bytes()
                done = self.install(name, "CrossOver.app", PATH=f"{self.home}:/usr/bin:/bin", FAIL=failure)
                self.assertNotEqual(done.returncode, 0)
                self.assertIn("injected failure", done.stderr)
                self.assertEqual(conf.read_bytes(), before)
                self.assertEqual(list(conf.parent.glob("cxbottle.conf.mullion*")), [])
                staging = self.home / "Library/Mullion/Staging"
                if failure == "restore":
                    saved = list(staging.glob("*/old/kept"))
                    self.assertEqual(len(saved), 1)
                    self.assertEqual(saved[0].read_text(), "old")
                    self.assertIn(str(saved[0].parent.parent), done.stderr)
                else:
                    self.assertEqual(root.exists(), existing)
                    if existing:
                        self.assertTrue((root / "kept").is_file())
                        self.assertEqual((root / "kept").read_text(), "old")
                    self.assertEqual(list(staging.iterdir()), [])

    def test_invalid_locations(self):
        conf = self.bottle("Steam", "[Bottle]\n")
        alias = self.home / "alias"
        alias.symlink_to(self.bottles.parent)
        for key, value in [("MULLION_CX_BOTTLES", ""), ("MULLION_CX_BOTTLES", self.bottles.relative_to(self.home)),
                           ("MULLION_CX_ROOTS", ""), ("MULLION_CX_ROOTS", "relative"),
                           ("MULLION_CX_ROOTS", self.home / 'bad"path'), ("MULLION_CX_ROOTS", alias)]:
            with self.subTest(key=key, value=value):
                done = self.install("Steam", "CrossOver.app", **{key: value})
                self.assertNotEqual(done.returncode, 0)
                self.assertEqual(conf.read_text(), "[Bottle]\n")
                self.assertFalse((self.home / "Library/Mullion").exists())

    def test_installs(self):
        before = ('[Bottle]\n"Version" = "26.3"\n\n[EnvironmentVariables]\n"WINEMSYNC" = "1"\n'
                  '"CX_GRAPHICS_BACKEND" = "d3dmetal"\n')
        for name, text in [("Steam", before), ("My Games", '[Bottle]\n"Version" = "26.3"\n')]:
            conf = self.bottle(name, text)
            root = self.home / "Library/Mullion/Bottles" / name
            for _ in range(2):
                done = self.install(name, self.home / "CrossOver.app")
                self.assertEqual(done.returncode, 0, done.stderr)
                lines = conf.read_text().splitlines()
                at = lines.index("[EnvironmentVariables]")
                self.assertEqual(lines[at + 1:at + 3], ['"CX_GRAPHICS_BACKEND" = "dxmt"', f'"CX_ROOT" = "{root}"'])
                self.assertEqual(sum("CX_GRAPHICS_BACKEND" in line or "CX_ROOT" in line for line in lines), 2)
                self.assertEqual([line for line in lines if "CX_" not in line and line != "[EnvironmentVariables]"],
                                 [line for line in text.splitlines() if "CX_" not in line and line != "[EnvironmentVariables]"])
                self.assertEqual((conf.parent / "cxbottle.conf.before-mullion").read_text(), text)
                for linked in ["bin", "share", "lib/wine"]:
                    self.assertEqual((root / linked).resolve(), (self.cx / linked).resolve())
                    self.assertTrue((root / linked).is_symlink())
                self.assertEqual({str(path.relative_to(root / "lib/dxmt")) for path in (root / "lib/dxmt").rglob("*.*")},
                                 {"x86_64-windows/d3d12.dll", "x86_64-unix/winemetal.so", "aarch64-windows/d3d12.dll",
                                  "i386-windows/d3d11.dll"})
                self.assertEqual((root / "lib/dxmt/x86_64-windows/d3d12.dll").read_text(), "Mullion's")
                self.assertEqual((self.cx / "lib/dxmt/x86_64-windows/d3d11.dll").read_text(), "CrossOver's")

    def test_wine(self):
        # a Wine that runs 32-bit programs beside its own, and one that does not
        for name, kinds in [("both", ["x86_64-windows", "x86_64-unix", "i386-windows"]),
                            ("one", ["x86_64-windows", "x86_64-unix"])]:
            wine, prefix = self.home / name, self.home / (name + "-prefix")
            for kind in kinds:
                (wine / "lib/wine" / kind).mkdir(parents=True)
                (wine / "lib/wine" / kind / "ntdll").write_text("Wine's")
            for directory in ["system32", "syswow64"]:
                (prefix / "drive_c/windows" / directory).mkdir(parents=True)
            done = subprocess.run(["sh", self.release / "install.sh", wine, prefix], capture_output=True, text=True,
                                  env=self.env)
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertEqual({str(path.relative_to(wine / "lib/wine")) for path in (wine / "lib/wine").rglob("*.*")},
                             {{"x86_64-windows": "x86_64-windows/d3d12.dll", "x86_64-unix": "x86_64-unix/winemetal.so",
                               "i386-windows": "i386-windows/d3d11.dll"}[kind] for kind in kinds})
            windows = prefix / "drive_c/windows"
            self.assertEqual([path.name for path in (windows / "system32").iterdir()], ["d3d12.dll"])
            self.assertEqual([path.name for path in (windows / "syswow64").iterdir()],
                             ["d3d11.dll"] if "i386-windows" in kinds else [])

    def test_release_libraries(self):
        wine = self.home / "Wine"
        target = wine / "lib/wine/x86_64-windows"
        target.mkdir(parents=True)
        (target.parent / "x86_64-unix").mkdir()
        (target / "d3d12.dll").write_text("installed")
        (self.release / "x86_64-windows/winemetal.dll").write_text("current")
        files = [p for pattern in ("*-windows/*.dll", "*-unix/*.so") for p in sorted(self.release.glob(pattern))]
        listing = "".join(f"{sha256(p.read_bytes()).hexdigest()}  {p.relative_to(self.release)}\n" for p in files)
        script = self.release / "install.sh"
        digest = sha256(listing.encode()).hexdigest()
        script.write_text(script.read_text().replace("release_sha256=\n", f"release_sha256={digest}\n"))
        dll = self.release / "x86_64-windows/d3d12.dll"
        extra = dll.with_name("d3d11.dll")
        for defect in ("mixed", "missing", "extra", "leftover", "no-host", "mixed-i386", None):
            with self.subTest(defect=defect):
                dll.write_text("older" if defect == "mixed" else "Mullion's")
                if defect == "missing":
                    dll.unlink()
                (self.release / "i386-windows/d3d11.dll").write_text("older" if defect == "mixed-i386" else "Mullion's")
                host = self.release / "x86_64-unix"
                if defect == "no-host":
                    host.rename(self.home / host.name)
                elif not host.exists():
                    (self.home / host.name).rename(host)
                for kind, file in [("extra", extra), ("leftover", dll.with_suffix(".a"))]:
                    if defect == kind:
                        file.write_text("older")
                    else:
                        file.unlink(missing_ok=True)
                done = subprocess.run(["sh", script, wine], env=self.env, text=True, capture_output=True)
                if defect:
                    self.assertNotEqual(done.returncode, 0)
                    self.assertIn("release", done.stderr)
                    self.assertEqual(list(target.iterdir()), [target / "d3d12.dll"])
                    self.assertEqual((target / "d3d12.dll").read_text(), "installed")
                else:
                    self.assertEqual(done.returncode, 0, done.stderr)
                    self.assertEqual((target / "d3d12.dll").read_text(), "Mullion's")

    def test_stock_update(self):
        wine = self.home / "Stock Wine"
        prefixes = [self.home / name for name in ("First", "Second Prefix")]
        for folder in ("wine", "mullion", "dxmt"):
            target = wine / "lib" / folder
            for kind, file in (("x86_64-windows", "d3d12.dll"), ("x86_64-unix", "winemetal.so"),
                               ("i386-windows", "d3d11.dll")):
                (target / kind).mkdir(parents=True)
                (target / kind / file).write_text("before")
        for prefix in prefixes:
            for folder in ("system32", "syswow64"):
                (prefix / "drive_c/windows" / folder).mkdir(parents=True)
            (prefix / "drive_c/windows/system32/d3d12.dll").write_text("before")
        (self.release / "x86_64-windows/winemetal.dll").write_text("current")
        external = self.home / "untouched"
        external.write_text("not a library")
        linked = prefixes[0] / "drive_c/windows/system32/d3d12.dll"
        linked.unlink()
        linked.symlink_to(external)

        def snapshot():
            return {p: os.readlink(p) if p.is_symlink() else None if p.is_dir() else p.read_bytes()
                    for root in (wine, *prefixes) for p in root.rglob("*")}

        before = snapshot()
        # tests/run.py holds the physical Wine directory while a session is using its libraries.
        alias = self.home / "Alias"
        alias.symlink_to(wine)
        fd = os.open(wine, os.O_RDONLY)
        try:
            fcntl.flock(fd, fcntl.LOCK_EX)
            busy = subprocess.run(["sh", self.release / "install.sh", alias, *prefixes], env=self.env,
                                  text=True, capture_output=True, timeout=10)
            self.assertNotEqual(busy.returncode, 0)
            self.assertIn("in use", busy.stderr)
            self.assertEqual(snapshot(), before)
        finally:
            os.close(fd)
        for tool in ("cp", "mv"):
            shim = self.home / tool
            shim.write_text('''#!/bin/sh
case "$FAULT:!tool!:$*" in
    copy:cp:*"Second Prefix/drive_c/windows/system32"*) exit 42 ;;
    rename:mv:*/new/*"Second Prefix/drive_c/windows/system32"*|restore:mv:*/new/*"Second Prefix/drive_c/windows/system32"*) exit 43 ;;
    restore:mv:*/old/*"wine/i386-windows/d3d11.dll") exit 44 ;;
    interrupt:mv:*/new/*"Second Prefix/drive_c/windows/system32"*)
        : > "$HOME/ready"
        for n in 1 2 3 4 5; do [ ! -e "$HOME/resume" ] || break; sleep 1; done ;;
esac
exec /bin/!tool! "$@"
'''.replace("!tool!", tool))
            shim.chmod(0o755)
        for fault, status in (("copy", 42), ("rename", 43), ("interrupt", 1), ("restore", 43), ("none", 0)):
            with self.subTest(fault=fault):
                env = dict(self.env, PATH=f"{self.home}:{self.env['PATH']}", FAULT=fault)
                command = ["sh", self.release / "install.sh", wine, *prefixes]
                with subprocess.Popen(command, env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.PIPE) as p:
                    if fault == "interrupt":
                        deadline = time.monotonic() + 10
                        while not (self.home / "ready").exists() and p.poll() is None and time.monotonic() < deadline:
                            time.sleep(.02)
                        if p.poll() is None:
                            p.terminate()
                        (self.home / "resume").touch()
                    out, err = p.communicate(timeout=20)
                self.assertEqual(p.returncode, status, out + err)
                if fault == "interrupt":
                    self.assertTrue((self.home / "ready").exists(), "did not interrupt a rename")
                if fault == "restore":
                    backup, = (wine / "lib/wine/i386-windows").glob(".mullion.*/old/d3d11.dll")
                    self.assertEqual(backup.read_text(), "before")
                    self.assertIn(str(backup.parent), err)
                elif fault != "none":
                    self.assertEqual(snapshot(), before)
                else:
                    for prefix in prefixes:
                        self.assertEqual((prefix / "drive_c/windows/system32/winemetal.dll").read_text(), "current")
                        self.assertEqual((prefix / "drive_c/windows/syswow64/d3d11.dll").read_text(), "Mullion's")
                    for folder in ("wine", "mullion", "dxmt"):
                        self.assertEqual((wine / "lib" / folder / "x86_64-unix/winemetal.so").read_text(), "Mullion's")
                self.assertEqual(external.read_text(), "not a library")

    def test_incomplete_bridge_leaves_wine_and_bottle_untouched(self):
        # A Windows-side bridge without its matching Unix library cannot load. Detect this before copying.
        wine = self.home / "Plain Wine"
        windows = wine / "lib/wine/x86_64-windows"
        windows.mkdir(parents=True)
        (wine / "lib/wine/x86_64-unix").mkdir()
        (windows / "d3d12.dll").write_text("original")
        (self.release / "x86_64-windows/winemetal.dll").write_text("new bridge")
        (self.release / "x86_64-unix/winemetal.so").unlink()
        status = subprocess.run(["sh", self.release / "install.sh", wine], capture_output=True, text=True, env=self.env)
        self.assertNotEqual(status.returncode, 0, status.stdout)
        self.assertIn("winemetal.so", status.stderr)
        self.assertEqual((windows / "d3d12.dll").read_text(), "original")
        self.assertFalse((windows / "winemetal.dll").exists())
        conf = self.bottle("Steam", "[Bottle]\n")
        status = self.install("Steam", "CrossOver.app")
        self.assertNotEqual(status.returncode, 0, status.stdout)
        self.assertIn("winemetal.so", status.stderr)
        self.assertEqual(conf.read_text(), "[Bottle]\n")
        self.assertFalse((conf.parent / "cxbottle.conf.before-mullion").exists())

    def test_missing_native_directory(self):
        wine = self.home / "Wine"
        windows = wine / "lib/wine/x86_64-windows"
        windows.mkdir(parents=True)
        (self.release / "x86_64-windows/winemetal.dll").write_text("bridge")
        status = subprocess.run(["sh", self.release / "install.sh", wine], capture_output=True, text=True, env=self.env)
        self.assertNotEqual(status.returncode, 0, status.stdout)
        self.assertIn("x86_64-unix", status.stderr)
        self.assertEqual(list(windows.iterdir()), [])

    def test_wow64_uses_host_bridge(self):
        wine = self.home / "WoW64"
        for kind in ["x86_64-windows", "i386-windows", "x86_64-unix"]:
            (wine / "lib/wine" / kind).mkdir(parents=True)
        for kind in ["x86_64-windows", "i386-windows"]:
            (self.release / kind / "winemetal.dll").write_text(kind)
        done = subprocess.run(["sh", self.release / "install.sh", wine], capture_output=True, text=True, env=self.env)
        self.assertEqual(done.returncode, 0, done.stderr)
        self.assertEqual((wine / "lib/wine/x86_64-unix/winemetal.so").read_text(), "Mullion's")
        self.assertEqual((wine / "lib/wine/i386-windows/winemetal.dll").read_text(), "i386-windows")

    def test_refuses_a_path_for_a_name(self):
        # a name that leaves the bottles: "../Victim" has a bottle's file beside the bottles and a root beside the roots,
        # which the old install removed before it wrote its own
        victim = self.home / "Library/Mullion/Victim/kept"
        victim.parent.mkdir(parents=True)
        victim.write_text("someone's")
        self.bottles.mkdir(parents=True)
        conf = self.bottles.parent / "Victim/cxbottle.conf"
        conf.parent.mkdir(parents=True)
        conf.write_text('[Bottle]\n"Version" = "26.3"\n')
        for name in ["../Victim", "..", ".", "a/b"]:
            done = self.install(name, self.home / "CrossOver.app")
            self.assertNotEqual(done.returncode, 0, name)
            self.assertTrue(victim.exists(), name)
            self.assertIn("not a bottle name", done.stderr)
        self.assertEqual(victim.read_text(), "someone's")
        self.assertEqual(conf.read_text(), '[Bottle]\n"Version" = "26.3"\n')
        self.assertFalse((self.home / "Library/Mullion/Bottles").exists())

    def test_failed_copy_keeps_the_root(self):
        # the new root is built beside the old one: a copy that fails leaves the bottle's root and its file as they were
        conf = self.bottle("Steam", '[Bottle]\n"Version" = "26.3"\n')
        done = self.install("Steam", self.home / "CrossOver.app")
        self.assertEqual(done.returncode, 0, done.stderr)
        root = self.home / "Library/Mullion/Bottles/Steam"
        before = {str(path.relative_to(root)) for path in root.rglob("*")}
        text = conf.read_text()
        unreadable = self.release / "x86_64-windows/d3d12.dll"
        unreadable.chmod(0)
        self.addCleanup(unreadable.chmod, 0o644)
        done = self.install("Steam", self.home / "CrossOver.app")
        self.assertNotEqual(done.returncode, 0)
        self.assertEqual({str(path.relative_to(root)) for path in root.rglob("*")}, before)
        self.assertEqual((root / "lib/dxmt/x86_64-windows/d3d12.dll").read_text(), "Mullion's")
        self.assertEqual(conf.read_text(), text)

    def test_root_it_cannot_remove(self):
        # a root with a folder it cannot write is moved aside whole, not removed half: the new one takes its place
        self.bottle("Steam", '[Bottle]\n"Version" = "26.3"\n')
        self.assertEqual(self.install("Steam", self.home / "CrossOver.app").returncode, 0)
        self.assertEqual(list((self.home / "Library/Mullion/Staging").iterdir()), [])
        root = self.home / "Library/Mullion/Bottles/Steam"
        locked = root / "lib/dxmt/x86_64-windows"
        locked.chmod(0o555)
        self.addCleanup(lambda: [path.chmod(0o755) for path in self.home.rglob("x86_64-windows") if path.is_dir()])
        (self.release / "x86_64-windows/d3d12.dll").write_text("Mullion's, newer")
        self.install("Steam", self.home / "CrossOver.app")
        self.assertEqual((root / "lib/dxmt/x86_64-windows/d3d12.dll").read_text(), "Mullion's, newer")
        self.assertTrue((root / "bin").is_symlink())

    def test_prefix_architecture(self):
        # each prefix gets the DLLs of the machine its system32 was built for (IMAGE_FILE_HEADER.Machine), not of
        # the Wine's: a WINEARCH=win32 prefix of a Wine that also runs 64-bit programs is 32-bit. one Wine has not
        # filled yet has no kernel32: system.reg's #arch says win32, otherwise the Wine's own architecture, which
        # for a Wine with an arm64 side is arm64
        for kind in ["x86_64-windows", "aarch64-windows", "i386-windows"]:
            (self.release / kind / "d3d12.dll").write_text(kind)
        i386, amd64, arm64, arm64ec, arm64x = 0x14C, 0x8664, 0xAA64, 0xA641, 0xA64E

        def kernel32(machine, signature=b"PE\0\0"):
            return bytes(0x3C) + (0x40).to_bytes(4, "little") + signature + machine.to_bytes(2, "little") + bytes(18)

        x86 = ["x86_64-windows", "x86_64-unix", "i386-windows"]
        arm = ["aarch64-windows", "x86_64-windows", "x86_64-unix", "i386-windows"]
        cases = [("win32", x86, kernel32(i386), None, "i386-windows", None),
                 ("win32-ntdll", x86, kernel32(i386), None, "i386-windows", None),
                 ("win32-empty", x86, None, "#arch=win32", "i386-windows", None),
                 ("win64", x86, kernel32(amd64), None, "x86_64-windows", "i386-windows"),
                 ("win64-empty", x86, None, "#arch=win64", "x86_64-windows", "i386-windows"),
                 ("arm64", arm, kernel32(arm64x), None, "aarch64-windows", "i386-windows"),
                 ("arm64-plain", arm, kernel32(arm64), None, "aarch64-windows", "i386-windows"),
                 ("arm64ec", arm, kernel32(arm64ec), None, "aarch64-windows", "i386-windows"),
                 ("arm64-empty", arm, None, None, "aarch64-windows", "i386-windows"),
                 ("only32", ["i386-windows"], None, None, "i386-windows", None),
                 # a file that is not a PE image is not read as one
                 ("not-pe", x86, kernel32(amd64, b"NE\0\0"), "#arch=win32", "i386-windows", None)]
        for name, kinds, dll, reg, system32, syswow64 in cases:
            with self.subTest(name):
                wine, prefix = self.home / ("wine-" + name), self.home / ("prefix-" + name)
                for kind in kinds:
                    (wine / "lib/wine" / kind).mkdir(parents=True)
                windows = prefix / "drive_c/windows"
                for directory in ["system32", "syswow64"]:
                    (windows / directory).mkdir(parents=True)
                if dll:
                    image = "ntdll.dll" if name == "win32-ntdll" else "kernel32.dll"
                    (windows / "system32" / image).write_bytes(dll)
                if reg:
                    (prefix / "system.reg").write_text(f"WINE REGISTRY Version 2\n{reg}\n")
                done = subprocess.run(["sh", self.release / "install.sh", wine, prefix], capture_output=True,
                                      text=True, env=self.env)
                self.assertEqual(done.returncode, 0, done.stderr)
                self.assertEqual((windows / "system32/d3d12.dll").read_text(), system32)
                if syswow64:
                    self.assertEqual((windows / "syswow64/d3d12.dll").read_text(), syswow64)
                else:
                    self.assertEqual(list((windows / "syswow64").iterdir()), [])

    def test_refuses_a_wine_of_other_architectures(self):
        # a release whose architectures this Wine has none of installs nothing, and says so
        for kind in ["x86_64-windows", "x86_64-unix", "i386-windows"]:
            shutil.rmtree(self.release / kind)
        wine = self.home / "wine"
        (wine / "lib/wine/x86_64-windows").mkdir(parents=True)
        done = subprocess.run(["sh", self.release / "install.sh", wine], capture_output=True, text=True,
                              env=self.env)
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("architectures", done.stderr)
        self.assertEqual(list((wine / "lib/wine/x86_64-windows").iterdir()), [])

    def test_names_what_it_does_not_find(self):
        text = '[Bottle]\n"Version" = "26.3"\n'
        conf = self.bottle("My Games", text)
        # a name with a space that was not quoted arrives as its first word
        for arguments in [("My", "Games"), ("Steam",), ()]:
            done = self.install(*arguments)
            self.assertNotEqual(done.returncode, 0)
            if arguments:
                self.assertIn(f'"{arguments[0]}"', done.stderr)
                self.assertIn("My Games", done.stderr)
        # a CrossOver without DXMT, and none where it is looked for
        shutil.rmtree(self.cx / "lib/dxmt")
        for arguments in [("My Games", self.home / "CrossOver.app"), ("My Games", self.home / "Missing.app")]:
            done = self.install(*arguments)
            self.assertNotEqual(done.returncode, 0)
            self.assertIn("DXMT", done.stderr)
            self.assertNotIn("usage", done.stderr)
            self.assertIn(str(arguments[1]), done.stderr)
        self.assertEqual(conf.read_text(), text)
        self.assertFalse((conf.parent / "cxbottle.conf.before-mullion").exists())
        self.assertFalse((self.home / "Library/Mullion").exists())

    def test_config_mode_is_preserved(self):
        # mktemp creates 0600; the rewritten bottle configuration keeps the permissions it had.
        for mode in [0o644, 0o640]:
            name = "Steam" + str(mode)
            conf = self.bottle(name, '[Bottle]\n"Version" = "26.3"\n')
            conf.chmod(mode)
            for _ in range(2):
                done = self.install(name, self.home / "CrossOver.app")
                self.assertEqual(done.returncode, 0, done.stderr)
                self.assertEqual(conf.stat().st_mode & 0o777, mode)
                self.assertEqual((conf.parent / "cxbottle.conf.before-mullion").stat().st_mode & 0o777,
                                 mode)

    def test_symlinked_config_or_root_is_refused(self):
        # A config link can point outside the bottle and a root link outside the roots; neither is written through.
        target = self.home / "elsewhere.conf"
        target.write_text('[Bottle]\n"Version" = "26.3"\n')
        conf = self.bottle("Steam", "")
        conf.unlink()
        conf.symlink_to(target)
        done = self.install("Steam", self.home / "CrossOver.app")
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("owned by this user", done.stderr)
        self.assertEqual(target.read_text(), '[Bottle]\n"Version" = "26.3"\n')
        self.assertTrue(conf.is_symlink())
        self.assertFalse((self.home / "Library/Mullion").exists())

        target.unlink()
        conf.unlink()
        conf.write_text('[Bottle]\n"Version" = "26.3"\n')
        root = self.home / "Library/Mullion/Bottles/Steam"
        root.parent.mkdir(parents=True)
        elsewhere = self.home / "elsewhere-root"
        elsewhere.mkdir()
        (elsewhere / "kept").write_text("kept")
        root.symlink_to(elsewhere, target_is_directory=True)
        done = self.install("Steam", self.home / "CrossOver.app")
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("unsafe CrossOver overlay destination", done.stderr)
        self.assertEqual(conf.read_text(), '[Bottle]\n"Version" = "26.3"\n')
        self.assertEqual((elsewhere / "kept").read_text(), "kept")
        self.assertTrue(root.is_symlink())

        # A backup link would be written through by cp; refuse before changing anything.
        root.unlink()
        backup = self.home / "backup-target"
        backup.write_text("other")
        (conf.parent / "cxbottle.conf.before-mullion").symlink_to(backup)
        done = self.install("Steam", self.home / "CrossOver.app")
        self.assertNotEqual(done.returncode, 0)
        self.assertIn("backup", done.stderr)
        self.assertEqual(backup.read_text(), "other")
        self.assertEqual(conf.read_text(), '[Bottle]\n"Version" = "26.3"\n')
        self.assertFalse(root.exists())


if __name__ == "__main__":
    result = unittest.main(exit=False).result
    print("passed: installer" if result.wasSuccessful() else "failed: installer")
    sys.exit(not result.wasSuccessful())
