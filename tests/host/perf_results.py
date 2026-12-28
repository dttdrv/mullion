# contract: TESTING.md 10. a run measures the requested work, keeps each repetition and distinguishes elapsed
# time from GPU time. a rejected run stays in the report. cbv_descriptors once printed OK after failed writes.
import contextlib
import io
import json
import os
import sys
import tempfile
import unittest
from pathlib import Path
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "perf"))
import perf_probe as probe


def d12(ms=1):
    rows = [f"{kind} frames {n} mean {ms} median {ms} p95 {ms} max {ms} ms"
            for kind, n in (("cpu", 2), ("api", 2), ("work", 2), ("gpu", 60), ("gputs", 2))]
    return "\n".join(["extra init_ms=2", *rows, "first 3 ms", "D3D12_PERF_PROBE_OK draws"])


D11 = """gpu samples 2
scene draws
api median 0.1 p95 0.2 ms
frame median 1.0 p95 1.5 ms
gpu median 0.4 p95 0.7 ms
first 3 ms
D3D11_PERF_PROBE_OK draws"""


class Performance(unittest.TestCase):
    def setUp(self):
        stack = contextlib.ExitStack()
        self.addCleanup(stack.close)
        self.root = Path(stack.enter_context(tempfile.TemporaryDirectory()))
        self.exe = self.root / "probe.py"
        self.report = self.root / "run.json"
        self.stdout = stack.enter_context(contextlib.redirect_stdout(io.StringIO()))
        stack.enter_context(contextlib.redirect_stderr(self.stdout))
        stack.enter_context(patch.dict(os.environ, {}, clear=True))
        stack.enter_context(patch.object(probe.tests, "PEAKS", self.root / "peaks"))
        stack.enter_context(patch.object(probe.tests, "pressure", return_value=1))
        stack.enter_context(patch.object(probe, "probe_machine", return_value="aarch64"))

    def command(self, *args):
        probe.tests.digest.cache_clear()
        runtime = ([self.root], Path(sys.executable), {"WINEPREFIX": str(self.root)})
        with patch.object(probe.tests, "session", return_value=contextlib.nullcontext(runtime)), \
                patch.object(sys, "argv", ["perf_probe.py", *map(str, args)]):
            try:
                return probe.main() or 0
            except SystemExit as exc:
                return exc.code

    def measure(self, *runs, menu="draws              [dxil] draw a quad", prepare=False, keep="median"):
        # the same process boundary as the probe, including separate stderr
        self.exe.with_suffix(".json").write_text(json.dumps(runs))
        self.exe.write_text(f"""import json
import sys
from pathlib import Path
if sys.argv[1] == "list":
    print({menu!r})
elif sys.argv[1] == "prepare":
    print("D3D12_PERF_PROBE_OK draws")
    sys.exit(1)
else:
    counter = Path(__file__).with_suffix('.count')
    index = int(counter.read_text()) if counter.exists() else 0
    counter.write_text(str(index + 1))
    out, err, status = json.loads(Path(__file__).with_suffix('.json').read_text())[index]
    print(out)
    print(err, file=sys.stderr)
    sys.exit(status)
""")
        self.exe.with_suffix(".count").write_text("0")
        opts = ["--prepare-exe", self.exe] if prepare else []
        return self.command("run", "--build", self.root, "--wine", self.root, "--exe", self.exe, "--frames", 2,
                            "--warmup", 1, "--repeat", len(runs), "--out", self.report, "--keep", keep, *opts)

    def test_bad_launch(self):
        for out, err, status in (
                (d12(), "warn:  AddConstantBufferView: E_INVALIDARG (d3d12_descriptor_heap.cpp:283)", 0),
                (d12(), "Device error: command buffer failed", 0), (d12(), "", 4),
                (d12().replace("draws", "empty"), "", 0), (d12().replace("gputs frames 2", "gputs frames 1"), "", 0),
                (d12().replace("extra init_ms=2\n", ""), "", 0), ("extra value=nan\n" + d12(), "", 0),
                (d12() + "\ncompleted 0.1 ms", "", 0), (d12() + "\ncompleted nan ms", "", 0),
                (d12() + "\ncompleted 3 ms\ncompleted 4 ms", "", 0),
                (d12() + "\nD3D12_PERF_PROBE_OK draws", "", 0),
                (d12().replace("gpu frames 60", "gpu frames 59"), "", 0), (d12(0), "", 0),
                ("extra unsupported=1\n" + d12(), "", 0), ("D3D12_PERF_PROBE_OK draws", "", 0)):
            with self.subTest(out=out, err=err, status=status):
                self.assertNotEqual(self.measure((out, err, status), (d12(), "", 0)), 0)
                result = json.loads(self.report.read_text())["scenes"]["draws"]
                self.assertFalse(result["ok"])
                self.assertEqual([x["ok"] for x in result["runs"]], [False, True])
                self.assertIn(err, result["runs"][0]["error"])

    def test_setup(self):
        self.assertEqual(self.measure((d12(), "", 0)), 0)
        self.assertNotEqual(self.measure((d12(), "", 0), menu=""), 0)
        refused = json.loads(self.report.read_text())
        self.assertFalse(refused["scenes"])
        self.assertIn("no scenes", refused["error"])
        self.assertNotEqual(self.command("compare", self.report, self.report), 0)
        self.assertNotEqual(self.measure((d12(), "", 0), prepare=True), 0)
        self.assertNotEqual(self.measure((d12(), "", 0), menu="draws [grid] draw a quad"), 0)
        self.assertEqual(self.measure(("extra unsupported=1\nunsupported: sampler feedback", "", 77)), 77)
        self.assertNotEqual(self.measure(("unsupported: sampler feedback\n" + d12(), "", 0)), 0)

    def test_timeout_after_marker(self):
        def ended(command, env, timeout, log, cwd, *, peak_key):
            log.write_text(d12())
            return None, timeout

        with patch.object(probe.tests, "finish", ended):
            result, _ = probe.launch(["probe"], {}, 1)
        self.assertFalse(result["ok"])
        self.assertIn("timeout", result["error"])

    def test_d9(self):
        menu = "D3D9\ndraws: edit a vertex buffer"
        rows = D11.replace("D3D11", "D3D9") + "\ncompleted 3 ms\nchecked 8192 pixels, 4096 per frame"
        self.assertEqual(self.measure((rows, "", 0), menu=menu), 0)
        before = self.root / "d9.json"
        before.write_bytes(self.report.read_bytes())
        self.assertEqual(self.measure((rows.replace("completed 3", "completed 5"), "", 0), menu=menu), 0)
        self.assertEqual(self.command("compare", before, self.report, "--max-regression", "5"), 1)
        data = json.loads(before.read_text())
        run = data["scenes"]["draws"]["runs"][0]
        self.assertEqual(run["checked_pixels"], 8192)
        for invalid in ("D3D11", "unknown", None):
            before.write_text(json.dumps({**data, "api": invalid}))
            self.assertNotEqual(self.command("compare", before, before), 0)
        run["checked_pixels"] -= 1
        before.write_text(json.dumps(data))
        self.assertNotEqual(self.command("compare", before, before), 0)
        for bad in (rows.replace("8192", "8191"), rows.replace("8192", "0").replace("4096", "0"),
                    rows.replace("samples 2", "samples 1"), rows.replace("completed 3 ms", ""), D11):
            with self.subTest(bad=bad):
                self.assertNotEqual(self.measure((bad, "", 0), menu=menu), 0)

    def test_d11(self):
        menu = "draws: 10,000 draws"
        self.assertEqual(self.measure((D11, "", 0), menu=menu), 0)
        scene = json.loads(self.report.read_text())["scenes"]["draws"]
        self.assertEqual((scene["frame_median"], scene["gpu_median"]), (1, 0.4))
        self.assertNotEqual(self.measure((D11.replace("samples 2", "samples 1"), "", 0), menu=menu), 0)

    def test_interrupted_report(self):
        self.assertEqual(self.measure((d12(), "", 0)), 0)
        with patch.object(probe, "cmd_run", side_effect=KeyboardInterrupt), self.assertRaises(KeyboardInterrupt):
            self.measure((d12(), "", 0))
        self.assertNotEqual(self.command("compare", self.report, self.report), 0)

    def test_refused_replaces_previous_report(self):
        for rows, menu in ((D11, "draws: quads"), (d12(), "draws  quads")):
            with self.subTest(menu=menu):
                probe.tests.PEAKS.write_text("{}")
                self.assertEqual(self.measure((rows, "", 0), menu=menu), 0)
                key, = [k for k in json.loads(probe.tests.PEAKS.read_text()) if " draws " in k]
                probe.tests.PEAKS.write_text(json.dumps({key: 101}))
                with patch.object(probe.tests, "available", return_value=100):
                    self.assertEqual(self.measure((rows, "", 0), (rows, "", 0), menu=menu), 1)
                self.assertEqual(self.exe.with_suffix(".count").read_text(), "0")
                scene = json.loads(self.report.read_text())["scenes"]["draws"]
                self.assertFalse(scene["ok"])
                self.assertEqual(len(scene["runs"]), 2)
                for run in scene["runs"]:
                    self.assertIn("not started", run["error"])

    def test_draw_load_changes_the_peak(self):
        self.assertEqual(self.measure((d12().replace("draws", "mt_submit"), "", 0), menu="mt_submit  quads"), 0)
        with patch.object(probe.tests, "available", return_value=100):
            key, = [k for k in json.loads(probe.tests.PEAKS.read_text()) if " mt_submit " in k]
            probe.tests.PEAKS.write_text(json.dumps({key: 101}))
            for setting in ("PROBE_MT_DRAWS=256", "PROBE_TINY_SCISSOR=1"):
                self.exe.with_suffix(".count").write_text("0")
                self.assertEqual(self.command("run", "--build", self.root, "--wine", self.root, "--exe", self.exe,
                                              "--frames", 2, "--warmup", 1, "--out", self.report, "--env", setting), 0)

    def test_completed_work(self):
        for rows, menu in ((D11, "draws: quads"), (d12(), "draws  quads")):
            with self.subTest(menu=menu):
                before = self.root / "before.json"
                for elapsed, path in ((10, before), (13, self.report)):
                    self.assertEqual(self.measure((rows + f"\ncompleted {elapsed} ms", "", 0), menu=menu), 0)
                    result = json.loads(self.report.read_text())
                    self.assertEqual(result["scenes"]["draws"].get("completed_ms"), elapsed)
                    path.write_text(json.dumps(result))
                self.assertEqual(self.command("compare", before, self.report, "--max-regression", "10"), 1)
                self.assertIn("REGRESSION", self.stdout.getvalue())
                self.assertEqual(self.measure((rows, "", 0), menu=menu), 0)
                self.assertNotEqual(self.command("compare", before, self.report), 0)

    def test_comparison(self):
        before = self.root / "before.json"
        for scale, path in ((1, before), (2, self.report)):
            self.assertEqual(self.measure(*[(d12(n * scale), "warn:  pipeline replay: made 1 pipelines, 0 failed", 0)
                                            for n in (1, 3, 5, 2)]), 0)
            data = json.loads(self.report.read_text())
            result = data["scenes"]["draws"]
            self.assertEqual(result["cpu_median"], 2.5 * scale)
            self.assertEqual([x["gpu_median"] for x in result["runs"]], [scale, 3 * scale, 5 * scale, 2 * scale])
            path.write_text(json.dumps(data))
        self.assertEqual(self.command("compare", before, self.report), 0)
        self.assertEqual(self.command("compare", before, self.report, "--max-regression", "10"), 1)
        self.assertIn("REGRESSION", self.stdout.getvalue())
        self.assertEqual(self.command("compare", before, before, "--max-regression", "0"), 0)
        self.assertEqual(self.command("compare", before, self.report, self.report, before, "--max-regression", "0"), 0)
        for changed in ({"exe_sha256": "other"}, {"env": {"MTL_DEBUG_LAYER": "1"}},
                        {"env": {"MULLION_D3D12_METAL4": "0"}}, {"env": {"MULLION_SHADER_CACHE": "1"}}):
            self.report.write_text(json.dumps({**data, **changed}))
            self.assertNotEqual(self.command("compare", before, self.report, "--max-regression", "1000"), 0)
        for changed in ({"frames": 3}, {"scenes": {}}, {"scenes": {"draws": {"ok": False}}},
                        {"repeat": 3}, {"env": {"PROBE_TINY_SCISSOR": "1"}}):
            self.report.write_text(json.dumps({**data, **changed}))
            self.assertNotEqual(self.command("compare", before, self.report), 0)
        data["scenes"]["draws"]["runs"][1]["ok"] = False
        self.report.write_text(json.dumps(data))
        self.assertNotEqual(self.command("compare", before, self.report), 0)


if __name__ == "__main__":
    unittest.main()
