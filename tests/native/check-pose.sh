#!/bin/sh
set -eu
cd "$(dirname "$0")/../.."
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
cc -std=c11 -Wall -Wextra -Werror -Wno-missing-field-initializers -Itools/xboxrecomp/src/d3d tests/native/pose_replay.c -lm -o "$out/replay"
"$out/replay"
c++ -std=c++17 -I. tests/native/pose_menu.cpp -o "$out/menu"
"$out/menu"
c++ -std=c++17 -I. tests/native/fps_modes12.cpp -o "$out/modes"
"$out/modes"
echo 'Pose replay, HUD model and FPS mode tests passed'
