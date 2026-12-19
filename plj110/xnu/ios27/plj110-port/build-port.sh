#!/bin/bash
# Compile the PLJ110 port work tree (RELEASE ARM64 PLJ110, arm64e, iOS 27 target).
# usage: build-port.sh WORK_TREE OUT_DIR SDK_BUILD [make args...]
#   SDK_BUILD: an plj110/out/ios27-* build whose UniXNU fakeroot and iig are reused.
set -euo pipefail
work=$(cd "$1" && pwd); out=$2; sdk=$(cd "$3" && pwd); shift 3
mkdir -p "$out"; out=$(cd "$out" && pwd)
export DEVELOPER_DIR="${DEVELOPER_DIR:-/Users/tosasitill/Downloads/Xcode.app/Contents/Developer}"
clt=/Library/Developer/CommandLineTools/usr
export CC="${CC:-$clt/bin/clang}" CXX="${CXX:-$clt/bin/clang++}"
export MIG="${MIG:-$clt/bin/mig}" MIGCOM="${MIGCOM:-$clt/libexec/migcom}"
export IIG="$sdk/iig"
export KERNEL_SDKROOT="$sdk/UniXNU/.cache/fakeroot"
export XNU_AVAILABILITY_PL="$KERNEL_SDKROOT/usr/local/libexec/availability.pl"
export XNU_BOOTSTRAP=1 XNU_CRYPTO_BOOTSTRAP=prelinked XNU_KERNEL_CHAINED_FIXUPS=0
exec make -C "$work" build SDKROOT=iphoneos ARCH_CONFIGS=ARM64 \
    MACHINE_CONFIGS=PLJ110 KERNEL_CONFIGS=RELEASE \
    ARCH_STRING_FOR_CURRENT_MACHINE_CONFIG=arm64e LARGE_MEMORY_DEFINE=-UARM_LARGE_MEMORY \
    ARM64_LINK_ADDR=0xfffffff007004000 ARM64_PLKSEG_ADDR=0xfffffff004004000 \
    'DEPLOYMENT_TARGET_FLAGS=-miphoneos-version-min=27.0 -DXNU_TARGET_OS_IOS' \
    'DEPLOYMENT_LINKER_FLAGS=-Wl,-ios_version_min,27.0' \
    RC_DARWIN_KERNEL_VERSION=25.5.0 RC_ProjectSourceVersion=12377.121.6 \
    BUILD_LTO=0 BOUND_CHECKS=0 BUILD_WERROR=0 \
    LDFLAGS_KERNEL_ONLY_CONFIG_RELEASEARM64= \
    "CFLAGS_EXTRA=-Wno-reserved-identifier -Wno-pre-c11-compat -Wno-missing-designated-field-initializers -Wno-suggest-override -Wno-unnecessary-virtual-specifier -Wno-suggest-destructor-override -Wno-ms-bitfield-padding" \
    XNU_KERNEL_CHAINED_FIXUPS=0 MAKEJOBS="-j${JOBS:-12}" \
    OBJROOT="$out/obj" SYMROOT="$out/sym" DSTROOT="$out/dst" "$@"
