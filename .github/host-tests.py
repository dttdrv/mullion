#!/usr/bin/env python3
"""Builds and runs Meson's host suite alone, without building the GPU tests' executables."""
import json
import os
import subprocess
import sys

USAGE = "usage: host-tests.py <build-dir> [--skip <test> ...]"


def introspect(build, what):
    return json.loads(subprocess.check_output(["meson", "introspect", what, build], text=True))


def main():
    if len(sys.argv) < 2 or (len(sys.argv) > 2 and sys.argv[2] != "--skip"):
        raise SystemExit(USAGE)
    build = os.path.abspath(sys.argv[1])
    skip = set(sys.argv[3:])
    host = [t for t in introspect(build, "--tests") if any(s == "host" or s.endswith(":host") for s in t["suite"])]
    unknown = skip - {t["name"] for t in host}
    if unknown:
        raise SystemExit(f"not host tests: {' '.join(sorted(unknown))}")
    tests = [t for t in host if t["name"] not in skip]
    if not tests:
        raise SystemExit("no host tests")
    targets = {t["id"]: t for t in introspect(build, "--targets")}
    outputs = dict.fromkeys(
        os.path.relpath(f, build) for t in tests for d in t["depends"] if d in targets for f in targets[d]["filename"]
    )
    print(f"building {len(outputs)} targets for {len(tests)} host tests", flush=True)
    # macOS checks a program at its first launch: on a fresh runner Apple's AIR verifier took about 150 s of the tests
    # that call it, so it starts once beside the build
    verifier = subprocess.Popen(["xcrun", "-sdk", "macosx", "metal-opt", "--version"],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    status = subprocess.run(["ninja", "-C", build, *outputs]).returncode
    verifier.wait()
    if not status:
        status = subprocess.run(["meson", "test", "-C", build, "--no-rebuild", "--print-errorlogs",
                                 *(t["name"] for t in tests)]).returncode
    if status:
        raise SystemExit(status)


if __name__ == "__main__":
    main()
