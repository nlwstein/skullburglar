#!/usr/bin/env python3
"""Every tracked file is either covered by .gitlab-ci.yml's .code_paths (a push to main that changes it runs a pipeline)
or is documentation that may skip it. A new top-level path that is neither fails here, so it can't silently skip CI."""
import re
import subprocess
import sys

DOCS_DIRS = ("docs/", "release-notes/", ".github/")
DOCS_FILES = {"LICENSE", "README.md", "BUILDING.md", "CLAUDE.md", "CONTRIBUTING.md"}

ci = open(".gitlab-ci.yml").read()
block = re.search(r"^\.code_paths: &code_paths\n((?:  - .*\n)+)", ci, re.M)
if not block:
    sys.exit("ci_paths_test: .code_paths not found in .gitlab-ci.yml")
code = [m.strip()[2:] for m in block.group(1).splitlines()]


def is_code(path):
    return any(path.startswith(c[:-4]) if c.endswith("/**/*") else path == c for c in code)


bad = []
for f in subprocess.check_output(["git", "ls-files"], text=True).splitlines():
    if is_code(f):
        continue
    if f in DOCS_FILES or f.startswith(DOCS_DIRS):
        continue
    bad.append(f)
if bad:
    sys.exit("ci_paths_test: neither .code_paths nor documentation (add it to one):\n  " + "\n  ".join(bad[:20]))
print(f"ci_paths_test: ok ({len(code)} code paths)")
