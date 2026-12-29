"""Keep the selected Windows programs and their Meson test definitions together."""
import json
import shutil
import subprocess
import sys
from pathlib import Path


def select(build, names):
    declared = json.loads((build / "meson-info/intro-tests.json").read_text())
    requested = set(names)
    probes = {n: f"tests/perf/{n}.exe" for n in requested if n.endswith("_perf_probe")}
    cases = requested - probes.keys()
    tests = [t for t in declared if t["name"] in cases]
    found = [t["name"] for t in tests]
    if probes:
        targets = json.loads((build / "meson-info/intro-targets.json").read_text())
        found.extend(t["name"] for t in targets if t["name"] in probes and t["type"] == "executable"
                     and t["filename"] == [str(build / probes[t["name"]])])
    if not names or len(requested) != len(names) or sorted(found) != sorted(names):
        sys.exit(f"expected tests {names}, found {found}")
    for t in tests:
        cmd = t["cmd"]
        if (not cmd[0].endswith(".exe") or t["workdir"] or len(t["depends"]) != 1
                or any("/" in s or "\\" in s for s in [*cmd[1:], *t["env"].values()])):
            sys.exit(f"{t['name']} needs more than a Windows test program")
        program = Path(cmd[0]).resolve().relative_to(build / "tests")
        cmd[0] = str(Path("tests") / program)
        t.pop("extra_paths", None)  # search paths for the runner's cross compiler
    return tests, sorted({t["cmd"][0] for t in tests}.union(probes.values()))


def stage(build, out, tests, programs):
    checker = Path(__file__).with_name("check-arm64x.py")
    subprocess.run([sys.executable, checker, *(build / p for p in programs)], check=True)
    for program in programs:
        (out / program).parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(build / program, out / program)
    (out / "meson-info").mkdir()
    (out / "meson-info/intro-tests.json").write_text(json.dumps(tests))


if __name__ == "__main__":
    build = Path("build").resolve()
    tests, programs = select(build, sys.argv[2].split())
    subprocess.run(["ninja", "-C", build, *programs], check=True)
    stage(build, Path(sys.argv[1]), tests, programs)
