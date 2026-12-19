#!/system/bin/sh
# PLJ110 boot record capture: /sys/fs/pstore is consumed/zapped by Android's own
# services minutes (sometimes seconds) after mount, so the HelioDarwin record
# must be copied the moment pstore is mounted.
mkdir -p /data/local/tmp/plj110boot
cp /sys/fs/pstore/* /data/local/tmp/plj110boot/ 2>/dev/null
chmod 644 /data/local/tmp/plj110boot/* 2>/dev/null
