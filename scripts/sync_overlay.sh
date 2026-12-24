#!/usr/bin/env bash
# Fast developer helper: copy overlay files into an already prepared work tree
# without deleting generated inputs. Run setup.sh afterwards for a clean check.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORK="${GTA4_WORK_DIR:-$HOME/.cache/liberty-auto-4-deko3d}"
[ -d "$WORK/upstream/.git" ] || { echo "error: no prepared work tree at $WORK/upstream" >&2; exit 1; }
exec python3 "$ROOT/scripts/apply_overlay.py" --repo "$ROOT" --upstream "$WORK/upstream" --files-only
