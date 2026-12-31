# an explicitly requested stage must run or fail. check the command line before any Wine operation.
import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

tests = Path(__file__).resolve().parents[1]

sys.path.insert(0, str(tests))
import conformance
import run


class Stages(unittest.TestCase):
    def test_empty_conformance(self):
        parser = argparse.ArgumentParser()
        conformance.arguments(parser)
        with tempfile.TemporaryDirectory() as home:
            args = parser.parse_args(["--wine-source", home, "--wine-build", home, "--conformance-family", "native"])
            with self.assertRaisesRegex(SystemExit, "no conformance suite matches"):
                conformance.conformance(args, [Path(home)], None, {})

    def test_selection(self):
        with tempfile.TemporaryDirectory() as home:
            build = Path(home)
            catalog = build / "meson-info" / "intro-tests.json"
            catalog.parent.mkdir()
            catalog.write_text(json.dumps([{"name": "case", "cmd": [sys.executable], "suite": ["host"]}]))
            parser = argparse.ArgumentParser()
            run.arguments(parser)
            run.options(parser)
            args = parser.parse_args(["--build", home, "--wine", home, "--family", "native", "--exact", "case"])
            self.assertEqual([t["name"] for t in run.chosen(args)], ["case"])
            for option, value in (("--stage", "conformnace"), ("--stage", "tests,typo"), ("--stage", "coverage"),
                                  ("--stage", "conformance"), ("--conformance-family", "native-metal3"),
                                  ("--jobs", "0"), ("--repeat", "-1")):
                with self.subTest(option=option, value=value):
                    result = subprocess.run([sys.executable, "-B", tests / "mullion-test", "--build", build,
                                             "--wine", build, option, value], text=True, capture_output=True)
                    self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                    self.assertIn(option, result.stderr)


if __name__ == "__main__":
    unittest.main()
