# contract: install.sh --crossover <bottle> [app] gives the bottle a root of its own, links to CrossOver's files with
# the release's libraries as lib/dxmt, names that root in the bottle's environment with DXMT chosen, and keeps the
# bottle's first configuration beside it. what it does not find, the bottle or a CrossOver with DXMT, it names, and
# then changes nothing; a name that is a path it refuses, and a copy that fails leaves the root it had.
# install.sh <wine> [prefix ...] puts each architecture's libraries where a Wine that has the architecture keeps its
# own, the prefix's own architecture (its kernel32.dll's machine) into each prefix's system32 and the 32-bit ones into
# a 64-bit prefix's syswow64, and nothing of an architecture the Wine does not run
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(sys.argv.pop())


class Install(unittest.TestCase):
    def setUp(self):
        self.home = Path(tempfile.mkdtemp())
        self.addCleanup(shutil.rmtree, self.home)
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

    def install(self, *arguments):
        return subprocess.run(["sh", self.release / "install.sh", "--crossover", *arguments], capture_output=True,
                              text=True, env={"HOME": str(self.home), "PATH": "/usr/bin:/bin"})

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
                                  env={"HOME": str(self.home), "PATH": "/usr/bin:/bin"})
            self.assertEqual(done.returncode, 0, done.stderr)
            self.assertEqual({str(path.relative_to(wine / "lib/wine")) for path in (wine / "lib/wine").rglob("*.*")},
                             {{"x86_64-windows": "x86_64-windows/d3d12.dll", "x86_64-unix": "x86_64-unix/winemetal.so",
                               "i386-windows": "i386-windows/d3d11.dll"}[kind] for kind in kinds})
            windows = prefix / "drive_c/windows"
            self.assertEqual([path.name for path in (windows / "system32").iterdir()], ["d3d12.dll"])
            self.assertEqual([path.name for path in (windows / "syswow64").iterdir()],
                             ["d3d11.dll"] if "i386-windows" in kinds else [])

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
        # each prefix gets the DLLs of the machine its kernel32.dll was built for (IMAGE_FILE_HEADER.Machine), not of
        # the Wine's: a WINEARCH=win32 prefix of a Wine that also runs 64-bit programs is 32-bit. one Wine has not
        # filled yet has no kernel32: system.reg's #arch says win32, otherwise the Wine's own architecture, which
        # for a Wine with an arm64 side is arm64
        for kind in ["x86_64-windows", "aarch64-windows", "i386-windows"]:
            (self.release / kind / "d3d12.dll").write_text(kind)
        i386, amd64, arm64, arm64x = 0x14C, 0x8664, 0xAA64, 0xA64E

        def kernel32(machine, signature=b"PE\0\0"):
            return bytes(0x3C) + (0x40).to_bytes(4, "little") + signature + machine.to_bytes(2, "little") + bytes(18)

        x86 = ["x86_64-windows", "x86_64-unix", "i386-windows"]
        arm = ["aarch64-windows", "x86_64-windows", "x86_64-unix", "i386-windows"]
        cases = [("win32", x86, kernel32(i386), None, "i386-windows", None),
                 ("win32-empty", x86, None, "#arch=win32", "i386-windows", None),
                 ("win64", x86, kernel32(amd64), None, "x86_64-windows", "i386-windows"),
                 ("win64-empty", x86, None, "#arch=win64", "x86_64-windows", "i386-windows"),
                 ("arm64", arm, kernel32(arm64x), None, "aarch64-windows", "i386-windows"),
                 ("arm64-plain", arm, kernel32(arm64), None, "aarch64-windows", "i386-windows"),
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
                    (windows / "system32/kernel32.dll").write_bytes(dll)
                if reg:
                    (prefix / "system.reg").write_text(f"WINE REGISTRY Version 2\n{reg}\n")
                done = subprocess.run(["sh", self.release / "install.sh", wine, prefix], capture_output=True,
                                      text=True, env={"HOME": str(self.home), "PATH": "/usr/bin:/bin"})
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
                              env={"HOME": str(self.home), "PATH": "/usr/bin:/bin"})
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
        for arguments in [("My Games", self.home / "CrossOver.app"), ("My Games",)]:
            done = self.install(*arguments)
            self.assertNotEqual(done.returncode, 0)
            self.assertIn("DXMT", done.stderr)
            self.assertNotIn("usage", done.stderr)
            if len(arguments) > 1:
                self.assertIn(str(arguments[1]), done.stderr)
        self.assertEqual(conf.read_text(), text)
        self.assertFalse((conf.parent / "cxbottle.conf.before-mullion").exists())
        self.assertFalse((self.home / "Library/Mullion").exists())


if __name__ == "__main__":
    result = unittest.main(exit=False).result
    print("passed: installer" if result.wasSuccessful() else "failed: installer")
    sys.exit(not result.wasSuccessful())
