#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
out=../../out/export27
mkdir -p "$out"
flags=(-fobjc-arc -fblocks -Wall -Wextra -Werror -O2 -framework Foundation -framework CoreGraphics -framework CoreImage -framework CoreMedia -framework CoreVideo -framework ImageIO -framework VideoToolbox -framework AVFoundation)
if [[ "${1:-}" == --ios ]]; then
    xcrun --sdk iphoneos clang -isysroot "$(xcrun --sdk iphoneos --show-sdk-path)" -target arm64-apple-ios17.0 \
        "${flags[@]}" -framework Photos -dynamiclib export27.m photos27.m ../encode27/encode27.m \
        -install_name @rpath/libPLJ110Export27.dylib -o "$out/libPLJ110Export27.dylib"
    exit 0
fi
export DEVELOPER_DIR=/Library/Developer/CommandLineTools
export SDKROOT="$DEVELOPER_DIR/SDKs/MacOSX.sdk"
xcrun --sdk macosx clang "${flags[@]}" -O3 -framework QuartzCore ../encode27/encode27.m \
    ../../camera/camera_isp.c test_chart27.m -o "$out/test-chart"
if [[ "${1:-}" == --first-photo ]]; then
    # Fresh process per trial. Balance order of the two paced cases.
    for mode in immediate overlap lazy prepared prepared lazy; do
        "$out/test-chart" --first-photo "$mode"
    done
    exit 0
fi
if [[ "${1:-}" == --timing || "${1:-}" == --timing-uhd || "${1:-}" == --work ]]; then
    exec "$out/test-chart" "$1"
fi
xcrun --sdk macosx clang "${flags[@]}" -framework QuartzCore export27.m ../encode27/encode27.m \
    ../../camera/camera_isp.c test_export27.m -o "$out/test-export"
"$out/test-chart"
dir=$(mktemp -d "$out/media.XXXXXXXX")
"$out/test-export" "$dir"
echo "$dir"
