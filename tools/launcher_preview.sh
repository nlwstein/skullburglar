#!/bin/sh
# Builds tools/launcher_preview.cpp (the launcher's menu without the game) and runs it:
#   tools/launcher_preview.sh <imgui dir> [launcher_preview arguments]
# <imgui dir>: Dear ImGui's sources at the SDK's version (the SDK checkout's thirdparty/imgui, or a clone of
# github.com/ocornut/imgui at v1.92.5). PREVIEW_BIN=<path> keeps the binary there.
# PREVIEW_REUSE=1: a binary already at PREVIEW_BIN is run as it is, not rebuilt (CI: 41 runs, one compile). Only for a fresh
# PREVIEW_BIN folder: nothing checks that the binary matches the sources.
set -eu
IMGUI=${1:?usage: tools/launcher_preview.sh <imgui dir> [arguments]}
shift
REPO=$(cd "$(dirname "$0")/.." && pwd)
BIN=${PREVIEW_BIN:-$(mktemp -d)/launcher_preview}
if [ "${PREVIEW_REUSE:-0}" != 1 ] || [ ! -x "$BIN" ]; then
  ${CXX:-c++} -std=c++20 -O2 -Wall -Werror -I "$REPO/src" -I "$IMGUI" \
    "$REPO/tools/launcher_preview.cpp" "$REPO/src/setup/launcher_menu.cpp" "$REPO/src/setup/launcher_shot.cpp" \
    "$REPO/src/setup/settings_catalog.cpp" "$REPO/src/setup/loading_screen.cpp" \
    "$IMGUI/imgui.cpp" "$IMGUI/imgui_draw.cpp" "$IMGUI/imgui_widgets.cpp" "$IMGUI/imgui_tables.cpp" \
    -o "$BIN"
fi
exec "$BIN" "$@"
