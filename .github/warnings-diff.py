#!/usr/bin/env python3
"""Compare compiler and linker warnings for the same builds on a pull request and its base.
A warning can move with the lines above it or repeat for every file that includes a header.
Count every occurrence, but fail only for new diagnostics, by file, flag and message.

  warnings-diff.py <run id> <main's run id>
"""
import posixpath
import re
import subprocess
import sys
from collections import Counter

# GCC leaves out the column. some diagnostics have no controlling warning flag.
WARNING = re.compile(r"^\S+ (?:\.\./)*(?:\S*?/mullion/mullion/)?(.+?):(\d+)(?::\d+)?: warning: (.*?)(?: \[(-W[^\]]+)\])?$")
TOOL = re.compile(r"^\S+ (\S+): warning: (.+)$")
RELEASE = "build-arm64ec-windows-cross"


def gh(*args):
    return subprocess.check_output(["gh", "api", *args], text=True)


def warnings(run, log_flags, *, split):
    jobs = gh(f"repos/{{owner}}/{{repo}}/actions/runs/{run}/jobs", "--paginate", "--jq",
              '.jobs[] | select(.conclusion == "success" and (.name | startswith("build-"))) | "\\(.id)\\t\\(.name)"')
    # release builds ARM64X and WoW64 separately. older runs also built debug in this job.
    required = {"build-release", "build-win32", "test-host", "test-host-sanitizers"}
    required.add("debugoptimized" if split or "\tbuild-debugoptimized" in jobs else "build")
    out, counts = {}, Counter()
    for entry in jobs.splitlines():
        job, name = entry.split("\t", 1)
        log = gh(f"repos/{{owner}}/{{repo}}/actions/jobs/{job}/logs", *log_flags)
        if not log.strip():
            sys.exit(f"missing log for {name} in run {run}")
        stage = name
        release_dir = None
        for line in re.sub(r"\x1b\[[0-9;]*m", "", log).splitlines():
            if m := re.match(r"^\S+ ##\[group\]Mullion (\S+)$", line):
                stage = m.group(1)
            elif re.match(r"^\S+ ##\[endgroup\]$", line):
                stage = name
            elif stage == RELEASE and (m := re.match(r"^\S+ Build dir: (.+)$", line)):
                release_dir = posixpath.basename(m.group(1))
            # a group header alone cannot distinguish a clean build from a missing log
            elif re.match(r"^\S+ (?:\[(\d+)/\1\] |ninja: no work to do\.$)", line):
                required.discard(release_dir if stage == RELEASE else stage)
                out.setdefault(stage, {})
            elif m := WARNING.match(line):
                path, number, message, flag = m.groups()
                out.setdefault(stage, {}).setdefault((posixpath.normpath(path), flag or "", message), number)
                counts[stage] += 1
            elif m := TOOL.match(line):
                tool, message = m.groups()
                # ld repeats a deployment target mismatch for thousands of objects in the same archive
                message = re.sub(r"^object file \(.+/([^/]+\.a)\[\d+\]\(.+\)\) was built for newer ",
                                 r"\1 was built for newer ", message)
                out.setdefault(stage, {}).setdefault((posixpath.basename(tool), "", message), None)
                counts[stage] += 1
    if required:
        sys.exit(f"missing builds in run {run}: {', '.join(sorted(required))}")
    return out, counts


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    flag = "--allow-escape-sequences"
    log_flags = [flag] if flag in gh("--help") else []
    new, counts = warnings(sys.argv[1], log_flags, split=True)
    base, _ = warnings(sys.argv[2], log_flags, split=False)

    print("### Build warnings against main\n")
    print("| Build | Occurrences | Distinct | On main | New | Gone |\n|---|---:|---:|---:|---:|---:|")
    added = []
    for stage in sorted(new):
        now = new[stage]
        # older runs built release and debug together. no individual removal can be inferred from that log.
        combined = stage in (RELEASE, "debugoptimized") and "debugoptimized" not in base
        previous = base.get(RELEASE if combined else stage)
        row = f"| {stage} | {counts[stage]} | {len(now)} |"
        if previous is None and stage.startswith("setup-"):
            print(f"{row} no rebuild | | |")
            continue
        if previous is None:
            sys.exit(f"no matching build on main for {stage}")
        diff = now.keys() - previous.keys()
        gone = "combined" if combined else len(previous.keys() - now.keys())
        print(f"{row} {len(previous)} | {len(diff)} | {gone} |")
        added.extend((stage, key, now[key]) for key in sorted(diff))

    for stage, (path, flag, message), line in added:
        where = f" file={path},line={line}" if line else ""
        label = f"{path}:{line}" if line else path
        detail = f"{message} [{flag}]" if flag else message
        print(f"::error{where}::{stage}: {detail}", file=sys.stderr)
        print(f"\n`{label}` ({stage}): {detail}")
    if added:
        sys.exit(1)


if __name__ == "__main__":
    main()
