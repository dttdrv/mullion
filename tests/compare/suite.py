#!/usr/bin/env python3
"""sets the suite's own tests side by side on Mullion and on D3DMetal: each test is a reference from the specification
of its own, so a test's verdict on two implementations sorts it as compare.py sorts a texel:

- Mullion fails, D3DMetal passes: a Mullion bug, or a path of the test D3DMetal does not take.
- both fail: a shared deviation, or an expectation that is wrong; the two failures' words say which results.
- D3DMetal fails, Mullion passes: D3DMetal's, or a test stricter than the specification.
- D3DMetal cannot run it (its device, or the feature, is not there): a capability.
- tests of Mullion's own machinery (a Mullion option changes what is right, the contract cites Mullion's documents,
  or the program includes Mullion's own interfaces): a result on D3DMetal says nothing, so they are counted apart.

and a failure tests/known.txt puts on Apple's GPU or on Metal that D3DMetal does not have is a cause to read again.

each side is a run.py log (its table of verdicts, and the lines that say what each failed test said); Mullion's side
may instead be tests/known.txt, whose tests not listed are taken as passing on main.

  suite.py --build <tests build> --d3dmetal <run.py log> (--mullion <run.py log> | --known tests/known.txt)
"""
import argparse
import json
import re
import sys
from pathlib import Path

# what a test that could not start on an implementation says: its device or the feature asked for is not there
CANNOT = re.compile(r"failed: (create|D3D1[012]CreateDevice|make_device|D3D10CreateDevice)|skipped:")


def verdicts(log):
    """{test: (verdict, what it said)} from run.py's output"""
    said, table = {}, {}
    for line in Path(log).read_text(errors="replace").splitlines():
        m = re.match(r"\s*\S+\s{2}(passed|failed|skipped)\s+(\S+)\s+[\d.]+ s\s+(.*)$", line)
        if m:
            said[m[2]] = m[3]
            table.setdefault(m[2], m[1])
        # the table at the end, over the lines of a run's last attempt
        m = re.match(r"(\S+)\s+(passed|failed|skipped|-)$", line)
        if m:
            table[m[1]] = m[2]
    return {name: (verdict, said.get(name, "")) for name, verdict in table.items()}


def known(path, names):
    """Mullion's verdicts as tests/known.txt lists main's: a listed test failed or skipped as it says, the rest passed"""
    listed = {}
    for line in Path(path).read_text().splitlines():
        m = re.fullmatch(r"native\(.*?\) (\S+) (.*?) -- (.*)", line)
        if m:
            listed[m[1]] = (m[2].split(":")[0], f"{m[2]} -- {m[3]}")
    return {name: listed.get(name, ("passed", "")) for name in names}


def machinery(build):
    """{test: why} for the tests of a meson build whose verdict is about Mullion rather than Direct3D: a Mullion option
    set in its meson entry changes what is right (MULLION_CONFIG), its contract (the comment before the first include)
    cites a Mullion document other than TESTING.md (whose method every test follows), or its program includes one of
    Mullion's interfaces (src/, other than the shader converter, which the program runs itself, shared utilities
    and constants)"""
    info = Path(build) / "meson-info"
    sources = {}
    for target in json.loads((info / "intro-targets.json").read_text()):
        for f in target.get("filename", []):
            sources[f] = [s for group in target.get("target_sources", []) for s in group.get("sources", [])]

    def own(path):
        text = Path(path).read_text(errors="replace")
        cited = [d for d in re.findall(r"\((docs/[^ ),;]+)", text[:text.find("#include")]) if d != "docs/TESTING.md"]
        headers = [h for h in re.findall(r'#include "(?:\.\./)+src/([^"]+)"', text)
                   if not h.startswith(("airconv/", "util/")) and not h.endswith("_constants.hpp")]
        return ", ".join(cited + headers)

    found = {}
    for test in json.loads((info / "intro-tests.json").read_text()):
        files = [f for f in sources.get(test["cmd"][0], []) if f.endswith((".cpp", ".hpp")) and Path(f).exists()]
        why = ", ".join(filter(None, ["MULLION_CONFIG" if "MULLION_CONFIG" in test.get("env", {}) else ""]
                               + [own(f) for f in files]))
        if why:
            found[test["name"]] = why
    return found


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--build", required=True, type=Path, help="the meson build both logs ran the tests of")
    parser.add_argument("--d3dmetal", required=True, type=Path, help="run.py's log of the suite on D3DMetal")
    side = parser.add_mutually_exclusive_group(required=True)
    side.add_argument("--mullion", type=Path, help="run.py's log of the suite on Mullion")
    side.add_argument("--known", type=Path, help="tests/known.txt, for Mullion's verdicts on main")
    args = parser.parse_args()
    theirs = verdicts(args.d3dmetal)
    mine = verdicts(args.mullion) if args.mullion else known(args.known, theirs)
    own = machinery(args.build)
    classes = {}
    for name in sorted(set(mine) & set(theirs)):
        (a, said_a), (b, said_b) = mine[name], theirs[name]
        if name in own:
            kind = "tests of Mullion's own machinery"
            said_a, said_b = f"{said_a or a} ({own[name]})", said_b
        elif b != "passed" and CANNOT.search(said_b):
            kind = "D3DMetal cannot run it"
        elif a == "passed" and b == "passed":
            continue
        elif a != "passed" and b == "passed":
            kind = "Mullion fails, D3DMetal passes"
            # a failure put on the GPU or on Metal that D3DMetal does not have
            if re.search(r"Apple|Metal\b|the GPU", said_a):
                kind = "Mullion fails, D3DMetal passes, its known cause names Apple or Metal"
        elif a == "passed":
            kind = "D3DMetal fails, Mullion passes"
        else:
            kind = "both fail"
        classes.setdefault(kind, []).append(f"{name}\n      Mullion: {said_a or a}\n      D3DMetal: {said_b or b}")
    total = len(set(mine) & set(theirs))
    for kind in ("Mullion fails, D3DMetal passes, its known cause names Apple or Metal", "Mullion fails, D3DMetal passes",
                 "both fail", "D3DMetal fails, Mullion passes", "D3DMetal cannot run it",
                 "tests of Mullion's own machinery"):
        lines = classes.get(kind, [])
        print(f"\n{kind}: {len(lines)}" + "".join(f"\n  {line}" for line in lines))
    agree = total - sum(len(lines) for lines in classes.values())
    print(f"\n{total} tests on both sides, {agree} pass on both"
          + (f"; Mullion's side from {args.known}" if args.known else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
