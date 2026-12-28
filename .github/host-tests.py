#!/usr/bin/env python3
"""Builds and runs Meson's host suite alone, without building the GPU tests' executables.

With --since <revision>, a pull request's run, only the tests that read a file changed since then run: a test reads
every input ninja has for its targets, the headers its compilers recorded for each object, and the files and
directories its command names; a Python test also reads every Python file, and none reads documentation. A changed
file no test reads leaves the tests out only when it is source a compiler reads (the compilers' records name every
one a built test includes) or a fault patch checked separately by check-faults.py. Any other input and every
build definition runs them all, since nothing says what reads it.
"""
import argparse
import json
import os
import subprocess
from collections import Counter
from functools import cache

COMPILED = (".c", ".cc", ".cpp", ".h", ".hpp", ".inc", ".m", ".mm", ".metal")


def introspect(build, what):
    return json.loads(subprocess.check_output(["meson", "introspect", what, build], text=True))


def ninja(build, *args):
    return subprocess.check_output(["ninja", "-C", build, *args], text=True).splitlines()


def recorded(build):
    """each object's headers, as its compiler reported them"""
    deps, current = {}, []
    for line in ninja(build, "-t", "deps"):
        if line and not line[0].isspace():
            current = deps.setdefault(line.split(": #deps")[0], [])
        elif line.strip():
            current.append(line.strip())
    return deps


def source_of(build):
    with open(os.path.join(build, "meson-info", "meson-info.json")) as f:
        return os.path.realpath(json.load(f)["directories"]["source"])


def selected(build, tests, outputs, changed):
    source = source_of(build)

    # a path's place in the source tree: "" for the tree itself, None outside it
    @cache
    def in_tree(path):
        p = os.path.realpath(os.path.join(build, path))
        return "" if p == source else os.path.relpath(p, source) if p.startswith(source + os.sep) else None

    definitions = {in_tree(f) for f in introspect(build, "--buildsystem-files")}
    deps = recorded(build)
    reads = {}
    for t in tests:
        files = set()
        built = outputs[t["name"]]
        for f in (ninja(build, "-t", "inputs", *built) if built else []) + built:
            files.update(p for p in map(in_tree, [f, *deps.get(f, [])]) if p)
        named = [p for p in map(in_tree, t["cmd"][1:]) if p is not None]
        files.update(named)
        reads[t["name"]] = (files, tuple(p and p + "/" for p in named if os.path.isdir(os.path.join(source, p))),
                            os.path.basename(t["cmd"][0]).startswith("python"))

    def reader(t, c):
        files, dirs, python = reads[t["name"]]
        return c in files or c.startswith(dirs) or (python and c.endswith(".py"))

    # a test that reads the whole tree says nothing of what reads a file in it
    def named(c):
        return any(c in files or c.startswith(tuple(d for d in dirs if d)) for files, dirs, _ in reads.values())

    changed = {c for c in changed if not c.endswith(".md") and not c.startswith("docs/")}
    unread = sorted(c for c in changed if not named(c))
    # host_mutate uses its own temporary faults. keep explicit readers of the real ones
    everything = sorted(c for c in changed if c in definitions or
                        (c in unread and not c.endswith(COMPILED) and
                         not (os.path.dirname(c) == "tests/breaks" and c.endswith(".patch"))))
    if everything:
        print(f"all host tests: {', '.join(everything[:5])} may change any of them", flush=True)
        return tests
    chosen = [t for t in tests if any(reader(t, c) for c in changed)]
    left = sorted(t["name"] for t in tests if t not in chosen)
    print(f"{len(chosen)} host tests read the {len(changed)} changed files; not run: {' '.join(left) or 'none'}",
          flush=True)
    return chosen


def report(build, host, tests, skip, status):
    expected = Counter(t["name"] for t in tests)
    results = []
    if tests:
        # meson logs include the full environment. read only the names and outcomes here
        with open(os.path.join(build, "meson-logs", "testlog.json")) as f:
            for line in f:
                row = json.loads(line)
                results.append((row["name"].rsplit(":", 1)[-1], row["result"]))
    ran = Counter(name for name, result in results)
    omitted = sorted(t["name"] for t in host if t["name"] not in expected and t["name"] not in skip)
    counts = Counter(result for name, result in results)
    lines = [f"### {os.path.basename(build)}",
             f"Selected {len(tests)} of {len(host)} host tests. " +
             (", ".join(f"{n} {result}" for result, n in sorted(counts.items())) or "No results.")]
    for label, names in (("Excluded by configuration", skip), ("Unaffected by this change", omitted),
                         ("Missing results", expected - ran), ("Unexpected results", ran - expected)):
        if names:
            lines.append(f"* {label} " + ", ".join(sorted(names)))
    for name, result in results:
        if result != "OK":
            lines.append(f"* {result} {name}")
    if path := os.environ.get("GITHUB_STEP_SUMMARY"):
        with open(path, "a") as summary:
            print(*lines, "", sep="\n", file=summary)
    if status:
        raise SystemExit(status)
    if ran != expected or counts["OK"] != len(tests):
        raise SystemExit("\n".join(lines))


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("build")
    ap.add_argument("--skip", nargs="+", default=[], metavar="TEST")
    ap.add_argument("--since", metavar="REVISION", help="run only the tests that read a file changed since it")
    a = ap.parse_args()
    build = os.path.abspath(a.build)
    host = [t for t in introspect(build, "--tests") if any(s == "host" or s.endswith(":host") for s in t["suite"])]
    unknown = set(a.skip) - {t["name"] for t in host}
    if unknown:
        raise SystemExit(f"not host tests: {' '.join(sorted(unknown))}")
    tests = [t for t in host if t["name"] not in a.skip]
    if not tests:
        raise SystemExit("no host tests")
    targets = {t["id"]: t for t in introspect(build, "--targets")}
    outputs = {t["name"]: [os.path.relpath(f, build)
                           for d in t["depends"] if d in targets for f in targets[d]["filename"]] for t in tests}
    every = list(dict.fromkeys(f for o in outputs.values() for f in o))
    print(f"building {len(every)} targets for {len(tests)} host tests", flush=True)
    # macOS checks a program at its first launch: on a fresh runner Apple's AIR verifier took about 150 s of the tests
    # that call it, so it starts once beside the build
    verifier = subprocess.Popen(["xcrun", "-sdk", "macosx", "metal-opt", "--version"],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    status = subprocess.run(["ninja", "-C", build, *every], check=False).returncode if every else 0
    verifier.wait()
    if status:
        raise SystemExit(status)
    if a.since:
        diff = ["git", "-C", source_of(build), "diff", "--no-renames", "--name-only", "-z", a.since, "HEAD"]
        changed = {os.fsdecode(p) for p in subprocess.check_output(diff).split(b"\0") if p}
        tests = selected(build, tests, outputs, changed)
    if tests:
        status = subprocess.run(["meson", "test", "-C", build, "--no-rebuild", "--print-errorlogs",
                                 *(t["name"] for t in tests)], check=False).returncode
    report(build, host, tests, a.skip, status)


if __name__ == "__main__":
    main()
