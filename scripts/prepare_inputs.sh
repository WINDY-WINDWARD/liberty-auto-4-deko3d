#!/usr/bin/env bash
# Wrapper around scripts/prepare_inputs.py. See docs/INPUTS.md.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORK="${GTA4_WORK_DIR:-$HOME/.cache/liberty-auto-4-deko3d}"
exec python3 "$ROOT/scripts/prepare_inputs.py" --work "$WORK" "$@"
