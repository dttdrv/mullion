#!/usr/bin/env python3
"""Check edited faults and catch source changes that break previously applicable faults."""
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def check(patch, env=None):
    result = subprocess.run(["git", "apply", "--cached", "--check", patch], env=env, stderr=subprocess.PIPE)
    if result.returncode not in (0, 1):
        sys.exit(os.fsdecode(result.stderr))
    return result


base = sys.argv[1]
changed = set(subprocess.check_output(
    ["git", "diff", "--cached", "--no-renames", "--name-only", "-z", base]
).split(b"\0")[:-1])
failed = False
with tempfile.TemporaryDirectory() as tmp:
    parent = None
    for name in subprocess.check_output(["git", "ls-files", "-z", "--", "tests/breaks/*.patch"]).split(b"\0")[:-1]:
        patch = Path(os.fsdecode(name))
        edited = name in changed
        if not edited:
            # Git quotes paths with escapes. keep those for Git to interpret.
            data = patch.read_bytes()
            if b"\\" not in data and not any(path in data for path in changed):
                continue
        result = check(patch)
        if not result.returncode:
            continue
        if not edited:
            if parent is None:
                parent = dict(os.environ, GIT_INDEX_FILE=os.path.join(tmp, "index"))
                subprocess.run(["git", "read-tree", base], env=parent, check=True)
            if check(patch, parent).returncode:
                continue
        print(f"::error file={patch}::Fault patch does not apply cleanly")
        sys.stderr.buffer.write(result.stderr)
        failed = True
sys.exit(failed)
