#!/bin/bash
# Compile the separate PLJ110 host reference from the pinned public XNU source.
set -euo pipefail
profile=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$profile/../../.." && pwd)
if [[ $# != 2 || ! "$1" =~ ^[a-zA-Z0-9][a-zA-Z0-9._-]*$ || ( "$2" != prepare && "$2" != build && "$2" != reference && "$2" != kext-kernel && "$2" != kext-kernel-release && "$2" != plj110-patches && "$2" != plj110-prepare && "$2" != plj110 ) ]]; then
    echo "usage: plj110/xnu/build-xnu.sh ios27 NAME {prepare|build|reference|kext-kernel|kext-kernel-release|plj110-patches|plj110-prepare|plj110}" >&2
    exit 2
fi
out="$root/plj110/out/$1"
unixnu="$out/UniXNU"
work="$unixnu/.cache/xnu-work"
unixnu_commit=7b1237932be1c66c85b39ddb702e1473deb1cc3b
xnu_commit=ac9718fb1af618d5ce8678d0dc6e8a58f252216f
ram_ranges="$root/plj110/kernel/src/osfmk/arm/pmap/plj110_ram_ranges.h"
identity() {
    shasum -a 256 < <(cat "$profile/port-kpi.py" "$profile/unixnu.series" "$profile/0001-plj110-native-16k.patch" \
        "$profile/0002-plj110-segmented-ram.patch" "$ram_ranges") | cut -d ' ' -f 1
}
# Resolve before plj110_identity: both build stages must hash and use the
# same final list. Do not opt pre-D93 diagnostics into a new device profile.
resolve_plj110_patches() {
    local path mode=${PLJ110_D93_DISPLAY:-native} d93=0 stretch=0 native=0 # native 418x920pt@3x 1254x2760 1:1 default; legacy stretch opt-in only
    extra_patches=()
    [[ -z "${PLJ110_PLJ110_EXTRA_PATCH:-}" ]] || IFS=: read -r -a extra_patches <<< "$PLJ110_PLJ110_EXTRA_PATCH"
    for path in ${extra_patches[@]+"${extra_patches[@]}"}; do
        case "${path##*/}" in
            0046-plj110-d93-canvas.patch) d93=1 ;;
            0049-plj110-d93-fullscreen.patch) stretch=1 ;;
            0070-plj110-d93-native-display.patch) native=1 ;;
        esac
    done
    if [[ $d93 == 0 ]]; then
        [[ $native == 0 ]] || { echo "0070 requires D93 patch 0046" >&2; return 2; }
        return 0
    fi
    case "$mode" in
        native) ;;
        legacy) [[ $native == 0 ]] || { echo "Remove explicit 0070 for legacy display" >&2; return 2; } ;;
        *) echo "PLJ110_D93_DISPLAY must be native or legacy" >&2; return 2 ;;
    esac
    if [[ $stretch == 0 ]]; then
        [[ $native == 0 ]] || { echo "Explicit 0070 must follow 0049" >&2; return 2; }
        extra_patches+=("$profile/0049-plj110-d93-fullscreen.patch")
    fi
    if [[ $mode == native && $native == 0 ]]; then
        extra_patches+=("$profile/0070-plj110-d93-native-display.patch")
    fi
}
case "$2" in
    plj110-prepare|plj110|plj110-patches) resolve_plj110_patches ;;
esac
# Offline preview of the same extra patches, without a prepared tree or build.
if [[ "$2" == plj110-patches ]]; then
    for path in ${extra_patches[@]+"${extra_patches[@]}"}; do printf '%s\n' "$path"; done
    exit 0
fi
if [[ "$2" == prepare ]]; then
    [[ ! -e "$out" ]] || { echo "Choose a fresh plj110/out name: $1" >&2; exit 1; }
    mkdir -p "$out"
    git init -q "$unixnu"
    git -C "$unixnu" fetch -q --depth 1 https://github.com/UniXNU/UniXNU.git "$unixnu_commit"
    git -C "$unixnu" checkout -q --detach FETCH_HEAD
    mkdir -p "$unixnu/refer" "$unixnu/.cache"
    git clone -q --depth 1 --branch xnu-12377.121.6         https://github.com/apple-oss-distributions/xnu.git "$unixnu/refer/xnu"
    [[ "$(git -C "$unixnu/refer/xnu" rev-parse HEAD)" == "$xnu_commit" ]]
    git clone -q --shared "$unixnu/refer/xnu" "$work"
    while IFS= read -r patch; do
        case "$patch" in ''|'#'*) continue;; esac
        git -C "$work" apply "$unixnu/patches/xnu-12377/$patch"
    done < "$profile/unixnu.series"
    git -C "$work" apply "$profile/0001-plj110-native-16k.patch"
    git -C "$work" apply "$profile/0002-plj110-segmented-ram.patch"
    cp "$ram_ranges" "$work/osfmk/arm/pmap/"
    python3 -I "$profile/port-kpi.py" "$unixnu"
    identity > "$out/prepare.identity"
    exit 0
fi
[[ -f "$out/prepare.identity" ]] || { echo "Run prepare first" >&2; exit 1; }
[[ "$(cat "$out/prepare.identity")" == "$(identity)" ]] || {
    echo "The patch series changed. Prepare a fresh output name." >&2; exit 1;
}
[[ "$(git -C "$unixnu" rev-parse HEAD)" == "$unixnu_commit" ]]
[[ "$(git -C "$work" rev-parse HEAD)" == "$xnu_commit" ]]
# PLJ110 (PLJ110 platform layer) on top of the prepared tree, in its own copy so the
# BCM2837 reference stays buildable. Overlay files are copied verbatim from
# plj110/kernel/src; 0004 carries the 12377 merge and everything else. Each input
# revision gets its own OUT/plj110-<identity> directory (work, generated, reference).
plj110_identity() {
    shasum -a 256 < <(cat "$out/prepare.identity" "$profile/plj110-overlay.list" "$profile/0004-plj110.patch" "$profile/0072-plj110-wifi-association-event.patch" "$profile/0073-plj110-non-cprotect-compat.patch" "$profile/0074-plj110-ktrace-bg-policy.patch" "$profile/0075-plj110-bindfs-stable-fsid-uuid.patch" "$profile/0076-plj110-owner-compat-inject.patch" "$profile/0077-plj110-union-root-checkdirs.patch" "$profile/0078-plj110-kqueue-wl-discover-only.patch" "$profile/0079-plj110-darwin26-clofork-fsctlat.patch" ${extra_patches[@]+"${extra_patches[@]}"}
        while IFS= read -r f; do cat "$root/plj110/kernel/src/$f"; done < "$profile/plj110-overlay.list"
        cat "$profile/0061-plj110-local-baseband.patch"
        printf '%s\n' "$bb_identity"
        cat "$root"/plj110/kernel/generated/*) | cut -d ' ' -f 1
}
if [[ "$2" == plj110-prepare || "$2" == plj110 ]]; then
    source "$profile/plj110-baseband.sh"
    bb_source="$root/plj110/baseband/qcom/baseband"
    bb_identity=$(plj110_bb_identity "$bb_source")
    plj110_id=$(plj110_identity)
    plj110_dir="$out/plj110-${plj110_id:0:12}"
    plj110="$plj110_dir/work"
fi
if [[ "$2" == plj110-prepare ]]; then
    [[ ! -e "$plj110_dir" ]] || { echo "Already prepared: $plj110_dir" >&2; exit 1; }
    mkdir -p "$plj110"
    rsync -a --exclude .git "$work/" "$plj110/"
    while IFS= read -r f; do
        mkdir -p "$plj110/$(dirname "$f")"
        cp "$root/plj110/kernel/src/$f" "$plj110/$f"
    done < "$profile/plj110-overlay.list"
    # Own repository: git apply skips paths when run inside the main checkout.
    git -C "$plj110" init -q
    git -C "$plj110" apply --whitespace=nowarn "$profile/0004-plj110.patch"
    # UniXNU PR #381 generic patches + owner-compat-inject (ios-auth-compat),
    # then PR #377 rootvnode/checkdirs, #372 NOTE_WL discover-only, #373 clofork/fsctlat.
    for x in 0072-plj110-wifi-association-event 0073-plj110-non-cprotect-compat 0074-plj110-ktrace-bg-policy 0075-plj110-bindfs-stable-fsid-uuid 0076-plj110-owner-compat-inject 0077-plj110-union-root-checkdirs 0078-plj110-kqueue-wl-discover-only 0079-plj110-darwin26-clofork-fsctlat; do git -C "$plj110" apply --whitespace=nowarn "$profile/$x.patch"; done
    # Optional diagnostic patch on top (e.g. 0005-plj110-bootdiag.patch); part of the identity.
    for x in ${extra_patches[@]+"${extra_patches[@]}"}; do git -C "$plj110" apply --whitespace=nowarn "$x"; done
    plj110_bb_stage "$bb_source" "$plj110_dir" "$bb_identity"
    rm -rf "$plj110/.git"
    # Firmware and table includes generated by the 8796 flow (plj110/build/build.py),
    # found as $(SRCROOT)/../generated. Blobs leave __TEXT: the fileset keeps
    # native __TEXT in a small donor hole, while __DATA may move to the
    # collection tail (xnuprelink-plj110.patch).
    mkdir "$plj110_dir/generated"
    for f in "$root"/plj110/kernel/generated/*; do
        sed 's/\.section __TEXT,__const/.section __DATA,__plj110fw/' "$f" > "$plj110_dir/generated/${f##*/}"
    done
    echo "$plj110_id" > "$plj110_dir/identity"
    echo "$plj110_dir"
    exit 0
fi
export DEVELOPER_DIR="${DEVELOPER_DIR:-/Users/tosasitill/Downloads/Xcode.app/Contents/Developer}"
export UNIXNU_PATCH_LIST="$profile/unixnu.series"
export UNIXNU_XNU_TAG=xnu-12377.121.6 UNIXNU_XNU_COMMIT="$xnu_commit"
export UNIXNU_XNU_VERSION=12377.121.6 UNIXNU_XNU_DARWIN=25.5.0
export UNIXNU_XNU_ARCH=arm64e UNIXNU_IOS_VERSION=27.0
export UNIXNU_DRIVERKIT_TAG=xnu-12377.121.6 UNIXNU_TRUSTCACHE_TAG=xnu-8796.101.5
export UNIXNU_LIBPLATFORM_TAG=libplatform-375.120.2 UNIXNU_LIBDISPATCH_TAG=libdispatch-1542.100.32
export UNIXNU_AVAILABILITYVERSIONS_TAG=AvailabilityVersions-157.2
export XNU_BOOTSTRAP=1 XNU_CRYPTO_BOOTSTRAP=prelinked XNU_KERNEL_CHAINED_FIXUPS=0
# Keep Xcode 15 SDK and linker selection while using newer host generators.
clt=/Library/Developer/CommandLineTools/usr
export CC="${CC:-$clt/bin/clang}" CXX="${CXX:-$clt/bin/clang++}"
export MIG="${MIG:-$clt/bin/mig}" MIGCOM="${MIGCOM:-$clt/libexec/migcom}"
case "$2" in
    kext-kernel) exec python3 -I "$profile/link-kext-kernel.py" "$out" development ;;
    kext-kernel-release) exec python3 -I "$profile/link-kext-kernel.py" "$out" release ;;
esac
if [[ -z "${IIG:-}" ]]; then
    iig_commit=ea6d147d668ca15d490da638012243fcd705f30d
    llvm="${PLJ110_LLVM22:-/opt/homebrew/opt/llvm@22}"
    if [[ ! -x "$out/iig" ]]; then
        git init -q "$out/iig-port"
        git -C "$out/iig-port" fetch -q --depth 1 https://github.com/Nyktis/iig-port "$iig_commit"
        git -C "$out/iig-port" checkout -q --detach FETCH_HEAD
        "$llvm/bin/clang++" -std=c++17 -I"$llvm/include" "$out/iig-port/iig.cpp" \
            -L"$llvm/lib" "-Wl,-rpath,$llvm/lib" -lclang -o "$out/iig"
    fi
    export IIG="$out/iig"
fi
if [[ "$2" == plj110 ]]; then
    [[ -f "$plj110_dir/identity" ]] || { echo "Run plj110-prepare first (PLJ110 inputs changed)." >&2; exit 1; }
    [[ ! -e "$plj110_dir/reference" ]] || { echo "Already built: $plj110_dir/reference" >&2; exit 1; }
    export KERNEL_SDKROOT="$unixnu/.cache/fakeroot"
    export XNU_AVAILABILITY_PL="$KERNEL_SDKROOT/usr/local/libexec/availability.pl"
    [[ -f "$KERNEL_SDKROOT/usr/local/lib/kernel/libfirehose_kernel.a" ]] || {
        echo "Build the DEVELOPMENT kernel first to prepare the XNU SDK." >&2
        exit 1
    }
    release="$plj110_dir/reference"
    exec make -C "$plj110" build SDKROOT=iphoneos ARCH_CONFIGS=ARM64 \
        MACHINE_CONFIGS=PLJ110 KERNEL_CONFIGS=RELEASE \
        ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG=arm64e LARGE_MEMORY_DEFINE=-UARM_LARGE_MEMORY \
        ARM64_LINK_ADDR=0xfffffff007004000 ARM64_PLKSEG_ADDR=0xfffffff004004000 \
        'DEPLOYMENT_TARGET_FLAGS=-miphoneos-version-min=27.0 -DXNU_TARGET_OS_IOS' \
        'DEPLOYMENT_LINKER_FLAGS=-Wl,-ios_version_min,27.0' \
        RC_DARWIN_KERNEL_VERSION=25.5.0 RC_ProjectSourceVersion=12377.121.6 \
        BUILD_LTO=0 BOUND_CHECKS=0 BUILD_WERROR=0 \
        LDFLAGS_KERNEL_ONLY_CONFIG_RELEASEARM64= \
        "CFLAGS_EXTRA=${PLJ110_DEBUG_MAP:-} -Wno-reserved-identifier -Wno-pre-c11-compat -Wno-missing-designated-field-initializers -Wno-suggest-override -Wno-unnecessary-virtual-specifier -Wno-suggest-destructor-override -Wno-ms-bitfield-padding" \
        XNU_KERNEL_CHAINED_FIXUPS=0 MAKEJOBS="-j${JOBS:-4}" \
        OBJROOT="$release/obj" SYMROOT="$release/sym" DSTROOT="$release/dst"
fi
if [[ "$2" == reference ]]; then
    export KERNEL_SDKROOT="$unixnu/.cache/fakeroot"
    export XNU_AVAILABILITY_PL="$KERNEL_SDKROOT/usr/local/libexec/availability.pl"
    [[ -f "$KERNEL_SDKROOT/usr/local/lib/kernel/libfirehose_kernel.a" ]] || {
        echo "Build the DEVELOPMENT kernel first to prepare the XNU SDK." >&2
        exit 1
    }
    lto="${PLJ110_IOS27_REFERENCE_LTO:-0}"
    set --
    case "$lto" in
        0) release="$out/release-reference" ;;
        1) release="$out/release-reference-lto"
           # The intermediate ld -r omits DEPLOYMENT_LINKER_FLAGS.
           set -- 'LDFLAGS_KERNEL_LTO=-miphoneos-version-min=27.0 -Wl,-mllvm,-inline-threshold=100 $(REMARKS_FLAGS)' ;;
        *) echo "PLJ110_IOS27_REFERENCE_LTO must be 0 or 1" >&2; exit 2 ;;
    esac
    exec make -C "$work" build SDKROOT=iphoneos ARCH_CONFIGS=ARM64 \
        MACHINE_CONFIGS=BCM2837 KERNEL_CONFIGS=RELEASE \
        ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG=arm64e LARGE_MEMORY_DEFINE=-UARM_LARGE_MEMORY \
        ARM64_LINK_ADDR=0xfffffff007004000 ARM64_PLKSEG_ADDR=0xfffffff004004000 \
        'DEPLOYMENT_TARGET_FLAGS=-miphoneos-version-min=27.0 -DXNU_TARGET_OS_IOS' \
        'DEPLOYMENT_LINKER_FLAGS=-Wl,-ios_version_min,27.0' \
        RC_DARWIN_KERNEL_VERSION=25.5.0 RC_ProjectSourceVersion=12377.121.6 \
        BUILD_LTO="$lto" "$@" BOUND_CHECKS=0 BUILD_WERROR=0 \
        LDFLAGS_KERNEL_ONLY_CONFIG_RELEASEARM64= \
        "CFLAGS_EXTRA=${PLJ110_IOS27_REFERENCE_CFLAGS--Wno-reserved-identifier -Wno-pre-c11-compat -Wno-missing-designated-field-initializers -Wno-suggest-override -Wno-unnecessary-virtual-specifier -Wno-suggest-destructor-override -Wno-ms-bitfield-padding}" \
        XNU_KERNEL_CHAINED_FIXUPS=0 MAKEJOBS="-j${JOBS:-4}" \
        OBJROOT="$release/obj" SYMROOT="$release/sym" DSTROOT="$release/dst"
fi
# The installed Xcode can build tools but its project loader aborts on Firehose.
export PLJ110_FIREHOSE_BUILD="$profile/firehose.sh"
upstream="$unixnu/scripts/build-xnu-4k-baseline.sh"
runner="$unixnu/scripts/plj110-host-reference.sh"
grep -Fq 'bash scripts/build-firehose.sh' "$upstream"
sed 's@bash scripts/build-firehose.sh@bash "$PLJ110_FIREHOSE_BUILD" "$ROOT"@' "$upstream" > "$runner"
exec bash "$runner"
