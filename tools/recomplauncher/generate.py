#!/usr/bin/env python3
"""Write packaging/recomplauncher.json, the file RecompLauncher reads to set the game up, show its settings and start it.

    python3 tools/recomplauncher/generate.py                    # write it
    python3 tools/recomplauncher/generate.py --check            # fail when the committed file is out of date (CI)
    python3 tools/recomplauncher/generate.py --check --sdk DIR  # also check SDK_DEFAULTS against a patched SDK checkout

The settings come from the launcher's own list (src/setup/settings_catalog.cpp, through catalog_dump.cpp) and their
defaults from the cvar definitions, so the two launchers can't drift apart. Run it after changing either; never edit the
JSON by hand. tools/ci/package.sh puts the file in the Windows zip, the Mac disk image, the AppImage and the Linux tarball.
Format: https://github.com/elripalda/RecompLauncher/blob/main/docs/DEVELOPERS.md
"""
import argparse
import glob
import json
import os
import re
import subprocess
import sys
import tempfile

REPO = os.path.dirname(os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
OUT = os.path.join(REPO, "packaging", "recomplauncher.json")

# Settings RecompLauncher can't show or shouldn't: a new text setting fails here until it is listed.
LEFT_OUT = {
    "check_updates": "RecompLauncher does the updating",
    "user_gamertag": "text: RecompLauncher has no text boxes",
    "netplay_peers": "text: RecompLauncher has no text boxes",
    "coop": "two windows: set up in our own launcher",
    "coop_pads": "only with coop",
}
# Cvars the SDK defines (type, default). --sdk checks them; a default the app sets itself (SetCvarDefault) wins.
SDK_DEFAULTS = {
    "fullscreen": ("BOOL", "true"),
    "framerate_limit": ("UINT32", "0"),
    "vulkan_hdr": ("BOOL", "false"),
    "vulkan_hdr_paper_white": ("DOUBLE", "203.0"),
    "vulkan_hdr_peak": ("DOUBLE", "1000.0"),
    "vulkan_hdr_ui_white": ("DOUBLE", "203.0"),
    "user_signin_live": ("BOOL", "false"),
}
# Defaults written as a C++ constant.
CONSTANTS = {"bots::kDefaultRenderer": '"new"'}  # renderer_choice.h, everywhere but tvOS
ADVANCED_PAGES = ("HDR", "Diagnostics")
ADVANCED_GROUPS = ("Renderer", "Advanced")
# RecompLauncher's key names to the ones bots.toml uses (rex/ui/keybinds.cpp).
KEY_NAMES = {"Mouse Left": "LMB", "Mouse Right": "RMB", "Mouse Middle": "MMB", "Wheel Up": "WheelUp",
             "Wheel Down": "WheelDown", "Ctrl": "Control", "Page Up": "PageUp", "Page Down": "PageDown"}
DEFINE = re.compile(r'^REXCVAR_DEFINE_(\w+)\(\s*(\w+)\s*,\s*("(?:[^"\\]|\\.)*"|[^,]+?)\s*,', re.M)


def read(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def definitions(root):
    """cvar -> (type, default) for every REXCVAR_DEFINE_* under root."""
    out = {}
    for path in sorted(glob.glob(os.path.join(root, "**", "*.cpp"), recursive=True)
                       + glob.glob(os.path.join(root, "**", "*.h"), recursive=True)):
        for kind, name, default in DEFINE.findall(read(path)):
            out[name] = (kind, default)
    return out


def defaults():
    out = dict(SDK_DEFAULTS)
    out.update(definitions(os.path.join(REPO, "src")))
    for name, value in re.findall(r'SetCvarDefault\("(\w+)", "\w+", "([^"]*)"\)', read(os.path.join(REPO, "src", "bots_app.h"))):
        if name in out:
            out[name] = (out[name][0], value)
    for name, keys in re.findall(r'^BOTS_KBM_BIND\((\w+), "([^"]*)"', read(os.path.join(REPO, "src", "mnk_input.cpp")), re.M):
        out["kbm_" + name] = ("STRING", f'"{keys}"')
    return {k: (kind, CONSTANTS.get(v, v)) for k, (kind, v) in out.items()}


def catalog():
    with tempfile.TemporaryDirectory() as tmp:
        exe = os.path.join(tmp, "dump")
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-I", os.path.join(REPO, "src"),
                        os.path.join(REPO, "tools", "recomplauncher", "catalog_dump.cpp"),
                        os.path.join(REPO, "src", "setup", "settings_catalog.cpp"), "-o", exe], check=True)
        return json.loads(subprocess.run([exe], check=True, capture_output=True, text=True).stdout)


def slider_step(s):
    span = s["max"] - s["min"]
    return s["step"] or (50 if span >= 1000 else 1 if span >= 20 else 0.05 if span >= 1 else 0.01)


def setting(s, kind, default):
    """One catalog setting as a RecompLauncher row."""
    key = s["cvar"]
    quote = (lambda v: f'"{v}"') if kind == "STRING" else str
    group = s["page"] + (f": {s['group']}" if s["group"] else "")
    row = {"id": key, "label": s["label"], "group": group}
    # Tips for our own slider widget mean nothing in RecompLauncher's.
    help_text = re.sub(r"\s*Ctrl-click to type a value\.", "", s["help"]).strip()
    if help_text:
        row["help"] = help_text
    if s["page"] in ADVANCED_PAGES or s["group"] in ADVANCED_GROUPS:
        row["advanced"] = True
    if s["max"] > s["min"]:
        step = slider_step(s)
        # Always a decimal point: a TOML integer isn't a double.
        row["slider"] = {"key": key, "min": s["min"], "max": s["max"], "step": step,
                         "format": "%.1f" if step >= 1 else "%.2f"}
    elif s["choices"]:
        row["choices"] = [{"label": label, "set": {key: quote(value)}} for value, label in s["choices"]]
    elif kind == "BOOL":
        row["choices"] = [{"label": "Off", "set": {key: "false"}}, {"label": "On", "set": {key: "true"}}]
    else:
        sys.exit(f"{key}: a {kind} setting without choices or a slider; teach tools/recomplauncher/generate.py about it")
    if "choices" in row and default not in [c["set"][key] for c in row["choices"]]:
        sys.exit(f"{key}: the default {default} isn't one of its choices")
    row["defaults"] = {key: default}
    return row


def profile():
    known, rows, bindings = defaults(), [], []
    # Our own launcher has what RecompLauncher can't show; with this choice it opens before the game.
    rows.append({
        "id": "on_play", "label": "When you press Play", "group": "Start", "in": "args",
        "help": "Skullburglar's own launcher has the settings that can't be shown here: your co-op name, joining by "
                "address, and co-op in two windows.",
        "choices": [{"label": "Start the game", "args": []},
                    {"label": "Open Skullburglar's launcher first", "args": ["--launcher=true"]}]})
    for s in catalog():
        key = s["cvar"]
        if key in LEFT_OUT:
            continue
        if s["text"] or not s["page"]:
            sys.exit(f"{key}: RecompLauncher can't show it; add it to LEFT_OUT in tools/recomplauncher/generate.py")
        if key not in known:
            sys.exit(f"{key}: no default found; if the SDK defines it, add it to SDK_DEFAULTS")
        if s["binding"]:
            bindings.append(s)
        else:
            rows.append(setting(s, *known[key]))
    rows.append({
        "id": "keys", "label": "Keyboard and mouse keys", "group": "Controls: Key bindings",
        "bindings": {"separator": ",", "max": 3, "names": KEY_NAMES,
                     "actions": [{"label": s["label"], "key": s["cvar"]} for s in bindings]},
        "defaults": {s["cvar"]: known[s["cvar"]][1] for s in bindings}})
    # No "repo": the source and the downloads are in different projects, and a file naming another one is ignored.
    return {
        "$schema": "https://recomplauncher.com/schema/recomplauncher.json",
        "format": 1,
        "name": "Skullburglar",
        "inputs": [{
            "id": "game", "role": "game",
            "label": "Your 50 Cent: Blood on the Sand (Xbox 360) disc image (.iso) or extracted disc folder",
            "formats": [{"type": "file", "extensions": ["iso"]}, {"type": "folder"}],
            "check": {"file": "default.xex", "ids": ["5451083B"]},
            "extract": "xdvdfs"}],
        # The AppImage entry starts its AppRun once RecompLauncher has unpacked it; bots is the tarball's program.
        "start": {"program": ["bots.exe", "Skullburglar.app", "Skullburglar.AppImage", "bots"],
                  "args": ["--game_data_root={input:game}"],
                  "env": {"BOTS_DATA_DIR": "{data}"},
                  "opens": "game"},
        "config": [{"id": "main", "format": "toml", "file": [{"path": "{data}/user/bots.toml"}]}],
        "saves": ["{data}/user"],
        "folders": {"saves": [{"path": "{data}/user"}], "logs": [{"path": "{data}/logs"}]},
        "actions": [{"id": "logs", "label": "Open Logs Folder", "open": "logs"}],
        "settings": rows,
    }


def check_sdk(sdk):
    found = definitions(os.path.join(sdk, "src"))
    wrong = [f"{k}: SDK_DEFAULTS has {v}, the SDK has {found.get(k)}" for k, v in SDK_DEFAULTS.items() if found.get(k) != v]
    if wrong:
        sys.exit("tools/recomplauncher/generate.py is out of date:\n  " + "\n  ".join(wrong))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--check", action="store_true")
    ap.add_argument("--sdk", help="a patched SDK checkout (tools/ci/sdk.sh)")
    args = ap.parse_args()
    if args.sdk:
        check_sdk(args.sdk)
    text = json.dumps(profile(), indent=1, ensure_ascii=False) + "\n"
    if not args.check:
        with open(OUT, "w", encoding="utf-8") as f:
            f.write(text)
        print(f"wrote {os.path.relpath(OUT, REPO)}")
    elif not os.path.exists(OUT) or read(OUT) != text:
        sys.exit("packaging/recomplauncher.json is out of date: run python3 tools/recomplauncher/generate.py and commit it")
    else:
        print("packaging/recomplauncher.json is up to date")


if __name__ == "__main__":
    main()
