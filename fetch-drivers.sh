#!/bin/bash
# Copy the in-tree driver sources we build as modules from the stblinux submodule into mod/ (git ignores the copies).
# So far only fuse, which the Mini's kernel lacks (the Roamio's has it built in).
# Usage: ./fetch-drivers.sh [-f]     a copy that was edited locally is kept, unless -f
# Then:  ./kbuild.sh mod/fuse CONFIG_FUSE_FS=m     -> mod/fuse/fuse.ko
set -e
cd "$(dirname "$0")"
K=stblinux/linux
[ -f $K/Makefile ] || git submodule update --init stblinux
mkdir -p mod/fuse
kept=0
for s in $K/fs/fuse/Makefile $K/fs/fuse/*.[ch]; do
  d=mod/fuse/$(basename "$s")
  if [ -e "$d" ] && ! cmp -s "$s" "$d" && [ "$1" != -f ]; then
    echo "kept $d: it differs from the source (-f overwrites it)"; kept=1
  else
    cmp -s "$s" "$d" || cp "$s" "$d"
  fi
done
[ $kept = 0 ] && echo "mod/fuse: sources in place"
