#!/system/bin/sh
# Device-side APFS container install (Android, root). Replaces the slow
# per-256-KiB adb loop of `apfs_userdata.py provision` with one local pass:
#
#   1. delete the old pinned APFS containers  DIR/iosapfs-*.img  (only those)
#   2. pinfile create DIR/iosapfs-system-data-1.img  SIZE  + chattr +i
#   3. stream the image (raw or .gz) into the file's own extents on DEV
#      with `pinfile rawwrite` (1 MiB O_DIRECT writes, extent-checked)
#   4. verify: pinfile rawhash == image sha256, pinned, immutable
#
# The APFS image itself still has to be built on the Mac (newfs_apfs /
# seed / seed-system); only ONE bulk transfer crosses USB:
#
#   img=plj110/out/apfs-full-system-r1/container.img
#   dir=/data/local/tmp/plj110-ios-pan92-20261027-1215     # parent of the root image
#   gzip -1 -c "$img" > "$img.gz"                      # zeros/free space compress away
#   adb push "$img.gz" "$dir/apfs-incoming.img.gz"
#   adb push plj110/tools/apfs_device_install.sh "$dir/"
#   adb shell su -c "sh $dir/apfs_device_install.sh --yes $dir $dir/apfs-incoming.img.gz \
#       $(stat -f %z "$img") $(python3 -c 'import json,sys;print(json.load(open(sys.argv[1]))["sha256"])' "$img.json")"
#   python3 -I plj110/tools/apfs_userdata.py adopt --root-manifest <base root manifest> \
#       --state-dir .local/plj110/apfs/<new dir> --image "$img" --yes
#
# `adopt` re-captures the new file's extents over adb, re-checks overlap with
# root/plugin/log/firmware files, re-verifies the raw hash and writes the
# private root manifest (apfs_policy) used by `build-usb-prelink.py --apfs`.
#
# WARNING: deleting the old containers returns their blocks to Android. Any
# boot.img built from an older manifest that maps them (apfs-b4..b7,
# apfs-full-root-code-r1, ...) must never be flashed again afterwards.
set -eu
set -o pipefail 2>/dev/null || true

DEV=${DEV:-/dev/block/sdc100}
NAME=iosapfs-system-data-1.img

die() { echo "apfs-install: $*" >&2; exit 1; }
# Android mksh arithmetic is 32-bit: do anything size-related in awk (doubles,
# exact below 2^53).
calc() { awk "BEGIN { printf \"%.0f\", ($1) }"; }

[ "${1:-}" = "--yes" ] || die "usage: $0 --yes DIR IMAGE[.gz] SIZE_BYTES SHA256 [--keep-input]"
[ $# -ge 5 ] || die "usage: $0 --yes DIR IMAGE[.gz] SIZE_BYTES SHA256 [--keep-input]"
DIR=$2 IMG=$3 SIZE=$4 SHA=$5 KEEP=${6:-}
[ "$(id -u)" = 0 ] || die "must run as root (su -c)"

PIN=$DIR/pinfile
TARGET=$DIR/$NAME
[ -x "$PIN" ] || die "no pinfile in $DIR"
[ -b "$DEV" ] || die "$DEV is not a block device"
[ -f "$IMG" ] || die "no image $IMG"
case $SIZE in *[!0-9]*|'') die "bad size $SIZE";; esac
case $SHA in *[!0-9a-f]*) die "bad sha256";; esac
[ ${#SHA} -eq 64 ] || die "bad sha256"
[ "$(calc "$SIZE % 2097152")" = 0 ] || die "size must be an even number of MiB"
MIB=$(calc "$SIZE / 1048576")
BLOCKS=$(calc "$SIZE / 4096")

case $IMG in
    *.gz) command -v zcat >/dev/null || die "no zcat on device; push the raw image instead"
          feed() { zcat "$IMG"; } ;;
    *)    [ "$(stat -c %s "$IMG")" = "$SIZE" ] || die "raw image size != $SIZE"
          feed() { cat "$IMG"; } ;;
esac

echo "== 1/4 delete old APFS containers in $DIR"
for f in "$DIR"/iosapfs-*.img; do
    [ -e "$f" ] || continue
    [ -L "$f" ] && die "refusing symlink $f"
    [ -f "$f" ] || die "not a regular file: $f"
    echo "   rm $f ($(stat -c %s "$f") B)"
    chattr -i "$f"
    rm -f "$f"
done
sync

echo "== 2/4 create pinned $TARGET ($MIB MiB)"
[ ! -e "$TARGET" ] || die "$TARGET still exists"
FREE=$(df -k "$DIR" | tail -n 1 | awk '{print $4}')
[ "$(calc "$FREE >= $SIZE / 1024 + 4194304")" = 1 ] || die "need size + 4 GiB free (have $FREE KiB)"
"$PIN" create "$TARGET" "$MIB"
chattr +i "$TARGET"
"$PIN" status "$TARGET" | grep -q ': pinned (GC move failures 0)' || die "not pinned"
lsattr "$TARGET" | awk '{print $1}' | grep -q i || die "not immutable"

echo "== 3/4 raw write (this is the long part; no USB involved)"
START=$(date +%s)
OUT=$(feed | "$PIN" rawwrite "$TARGET" "$DEV" all --yes)
echo "   $OUT  ($(( $(date +%s) - START )) s)"
case $OUT in *"wrote $BLOCKS blocks"*) ;; *) die "short write: $OUT";; esac
case $OUT in *"$SHA"*) ;; *) die "written stream sha256 != $SHA (truncated/corrupt input?)";; esac

echo "== 4/4 verify raw readback"
GOT=$("$PIN" rawhash "$TARGET" "$DEV")
case $GOT in *"$SHA  "*", first $SIZE bytes"*) ;; *) die "raw readback mismatch: $GOT";; esac
"$PIN" status "$TARGET" | grep -q ': pinned (GC move failures 0)' || die "lost pin"
lsattr "$TARGET" | awk '{print $1}' | grep -q i || die "lost immutable"

[ "$KEEP" = "--keep-input" ] || rm -f "$IMG"
echo "OK $TARGET $SIZE B sha256 $SHA, $("$PIN" extents "$TARGET" | head -n 1 | awk '{print $1}') extents"
echo "next (host): apfs_userdata.py adopt ... to capture extents and write the root manifest"
