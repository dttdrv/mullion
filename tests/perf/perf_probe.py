#!/usr/bin/env python3
"""Run the Direct3D performance probes under the same Wine installation lock as tests/run.py.

  tests/perf/perf_probe.py run --build BUILD --wine WINE [--prefix PREFIX] [--exe PROBE.exe]
                                [--scenes draws,...] [--frames N] [--warmup N] [--repeat N]
                                [--label NAME] [--out FILE.json]
  tests/perf/perf_probe.py compare BEFORE.json AFTER.json [BEFORE2.json AFTER2.json ...] [--max-regression PERCENT]

The default executable is d3d12_perf_probe.exe. Pass d3d9_perf_probe.exe or d3d11_perf_probe.exe to select that API.
For an emulated x86_64 probe missing dxcompiler.dll use --prepare-exe with a native D3D12 probe to
populate its DXIL cache. The probes need Microsoft's d3dcompiler_47.dll to compile DXBC.

Every launch stays in the report. The summary gives each metric's median across launches, except
with --keep best, which displays the launch with the shortest median frame interval. A failed
launch invalidates the scene. The comparison always uses all launches. See docs/TESTING.md 10.
"""
import argparse
import json
import math
import re
import statistics
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import run as tests

# the variables a run is recorded with
RECORDED = ("MULLION_", "DXMT_", "MTL_", "WINE", "PROBE_", "NSZombie")
DRAW_SETTINGS = ("PROBE_TINY_SCISSOR", "PROBE_MT_DRAWS")


def probe_machine(exe, build):
    """the probe's machine: its build's host (an ARM64EC PE names x86_64 in its header), or, for one from elsewhere,
    its header's"""
    machines = build / "meson-info" / "intro-machines.json"
    if exe.is_relative_to(build) and machines.exists():
        return json.loads(machines.read_text())["host"]["cpu_family"]
    return tests.machine(exe)


def windows_path(path):
    return "Z:" + str(Path(path).resolve()).replace("/", "\\")


# a diagnostic can follow the marker on stderr. pipeline replay also reports its successes as warnings.
FAILURE = re.compile(r"^(?:err(?:or)?|failed|fatal|wrong):|:err:|\b(?:E_|DXGI_ERROR_|D3DERR_)[A-Z0-9_]+\b|"
                     r"\b[1-9]\d* failed\b|out of memory|GPU execution failed|Shader Validation Error", re.IGNORECASE)


def launch(command, env, timeout, *, peak_key=None):
    with tempfile.TemporaryDirectory() as directory:
        log = Path(directory) / "probe.log"
        try:
            status, elapsed = tests.finish(command, env, timeout, log, cwd=directory, peak_key=peak_key)
        except tests.NotStarted as error:
            return {"ok": False, "status": None, "error": str(error)}, ""
        result = {"status": status, "wall_s": round(elapsed, 4)}
        lines = []
        # stop on the first failure. a bad descriptor can print the same diagnostic hundreds of thousands of times.
        with log.open(errors="replace") as stream:
            for raw in stream:
                line = raw.rstrip()
                if FAILURE.search(line) or tests.faults([line]):
                    result["error"] = line
                    break
                lines.append(line)
    text = "\n".join(lines)
    if status is None:
        result["error"] = f"timeout after {elapsed:.1f} s"
    elif "error" not in result and (reason := re.search(r"^unsupported: (.+)$", text, re.MULTILINE)):
        result["error"] = reason[0]
        result["unsupported"] = status == tests.RESULTS["skipped"]
    elif status and "error" not in result:
        result["error"] = f"probe exited with status {status}"
    if "error" in result:
        result.update(ok=False, log_tail=text[-1000:])
    return result, text


def list_scenes(wine, exe, env, timeout):
    result, text = launch([wine, exe, "list"], env, timeout)
    if "error" in result:
        sys.exit(f"listing scenes: {result['error']}")
    # D3D9 and 11 print "name: description", D3D12 pads the name and tags scenes needing DXIL.
    lines = text.partition("\n\n")[0].splitlines()
    immediate = "D3D9" if "D3D9" in lines else "D3D11"
    menu = {}
    for line in lines:
        m = re.fullmatch(r"([a-z0-9_]+)(:?) +(\[dxil\] )?(\[grid\] )?(.+)", line)
        if not m or m[1] in ("info", "trace", "debug", "warn", "fixme", "offscreen"):
            continue
        if m[1] in menu:
            sys.exit(f"duplicate scene {m[1]}")
        menu[m[1]] = (immediate if m[2] else "D3D12", bool(m[3]), bool(m[4]))
    if not menu:
        sys.exit("probe listed no scenes")
    if len({api for api, _, _ in menu.values()}) != 1:
        sys.exit("mixed APIs in probe scene list")
    return menu


def parse(text, api, scene, frames):
    def one(pattern, name):
        matches = re.findall("^" + pattern + "$", text, re.MULTILINE)
        if len(matches) != 1:
            raise ValueError(f"expected one {name} for {scene}, found {len(matches)}")
        return matches[0]

    values = {}
    if api != "D3D12":
        if one(r"scene (\w+)", "scene") != scene:
            raise ValueError(f"expected scene {scene}")
        values["gpu_frames"] = int(one(r"gpu samples (\d+)", "GPU count"))
        if api == "D3D9":
            pixels = one(r"checked (\d+) pixels, (\d+) per frame", "pixel count")
            values["checked_pixels"], values["frame_pixels"] = map(int, pixels)
        for kind in ("frame", "api", "gpu"):
            median, p95 = one(kind + r" median ([\d.]+) p95 ([\d.]+) ms", kind)
            values[kind + "_median"], values[kind + "_p95"] = float(median), float(p95)
    else:
        for kind in ("cpu", "api", "work", "gpu", "gputs"):
            row = one(kind + r" frames (\d+) mean ([\d.]+) median ([\d.]+) p95 ([\d.]+) max ([\d.]+) ms", kind)
            values[kind + "_frames"] = int(row[0])
            for name, value in zip(("mean", "median", "p95", "max"), row[1:]):
                values[f"{kind}_{name}"] = float(value)
        for key, value in re.findall(r"^extra (\w+)=(.*)$", text, re.MULTILINE):
            if key in values or key in ("unsupported", "ok", "status", "wall_s", "error", "runs", "first_ms", "completed_ms"):
                raise ValueError(f"unexpected extra {key}")
            values[key] = float(value)
    values["first_ms"] = float(one(r"first ([\d.]+) ms", "first frame"))
    if re.search(r"^completed\b", text, re.MULTILINE):
        values["completed_ms"] = float(one(r"completed ([\d.]+) ms", "completed work"))
    check_metrics(values, api, frames)
    return values


def check_metrics(values, api, frames):
    if api not in ("D3D9", "D3D11", "D3D12") or ("frame_pixels" in values and api != "D3D9"):
        raise ValueError("invalid probe API")
    if api == "D3D12" and values.get("init_ms", -1) < 0:
        raise ValueError("missing or invalid initialization time")
    if api == "D3D9":
        pixels = values.get("frame_pixels")
        if type(pixels) is not int or pixels <= 0 or values.get("checked_pixels") != frames * pixels:
            raise ValueError("incomplete pixel checks")
        if "completed_ms" not in values:
            raise ValueError("missing completed work")
    kinds = ("cpu", "api", "work", "gpu", "gputs") if api == "D3D12" else ("frame", "api", "gpu")
    for kind in kinds:
        if api == "D3D12" or kind == "gpu":
            # D3D12's serialized submit-to-fence pass is 60 frames after the timed run.
            expected = 60 if api == "D3D12" and kind == "gpu" else frames
            count = values.get(kind + "_frames")
            if count != expected:
                raise ValueError(f"{kind}: {count} samples, expected {expected}")
        median, p95 = values.get(kind + "_median"), values.get(kind + "_p95")
        if median is None or p95 is None or not 0 <= median <= p95 or (kind != "api" and median == 0):
            raise ValueError(f"invalid {kind} timing")
        if api == "D3D12" and (values.get(kind + "_max", -1) < p95 or
                               not 0 <= values.get(kind + "_mean", -1) <= values[kind + "_max"]):
            raise ValueError(f"invalid {kind} mean or maximum")
    if values.get("first_ms", 0) <= 0 or any(not math.isfinite(v) for v in values.values() if isinstance(v, float)):
        raise ValueError("invalid probe timing")
    if "completed_ms" in values:
        # elapsed time includes the last queue wait. intervals are reported to three decimal places.
        minimum = (max(values["cpu_max"], (values["cpu_mean"] - 0.0005) * frames - 0.0005)
                   if api == "D3D12" else values["frame_p95"])
        if values["completed_ms"] < minimum:
            raise ValueError("completed work shorter than measured frames")


def measure(wine, exe, scene, spec, args, env):
    api, dxil, grid = spec
    # a cold pipeline scene needs a different source on every launch, including repeats
    salt = time.time_ns() & 0xffffffff if api == "D3D12" else None
    inputs = [scene, str(args.frames), str(args.warmup)]

    def invoke(program, *prefix):
        command = [wine, program, *prefix, *inputs]
        # repeats change the shader salt, not the memory budget of this workload
        key = tests.measured([*command, api], env)
        if salt is not None:
            key += "".join(f" {k}={env[k]}" for k in DRAW_SETTINGS if k in env)
            command.append(str(salt))
        result, text = launch(command, env, args.timeout, peak_key=key)
        if "error" not in result and re.findall(r"^D3D\d+_PERF_PROBE_OK .*$", text, re.MULTILINE) != [f"{api}_PERF_PROBE_OK {scene}"]:
            result.update(ok=False, error=f"missing or incorrect success marker for {scene}", log_tail=text[-1000:])
        return result, text

    if dxil and args.prepare_exe:
        result, _ = invoke(args.prepare_exe.resolve(), "prepare")
        if "error" in result:
            result["error"] = "DXIL preparation: " + result["error"]
            return result
    result, text = invoke(exe)
    if "error" in result:
        return result
    try:
        values = parse(text, api, scene, args.frames)
        if grid:
            checked = values.get("checked_pixels")
            if checked is None or not checked.is_integer() or checked < 0 or (not checked and "PROBE_TINY_SCISSOR" not in env):
                raise ValueError(f"{scene}: missing pixel checks")
    except ValueError as error:
        return dict(result, ok=False, error=str(error), log_tail=text[-1000:])
    return dict(result, ok=True, **values)


def summary(runs, kind, keep):
    failed = next((r for r in runs if not r["ok"]), None)
    if failed:
        return dict(failed, runs=runs)
    if any(r.keys() != runs[0].keys() or r.get("checked_pixels") != runs[0].get("checked_pixels") for r in runs):
        return {"ok": False, "error": "different metrics or pixel counts across launches", "runs": runs}
    frame = kind + "_median"
    if keep == "best":
        chosen = min(runs, key=lambda r: r[frame])
    else:
        chosen = {k: statistics.median(r[k] for r in runs) for k in runs[0] if k not in ("ok", "status")}
    return dict(chosen, ok=True, runs=runs, repeat_cpu_medians=sorted(r[frame] for r in runs))


def cmd_run(args, builds, wine, env):
    exe = args.exe.resolve() if args.exe else builds[0] / "tests" / "perf" / "d3d12_perf_probe.exe"
    if not wine:
        sys.exit("Wine unavailable for this probe")
    for path in (exe, args.prepare_exe):
        if path and not path.is_file():
            sys.exit(f"{path}: no probe (enable tests and the requested API in the build)")
    for kv in args.env or []:
        k, sep, v = kv.partition("=")
        if not sep or not k or k == "WINEPREFIX":
            sys.exit("expected NAME=VALUE (select the Wine prefix with --prefix)")
        env[k] = v
    if env.get("MULLION_LOG_LEVEL") in ("error", "none"):
        sys.exit("benchmarking requires warnings in the log")
    cache = builds[0] / "perf" / "dxilcache"
    cache.mkdir(parents=True, exist_ok=True)
    env.setdefault("PROBE_DXIL_CACHE", windows_path(cache))
    machine = probe_machine(exe, builds[0])
    print(f"probe {exe} ({machine}), Wine {wine}, prefix {env['WINEPREFIX']}", flush=True)
    menu = list_scenes(wine, exe, env, args.timeout)
    scenes = args.scenes.split(",") if args.scenes is not None else list(menu)
    if len(set(scenes)) != len(scenes):
        sys.exit("duplicate scene requested")
    for scene in scenes:
        if scene not in menu:
            sys.exit(f"no such scene {scene!r}")
    data = {"label": args.label, "api": menu[scenes[0]][0], "exe": str(exe), "exe_sha256": tests.digest(exe),
            "machine": machine, "wine": str(wine),
            "builds": [str(b) for b in builds], "frames": args.frames, "warmup": args.warmup, "repeat": args.repeat,
            "keep": args.keep, "env": {k: env[k] for k in sorted(env) if k.startswith(RECORDED)},
            "time": time.strftime("%Y-%m-%d %H:%M:%S"), "scenes": {}}
    failed = unsupported = 0
    for scene in scenes:
        api = menu[scene][0]
        runs = [measure(wine, exe, scene, menu[scene], args, env) for _ in range(args.repeat)]
        frame, device = ("cpu", "gputs") if api == "D3D12" else ("frame", "gpu")
        result = summary(runs, frame, args.keep)
        data["scenes"][scene] = result
        if result["ok"]:
            gpu = "main-list GPU" if api == "D3D12" else "GPU"
            elapsed = f"completed {result['completed_ms']:.3f} ms  " if "completed_ms" in result else ""
            print(f"{scene:22} frame {result[frame + '_median']:.3f} (p95 {result[frame + '_p95']:.3f}) "
                  f"API {result['api_median']:.3f} {gpu} {result[device + '_median']:.3f} ms  "
                  f"{elapsed}frame medians {result['repeat_cpu_medians']}", flush=True)
        elif all(r.get("unsupported") for r in runs):
            unsupported += 1
            print(f"{scene:22} UNSUPPORTED  {result['error']}", flush=True)
        else:
            failed += 1
            print(f"{scene:22} FAILED  {result['error']}\n{result.get('log_tail', '')}", flush=True)
    status = 1 if failed else tests.RESULTS["skipped"] if unsupported else 0
    return status, data


def series(report, scene):
    summary = report["scenes"][scene]
    if not summary.get("ok"):
        sys.exit(f"{scene}: failed measurement")
    if "repeat" not in report:
        # older files kept a single chosen launch and omitted API timing
        if not summary.get("cpu_median") or not summary.get("gpu_median"):
            sys.exit(f"{scene}: missing legacy result")
        return [summary]
    runs = summary.get("runs")
    if not runs or len(runs) != report["repeat"]:
        sys.exit(f"{scene}: missing launches")
    for row in runs:
        if not row.get("ok") or row.get("status") != 0:
            sys.exit(f"{scene}: failed launch")
        try:
            api = report.get("api", "D3D11" if "frame_median" in row else "D3D12")
            check_metrics(row, api, report["frames"])
        except (ValueError, TypeError) as error:
            sys.exit(f"{scene}: {error}")
    return runs


def cmd_compare(args):
    reports = [json.loads(p.read_text()) for p in args.files]
    for path, report in zip(args.files, reports):
        if "error" in report:
            sys.exit(f"{path}: {report['error']}")
    before, after = reports[:2]
    limit = args.max_regression
    if "repeat" not in before:
        if limit is not None:
            sys.exit("a regression limit requires individual launch results")
        print("legacy summaries only")
    for report in reports:
        if not report["scenes"] or report["scenes"].keys() != before["scenes"].keys():
            missing = report["scenes"].keys() ^ before["scenes"].keys()
            sys.exit("missing scenes: " + ", ".join(sorted(missing)))
        for field in ("machine", "frames", "warmup", "repeat"):
            if report.get(field) != before.get(field):
                sys.exit(f"different {field} in the reports")
        # these variables change what a scene records and draws
        for key in DRAW_SETTINGS:
            if report["env"].get(key) != before["env"].get(key):
                sys.exit(f"different {key} in the reports")
        if limit is not None:
            if not report.get("exe_sha256") or report["exe_sha256"] != before["exe_sha256"]:
                sys.exit("a regression limit needs one probe executable (use --exe)")
            if any(report["env"].get(k) == "1" for k in tests.VALIDATION) or report["env"].get("NSZombieEnabled"):
                sys.exit("a regression limit needs validation off")
            for key in report["env"].keys() | before["env"].keys():
                if key in tests.OUTPUTS or key in ("MULLION_BUILD", "PROBE_DXIL_CACHE", "WINEPREFIX"):
                    continue
                if report["env"].get(key) != before["env"].get(key):
                    sys.exit(f"different {key} in the reports")
    print(f"{'scene':22} {'value':25} {before['label'][:12]:>12} {after['label'][:12]:>12}   change  ranges")
    slower = False
    for scene in before["scenes"]:
        sides = [[row for report in reports[i::2] for row in series(report, scene)] for i in (0, 1)]
        first = sides[0][0]
        if any(row.keys() != first.keys() for group in sides for row in group):
            sys.exit(f"{scene}: different metrics")
        if any(row.get("checked_pixels") != first.get("checked_pixels") for group in sides for row in group):
            sys.exit(f"{scene}: different number of checked pixels")
        for key, value in first.items():
            if (type(value) not in (int, float) or key.endswith("_frames") or
                    key in ("status", "wall_s", "checked_pixels", "frame_pixels")):
                continue
            left, right = ([r[key] for r in group] for group in sides)
            x, y = statistics.median(left), statistics.median(right)
            change = f"{100 * (y - x) / x:+.1f}%" if x else "n/a"
            gated = key.endswith(("_median", "_p95")) or key == "completed_ms"
            exceeded = limit is not None and gated and y > x * (1 + limit / 100)
            slower |= exceeded
            print(f"{scene:22} {key:25} {x:12.4f} {y:12.4f} {change:>8}  "
                  f"{min(left):.4f}..{max(left):.4f}  {min(right):.4f}..{max(right):.4f}"
                  + ("  REGRESSION" if exceeded else ""))
    return int(slower)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = parser.add_subparsers(dest="cmd", required=True)
    run = sub.add_parser("run")
    tests.arguments(run)
    run.set_defaults(benchmark=True)
    run.add_argument("--exe", type=Path, help="the probe to run (default: the first build's)")
    run.add_argument("--prepare-exe", type=Path, help="a probe that can load dxcompiler.dll, which fills the DXIL cache first")
    run.add_argument("--label", default="baseline")
    run.add_argument("--frames", type=int, default=200)
    run.add_argument("--warmup", type=int, default=30)
    run.add_argument("--repeat", type=int, default=1)
    run.add_argument("--keep", choices=("best", "median"), default="median",
                     help="summary of the launches: per-metric medians (default) or the fastest frame median")
    run.add_argument("--timeout", type=int, default=240)
    run.add_argument("--scenes")
    run.add_argument("--env", action="append", help="K=V for the probe's environment (may repeat)")
    run.add_argument("--out", type=Path)
    cmp = sub.add_parser("compare")
    cmp.add_argument("files", nargs="+", type=Path, help="BEFORE AFTER pairs in the same order")
    cmp.add_argument("--max-regression", type=float, help="limit the percent increase in median, p95 or completed time")
    args = parser.parse_args()
    if args.cmd == "run":
        if min(args.frames, args.repeat, args.timeout) < 1 or args.warmup < 0:
            run.error("positive frames, repeat and timeout required, warmup cannot be negative")
        out = args.out or args.build[0].resolve() / "perf" / f"{args.label}.json"
        out.parent.mkdir(parents=True, exist_ok=True)
        # a killed process must never leave the last measurement looking current
        out.write_text(json.dumps({"label": args.label, "scenes": {}, "error": "measurement incomplete"}) + "\n")
        try:
            with tests.session(args) as runtime:
                status, data = cmd_run(args, *runtime)
        except (SystemExit, OSError) as error:
            status = str(error) or "probe setup failed"
            data = {"label": args.label, "scenes": {}, "error": status}
        out.write_text(json.dumps(data, indent=1, allow_nan=False) + "\n")
        print("wrote", out)
        return status
    if len(args.files) % 2:
        cmp.error("expected BEFORE AFTER pairs")
    if args.max_regression is not None and (not math.isfinite(args.max_regression) or args.max_regression < 0):
        cmp.error("the regression limit must be finite and non-negative")
    return cmd_compare(args)


if __name__ == "__main__":
    sys.exit(main())
