#!/bin/sh
# SPDX-License-Identifier: MIT
# Cross build of the NativeMetal V2 AIR -> NIR -> Mali v14 compiler library for iOS arm64.
#
# Produces $BUILD_DIR/libplj110nm_compiler.a (device, arm64, iOS >= $IOS_MIN) for the frontend
# (plj110/metal/NativeV2/objc).  The host tests and tools are not built: they link on Linux only.
#
# This script cannot run on the Linux build server.  It is meant for the Mac (xcrun, iPhoneOS SDK).
#
# Environment:
#   MESA_BUILD_IOS  REQUIRED. Mesa meson build dir configured for iOS arm64 (see the cross file).
#   MESA_SRC        Mesa source tree (headers).  Default: $HOME/mesa.
#   BUILD_DIR       Output dir.  Default: build-ios (relative to this cpp/ directory).
#   ARCH            arm64 (default, iOS 16) or arm64e (iOS 27); MESA_BUILD_IOS must match.
#   IOS_MIN         Deployment target.  Default: 16.0 (iOS 16.7 is the oldest client).
#   OPT             Optimisation flags.  Default: -O2 -g.
#   MAKE            make to use (GNU make).  Default: make.
#
# Meson cross file expected in MESA_BUILD_IOS (save as ios-arm64-cross.ini, configure Mesa with
#   meson setup build-ios --cross-file ios-arm64-cross.ini -Dgallium-drivers= -Dvulkan-drivers= \
#         -Dplatforms= -Dglx=disabled -Dllvm=disabled -Dopengl=true -Dshared-glapi=disabled):
#
#   [binaries]
#   c = ['xcrun', '--sdk', 'iphoneos', 'clang', '-arch', 'arm64']
#   cpp = ['xcrun', '--sdk', 'iphoneos', 'clang++', '-arch', 'arm64', '-stdlib=libc++']
#   ar = ['xcrun', '--sdk', 'iphoneos', 'ar']
#   strip = ['xcrun', '--sdk', 'iphoneos', 'strip']
#
#   [built-in options]
#   c_args = ['-miphoneos-version-min=16.0']
#   cpp_args = ['-miphoneos-version-min=16.0']
#
#   [host_machine]
#   system = 'darwin'
#   cpu_family = 'aarch64'
#   cpu = 'arm64'
#   endian = 'little'
#
# The Mesa build must contain the archives the Makefile links (MESA_LIBS): src/panfrost (compiler,
# bifrost, midgard, valhall disasm, model, shared), src/compiler/nir, src/compiler, src/util,
# src/util/blake3 and src/c11.  The script checks for them before compiling.
#
# The Makefile's Linux-only defines are replaced: HAVE_ENDIAN_H is dropped (Darwin has no
# <endian.h>; Mesa picks <machine/endian.h> through its own config), and _DARWIN_C_SOURCE is set.
set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
cd "$here"

: "${MESA_BUILD_IOS:?set MESA_BUILD_IOS to the iOS arm64 Mesa build dir (see the cross file in this script)}"
MESA_SRC=${MESA_SRC:-$HOME/mesa}
BUILD_DIR=${BUILD_DIR:-build-ios}
IOS_MIN=${IOS_MIN:-16.0}
ARCH=${ARCH:-arm64}
case "$ARCH" in arm64|arm64e) ;; *) echo "build-ios.sh: ARCH must be arm64 or arm64e" >&2; exit 1 ;; esac
OPT=${OPT:--O2 -g}
MAKE=${MAKE:-make}

if [ "$(uname -s)" != "Darwin" ]; then
    echo "build-ios.sh: needs macOS with the iPhoneOS SDK (xcrun --sdk iphoneos); this is $(uname -s)" >&2
    exit 1
fi
for tool in xcrun; do
    command -v "$tool" >/dev/null 2>&1 || { echo "build-ios.sh: $tool not found" >&2; exit 1; }
done
xcrun --sdk iphoneos --show-sdk-path >/dev/null 2>&1 || { echo "build-ios.sh: iPhoneOS SDK not installed" >&2; exit 1; }

# The archives the Makefile links.  A missing one means the Mesa build is not the iOS arm64 one.
for lib in \
    src/panfrost/compiler/libpanfrost_compiler.a \
    src/panfrost/compiler/bifrost/libpanfrost_bifrost.a \
    src/panfrost/compiler/midgard/libpanfrost_midgard.a \
    src/panfrost/compiler/bifrost/valhall/libpanfrost_valhall_disasm.a \
    src/panfrost/compiler/bifrost/libpanfrost_bifrost_disasm.a \
    src/panfrost/compiler/midgard/libpanfrost_midgard_disasm.a \
    src/panfrost/model/libpanfrost_model_lib.a \
    src/panfrost/shared/libpanfrost_shared.a \
    src/compiler/nir/libnir.a \
    src/compiler/libcompiler.a \
    src/util/libmesa_util.a \
    src/util/libmesa_util_simd.a \
    src/c11/impl/libmesa_util_c11.a \
    src/util/blake3/libblake3.a
do
    [ -f "$MESA_BUILD_IOS/$lib" ] || { echo "build-ios.sh: missing $MESA_BUILD_IOS/$lib" >&2; exit 1; }
done

# Make sure the archives really are $ARCH (a host build here would fail only at the app link).
probe=$MESA_BUILD_IOS/src/util/libmesa_util.a
archs=$(xcrun --sdk iphoneos lipo -archs "$probe" 2>/dev/null || true)
case " $archs " in
    *" $ARCH "*) ;;
    *) echo "build-ios.sh: $probe is not an $ARCH archive (lipo: '$archs')" >&2; exit 1 ;;
esac

driver="xcrun --sdk iphoneos clang"
if [ "${PLJ110_CCACHE:-0}" = 1 ] && command -v ccache >/dev/null; then
    driver="ccache $(xcrun --sdk iphoneos --find clang)"
    export SDKROOT="$(xcrun --sdk iphoneos --show-sdk-path)"
fi
clang="$driver -arch $ARCH -miphoneos-version-min=$IOS_MIN"
clangxx="${driver}++ -arch $ARCH -miphoneos-version-min=$IOS_MIN -stdlib=libc++"

ios_defs="-DNM_AIR_HAS_MESA=1 -DHAVE_FUNC_ATTRIBUTE_PACKED=1 -DMESA_DEBUG=0 -DHAVE_PTHREAD=1 \
 -DHAVE_STRUCT_TIMESPEC=1 -D__STDC_CONSTANT_MACROS -D__STDC_FORMAT_MACROS \
 -D__STDC_LIMIT_MACROS -DUSE_GCC_ATOMIC_BUILTINS -D_DARWIN_C_SOURCE"

ios_inc="-isystem $MESA_SRC/include -isystem $MESA_SRC/src -isystem $MESA_BUILD_IOS/src \
 -isystem $MESA_SRC/src/compiler -isystem $MESA_BUILD_IOS/src/compiler \
 -isystem $MESA_SRC/src/compiler/nir -isystem $MESA_BUILD_IOS/src/compiler/nir \
 -isystem $MESA_SRC/src/util -isystem $MESA_BUILD_IOS/src/util \
 -isystem $MESA_SRC/src/panfrost -isystem $MESA_SRC/src/panfrost/compiler \
 -isystem $MESA_BUILD_IOS/src/panfrost/compiler -isystem $MESA_SRC/src/panfrost/compiler/bifrost \
 -isystem $MESA_BUILD_IOS/src/panfrost/compiler/bifrost -isystem $MESA_SRC/src/panfrost/compiler/bifrost/valhall \
 -isystem $MESA_BUILD_IOS/src/panfrost/compiler/bifrost/valhall -isystem $MESA_SRC/src/panfrost/model"

echo "build-ios.sh: building $BUILD_DIR/libplj110nm_compiler.a for iOS $ARCH (min $IOS_MIN)"
# Only the static library: the tests and tools (Makefile 'all') link with GNU ld flags.
# Command-line make variables override the Makefile's Linux defaults.
"$MAKE" -j"$(sysctl -n hw.ncpu 2>/dev/null || echo 4)" \
    BUILD="$BUILD_DIR" \
    MESA_SRC="$MESA_SRC" \
    MESA_BUILD="$MESA_BUILD_IOS" \
    CC="$clang" \
    CXX="$clangxx" \
    OPT="$OPT" \
    MESA_DEFS="$ios_defs" \
    MESA_INC="$ios_inc" \
    "$BUILD_DIR/libplj110nm_compiler.a"

lib="$BUILD_DIR/libplj110nm_compiler.a"
[ -s "$lib" ] || { echo "build-ios.sh: $lib was not produced" >&2; exit 1; }
echo "build-ios.sh: lipo -archs $lib: $(xcrun --sdk iphoneos lipo -archs "$lib" 2>/dev/null || echo unknown)"
echo "build-ios.sh: ok $lib ($(wc -c < "$lib") bytes)"
