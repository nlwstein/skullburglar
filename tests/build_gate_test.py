#!/usr/bin/env python3
"""tools/ci/build_gate.py: which pushes to main skip the build pipeline."""
import os
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.join(os.path.dirname(__file__), "..", "tools", "ci"))
import build_gate as g  # noqa: E402

D = ["docs"]
assert not g.should_build(["docs: x"], D)
assert not g.should_build(["docs(readme): x", "docs: y"], D)
assert g.should_build(["docs: x", "ci: y"], D)
assert g.should_build(["docs!: x"], D)
assert g.should_build(["docs: x\n\nBREAKING CHANGE: y"], D)
assert g.should_build(["Update the readme"], D)
assert g.should_build(["fix: x"], D)
assert g.should_build([], D)
assert not g.should_build(["Docs: x"], D)
assert not g.should_build(["docs: x", "style: y"], ["docs", "style"])
assert g.should_build(["docs: x"], [])

# a merge commit is judged by the commits it brings in, not by its own "Merge branch" subject
def git(*a, cwd):
    return subprocess.run(["git", "-c", "user.name=t", "-c", "user.email=t@t", *a], cwd=cwd, check=True,
                          capture_output=True, text=True).stdout.strip()

with tempfile.TemporaryDirectory() as d:
    git("init", "-q", "-b", "main", cwd=d)
    git("commit", "-q", "--allow-empty", "-m", "feat: base", cwd=d)
    base = git("rev-parse", "HEAD", cwd=d)
    git("checkout", "-q", "-b", "topic", cwd=d)
    git("commit", "-q", "--allow-empty", "-m", "docs: a", cwd=d)
    git("checkout", "-q", "main", cwd=d)
    git("merge", "-q", "--no-ff", "-m", "Merge branch 'topic' into 'main'", "topic", cwd=d)
    head = git("rev-parse", "HEAD", cwd=d)
    os.chdir(d)
    msgs = g.push_messages(base, head)
    assert msgs == ["docs: a"], msgs
    assert not g.should_build(msgs, D)
    assert g.push_messages("0" * 40, head) is None
    assert g.push_messages("", head) is None
    assert g.push_messages("deadbeef" * 5, head) is None
print("build_gate_test: ok")
