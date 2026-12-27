#!/usr/bin/env bash
# Prepare the upstream source tree and all host tools for a clean build.
# Run inside WSL (Windows) or on Linux. No game files are needed here.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
UPSTREAM_URL="https://github.com/vaduur/LibertyRecompAndroid.git"
UPSTREAM_PIN="7c97c58e1294331dffd617a5eb7267be55debdfc"
SPIRV_CROSS_PIN="41c2648c7d1d45b9c97922af2f6ad75e26802c29"
WORK="${GTA4_WORK_DIR:-$HOME/.cache/liberty-auto-4-deko3d}"
UPSTREAM="$WORK/upstream"
TOOLS="$WORK/tools"
JOBS="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"

say() { printf '\n== %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

for cmd in git cmake ninja clang clang++ python3 zstd; do
  command -v "$cmd" >/dev/null 2>&1 || die "missing '$cmd'. Install the prerequisites from docs/BUILDING.md."
done
if [ -z "${DEVKITPRO:-}" ]; then
  if [ -d /opt/devkitpro ]; then DEVKITPRO=/opt/devkitpro; else die "DEVKITPRO is not set. Install devkitPro devkitA64."; fi
fi
[ -x "$DEVKITPRO/devkitA64/bin/aarch64-none-elf-g++" ] || die "devkitA64 not found under $DEVKITPRO"
[ -f "$DEVKITPRO/tools/bin/nacptool" ] || die "nacptool not found under $DEVKITPRO/tools/bin"
[ -f "$DEVKITPRO/tools/bin/elf2nro" ] || die "elf2nro not found under $DEVKITPRO/tools/bin"
[ -f "$DEVKITPRO/libnx/switch.specs" ] || die "libnx not found under $DEVKITPRO"

mkdir -p "$WORK" "$WORK/bin" "$WORK/state" "$TOOLS"

fetch_repo() {
  local dir="$1" url="$2" commit="$3"
  if [ ! -d "$dir/.git" ]; then
    rm -rf "$dir"
    mkdir -p "$dir"
    git -C "$dir" init -q
    git -C "$dir" remote add origin "$url"
  fi
  if ! git -C "$dir" cat-file -e "$commit^{commit}" 2>/dev/null; then
    git -C "$dir" fetch --depth 1 origin "$commit" 2>/dev/null || git -C "$dir" fetch origin "$commit"
  fi
  git -C "$dir" checkout -q --detach "$commit"
}

say "Upstream source ($UPSTREAM_PIN)"
fetch_repo "$UPSTREAM" "$UPSTREAM_URL" "$UPSTREAM_PIN"
git -C "$UPSTREAM" reset -q --hard "$UPSTREAM_PIN"
git -C "$UPSTREAM" clean -q -fd

say "Pinned source dependencies"
SUBS="$(git -C "$UPSTREAM" config -f .gitmodules --get-regexp '\.path$' | awk '{print $2}' \
  | grep '^glue/rexglue-sdk-main/thirdparty/')"
# shellcheck disable=SC2086
git -C "$UPSTREAM" submodule update --init --depth 1 --jobs 4 -- \
  $SUBS tools/XenosRecomp tools/extract-xiso thirdparty/msdf-atlas-gen thirdparty/MoltenVK/SPIRV-Cross
git -C "$UPSTREAM/tools/XenosRecomp" submodule update --init --depth 1 -- \
  thirdparty/smol-v thirdparty/xxHash thirdparty/zstd thirdparty/fmt thirdparty/dxc-bin
fetch_repo "$UPSTREAM/glue/rexglue-sdk-main/thirdparty/MoltenVK/SPIRV-Cross" \
  "https://github.com/KhronosGroup/SPIRV-Cross.git" "$SPIRV_CROSS_PIN"

say "Apply port overlay and remove game-derived upstream files"
python3 "$ROOT/scripts/apply_overlay.py" --upstream "$UPSTREAM" --repo "$ROOT"

# Renut's host translator links the DXC binaries shipped by tools/XenosRecomp.
DXC_SRC="$UPSTREAM/tools/XenosRecomp/thirdparty/dxc-bin"
DXC_DST="$UPSTREAM/thirdparty/renut/reblue-XenosRecomp/thirdparty/dxc-bin"
[ -f "$DXC_SRC/bin/x64/dxc-linux" ] || die "missing $DXC_SRC/bin/x64/dxc-linux"
mkdir -p "$DXC_DST/bin/x64" "$DXC_DST/lib/x64"
cp -f "$DXC_SRC/bin/x64/dxc-linux" "$DXC_DST/bin/x64/"
cp -f "$DXC_SRC/lib/x64/libdxcompiler.so" "$DXC_DST/lib/x64/"
cat > "$TOOLS/dxc" <<EOF
#!/bin/sh
export LD_LIBRARY_PATH="$DXC_DST/lib/x64\${LD_LIBRARY_PATH:+:\$LD_LIBRARY_PATH}"
exec "$DXC_DST/bin/x64/dxc-linux" "\$@"
EOF
chmod +x "$TOOLS/dxc"

say "Apply pinned dependency patches"
python3 "$UPSTREAM/tools/setup_repo.py" --root "$UPSTREAM" --prepare-only

say "Build host tools (SPIRV-Cross, uam, XenosRecomp, rexglue, extract-xiso, lzxdelta, lsfg-prep)"
HOST="$TOOLS/host"
rm -rf "$HOST"
mkdir -p "$HOST"

cmake -S "$UPSTREAM/glue/rexglue-sdk-main/thirdparty/MoltenVK/SPIRV-Cross" -B "$HOST/spirv-cross" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DSPIRV_CROSS_ENABLE_TESTS=OFF -DSPIRV_CROSS_SHARED=OFF -DSPIRV_CROSS_ENABLE_C_API=OFF
cmake --build "$HOST/spirv-cross" --target spirv-cross -j "$JOBS"
cp -f "$HOST/spirv-cross/spirv-cross" "$TOOLS/spirv-cross"

cmake -S "$UPSTREAM/glue/rexglue-sdk-main/thirdparty/uam" -B "$HOST/uam" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
cmake --build "$HOST/uam" --target uam_tool -j "$JOBS"
UAM_BIN="$(find "$HOST/uam" -maxdepth 2 -type f -name uam | head -n 1)"
[ -n "$UAM_BIN" ] || die "uam tool was not produced"
cp -f "$UAM_BIN" "$TOOLS/uam"

cmake -S "$UPSTREAM/thirdparty/renut/reblue-XenosRecomp" -B "$HOST/xenosrecomp" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DXENOS_RECOMP_RENUT=ON -DXENOS_RECOMP_DXIL=OFF \
  -DXXHASH_BUILD_XXHSUM=OFF -DZSTD_BUILD_PROGRAMS=OFF -DZSTD_BUILD_TESTS=OFF -DZSTD_BUILD_SHARED=OFF
cmake --build "$HOST/xenosrecomp" --target XenosRecomp -j "$JOBS"
cp -f "$HOST/xenosrecomp/XenosRecomp/XenosRecomp" "$TOOLS/xenosrecomp"

cmake -S "$UPSTREAM/glue/rexglue-sdk-main" -B "$HOST/rexglue" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_C_FLAGS=-mssse3 -DCMAKE_CXX_FLAGS=-mssse3 -DREXGLUE_ENABLE_TRACY=OFF \
  -DREXGLUE_USE_VULKAN=ON -DREXGLUE_BUILD_TESTS=OFF
cmake --build "$HOST/rexglue" --target rexglue -j "$JOBS"
REX="$(find "$UPSTREAM/glue/rexglue-sdk-main/out" -maxdepth 2 -type f -name rexglue | head -n 1)"
[ -n "$REX" ] || die "rexglue host tool was not produced"
cp -f "$REX" "$TOOLS/rexglue"

XISO_SRC="$UPSTREAM/tools/extract-xiso"
if [ -f "$XISO_SRC/CMakeLists.txt" ]; then
  cmake -S "$XISO_SRC" -B "$HOST/extract-xiso" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
  cmake --build "$HOST/extract-xiso" -j "$JOBS"
  XISO_BIN="$(find "$HOST/extract-xiso" -maxdepth 3 -type f -name extract-xiso | head -n 1)"
else
  XISO_BIN=""
fi
[ -n "$XISO_BIN" ] || die "extract-xiso was not produced from $XISO_SRC"
cp -f "$XISO_BIN" "$TOOLS/extract-xiso"

MSPACK="$UPSTREAM/glue/rexglue-sdk-main/thirdparty/libmspack/libmspack/mspack"
clang -shared -fPIC -O2 -I"$MSPACK" -I"$ROOT/scripts/native" \
  "$ROOT/scripts/native/lzxdelta.cpp" "$MSPACK/lzxd.c" "$MSPACK/system.c" \
  -o "$TOOLS/liblzxdelta.so"

say "Build host LSFG cache preparer"
bash "$ROOT/scripts/build_lsfg_prep.sh"

printf '%s\n' "$UPSTREAM_PIN" > "$WORK/state/setup-ok"
rm -f "$WORK/state/inputs-ok"
say "Setup complete"
printf 'Work tree: %s\nHost tools: %s\nNext: scripts/prepare_inputs.sh --iso <game.iso> --tu8 <default.xexp>\n' \
  "$UPSTREAM" "$TOOLS"
