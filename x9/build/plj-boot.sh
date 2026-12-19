#!/bin/bash
# Internal PLJ110 iOS 27 recipe. Run via ./plj.
set -eu
: "${DEVELOPER_DIR:?}"
d=$1
base=$d
phase() {
    echo "PLJ $1"
}
phase prepare
for item in UniXNU prepare.identity iig; do
    ln -s "$PWD/x9/out/ios27-xnu-ram-r1/$item" "$base/$item"
done
name=$2
donor=x9/out/ios27-xnu-kext-r1
W=$PWD/x9/xnu/ios27
export CXX=/Library/Developer/CommandLineTools/usr/bin/clang++ X9_SWEET_EXTRA_PATCH="$W/0006-x9-sweet-12377-fixes-r5.patch:\
$W/0007-x9-platform-fault.patch:\
$W/0008-x9-early-boot-serror.patch:\
$W/0009-x9-pre-vm-serror.patch:\
$W/0010-x9-reserved-dram-wcomb.patch:\
$W/0011-x9-ramoops-atomic-publish.patch:\
$W/0012-x9-boot-trace.patch:\
$W/0013-x9-kext-start-trace.patch:\
$W/0014-x9-trustcache-fallback.patch:\
$W/0015-x9-sweet-pac-entry.patch:\
$W/0016-x9-sweet-boot-cpu-register-order.patch:\
$W/0017-x9-sweet-amfi-before-lockdown.patch:\
$W/0018-x9-sweet-stock-kext-class-shadow.patch:\
$W/0019-x9-sweet-legacy-userland-ipc-policy.patch:\
$W/0020-x9-sweet-ios27-apfs-root.patch:\
$W/0021-x9-sweet-storage-arm64e-vtable.patch:\
$W/0022-x9-sweet-apfs-root-readonly-mount.patch:\
$W/0023-x9-sweet-apfs-kernel-mounts.patch:\
$W/0024-x9-sweet-systemos-union.patch:\
$W/0025-x9-sweet-init-container-query.patch:\
$W/0026-x9-sweet-process-container-query.patch:\
$W/0027-x9-sweet-init-abort-trace.patch:\
$W/0028-x9-public-lockdown-mode-state.patch:\
$W/0029-x9-wifi-reserved-dram-wcomb.patch:\
$W/0030-x9-session-directories.patch:\
$W/0031-x9-container-parents.patch:\
$W/0032-x9-container-dir-results.patch:\
$W/0033-x9-container-classes-shutdown.patch:\
$W/0034-x9-bounded-console-newline.patch:\
$W/0035-x9-shutdown-apfs-root.patch:\
$W/0036-x9-startup-service-samples.patch:\
$W/0037-x9-sync-peer-apfs-flags.patch:\
$base/UniXNU/patches/xnu-12377/native-union-getattrlistbulk.patch:\
$base/UniXNU/patches/xnu-12377/native-union-lower-directory.patch:\
$base/UniXNU/patches/xnu-12377/native-union-statfs-fsid.patch:\
$base/UniXNU/patches/xnu-12377/native-union-readdir-eof.patch:\
$W/0038-x9-csops-entitlement-report.patch:\
$W/0039-x9-startup-evidence.patch:\
$W/0040-x9-peer-identity-and-lock-owner.patch:\
$W/0041-x9-xpc-connection-for-service.patch:\
$W/0042-x9-grow-apfs-root.patch:\
$W/0043-x9-panel-reserved-dram-wcomb.patch:\
$W/0044-x9-metal-before-systemos.patch:\
$W/0045-x9-24a446-setup-migration.patch:\
$W/0045b-x9-migration-unseed.patch:\
$W/0046-x9-d93-canvas.patch:\
$W/0047-x9-disable-retention-default.patch:\
$W/0048-x9-digitizer-wire.patch:\
$W/0049-x9-d93-fullscreen.patch:\
$W/0052-x9-bga-layer-and-early-fastboot.patch:\
$W/0053-x9-shanghai-radio-scope.patch:\
$W/0054-x9-d93-hal-arm64e.patch:\
$W/0055-x9-d93-mav24-telephony.patch:\
$W/0056-x9-d93-identity-mg-epoch.patch:\
$W/0057-x9-mgwipe-after-data-mount.patch:\
$W/0058-x9-d93-boot-preferences.patch:\
$W/0059-x9-data-after-systemos.patch:\
$W/0060-x9-data-mount-diagnostics.patch:\
$W/0061-x9-data-device-probe.patch:\
$W/0062-x9-data-volume-under-container.patch:\
$W/0063-x9-amfi-userclient.patch:\
$W/0064-x9-charging-eint-lease.patch:\
$W/0059-x9-icon-budget-mav24-preboot.patch:\
$W/0064-x9-eur20-apticket-shell.patch:\
$W/0065-x9-appsync-data-and-usb-udid.patch:\
$W/0066-x9-apfs-unencrypted-dataprotect.patch:\
$W/0067-x9-d93-peripherals-setup.patch:\
$W/0071-x9-duetexpertd-off.patch:\
$W/0080-x9-union-traverse-nofollow.patch:\
$W/0081-x9-union-root-fsid-attrlist.patch:\
$W/0082-x9-rt-min-quantum-clamp.patch:\
$W/0083-x9-storm-daemons-off.patch:\
$W/0084-x9-sample-sched.patch:\
$W/0085-x9-corefp-jit-rwx.patch"
if command -v ccache >/dev/null && [[ ${PLJ_CCACHE:-1} == 1 ]]; then
    export X9_SWEET_EXTRA_PATCH="$X9_SWEET_EXTRA_PATCH:$W/plj-ccache.patch"
    export CCACHE="$(command -v ccache)"
fi
x9/xnu/build-xnu.sh ios27 "${d##*/}" sweet-prepare > "$d/prepare.log"
id=$(basename "$(tail -1 "$d/prepare.log")")
[[ "$id" =~ ^sweet-[0-9a-f]{12}$ ]] || exit 1
echo "$id"
phase xnu
if [[ -n ${CCACHE:-} ]]; then
    export CCACHE_BASEDIR="$base"
    export CCACHE_STATSLOG="$d/ccache.stats"
    export X9_DEBUG_MAP="-fdebug-prefix-map=$base/$id=/x9/sweet"
fi
JOBS=${JOBS:-12} x9/xnu/build-xnu.sh ios27 "${d##*/}" sweet
phase link
R=$base/$id/reference/obj/RELEASE_ARM64_SWEET/mach.release.sweet.unstripped.noctf
python3 -I x9/xnu/ios27/link-kext-kernel.py "$base" sweet "$id" "$name"
phase prelink
python3.13 -I x9/xnu/ios27/donor.py prelink --prelink "$donor/XnuPrelink" --kernel "$base/$id/kext-kernel-$name/kernel.macho" --reference "$donor/references-r1/kpi.macho" --secondary-reference "$R" --name ios27-24A446-fileset-sweet-$name
phase boot
boot=x9/out/ios27-x9-fileset-sweet-$name-boot-r1
mkdir "$boot"
cp x9/out/ios27-24A446-fileset-sweet-$name/{kernel.macho,kernel.json} "$boot/"
cp .local/x9/ios27/baseband/{Mav17-external.pack,baseband-firmware.json,baseband_firmware.h} "$boot/"
udid_args=()
if [[ -f .local/x9/ios27/usb-mux-udid.txt ]]; then
    udid_args=(--usb-mux-udid-file .local/x9/ios27/usb-mux-udid.txt)
else
    echo "WARNING: .local/x9/ios27/usb-mux-udid.txt missing; mode-3 USB iSerial will not match lockdownd UniqueDeviceID and Finder pairing/Trust will fail (479). Read GetValue(UniqueDeviceID) from the device and save the observed 8-16 (D93) or 40-hex identifier there." >&2
fi
python3 -I x9/build/build.py boot --kernel "$boot/kernel.macho" --boot-config x9/build/boot-ios27.json --boot-arg x9_initwait=8 --boot-arg x9_metal_native=1 ${udid_args[@]+"${udid_args[@]}"} --name ios27-x9-fileset-sweet-$name-boot-r1
wc -c "$boot/boot.img"
