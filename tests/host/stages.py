# an explicitly requested stage must run or fail. check the command line before any Wine operation.
import argparse
from contextlib import nullcontext, redirect_stdout
from io import StringIO
import json
from pathlib import Path
import runpy
import subprocess
import sys
import tempfile
import unittest
from unittest.mock import patch

tests = Path(__file__).resolve().parents[1]

sys.path.insert(0, str(tests))
import conformance
import coverage
import run


class Stages(unittest.TestCase):
    def test_empty_conformance(self):
        parser = argparse.ArgumentParser()
        conformance.arguments(parser)
        with tempfile.TemporaryDirectory() as home:
            args = parser.parse_args(["--wine-source", home, "--wine-build", home, "--conformance-family", "native"])
            with self.assertRaisesRegex(SystemExit, "no conformance suite matches"):
                conformance.conformance(args, [Path(home)], None, {})

    def test_coverage_verdict(self):
        main = runpy.run_path(str(tests / "mullion-test"))["main"]
        with tempfile.TemporaryDirectory() as home:
            build = Path(home)
            command = ["mullion-test", "--build", home, "--wine", home, "--stage", "coverage", "--coverage", home,
                       "--vkd3d-proton", home]
            for own, upstream in ((1, 0), (0, 1), (0, 0)):
                with self.subTest(own=own, upstream=upstream), redirect_stdout(StringIO()), \
                     patch.object(sys, "argv", command), \
                     patch.object(run, "session", return_value=nullcontext(([build], None, {}))), \
                     patch.object(run, "environment") as restore, patch.object(run, "chosen", return_value=[]), \
                     patch.object(run, "own", return_value=own), patch.object(coverage, "report"), \
                     patch.object(conformance, "conformance", return_value=upstream):
                    with self.assertRaises(SystemExit) as result:
                        main()
                    self.assertEqual(result.exception.code, bool(own or upstream))
                    restore.assert_called_once()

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
                                  ("--stage", "conformance"), ("--conformance-family", "typo"),
                                  ("--conformance-family", "native-metal3"),
                                  ("--jobs", "0"), ("--repeat", "-1")):
                with self.subTest(option=option, value=value):
                    result = subprocess.run([sys.executable, "-B", tests / "mullion-test", "--build", build,
                                             "--wine", build, option, value], text=True, capture_output=True)
                    self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                    self.assertIn(option, result.stderr)


if __name__ == "__main__":
    result = unittest.main(exit=False).result
    print("passed: stage selection and verdicts" if result.wasSuccessful() else "failed: stage selection and verdicts")
    sys.exit(not result.wasSuccessful())
