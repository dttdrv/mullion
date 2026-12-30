#!/usr/bin/env python3
"""whether each fault of tests/breaks makes its test give a new answer.

a fault is tests/breaks/<test>[.<n>].patch: a change to the source that the test must notice. its `# family <f>` lines
select native runs, the GPU's own by default. 7, 8 and 9 require that physical Apple GPU generation. a -metal3
suffix selects the Metal 3 backend of D3D12. a `# validate` line runs it, faulted and not, under
Metal's validation. a diagnostic after `# validate` names the exact assertion or Metal usage error to provoke.
the source is copied beside the first build, the patch applied, and built with that build's options. run.py runs
every front end of the test on that build. a fault is caught when the test reports a new wrong result or the
specified diagnostic. a skip, unexpected crash or incomplete run on either build gives no answer.

  faults.py --build <library build> --build <tests build> --wine <wine> [--prefix <prefix>] <test or patch> ...
"""
import argparse
import ast
import configparser
import functools
import re
import shutil
import subprocess
import sys
from pathlib import Path

import run

SOURCE = Path(__file__).resolve().parents[1]
RUN = Path(__file__).with_name("run.py")


def patches(names):
    """the faults the arguments name: a patch file as it is, a test as all of its patches"""
    found = []
    for name in names:
        selected = [Path(name)] if name.endswith(".patch") else sorted(
            p for p in (SOURCE / "tests" / "breaks").glob(f"{name}*.patch")
            if re.fullmatch(rf"{re.escape(name)}(\.\d+)?\.patch", p.name))
        if not selected or not all(path.is_file() for path in selected):
            sys.exit(f"no such fault: {name}")
        found.extend(selected)
    return found


def test_name(patch):
    return re.sub(r"(\.\d+)?\.patch$", "", patch.name)


def check_catalog(build, patches):
    """resolve each fault to its built programs without running them"""
    names = sorted({test_name(patch) for patch in patches})
    if not names:
        sys.exit("no fault patches")
    args = argparse.Namespace(build=[build], tests=names, suite=[], exact=True)
    tests = run.chosen(args)
    if len({t["name"] for t in tests}) != len(tests):
        sys.exit("duplicate fault test registration")
    if None in args.programs:
        sys.exit("unknown target machine for a fault test")
    for program in {Path(t["cmd"][0]) for t in tests}:
        if not program.resolve().is_relative_to(args.test_build):
            sys.exit(f"fault test outside {args.test_build}: {program}")
        if not program.is_file() or not program.stat().st_size:
            sys.exit(f"not built: {program}")
    return len(tests)


class NoAnswer(Exception):
    pass


@functools.cache
def apple_families():
    """Metal reports every supported generation. Apple10 and later all exceed the old targets."""
    probe = """
import Metal
if let gpu = MTLCreateSystemDefaultDevice() {
    let families: [(String, MTLGPUFamily)] = [("7", .apple7), ("8", .apple8), ("9", .apple9), ("10+", .apple10)]
    for (name, family) in families where gpu.supportsFamily(family) { print(name) }
}
"""
    try:
        with run.alone():
            return subprocess.run(["xcrun", "swift", "-e", probe], capture_output=True, text=True)
    finally:
        run.release_turn()


def modes(body):
    """numbered faults need that physical GPU generation, not a feature set also available on newer GPUs"""
    requested = ",".join(re.findall(r"^# family (\S+)", body, re.M) or ["native"]).split(",")
    targets = [mode for mode in requested if re.fullmatch(r"[789](-metal3)?", mode)]
    if error := run.family_error(requested, (*run.FAMILIES, *targets)):
        raise NoAnswer(error)
    if not targets:
        return ",".join(requested)
    result = apple_families()
    if result.returncode or not result.stdout.strip():
        raise NoAnswer(result.stderr.strip() or "no supported Apple GPU")
    actual = result.stdout.split()[-1]
    selected = [mode if mode in run.FAMILIES else "native" + mode.removeprefix(actual)
                for mode in requested if mode in run.FAMILIES or mode.removesuffix("-metal3") == actual]
    if not selected:
        raise NoAnswer(f"requires Apple GPU family {','.join(targets)}, found {actual}")
    return ",".join(dict.fromkeys(selected))


def wrong_answers(build, record, options, validation=None):
    """run.py records only a complete run. its console also lists skips and setup failures as new."""
    if not record.exists():
        out = subprocess.run([sys.executable, RUN, "--build", build, "--fresh", "--record", record, *options],
                             capture_output=True, text=True)
        if out.returncode not in (0, 1) or not record.exists():
            record.unlink(missing_ok=True)
            reason = out.stderr.strip() or next((line for line in out.stdout.splitlines() if " tests not run: " in line),
                                                f"incomplete run on {build.name}")
            if out.returncode not in (0, 1):
                reason = f"runner exit status {out.returncode}, {reason}"
            raise NoAnswer("did not run: " + reason)
    answers = set()
    for line in record.read_text().splitlines():
        answer = line.rsplit(" -- ", 1)[0]
        fields = re.fullmatch(r"(?:native\(.*?\)|native-metal3) \S+ (.+)", answer)
        said = fields[1] if fields else ""
        if validation:
            status = 0 if validation.startswith("Invalid Metal usage: ") else 3
            caught = said == f"exit status {status} after: Metal validation: {validation}"
        else:
            caught = run.wrong_result(said)
        if not caught:
            raise NoAnswer(f"no answer on {build.name}: {answer}")
        answers.add(answer)
    return answers


def setup(library, faulted, source):
    """a build of the faulted source with the library build's options and machine files"""
    if (faulted / "build.ninja").exists():
        return 0
    line = configparser.ConfigParser()
    line.read(library / "meson-private" / "cmd_line.txt")
    files = [f"--{key.replace('_', '-')}={path}" for key in ("cross_file", "native_file")
             for path in ast.literal_eval(line.get("properties", key, fallback="[]"))]
    options = [f"-D{key}={value}" for key, value in line["options"].items()]
    return subprocess.run(["meson", "setup", faulted, source, *files, *options], capture_output=True).returncode


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    run.arguments(parser)
    parser.add_argument("faults", nargs="+", help="tests, whose patches all run, or patch files")
    args = parser.parse_args(argv)
    if args.no_install:
        parser.error("--no-install would leave the faulted libraries unused")
    selected = patches(args.faults)
    declared = run.declared(args)
    library = args.build[0].resolve()
    # what the unfaulted build answers, once per test and families in each run, as the source may have changed since
    answers = library.with_name(library.name + "-fault-answers")
    common = None
    missed = 0
    for number, patch in enumerate(selected):
        test = test_name(patch)
        body = patch.read_text()
        cases = [t for t in declared if run.exact(t, test)]
        try:
            if not cases:
                raise NoAnswer(f"no such test: {test}")
            families = modes(body)
        except NoAnswer as error:
            print(f"{patch.name}: did not run: {error}", flush=True)
            missed += 1
            continue
        if common is None:
            # --clone uses the same Wine copy for both builds
            run.cloned(args)
            common = ["--wine", args.wine,
                      *(["--prefix", args.prefix] if args.prefix else []), *(["--validate"] if args.validate else []),
                      *(["--validate-shaders"] if args.validate_shaders else []),
                      *(["--compilers", args.compilers] if args.compilers else [])]
            shutil.rmtree(answers, ignore_errors=True)
            answers.mkdir()
        check = re.search(r"^# validate(?: (.+))?$", body, re.M)
        validate = ["--validate"] if check and not args.validate else []
        expected = check[1] if check else None
        before = answers / f"{test}-{families}{'-validated' if validate else ''}.txt"
        # host tests embed the implementation, so rebuilding only the DLLs would run the clean program twice
        base = library if any(t["cmd"][0].endswith(".exe") for t in cases) else args.test_build
        source, faulted = base.with_name(base.name + "-fault-src"), base.with_name(base.name + "-fault")
        # by content, not times: a file the last fault changed comes back newer than its objects, so it is rebuilt
        # the tree's build directories are left out: a fault's copy needs only the source, and the copy itself is one
        # of them when it is made in the tree (copying it into itself, and Wine's files a test may still be writing)
        subprocess.run(["rsync", "-rlpc", "--delete", "--exclude", ".git", "--exclude", "/build*/", f"{SOURCE}/",
                        f"{source}/"], check=True)
        if subprocess.run(["git", "apply", patch.resolve()], cwd=source, capture_output=True).returncode:
            said = "does not apply"
        elif setup(base, faulted, source) or subprocess.run(["ninja", "-C", faulted], capture_output=True).returncode:
            said = "does not build"
        else:
            extra = args.build[1:] if base == library else []
            options = [*[a for b in extra for a in ("--build", b)], *common, *validate,
                       "--family", families, "--exact", *sorted(t["name"] for t in cases)]
            try:
                clean = wrong_answers(base, before, options)
                changed = wrong_answers(faulted, answers / f"{number}.txt", options, expected) - clean
                if changed:
                    print(f"{patch.name}: caught, {min(changed)}", flush=True)
                    continue
                said = "NOT CAUGHT"
            except NoAnswer as error:
                said = str(error)
        missed += 1
        print(f"{patch.name}: {said}", flush=True)
    return missed


if __name__ == "__main__":
    sys.exit(main() != 0)
