#!/usr/bin/env python3
"""A graphics switch must take effect on a warm cache (B-418). Checks the n1 logs of the boots of one switch:

    tools/switch_cache_check.py --a A.log --b B.log [--fresh F.log] [--back K.log] [--expect changes|same]
    tools/switch_cache_check.py --self-test

A = a warm boot with the switch at its default; B = a warm boot of the same cache folder with the switch flipped;
F = a boot of a brand-new cache folder with the switch flipped (what B should look like); K = the same folder again with
the switch back at its default. Every log is from a game run with BOTS_N1_COMPILE_LOG=1. Each log's "text hash" is a hash of
the SPIR-V text of every shader the boot built (`summary: n1: shaders after the startup step`), so it says which shader
text ran, whatever the material keys.

    --expect changes (default): the switch changes shader text, so B's hash differs from A's and equals F's, and K's equals A's.
    --expect same: the switch doesn't change shader text (a uniform or a pass toggle): all hashes are equal.
Each log must have no compile in play (tools/compile_gate.py's rule). Exit 1 on any failure."""
import argparse
import re
import sys

STARTUP = re.compile(r"shaders after the startup step: (\d+) scene \+ (\d+) particle, text hash ([0-9a-f]{16})")
DONE = re.compile(r"precompile done in ([\d.]+) s \((\w+)\): (\d+) shaders, (\d+) pipelines \((\d+) spv cache hits, (\d+) naga builds")
PLAY = re.compile(r"compile-in-play")
SUMMARY = re.compile(r"compiles startup=(\d+)/(\d+)ms loading=(\d+)/(\d+)ms play=(\d+)/(\d+)ms")


def scan(text):
    """-> dict: hash, scene, particle, how ('manifest'|'enumerated'), secs, hits, naga, in_play, loading (None when absent)."""
    r = {"hash": None, "scene": None, "particle": None, "how": None, "secs": None, "hits": None, "naga": None, "in_play": len(PLAY.findall(text)), "loading": None}
    m = STARTUP.search(text)
    if m:
        r["scene"], r["particle"], r["hash"] = int(m[1]), int(m[2]), m[3]
    m = DONE.search(text)
    if m:
        r["secs"], r["how"], r["hits"], r["naga"] = float(m[1]), m[2], int(m[5]), int(m[6])
    sums = SUMMARY.findall(text)
    if sums:
        r["in_play"] = max(r["in_play"], int(sums[-1][4]))
        r["loading"] = int(sums[-1][2])
    return r


def check(a, b, fresh=None, back=None, expect="changes"):
    """-> list of failure strings (empty = pass)."""
    bad = []
    for name, r in (("A", a), ("B", b), ("fresh", fresh), ("back", back)):
        if r is None:
            continue
        if r["hash"] is None:
            bad.append(f"{name}: no 'shaders after the startup step' line (an older build, or not an n1 run)")
        if r["in_play"]:
            bad.append(f"{name}: {r['in_play']} compile(s) in play")
    if bad:
        return bad
    if expect == "changes":
        if b["hash"] == a["hash"]:
            bad.append(f"B ran the same shader text as A ({a['hash']}): the switch was ignored on the warm cache")
        if fresh and b["hash"] != fresh["hash"]:
            bad.append(f"B ({b['hash']}) is not what a fresh cache builds with the switch ({fresh['hash']})")
        if back and back["hash"] != a["hash"]:
            bad.append(f"back ({back['hash']}) is not A's shader text ({a['hash']})")
    else:
        for name, r in (("B", b), ("fresh", fresh), ("back", back)):
            if r and r["hash"] != a["hash"]:
                bad.append(f"{name} changed shader text ({r['hash']} vs A {a['hash']}) for a switch expected to leave it alone")
    return bad


def load(path):
    return scan(open(path, errors="replace").read()) if path else None


def self_test():
    def log(h, plays=0, how="manifest"):
        return (f"summary: n1: shaders after the startup step: 841 scene + 12 particle, text hash {h}\n"
                f"summary: n1: precompile done in 8.4 s ({how}): 841 shaders, 1005 pipelines (840 spv cache hits, 1 naga builds, 0.1 s naga, 1.0 s in the driver, worst pipeline 5 ms), 0 failed\n"
                f"summary: n1: compiles startup=1005/8400ms loading=0/0ms play={plays}/0ms play-render-thread=0/0ms play-max=0.0ms\n")
    a, same, other = scan(log("aaaaaaaaaaaaaaaa")), scan(log("aaaaaaaaaaaaaaaa")), scan(log("bbbbbbbbbbbbbbbb", how="enumerated"))
    assert a["hash"] == "aaaaaaaaaaaaaaaa" and a["how"] == "manifest" and a["hits"] == 840 and a["naga"] == 1 and a["loading"] == 0
    assert check(a, other, fresh=other, back=same) == []
    assert any("ignored on the warm cache" in f for f in check(a, same, fresh=other, back=same)), "the 1.19.0 bug"
    assert any("not what a fresh cache" in f for f in check(a, scan(log("cccccccccccccccc")), fresh=other))
    assert any("not A's" in f for f in check(a, other, back=other))
    assert any("in play" in f for f in check(a, scan(log("bbbbbbbbbbbbbbbb", plays=2))))
    assert check(a, same, fresh=same, back=same, expect="same") == []
    assert check(a, other, expect="same")
    assert check(a, scan("no hash here"))
    print("self-test ok")
    return 0


def main(argv):
    if argv[:1] == ["--self-test"]:
        return self_test()
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("--a", required=True)
    p.add_argument("--b", required=True)
    p.add_argument("--fresh")
    p.add_argument("--back")
    p.add_argument("--expect", choices=("changes", "same"), default="changes")
    o = p.parse_args(argv)
    a, b, f, k = load(o.a), load(o.b), load(o.fresh), load(o.back)
    for name, r in (("A", a), ("B", b), ("fresh", f), ("back", k)):
        if r:
            print(f"{name:6} {r['how']} {r['secs']}s hash {r['hash']} ({r['scene']}+{r['particle']} modules, {r['hits']} spv hits, {r['naga']} naga builds, {r['in_play']} in play)")
    bad = check(a, b, f, k, o.expect)
    for x in bad:
        print("FAIL:", x)
    print("ok" if not bad else "FAIL")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
