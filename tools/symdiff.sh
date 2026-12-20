#!/bin/bash
# Device kallsyms vs our vmlinux: score + per-CONFIG attribution (tivo-image tools/sym_diff.py).
# Usage: [VMDIR=dir] tools/symdiff.sh [tag] [out.md]     (after ./vmbuild.sh [tag])
#   default out.md: the tivo-image report (mini/kernel-sym-diff.md, which the config fragment cites)
#   for the pinned release's default tree; build/vm-<tag>/symdiff.md for anything else
cd "$(dirname "$0")/.."
. ./env.sh
TAG=${1:-$STBLINUX_TAG}
DEVKS=${DEVKS:-$HOME/tivo-image/mini/te4-21.11.1/kernel/kallsyms.txt}
T=${TOOLS:-$HOME/tivo-image/tools}
B=${VMDIR:-build/vm-$TAG}
if [ -z "$2" ] && [ -z "$VMDIR" ] && [ "$TAG" = "$STBLINUX_TAG" ]; then OUT=$HOME/tivo-image/mini/kernel-sym-diff.md
else OUT=${2:-$B/symdiff.md}; fi
[ -f $B/System.map ] && [ -f $B/.config ] || { echo "no $B/System.map or .config -> run ./vmbuild.sh $TAG" >&2; exit 1; }
python3 $T/roamio_symscore.py $DEVKS $B/System.map || exit 1
OUT=$(realpath -m "$OUT")
(cd $B && python3 $T/sym_diff.py $DEVKS System.map . .config "$OUT" > /dev/null 2> sym_diff.err) \
  || { echo "sym_diff.py failed:" >&2; tail -5 $B/sym_diff.err >&2; exit 1; }
grep -E '^## |^\| `' "$OUT" | awk -F'|' '/^## /{print; next} {printf "%-42s %-30s %5s %s\n", $2, $3, $4, substr($5,1,110)}'
