#!/usr/bin/env python3
"""Decide whether a push to main needs the build pipeline (.gitlab-ci.yml's plan job).

A push is skipped only when every non-merge commit in BEFORE..SHA has a conventional-commit type listed in NO_BUILD_TYPES
(env, space or comma separated; `type(scope):` counts, `type!:` or a BREAKING CHANGE footer does not). Anything else (another
type, a subject that isn't conventional, no commits, an unknown BEFORE) builds. Release decisions stay with
python-semantic-release; this only keeps pipelines for documentation-type commits from starting jobs.

  build_gate.py BEFORE SHA      prints `build` or `skip` (and why, on stderr)
"""
import os
import re
import subprocess
import sys

SUBJECT = re.compile(r"^(?P<type>[A-Za-z]+)(\([^)]*\))?(?P<bang>!)?:\s")
BREAKING = re.compile(r"^BREAKING[ -]CHANGE:", re.M)


def commit_type(message):
    """(type, breaking) of a commit message, or (None, False) when the subject isn't conventional."""
    m = SUBJECT.match(message.split("\n", 1)[0])
    if not m:
        return None, False
    return m["type"].lower(), bool(m["bang"]) or bool(BREAKING.search(message))


def should_build(messages, no_build_types):
    """False only when there are commits and every one is a non-breaking commit of a no-build type."""
    skip = {t.lower() for t in no_build_types}
    if not messages:
        return True
    for msg in messages:
        t, breaking = commit_type(msg)
        if t is None or breaking or t not in skip:
            return True
    return False


def push_messages(before, sha):
    """Messages of the non-merge commits in before..sha, or None when the range can't be read."""
    if not before or set(before) == {"0"}:
        return None
    r = subprocess.run(["git", "log", "--no-merges", "--format=%B%x00", f"{before}..{sha}"],
                       capture_output=True, text=True)
    if r.returncode != 0:
        return None
    return [m.strip() for m in r.stdout.split("\0") if m.strip()]


def main(argv):
    before, sha = (argv + ["", "HEAD"])[:2] if len(argv) < 2 else argv[:2]
    types = re.split(r"[ ,]+", os.environ.get("NO_BUILD_TYPES", "").strip())
    msgs = push_messages(before, sha)
    if msgs is None:
        print("no readable commit range: build", file=sys.stderr)
        print("build")
    elif should_build(msgs, [t for t in types if t]):
        print(f"{len(msgs)} commit(s), not all of type {types}: build", file=sys.stderr)
        print("build")
    else:
        print(f"{len(msgs)} commit(s), all of type {types}: skip", file=sys.stderr)
        print("skip")


if __name__ == "__main__":
    main(sys.argv[1:])
