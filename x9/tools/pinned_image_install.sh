#!/system/bin/sh
# Device-side (Android, root): copy one raw image that already lives on the
# phone into a NEW pinned+immutable file on userdata, through that file's own
# extents (pinfile rawwrite, O_DIRECT, extent-checked), then verify the raw
# readback hash. Never deletes or touches any other file; refuses an existing
# target. Used for the iOS 27 24A446 APFS containers (2026-12-12), whose images
# are downloaded and decrypted on the phone, so nothing crosses USB.
#
#   sh pinned_image_install.sh --yes PINFILE TARGET IMAGE
#
set -eu
DEV=${DEV:-/dev/block/sdc100}
die() { echo "pinned-install: $*" >&2; exit 1; }
calc() { awk "BEGIN { printf \"%.0f\", ($1) }"; }   # mksh arithmetic is 32-bit
[ "${1:-}" = "--yes" ] && [ $# -eq 4 ] || die "usage: $0 --yes PINFILE TARGET IMAGE"
PIN=$2 TARGET=$3 IMG=$4
[ "$(id -u)" = 0 ] || die "must run as root"
[ -x "$PIN" ] || die "no pinfile $PIN"
[ -b "$DEV" ] || die "$DEV is not a block device"
[ -f "$IMG" ] && [ ! -L "$IMG" ] || die "no regular image $IMG"
[ ! -e "$TARGET" ] && [ ! -L "$TARGET" ] || die "$TARGET already exists"
SIZE=$(stat -c %s "$IMG")
[ "$(calc "$SIZE % 2097152")" = 0 ] || die "image size $SIZE is not an even number of MiB"
MIB=$(calc "$SIZE / 1048576"); BLOCKS=$(calc "$SIZE / 4096")
echo "== 1/4 sha256 of $IMG ($SIZE B)"
SHA=$(sha256sum "$IMG" | awk '{print $1}')
echo "   $SHA"
FREE=$(df -k "$(dirname "$TARGET")" | tail -n 1 | awk '{print $4}')
[ "$(calc "$FREE >= $SIZE / 1024 + 4194304")" = 1 ] || die "need size + 4 GiB free (have $FREE KiB)"
echo "== 2/4 create pinned $TARGET ($MIB MiB)"
"$PIN" create "$TARGET" "$MIB"
chattr +i "$TARGET"
"$PIN" status "$TARGET" | grep -q ': pinned (GC move failures 0)' || die "not pinned"
lsattr "$TARGET" | awk '{print $1}' | grep -q i || die "not immutable"
echo "== 3/4 raw write"
OUT=$(cat "$IMG" | "$PIN" rawwrite "$TARGET" "$DEV" all --yes)
echo "$OUT"
case $OUT in *"wrote $BLOCKS blocks"*) ;; *) die "short write";; esac
case $OUT in *"$SHA"*) ;; *) die "written stream sha256 != $SHA";; esac
echo "== 4/4 verify raw readback"
GOT=$("$PIN" rawhash "$TARGET" "$DEV")
case $GOT in *"$SHA  "*", first $SIZE bytes"*) ;; *) die "raw readback mismatch: $GOT";; esac
"$PIN" status "$TARGET" | grep -q ': pinned (GC move failures 0)' || die "lost pin"
"$PIN" extents "$TARGET" --json > "$TARGET.extents.json"
echo "OK $TARGET $SIZE B sha256 $SHA"
