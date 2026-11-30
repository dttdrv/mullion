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


def warnings(run):
    """each job's warnings, by name, with a line each was given at"""
    jobs = gh(f"repos/{{owner}}/{{repo}}/actions/runs/{run}/jobs", "--paginate",
              "--jq", '.jobs[] | select(.conclusion == "success") | "\\(.id)\\t\\(.name)"').splitlines()
    out = {}
    for job, name in (j.split("\t", 1) for j in jobs):
        found = out.setdefault(name, {})
        for line in gh(f"repos/{{owner}}/{{repo}}/actions/jobs/{job}/logs").splitlines():
            if m := WARNING.match(line):
                path, number, message, flag = m.groups()
                found.setdefault((posixpath.normpath(path), flag, message), number)
    return out


def main():
    if len(sys.argv) != 3:
        raise SystemExit(__doc__)
    new, base = warnings(sys.argv[1]), warnings(sys.argv[2])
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
