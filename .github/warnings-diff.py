#!/usr/bin/env python3
"""Sets the compiler warnings of a run's jobs against those of main's run, job by job, and fails on one main's jobs
do not give: a flag and a message in a file. A header's warning comes once for each file that includes it and moves
with the lines above it, so warnings are told apart by file, flag and message, not by line or count. Reads the jobs'
logs through gh (GH_REPO names the repository) and prints Markdown.

  warnings-diff.py <run id> <main's run id>
"""
import posixpath
import re
import subprocess
import sys

# "<time> ../src/x.cpp:12:5: warning: message [-Wflag]": GCC leaves out the column, paths are from a build directory
WARNING = re.compile(r"^\S+ (?:\.\./)*(?:\S*?/mullion/mullion/)?(\S+?):(\d+)(?::\d+)?: warning: (.*) \[(-W[^\]]+)\]$")


def gh(*args):
    return subprocess.check_output(["gh", "api", *args], text=True)


def warnings(run, log_flags):
    """each build's warnings, by name, with a line each was given at"""
    jobs = gh(f"repos/{{owner}}/{{repo}}/actions/runs/{run}/jobs", "--paginate",
              "--jq", '.jobs[] | select(.conclusion == "success") | "\\(.id)\\t\\(.name)"').splitlines()
    out = {}
    for job, name in (j.split("\t", 1) for j in jobs):
        stage = name
        out.setdefault(name, {})
        log = gh(f"repos/{{owner}}/{{repo}}/actions/jobs/{job}/logs", *log_flags)
        for line in re.sub(r"\x1b\[[0-9;]*m", "", log).splitlines():
            # a job can run several builds. compare each with its own log on older main runs.
            if m := re.match(r"^\S+ ##\[group\]Mullion (\S+)$", line):
                stage = m.group(1)
                out.setdefault(stage, {})
            elif re.match(r"^\S+ ##\[endgroup\]$", line):
                stage = name
            elif m := WARNING.match(line):
                path, number, message, flag = m.groups()
                out[stage].setdefault((posixpath.normpath(path), flag, message), number)
    return out


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    # recent gh refuses the runner's colored logs even when stdout is a pipe
    flag = "--allow-escape-sequences"
    log_flags = [flag] if flag in gh("--help") else []
    new, base = warnings(sys.argv[1], log_flags), warnings(sys.argv[2], log_flags)
    # a build main's run did not name is compared with everything that run gave. the toolchains are not Mullion's code
    everything = {w: line for found in base.values() for w, line in found.items()}
    for job in new.keys() - base.keys():
        if not job.startswith("setup-"):
            base[job] = everything
    shared = sorted(new.keys() & base.keys())
    added = {job: sorted(new[job].keys() - base[job].keys()) for job in shared}
    print("### Compiler warnings against main\n")
    for job in shared:
        print(f"- {job}: {len(new[job])} ({len(base[job])} on main), {len(added[job])} new, "
              f"{len(base[job].keys() - new[job].keys())} gone")
    print()
    for job in shared:
        for path, flag, message in added[job]:
            line = new[job][(path, flag, message)]
            print(f"::error file={path},line={line}::{job}: {message} [{flag}]", file=sys.stderr)
            print(f"`{path}:{line}` ({job}): {message} [{flag}]  ")
    if any(added.values()):
        sys.exit(1)


if __name__ == "__main__":
    main()
