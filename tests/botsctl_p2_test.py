#!/usr/bin/env python3
"""Unit test: botsctl's player-2 command rewriting (tools/instr/botsctl.py expand_player)."""
import os
import sys

sys.path.insert(0, os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools", "instr"))
from botsctl import expand_player as e  # noqa: E402

cases = [
    (("press A",), "press A"),
    (("p2 press A",), "press A user=1"),
    (("try p2 hold RT",), "try hold RT user=1"),
    (("p1 press A",), "press A"),
    (("p3 stick L 1 0",), "stick L 1 0 user=2"),
    (("press A", 1), "press A user=1"),
    (("press A", 0), "press A"),
    (("press A user=1", 1), "press A user=1"),
    (("wait -t 5 p1.health<=0",), "wait -t 5 p1.health<=0"),
    (("pause", None), "pause"),
]
bad = 0
for args, want in cases:
    got = e(*args)
    if got != want:
        print(f"FAIL {args}: {got!r} != {want!r}")
        bad += 1
print("botsctl_p2_test: ok" if not bad else f"{bad} failed")
sys.exit(1 if bad else 0)
