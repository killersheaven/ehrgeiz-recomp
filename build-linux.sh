#!/bin/sh
# Builds KLRS-011 Ehrgeiz (PS1 USA) natively for Linux using SDL2.
# Prereqs: cmake, ninja (or make), gcc/clang, libsdl2-dev.
set -e
cd "$(dirname "$0")"
GEN=Ninja; command -v ninja >/dev/null 2>&1 || GEN="Unix Makefiles"
cmake -S . -B build-linux -G "$GEN" -DCMAKE_BUILD_TYPE=Release -DUSE_SDL=ON
cmake --build build-linux -j"$(nproc 2>/dev/null || echo 4)"
echo "Built: build-linux/ehrgeiz_ez00 (run with --scale 2 --aspect 4:3)"
