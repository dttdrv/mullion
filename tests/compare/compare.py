#!/usr/bin/env python3
"""runs tests/compare/compare.cpp's cases on Mullion, in a Wine, and on D3DMetal, natively through d3dmetal-native
(https://github.com/utmapp/d3dmetal-native), and sets their answers side by side: each step's HRESULT, the values a
case asked for, the bytes it read back (a difference located to the texel), and the time it took on the CPU and the
GPU, as Metal reports it through tests/compare/metal_spy.c (D3DMetal answers no timestamp query). neither side is the
reference: where a case can, it judges each texel it read back by the specification (tests/compare/judge.hpp and the
suite's own references), and that third voice sorts each difference:

- Mullion outside the specification, D3DMetal within it: a Mullion bug.
- both outside, the same bytes or not: a shared bug, or a reference that is wrong.
- D3DMetal outside, Mullion within: D3DMetal's; reported, not failed.
- both within it, different bytes: the specification allows both; reported, not failed.
- open: nothing the specification says decides it, or the case has no reference: a lead, read before it is settled.

a difference read and found allowed is written in tests/compare/settled.json with the rule that allows it; the run
fails on any other Mullion bug, shared failure, open difference, failed step or value, and on a law that does not
hold on Mullion. capabilities (the caps cases, a format one side does not offer) are reported apart and never fail.
each case runs in a process of its own, so a crash loses that case alone and a process's telemetry is one case's.

D3DMetal is Apple's, from the Game Porting Toolkit, and is loaded as it ships: d3dmetal-native finds it through
D3DMETAL_FRAMEWORK_PATH (--d3dmetal). nothing here patches or copies it.
"""
import argparse
import fnmatch
import json
import os
import re
import subprocess
import sys
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent.parent))
import run  # noqa: E402

# how long one case may take, in either implementation
SECONDS = 300


def program(builds, name):
    for build in builds:
        path = build / "tests" / "compare" / name
        if path.exists():
            return path
    sys.exit(f"no tests/compare/{name} in the builds: configure one with -Denable_tests=true"
             + (" and -Dd3dmetal_native=<its source>" if not name.endswith(".exe") else ""))


def windows_path(path):
    return "Z:" + str(path).replace("/", "\\")


def cases(native, chosen):
    names = subprocess.run([native, "--list"], capture_output=True, text=True, check=True).stdout.split()
    return [name for name in names if not chosen or any(name.startswith(prefix) for prefix in chosen)]


def results(directory):
    path = directory / "results.jsonl"
    if not path.exists():
        return None
    lines = [line for line in path.read_text(errors="replace").splitlines() if line.startswith("{")]
    return json.loads(lines[-1]) if lines else None


def metal(path):
    """what tests/compare/metal_spy.c saw the case's processes commit: commits and command buffers by Metal version,
    the time the GPU spent on any of them (their spans merged), the errors Metal reported, and the most bytes the
    device had allocated for the process when a commit's work ended; and what the process made (pipelines, libraries,
    buffers, textures, heaps) and how long pipelines and libraries took, counted from its start, so the most any of its
    lines says. a process other than the one that committed most (a Wine's own) is counted apart"""
    every = [json.loads(line) for line in path.read_text().splitlines()] if path.exists() else []
    # a commit's line, or the line a process leaves at exit with its counts alone
    lines = [line for line in every if line["metal"] != "exit"]
    if not lines:
        return {"metal.commits": 0}
    pids = sorted({line["pid"] for line in lines}, key=lambda pid: -sum(line["pid"] == pid for line in lines))
    own = [line for line in lines if line["pid"] == pids[0]]
    counted = [line for line in every if line["pid"] == pids[0]]
    made = {f"metal.{k}": max(line.get(k, 0) for line in counted) for k in {k for line in counted for k in line}
            if k.startswith("made_")}
    found = {"metal.commits": len(own), "metal.errors": sum(line["error"] for line in own),
             "metal.other_processes_commits": len(lines) - len(own)}
    for version in sorted({line["metal"] for line in own}):
        found[f"metal.{version}.buffers"] = sum(line["buffers"] for line in own if line["metal"] == version)
    busy, end = 0.0, None
    for line in sorted(own, key=lambda line: line["gpu_start"]):
        start = line["gpu_start"] if end is None else max(line["gpu_start"], end)
        if line["gpu_end"] > start:
            busy += line["gpu_end"] - start
        end = line["gpu_end"] if end is None else max(end, line["gpu_end"])
    found["metal.gpu_busy_ns"] = round(busy * 1e9)
    found["metal.allocated_most_bytes"] = max(line.get("allocated", 0) for line in own)
    found["metal.encoders"] = sum(line.get("encoders", 0) for line in own)
    found.update(made)
    return found


def timing(report):
    """each timed kind's cost of one operation on each side: two cases of a kind (d3d12.time.<kind>.<n>) differ only in
    n, so the difference of a time over the difference of n takes out what they share. lines of text"""
    kinds = {}
    for case, entry in report.items():
        if case.startswith("d3d12.time."):
            kinds.setdefault(case.rsplit(".", 1)[0], []).append(entry)
    lines = []
    for kind, entries in sorted(kinds.items()):
        if len(entries) != 2:
            continue
        cells = []
        for side_name in ("mullion", "d3dmetal"):
            small, large = sorted((e[side_name] for e in entries), key=lambda r: r.get("time.n", 0))
            dn = large.get("time.n", 0) - small.get("time.n", 0)
            if not dn:
                cells.append(f"{side_name}: no times")
                continue
            per = {key: (large.get(key, 0) - small.get(key, 0)) / dn
                   for key in ("time.record_ns", "time.execute_ns", "metal.gpu_busy_ns")}
            # the GPU's time is the process's, over every timed list (the warm-up list is the same in both)
            per["metal.gpu_busy_ns"] /= large.get("time.runs", 1)
            cells.append(f"{side_name}: record {per['time.record_ns']:.0f} ns, execute {per['time.execute_ns']:.0f} ns, "
                         f"GPU {per['metal.gpu_busy_ns']:.0f} ns")
        lines.append(f"{kind[len('d3d12.time.'):]} (per operation): " + "; ".join(cells))
    return lines


def side(name, command, env, directory, case, spy):
    """one case in one implementation: its line, or what the process left when it gave none, with what metal_spy saw"""
    directory.mkdir(parents=True, exist_ok=True)
    for stale in ("results.jsonl", "metal.jsonl"):
        (directory / stale).unlink(missing_ok=True)
    log = directory / "log.txt"
    env = dict(env, DYLD_INSERT_LIBRARIES=str(spy), COMPARE_METAL_LOG=str(directory / "metal.jsonl"))
    status, _ = run.finish(command, env, SECONDS, log)
    record = results(directory)
    if record is None:
        lines = [line for line in log.read_text(errors="replace").splitlines() if line.strip()]
        record = {"case": case, "ok": False,
                  "no_result": f"{'timed out' if status is None else f'exit status {status}'}: {lines[-1] if lines else 'no output'}"}
    record["exit"] = status
    record.update(metal(directory / "metal.jsonl"))
    print(f"  {name:9} {'ok' if record['ok'] else 'FAILED':6} {record.get('cpu_ns', 0) / 1e6:9.1f} ms CPU"
          + f"  {record.get('metal.gpu_busy_ns', 0) / 1e6:8.3f} ms GPU in {record['metal.commits']} Metal commits"
          + f", {record.get('metal.encoders', 0)} encoders, {record.get('metal.allocated_most_bytes', 0) / 2**20:.1f} MiB"
          + "".join(f"  {k} {v / 1e6:.3f} ms" for k, v in record.items() if k.startswith("gpu_ns.") and v is not None)
          + (f"  {record['no_result']}" if "no_result" in record else ""), flush=True)
    return record


# names for the numbers the cases report: DXGI formats and Direct3D's feature queries, from the headers the build
# compiled with, and each feature's struct fields in order (every field of the structs queried is 4 bytes)
def names(builds):
    text = subprocess.run(run.compiler(builds) + ["-E", "-x", "c++", "-"], capture_output=True, text=True,
                          input="#include <d3d11_4.h>\n#include <d3d12.h>\n").stdout
    formats = {int(v, 0): n for n, v in re.findall(r"\b(DXGI_FORMAT_\w+) = (0x[0-9a-fA-F]+|\d+)", text)}
    features = {}
    for api in ("D3D11", "D3D12"):
        body = re.search(r"enum %s_FEATURE\s*\{(.*?)\}" % api, text, re.S)
        for feature, value in re.findall(r"%s_FEATURE_(\w+) = (\d+)" % api, body[1] if body else ""):
            struct = re.search(r"typedef struct %s_FEATURE_DATA_%s\s*\{(.*?)\}" % (api, feature), text, re.S)
            fields = re.findall(r"(\w+)\s*;", struct[1]) if struct else []
            features[api.lower(), int(value)] = (feature, fields)
    return formats, features


def label(case, key, formats, features):
    api = case.split(".")[0]
    match = re.match(r"feature\.(\d+)\.(w(\d+)|supported)$", key)
    if match and (api, int(match[1])) in features:
        feature, fields = features[api, int(match[1])]
        field = match[2] if match[3] is None else (fields[int(match[3])] if int(match[3]) < len(fields) else match[2])
        return f"{feature}.{field}"
    match = re.match(r"format\.(\d+)\.(\w+)$", key)
    if match:
        return f"{formats.get(int(match[1]), match[1])}.{match[2]}"
    # a view's format in a read-back buffer's name: rtv28 is DXGI_FORMAT_R8G8B8A8_UNORM's
    return re.sub(r"\b(rtv|dsv|uav)(\d+)", lambda m: f"{m[1]}.{formats.get(int(m[2]), m[2])}", key)


def where_names(record, name):
    """a texel's location by the names the case gives its columns and rows, or by (x, y)"""
    columns, rows = record.get(f"columns.{name}"), record.get(f"rows.{name}")

    def where(x, y):
        if columns and rows and x < len(columns) and y < len(rows):
            return f"{columns[x]} of {rows[y]}" if rows[y] else f"{columns[x]}"
        return f"({x},{y})"
    return where


OUTSIDE, OPEN = 1, 2
# the classes of a texel that differs, or that both sides read back alike outside the specification
CLASSES = {(1, 0): "Mullion outside the specification", (0, 1): "D3DMetal outside the specification",
           (0, 0): "both within the specification, different bytes", (1, 1): "both outside the specification"}
# classes that pass: D3DMetal's own deviations, and what the specification allows either way
PASSING = {"D3DMetal outside the specification", "both within the specification, different bytes", "capability"}


def texels(case, key, blob, ours, theirs, mine, theirs_record):
    """each texel of a read-back buffer that differs, or that both sides got wrong alike, by class: {class: [where:
    bytes vs bytes]}. a texel without a verdict on either side is open"""
    name = key[5:]
    a = (ours / f"{case}.{name}.bin").read_bytes()
    b = (theirs / f"{case}.{name}.bin").read_bytes()
    spec = [(directory / f"{case}.{name}.spec") for directory in (ours, theirs)]
    va, vb = [path.read_bytes() if path.exists() else None for path in spec]
    size, row = blob["texel"], blob["row_bytes"]
    where = where_names(mine, name)
    # a 32-bit word (DXGI_FORMAT_R32_TYPELESS to R32_SINT) reads as a number; a texel of several channels as its bytes
    order = -1 if 39 <= blob["format"] <= 43 else 1
    found = {}
    for t, i in enumerate(range(0, min(len(a), len(b)), size)):
        x, y = i % row // size, i // row
        p, q = a[i:i + size], b[i:i + size]
        u = va[t] if va and t < len(va) else OPEN
        v = vb[t] if vb and t < len(vb) else OPEN
        if p == q and not (u == OUTSIDE and v == OUTSIDE):
            continue
        kind = "open" if OPEN in (u, v) else CLASSES[u, v]
        found.setdefault(kind, []).append(f"{where(x, y)}: {p[::order].hex()} vs {q[::order].hex()}")
    return found


def settled_by(rules, case, key, kind, line):
    """the rule of tests/compare/settled.json that settles a difference, if one does"""
    for rule in rules:
        if (fnmatch.fnmatch(case, rule["case"]) and fnmatch.fnmatch(key, rule.get("key", "*"))
                and rule["class"] == kind and re.search(rule.get("where", ""), line)):
            return rule
    return None


def differences(case, mine, theirs, directories, formats, features):
    """what differs between two records of a case, by class: {class: [line]}; timing is not a difference"""
    found = {}
    capability = case.endswith(".caps")
    for key in sorted(set(mine) | set(theirs)):
        if key in ("case", "cpu_ns", "ok", "exit") or key.startswith(
                ("gpu_ns.", "gpu_ticks.", "metal.", "law.", "columns.", "rows.", "shader.", "time.")):
            continue
        a, b = mine.get(key), theirs.get(key)
        named = label(case, key, formats, features)
        if key.startswith("blob.") and a and b and a["size"] == b["size"] and (a != b or a.get("outside")):
            for kind, lines in texels(case, key, a, *directories, mine, theirs).items():
                found.setdefault(kind, []).extend(f"{named}: {line}" for line in lines)
            continue
        if a == b:
            continue
        # what an implementation offers: its caps, its clock, and a format one side does not offer for what the case
        # does, whose bytes and footprint only the other has
        subject = key.split(".")[1 if key.startswith("blob.") else 0]
        if (capability or key.startswith("supported.") or key == "timestamp_frequency"
                or False in (mine.get("supported." + subject), theirs.get("supported." + subject))):
            kind = "capability"
        elif key.startswith("hr."):
            kind = "hr"
        else:
            kind = "value"
        found.setdefault(kind, []).append(f"{named}: {a} vs {b}")
    # a law needs no other implementation: one that fails is reported, whatever the other side did
    for name, record in (("Mullion", mine), ("D3DMetal", theirs)):
        for key, held in record.items():
            if key.startswith("law.") and not held:
                found.setdefault(f"law on {name}", []).append(f"{key[4:]} does not hold")
    if not mine.get("ok", False) and "no_result" in mine:
        found.setdefault("Mullion gave no result", []).append(mine["no_result"])
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    run.arguments(parser)
    parser.add_argument("--d3dmetal-native", required=True, type=Path,
                        help="a d3dmetal-native build directory, with libd3dmetal-native.dylib")
    parser.add_argument("--d3dmetal", type=Path, default=os.environ.get("D3DMETAL_FRAMEWORK_PATH"),
                        help="Apple's D3DMetal.framework (default: $D3DMETAL_FRAMEWORK_PATH)")
    parser.add_argument("--out", required=True, type=Path, help="where each side's answers and read-back bytes go")
    parser.add_argument("--settled", type=Path, default=Path(__file__).resolve().parent / "settled.json",
                        help="differences read and allowed, each with the rule that allows it")
    parser.add_argument("--mullion-only", action="store_true",
                        help="run Mullion's side alone and judge nothing: what tests/compare/faults.py compares")
    parser.add_argument("cases", nargs="*", help="case name prefixes (default: all)")
    args = parser.parse_args()
    if not args.d3dmetal:
        sys.exit("--d3dmetal or D3DMETAL_FRAMEWORK_PATH must name D3DMetal.framework")
    builds = [build.resolve() for build in args.build]
    native, windows = program(builds, "compare-native"), program(builds, "compare.exe")
    spy = program(builds, "libmetal_spy.dylib")
    library = (args.d3dmetal_native / "libd3dmetal-native.dylib").resolve()
    out = args.out.resolve()
    formats, features = names(builds)
    rules = json.loads(args.settled.read_text())
    for rule in rules:
        if not rule.get("why"):
            sys.exit(f"{args.settled}: a settled difference names no reason: {rule}")
    report = {}
    failing = 0
    with run.session(args) as (builds, binary, base):
        if binary is None:
            sys.exit("the Wine does not run here")
        # the cases' shaders, compiled once by Microsoft's compilers in the Wine (--compilers gives them to the
        # prefix), and read by both sides
        shaders = out / "shaders"
        shaders.mkdir(parents=True, exist_ok=True)
        status, _ = run.finish([binary, windows, "--compile", windows_path(shaders)], base, SECONDS, out / "compile.txt")
        if status != 0:
            sys.exit(f"the shaders did not compile (exit status {status}): {out / 'compile.txt'}")
        apple = dict(os.environ, D3DMETAL_FRAMEWORK_PATH=str(args.d3dmetal.resolve()), DMN_LOG=os.environ.get("DMN_LOG", "warn"))
        for case in cases(native, args.cases):
            print(case, flush=True)
            mullion_dir, apple_dir = out / "mullion" / case, out / "d3dmetal" / case
            mine = side("Mullion", [binary, windows, "--out", windows_path(mullion_dir), "--shaders", windows_path(shaders),
                                    case], base, mullion_dir, case, spy)
            if args.mullion_only:
                report[case] = {"mullion": mine}
                continue
            theirs = side("D3DMetal", [native, "--backend", library, "--out", apple_dir, "--shaders", shaders, case], apple,
                          apple_dir, case, spy)
            found = differences(case, mine, theirs, (mullion_dir, apple_dir), formats, features)
            verdicts = {}
            for kind, lines in found.items():
                open_lines, settled = [], {}
                for line in lines:
                    rule = settled_by(rules, case, line.split(":", 1)[0], kind, line)
                    if rule:
                        settled[rule["why"]] = settled.get(rule["why"], 0) + 1
                    else:
                        open_lines.append(line)
                fails = kind not in PASSING and kind != "law on D3DMetal" and bool(open_lines)
                failing += len(open_lines) if fails else 0
                verdicts[kind] = {"lines": open_lines, "settled": settled, "fails": fails}
                print(f"  {kind}: {len(lines)}" + (f", {len(lines) - len(open_lines)} settled" if settled else "")
                      + (" FAILS" if fails else "")
                      + "".join(f"\n    {line}" for line in open_lines[:12])
                      + (f"\n    ... {len(open_lines) - 12} more" if len(open_lines) > 12 else "")
                      + "".join(f"\n    settled ({n}): {why}" for why, n in settled.items()), flush=True)
            if not found:
                print("  same answers", flush=True)
            report[case] = {"mullion": mine, "d3dmetal": theirs, "differences": verdicts}
    (out / "report.json").write_text(json.dumps(report, indent=1))
    for line in timing(report):
        print(line)
    if args.mullion_only:
        return 0
    differing = [case for case, entry in report.items() if entry["differences"]]
    print(f"\n{len(report)} cases, {len(report) - len(differing)} with the same answers, {len(differing)} differ"
          + (": " + ", ".join(differing) if differing else "") + f"; {failing} differences fail; report in {out / 'report.json'}")
    return 1 if failing else 0


if __name__ == "__main__":
    sys.exit(main())
