#!/bin/bash
# Compile the separate X9 host reference from the pinned public XNU source.
set -euo pipefail
profile=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$profile/../../.." && pwd)
if [[ $# != 2 || ! "$1" =~ ^[a-zA-Z0-9][a-zA-Z0-9._-]*$ || ( "$2" != prepare && "$2" != build && "$2" != reference && "$2" != kext-kernel && "$2" != kext-kernel-release ) ]]; then
    echo "usage: x9/xnu/build-xnu.sh ios27 NAME {prepare|build|reference|kext-kernel|kext-kernel-release}" >&2
    exit 2
fi
out="$root/x9/out/$1"
unixnu="$out/UniXNU"
work="$unixnu/.cache/xnu-work"
unixnu_commit=7b1237932be1c66c85b39ddb702e1473deb1cc3b
xnu_commit=ac9718fb1af618d5ce8678d0dc6e8a58f252216f
ram_ranges="$root/x9/kernel/src/osfmk/arm/pmap/x9_ram_ranges.h"
identity() {
    shasum -a 256 < <(cat "$profile/port-kpi.py" "$profile/unixnu.series" "$profile/0001-x9-native-16k.patch" \
        "$profile/0002-x9-segmented-ram.patch" "$ram_ranges") | cut -d ' ' -f 1
}
if [[ "$2" == prepare ]]; then
    [[ ! -e "$out" ]] || { echo "Choose a fresh x9/out name: $1" >&2; exit 1; }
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
    git -C "$work" apply "$profile/0001-x9-native-16k.patch"
    git -C "$work" apply "$profile/0002-x9-segmented-ram.patch"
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
    llvm="${X9_LLVM22:-/opt/homebrew/opt/llvm@22}"
    if [[ ! -x "$out/iig" ]]; then
        git init -q "$out/iig-port"
        git -C "$out/iig-port" fetch -q --depth 1 https://github.com/Nyktis/iig-port "$iig_commit"
        git -C "$out/iig-port" checkout -q --detach FETCH_HEAD
        "$llvm/bin/clang++" -std=c++17 -I"$llvm/include" "$out/iig-port/iig.cpp" \
            -L"$llvm/lib" "-Wl,-rpath,$llvm/lib" -lclang -o "$out/iig"
    fi
    export IIG="$out/iig"
fi
if [[ "$2" == reference ]]; then
    export KERNEL_SDKROOT="$unixnu/.cache/fakeroot"
    export XNU_AVAILABILITY_PL="$KERNEL_SDKROOT/usr/local/libexec/availability.pl"
    [[ -f "$KERNEL_SDKROOT/usr/local/lib/kernel/libfirehose_kernel.a" ]] || {
        echo "Build the DEVELOPMENT kernel first to prepare the XNU SDK." >&2
        exit 1
    }
    lto="${X9_IOS27_REFERENCE_LTO:-0}"
    set --
    case "$lto" in
        0) release="$out/release-reference" ;;
        1) release="$out/release-reference-lto"
           # The intermediate ld -r omits DEPLOYMENT_LINKER_FLAGS.
           set -- 'LDFLAGS_KERNEL_LTO=-miphoneos-version-min=27.0 -Wl,-mllvm,-inline-threshold=100 $(REMARKS_FLAGS)' ;;
        *) echo "X9_IOS27_REFERENCE_LTO must be 0 or 1" >&2; exit 2 ;;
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
        "CFLAGS_EXTRA=${X9_IOS27_REFERENCE_CFLAGS--Wno-reserved-identifier -Wno-pre-c11-compat -Wno-missing-designated-field-initializers -Wno-suggest-override -Wno-unnecessary-virtual-specifier -Wno-suggest-destructor-override -Wno-ms-bitfield-padding}" \
        XNU_KERNEL_CHAINED_FIXUPS=0 MAKEJOBS="-j${JOBS:-4}" \
        OBJROOT="$release/obj" SYMROOT="$release/sym" DSTROOT="$release/dst"
fi
# The installed Xcode can build tools but its project loader aborts on Firehose.
export X9_FIREHOSE_BUILD="$profile/firehose.sh"
upstream="$unixnu/scripts/build-xnu-4k-baseline.sh"
runner="$unixnu/scripts/x9-host-reference.sh"
grep -Fq 'bash scripts/build-firehose.sh' "$upstream"
sed 's@bash scripts/build-firehose.sh@bash "$X9_FIREHOSE_BUILD" "$ROOT"@' "$upstream" > "$runner"
exec bash "$runner"
