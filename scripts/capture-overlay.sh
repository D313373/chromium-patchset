#!/usr/bin/env bash
# Captures a Chromium working tree as a full-file overlay.
#
# Lists every file that differs from BASE_COMMIT (committed or not, plus
# untracked source files) and copies into overlays/<N>/ each one that is
# not already identical to its newest copy in an earlier overlay.
# Line endings are compared without carriage returns.
#
# Runs on macOS's /bin/bash 3.2: no associative arrays or mapfile.
set -euo pipefail

usage() {
  echo "Usage: $0 --chromium-dir PATH --overlay N [--dry-run]"
  exit 2
}

CHROMIUM_DIR=""
OVERLAY=""
DRY_RUN=0
while [[ $# -gt 0 ]]; do
  case "$1" in
    --chromium-dir) [[ $# -ge 2 ]] || usage; CHROMIUM_DIR="$2"; shift 2 ;;
    --overlay) [[ $# -ge 2 ]] || usage; OVERLAY="$2"; shift 2 ;;
    --dry-run) DRY_RUN=1; shift ;;
    *) usage ;;
  esac
done
[[ -n "$CHROMIUM_DIR" && -n "$OVERLAY" ]] || usage
[[ "$OVERLAY" =~ ^[0-9]+$ ]] || { echo "error: --overlay must be a number" >&2; exit 2; }

ROOT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BASE_COMMIT="$(tr -d '[:space:]' < "$ROOT_DIR/BASE_COMMIT")"
OUT="$ROOT_DIR/overlays/$OVERLAY"
[[ ! -e "$OUT" ]] || { echo "error: $OUT already exists" >&2; exit 1; }

CHROMIUM_DIR="$(cd "$CHROMIUM_DIR" && pwd)"
git -C "$CHROMIUM_DIR" rev-parse --verify -q "$BASE_COMMIT^{commit}" >/dev/null || {
  echo "error: $CHROMIUM_DIR does not contain BASE_COMMIT $BASE_COMMIT" >&2
  exit 1
}

# Earlier overlays, newest first.
EARLIER="$(ls "$ROOT_DIR/overlays" | grep -E '^[0-9]+$' | awk -v n="$OVERLAY" '$1 < n' | sort -rn)"

LIST="$(mktemp)"
trap 'rm -f "$LIST"' EXIT
{
  git -C "$CHROMIUM_DIR" diff --name-only "$BASE_COMMIT"
  git -C "$CHROMIUM_DIR" ls-files --others --exclude-standard
} | grep -E '^(chrome|components|content|services|third_party/blink|ui|headless|gpu|cc|base|net|mojo)/' \
  | grep -vE '(^|/)out[^/]*/|\.(pyc|o|obj|a|so|dylib|dll|exe|pdb|log)$|/__pycache__/' \
  | sort -u > "$LIST"

copied=0; same=0; removed=0
COPIED_LIST=""
while IFS= read -r f; do
  if [[ ! -f "$CHROMIUM_DIR/$f" ]]; then
    echo "removed in tree (not captured): $f"
    removed=$((removed + 1))
    continue
  fi
  prev=""
  for n in $EARLIER; do
    if [[ -f "$ROOT_DIR/overlays/$n/$f" ]]; then prev="$ROOT_DIR/overlays/$n/$f"; break; fi
  done
  if [[ -n "$prev" ]] && cmp -s <(tr -d '\r' < "$prev") <(tr -d '\r' < "$CHROMIUM_DIR/$f"); then
    same=$((same + 1))
    continue
  fi
  copied=$((copied + 1))
  COPIED_LIST="$COPIED_LIST$f"$'\n'
  if [[ $DRY_RUN -eq 0 ]]; then
    mkdir -p "$OUT/$(dirname "$f")"
    cp -p "$CHROMIUM_DIR/$f" "$OUT/$f"
  fi
done < "$LIST"

if [[ $DRY_RUN -eq 0 && $copied -gt 0 ]]; then
  printf '%s' "$COPIED_LIST" > "$OUT/FILES.txt"
fi
printf '%s' "$COPIED_LIST"
echo "candidates=$(wc -l < "$LIST" | tr -d ' ') copied=$copied unchanged=$same removed=$removed"
[[ $DRY_RUN -eq 1 ]] && echo "(dry run: nothing written)"
exit 0
