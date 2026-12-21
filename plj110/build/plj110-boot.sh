#!/bin/bash
# Internal PLJ110 iOS 27 recipe. Run via ./plj110.
set -eu
: "${DEVELOPER_DIR:?}"
d=$1
base=$d
phase() {
    echo "PLJ110 $1"
}
phase prepare
for item in UniXNU prepare.identity iig; do
    ln -s "$PWD/plj110/out/ios27-xnu-ram-r2/$item" "$base/$item"
done
name=$2
donor=plj110/out/ios27-xnu-kext-r1
W=$PWD/plj110/xnu/ios27
export CXX=/Library/Developer/CommandLineTools/usr/bin/clang++ PLJ110_PLJ110_EXTRA_PATCH="$W/0006-plj110-12377-fixes-r5.patch:\
$W/0007-plj110-platform-fault.patch:\
$W/0008-plj110-early-boot-serror.patch:\
$W/0009-plj110-pre-vm-serror.patch:\
$W/0010-plj110-reserved-dram-wcomb.patch:\
$W/0011-plj110-ramoops-atomic-publish.patch:\
$W/0012-plj110-boot-trace.patch:\
$W/0013-plj110-kext-start-trace.patch:\
$W/0014-plj110-trustcache-fallback.patch:\
$W/0015-plj110-pac-entry.patch:\
$W/0016-plj110-boot-cpu-register-order.patch:\
$W/0017-plj110-amfi-before-lockdown.patch:\
$W/0018-plj110-stock-kext-class-shadow.patch:\
$W/0019-plj110-legacy-userland-ipc-policy.patch:\
$W/0020-plj110-ios27-apfs-root.patch:\
$W/0021-plj110-storage-arm64e-vtable.patch:\
$W/0022-plj110-apfs-root-readonly-mount.patch:\
$W/0023-plj110-apfs-kernel-mounts.patch:\
$W/0024-plj110-systemos-union.patch:\
$W/0025-plj110-init-container-query.patch:\
$W/0026-plj110-process-container-query.patch:\
$W/0027-plj110-init-abort-trace.patch:\
$W/0028-plj110-public-lockdown-mode-state.patch:\
$W/0029-plj110-wifi-reserved-dram-wcomb.patch:\
$W/0030-plj110-session-directories.patch:\
$W/0031-plj110-container-parents.patch:\
$W/0032-plj110-container-dir-results.patch:\
$W/0033-plj110-container-classes-shutdown.patch:\
$W/0034-plj110-bounded-console-newline.patch:\
$W/0035-plj110-shutdown-apfs-root.patch:\
$W/0036-plj110-startup-service-samples.patch:\
$W/0037-plj110-sync-peer-apfs-flags.patch:\
$base/UniXNU/patches/xnu-12377/native-union-getattrlistbulk.patch:\
$base/UniXNU/patches/xnu-12377/native-union-lower-directory.patch:\
$base/UniXNU/patches/xnu-12377/native-union-statfs-fsid.patch:\
$base/UniXNU/patches/xnu-12377/native-union-readdir-eof.patch:\
$W/0038-plj110-csops-entitlement-report.patch:\
$W/0039-plj110-startup-evidence.patch:\
$W/0040-plj110-peer-identity-and-lock-owner.patch:\
$W/0041-plj110-xpc-connection-for-service.patch:\
$W/0042-plj110-grow-apfs-root.patch:\
$W/0043-plj110-panel-reserved-dram-wcomb.patch:\
$W/0044-plj110-metal-before-systemos.patch:\
$W/0045-plj110-24a446-setup-migration.patch:\
$W/0045b-plj110-migration-unseed.patch:\
$W/0046-plj110-d93-canvas.patch:\
$W/0047-plj110-disable-retention-default.patch:\
$W/0048-plj110-digitizer-wire.patch:\
$W/0049-plj110-d93-fullscreen.patch:\
$W/0052-plj110-bga-layer-and-early-fastboot.patch:\
$W/0053-plj110-shanghai-radio-scope.patch:\
$W/0054-plj110-d93-hal-arm64e.patch:\
$W/0055-plj110-d93-mav24-telephony.patch:\
$W/0056-plj110-d93-identity-mg-epoch.patch:\
$W/0057-plj110-mgwipe-after-data-mount.patch:\
$W/0058-plj110-d93-boot-preferences.patch:\
$W/0059-plj110-data-after-systemos.patch:\
$W/0060-plj110-data-mount-diagnostics.patch:\
$W/0061-plj110-data-device-probe.patch:\
$W/0062-plj110-data-volume-under-container.patch:\
$W/0063-plj110-amfi-userclient.patch:\
$W/0064-plj110-charging-eint-lease.patch:\
$W/0059-plj110-icon-budget-mav24-preboot.patch:\
$W/0064-plj110-eur20-apticket-shell.patch:\
$W/0065-plj110-appsync-data-and-usb-udid.patch:\
$W/0066-plj110-apfs-unencrypted-dataprotect.patch:\
$W/0067-plj110-d93-peripherals-setup.patch:\
$W/0071-plj110-duetexpertd-off.patch:\
$W/0080-plj110-union-traverse-nofollow.patch:\
$W/0081-plj110-union-root-fsid-attrlist.patch:\
$W/0082-plj110-rt-min-quantum-clamp.patch:\
$W/0083-plj110-storm-daemons-off.patch:\
$W/0084-plj110-sample-sched.patch:\
$W/0085-plj110-corefp-jit-rwx.patch:\
$W/0086-plj110-bg-app-inactive-floor.patch:\
$W/0087-plj110-ufs-mcq-irq.patch:\
$W/0088-plj110-unixnu385-generic-arm64.patch:\
$W/0089-plj110-upstream-probes.patch:\
$W/0090-plj110-stackshot-workqueue.patch:\
$W/0091-plj110-handoff-legacy-hal.patch:\
$W/0092-plj110-sileo-helper-upgrade.patch:\
$W/0093-plj110-cc-compat.patch:\
$W/0094-plj110-zero-copy-36bit.patch"
if command -v ccache >/dev/null && [[ ${PLJ110_CCACHE:-1} == 1 ]]; then
    export PLJ110_PLJ110_EXTRA_PATCH="$PLJ110_PLJ110_EXTRA_PATCH:$W/plj110-ccache.patch"
    export CCACHE="$(command -v ccache)"
fi
plj110/xnu/build-xnu.sh ios27 "${d##*/}" plj110-prepare > "$d/prepare.log"
id=$(basename "$(tail -1 "$d/prepare.log")")
[[ "$id" =~ ^plj110-[0-9a-f]{12}$ ]] || exit 1
echo "$id"
phase xnu
if [[ -n ${CCACHE:-} ]]; then
    export CCACHE_BASEDIR="$base"
    export CCACHE_STATSLOG="$d/ccache.stats"
    export PLJ110_DEBUG_MAP="-fdebug-prefix-map=$base/$id=/plj110/plj110"
fi
JOBS=${JOBS:-12} plj110/xnu/build-xnu.sh ios27 "${d##*/}" plj110
phase link
R=$base/$id/reference/obj/RELEASE_ARM64_PLJ110/mach.release.plj110.unstripped.noctf
python3 -I plj110/xnu/ios27/link-kext-kernel.py "$base" plj110 "$id" "$name"
phase prelink
python3.13 -I plj110/xnu/ios27/donor.py prelink --prelink "$donor/XnuPrelink" --kernel "$base/$id/kext-kernel-$name/kernel.macho" --reference "$donor/references-r1/kpi.macho" --secondary-reference "$R" --name ios27-24A446-fileset-plj110-$name
phase boot
boot=plj110/out/ios27-plj110-fileset-plj110-$name-boot-r1
mkdir "$boot"
cp plj110/out/ios27-24A446-fileset-plj110-$name/{kernel.macho,kernel.json} "$boot/"
cp .local/plj110/ios27/baseband/{Mav17-external.pack,baseband-firmware.json,baseband_firmware.h} "$boot/"
udid_args=()
if [[ -f .local/plj110/ios27/usb-mux-udid.txt ]]; then
    udid_args=(--usb-mux-udid-file .local/plj110/ios27/usb-mux-udid.txt)
else
    echo "WARNING: .local/plj110/ios27/usb-mux-udid.txt missing; mode-3 USB iSerial will not match lockdownd UniqueDeviceID and Finder pairing/Trust will fail (479). Read GetValue(UniqueDeviceID) from the device and save the observed 8-16 (D93) or 40-hex identifier there." >&2
fi
python3 -I plj110/build/build.py boot --kernel "$boot/kernel.macho" --boot-config plj110/build/boot-ios27.json --boot-arg plj110_initwait=8 --boot-arg plj110_metal_native=1 ${udid_args[@]+"${udid_args[@]}"} --name ios27-plj110-fileset-plj110-$name-boot-r1
wc -c "$boot/boot.img"
