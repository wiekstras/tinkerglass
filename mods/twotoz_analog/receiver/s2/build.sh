#!/usr/bin/env bash
# Build the Sparrow2 hook .bin. Thin wrapper; the builder is host/recked_analog/s2build.py
# (clang + lld, or Zig from `pip install ziglang`; works the same from Windows without bash):
#   ./s2/build.sh                    -> build/rk_s2_hook_<id>.bin for every buildable profile
#   ./s2/build.sh g3_1600            -> just that one
#   DEMOD=my_demod ./s2/build.sh     -> build/rk_s2_hook_<id>_my_demod.bin (s2/demods/my_demod)
set -euo pipefail
cd "$(dirname "$0")/../host"
args=()
for id in "$@"; do args+=(--profile "$id"); done
exec "${PYTHON:-python3}" -m recked_analog.s2build build --demod "${DEMOD:-fm_atan}" "${args[@]}"
