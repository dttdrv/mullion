#!/usr/bin/env python3
"""Check every fault against the same source, including faults this PR did not touch."""
import os
import subprocess
import sys


def check(patches):
    # --check leaves the index unchanged between input files, even for overlapping edits.
    result = subprocess.run(["git", "apply", "--cached", "--check", "--numstat", "-z", "--", *patches],
                            capture_output=True)
    if result.returncode:
        reason = "Fault patch does not apply cleanly"
    elif any(row.split(b"\t", 2)[2].startswith(b"tests/breaks/") for row in result.stdout.split(b"\0")[:-1]):
        reason = "Fault patch changes a fault file"
    else:
        return 0
    if len(patches) == 1:
        print(f"::error file={os.fsdecode(patches[0])}::{reason}")
        sys.stderr.buffer.write(result.stderr)
        return 1
    # Git reports the file being patched. isolate the input to annotate the fault itself.
    mid = len(patches) // 2
    failures = check(patches[:mid]) + check(patches[mid:])
    if not failures:
        sys.exit(os.fsdecode(result.stderr) or reason)
    return failures


patches = subprocess.check_output(["git", "ls-files", "-z", "--", "tests/breaks/*.patch"]).split(b"\0")[:-1]
if not patches:
    sys.exit("No fault patches found")
sys.exit(check(patches) != 0)
