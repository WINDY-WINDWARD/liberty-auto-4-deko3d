#!/usr/bin/env bash
# Configure and build gta4nx.nro in the WSL/Linux work tree.
# Usage: scripts/build.sh [--iso FILE | --game-dir DIR] [--tu8 FILE] [--force] [--clean]
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORK="${GTA4_WORK_DIR:-$HOME/.cache/liberty-auto-4-deko3d}"
UPSTREAM="$WORK/upstream"
TOOLS="$WORK/tools"
BUILD="$WORK/build"
[ -n "${DEVKITPRO:-}" ] || { [ -d /opt/devkitpro ] && DEVKITPRO=/opt/devkitpro; }
export DEVKITPRO
if [ -z "${JOBS:-}" ]; then
  # Generated translation units can each need about 2 GB of RAM.
  JOBS="$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)"
  avail_mb="$(awk '/MemAvailable:/ {print int($2 / 1024)}' /proc/meminfo 2>/dev/null || echo 4096)"
  by_ram="$(( avail_mb / 2048 ))"
  [ "$by_ram" -lt 1 ] && by_ram=1
  [ "$by_ram" -lt "$JOBS" ] && JOBS="$by_ram"
fi

say() { printf '\n== %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }

if [ "${1:-}" = "--clean" ]; then
  rm -rf "$BUILD"
  shift
fi

for cmd in git cmake ninja clang clang++ python3 zstd; do
  command -v "$cmd" >/dev/null 2>&1 || die "missing '$cmd'; see docs/BUILDING.md"
done
[ -n "${DEVKITPRO:-}" ] && [ -x "$DEVKITPRO/devkitA64/bin/aarch64-none-elf-g++" ] \
  || die "devkitA64 not found. Set DEVKITPRO or install devkitPro at /opt/devkitpro"

if [ ! -f "$WORK/state/setup-ok" ]; then
  say "First-time setup"
  bash "$ROOT/scripts/setup.sh"
fi

if [ ! -f "$WORK/state/inputs-ok" ] || [ "${1:-}" != "" ]; then
  say "Prepare game inputs"
  python3 "$ROOT/scripts/prepare_inputs.py" --work "$WORK" "$@"
fi

say "Configure"
cmake -S "$UPSTREAM" -B "$BUILD" -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_TOOLCHAIN_FILE="$UPSTREAM/toolchains/switch-devkitA64.cmake" \
  -DDEVKITPRO="$DEVKITPRO" \
  -DGTA4_HOST_TOOLS_DIR="$TOOLS" \
  -DPython3_EXECUTABLE="$(command -v python3)"

say "Build gta4nx (jobs: $JOBS)"
cmake --build "$BUILD" --target gta4nx -j "$JOBS" -- -k 0

NRO="$(find "$BUILD" -type f -name gta4nx.nro | head -n 1)"
[ -n "$NRO" ] || die "gta4nx.nro was not produced"
mkdir -p "$ROOT/dist"
cp -f "$NRO" "$ROOT/dist/gta4nx.nro"
cp -f "$ROOT/config/gta4.toml" "$ROOT/dist/gta4.toml"
say "Build complete"
ls -lh "$ROOT/dist/gta4nx.nro" "$ROOT/dist/gta4.toml"
printf 'Deploy with: python3 scripts/deploy_nro.py --host <console-ip> --nro dist/gta4nx.nro --config dist/gta4.toml\n'
