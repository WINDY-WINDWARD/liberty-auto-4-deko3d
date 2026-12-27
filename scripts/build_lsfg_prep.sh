#!/usr/bin/env bash
# Build the host LSFG-Deko3D cache preparer from source.
# It converts Lossless.dll shaders (SPIR-V, or DXBC from Lossless Scaling 3.3+)
# to GLSL, compiles them with uam, and writes cache/Deko3D entries.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORK="${GTA4_WORK_DIR:-$HOME/.cache/liberty-auto-4-deko3d}"
UPSTREAM="$WORK/upstream"
TOOLS="$WORK/tools"
HOST="$TOOLS/host"
BASE="$UPSTREAM/glue/rexglue-sdk-main"
SRC="$ROOT/scripts/native/lsfg_prepare"
LSFG="$ROOT/overlay/thirdparty/lsfg-deko3d"

say() { printf '\n== %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

command -v clang++ >/dev/null 2>&1 || die "missing 'clang++'; see docs/BUILDING.md"
for f in \
  "$HOST/uam/libuamlib.a" \
  "$HOST/spirv-cross/libspirv-cross-glsl.a" \
  "$HOST/spirv-cross/libspirv-cross-core.a"; do
  [ -f "$f" ] || die "missing $f. Run bash scripts/setup.sh first."
done
for f in \
  "$SRC/main.cpp" "$SRC/lsfg_dxbc.cpp" "$SRC/lsfg_translate.cpp" "$SRC/lsfg_prepare.cpp" \
  "$BASE/thirdparty/uam/uam_api.h" \
  "$BASE/thirdparty/MoltenVK/SPIRV-Cross/spirv_glsl.hpp"; do
  [ -f "$f" ] || die "missing $f. Run bash scripts/setup.sh first."
done

say "Build host LSFG cache preparer"
mkdir -p "$TOOLS"
clang++ -std=c++20 -O2 -pthread \
  -I"$LSFG/include" \
  -I"$BASE/thirdparty/uam" \
  -I"$BASE/thirdparty/MoltenVK/SPIRV-Cross" \
  -I"$SRC" \
  "$SRC/main.cpp" "$SRC/lsfg_dxbc.cpp" "$SRC/lsfg_translate.cpp" "$SRC/lsfg_prepare.cpp" \
  "$LSFG/src/cache_store.cpp" "$LSFG/src/cache_format.cpp" "$LSFG/src/image_graph.cpp" \
  "$LSFG/src/shader_set.cpp" "$LSFG/src/spirv_module.cpp" "$LSFG/src/pe_resources.cpp" \
  "$LSFG/src/dksh.cpp" "$LSFG/src/sha256.cpp" "$LSFG/src/error.cpp" \
  "$HOST/uam/libuamlib.a" \
  "$HOST/spirv-cross/libspirv-cross-glsl.a" "$HOST/spirv-cross/libspirv-cross-core.a" \
  -o "$TOOLS/lsfg-prep"
[ -x "$TOOLS/lsfg-prep" ] || die "lsfg-prep was not produced"
printf 'Built: %s\n' "$TOOLS/lsfg-prep"
