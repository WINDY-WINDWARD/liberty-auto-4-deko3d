#!/usr/bin/env bash
# Prepare LSFG-Deko3D shader caches from your own Lossless Scaling DLL.
# Usage: scripts/prepare_lsfg.sh [--dll FILE] [--out DIR] [--flow 1|2|3|4]
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORK="${GTA4_WORK_DIR:-$HOME/.cache/liberty-auto-4-deko3d}"
TOOLS="$WORK/tools"
DLL=""
OUT="$ROOT/dist/lsfg/Cache/Deko3D"
FLOW=4

say() { printf '\n== %s\n' "$*"; }
die() { printf 'error: %s\n' "$*" >&2; exit 1; }
usage() {
  cat <<EOF
Usage: scripts/prepare_lsfg.sh [--dll FILE] [--out DIR] [--flow 1|2|3|4]

  --dll FILE   your own Lossless Scaling Lossless.dll (3.2.2 or older, or 3.3+)
  --out DIR    cache root to write (default: dist/lsfg/Cache/Deko3D)
  --flow N     optical-flow divisor: 1, 2, 3 or 4 (default: 4; 3 behaves as 4)
EOF
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --dll) [ "$#" -ge 2 ] || die "--dll needs a file"; DLL="$2"; shift 2 ;;
    --out) [ "$#" -ge 2 ] || die "--out needs a directory"; OUT="$2"; shift 2 ;;
    --flow) [ "$#" -ge 2 ] || die "--flow needs a number"; FLOW="$2"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) usage >&2; die "unknown argument: $1" ;;
  esac
done

case "$FLOW" in
  1|2|3|4) ;;
  *) die "--flow must be 1, 2, 3 or 4" ;;
esac

if [ -z "$DLL" ]; then
  for cand in \
    "/mnt/c/Program Files (x86)/Steam/steamapps/common/Lossless Scaling/Lossless.dll" \
    "/mnt/d/SteamLibrary/steamapps/common/Lossless Scaling/Lossless.dll"; do
    if [ -f "$cand" ]; then DLL="$cand"; break; fi
  done
fi
if [ -z "$DLL" ]; then
  usage >&2
  die "Lossless.dll not found. Pass --dll with the path to your own copy."
fi
[ -f "$DLL" ] || die "Lossless.dll not found: $DLL"

if [ ! -f "$WORK/state/setup-ok" ] && [ ! -f "$TOOLS/host/uam/libuamlib.a" ]; then
  die "host tools are not set up. Run bash scripts/setup.sh first."
fi
if [ ! -x "$TOOLS/lsfg-prep" ]; then
  bash "$ROOT/scripts/build_lsfg_prep.sh"
fi

say "Prepare LSFG cache from Lossless.dll"
mkdir -p "$OUT"
"$TOOLS/lsfg-prep" "$DLL" "$OUT" "$FLOW"

say "Done"
printf 'Cache root: %s\n' "$OUT"
printf 'Copy the Cache/Deko3D folders to the SD card:\n'
printf '  sdmc:/config/lsfg/Cache/Deko3D/Performance/\n'
printf '  sdmc:/config/lsfg/Cache/Deko3D/Quality/\n'
printf 'Then add to gta4.toml:\n'
printf '  deko3d_lsfg_mode = 1            # 30 -> 60 (2 = 25 -> 50, 3 = 20 -> 40)\n'
printf '  deko3d_lsfg_performance = true  # true uses Performance; false uses Quality\n'
printf '  deko3d_lsfg_flow = %s\n' "$FLOW"
printf '  deko3d_lsfg_max_height = 720\n'
printf 'The cache and Lossless.dll are user data. Do not commit them.\n'
