#!/bin/sh
# tools/shaderc/preview.sh OUT.ppm 1280 800 160 60 0.5 [YAW PITCH DISTANCE]
set -e
root=$(cd "$(dirname "$0")/../.." && pwd)
out=$(realpath "$1"); shift
work=$(mktemp -d)
trap 'rm -rf "$work"' EXIT
cp "$root/user/shaders/screen.vert" "$work"
for name in surface path reuse filter show; do
    { echo "#version 410 core"; cat "$root/user/shaders/scene.glsl"; grep -v '^#include' "$root/user/shaders/$name.frag"; } > "$work/$name.frag"
done
cc -O2 -I"$root/user/robot" -o "$work/preview" "$root/tools/shaderc/preview.c" -lEGL -lGL -lm
cd "$work" && ./preview "$out" "$@"
