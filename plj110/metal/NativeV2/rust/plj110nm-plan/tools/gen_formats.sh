#!/bin/sh
# Regenerates ../src/formats_v14.rs from the reference Mesa tree (host only, read-only use of Mesa).
set -eu
HERE="$(cd "$(dirname "$0")" && pwd)"
MESA="${MESA_SRC:-/root/ref/mesa}"
BUILD="${MESA_BUILD:-$MESA/build-plj110}"
T="$(mktemp -d)"
mkdir -p "$T/genxml"
awk 'NR>=189 && NR<=326' "$MESA/src/panfrost/lib/pan_texture.c" > "$T/clump.inc"
grep -q 'special_clump_formats\[PIPE_FORMAT_COUNT\]' "$T/clump.inc" && tail -1 "$T/clump.inc" | grep -q '^}' || { echo "pan_texture.c layout changed: update the clump line range" >&2; exit 1; }
python3 "$MESA/src/panfrost/genxml/gen_pack.py" "$MESA/src/panfrost/genxml/v14.xml" > "$T/genxml/v14_pack.h"
cc -std=gnu11 -w -DPAN_ARCH=14 -DUTIL_ARCH_LITTLE_ENDIAN=1 -DUTIL_ARCH_BIG_ENDIAN=0 -DHAVE_ENDIAN_H -I "$T" -I "$MESA/src/panfrost/lib" -I "$MESA/src/panfrost" -I "$MESA/src" -I "$MESA/include" \
   -I "$BUILD/src" -I "$MESA/src/panfrost/genxml" -I "$BUILD/src/panfrost/genxml" "$HERE/format_dump.c" \
   "$BUILD/src/util/libmesa_util.a" "$BUILD/src/c11/impl/libmesa_util_c11.a" -lm -lpthread -o "$T/dump"
"$T/dump" > "${1:-$HERE/../src/formats_v14.rs}"
rm -rf "$T"
