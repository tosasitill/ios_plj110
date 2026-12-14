#!/bin/bash
# Standalone, local link check only. No install, signing identity, or device I/O.
set -euo pipefail
cd "$(dirname "$0")"
out=../../out/hevc27-encode
mkdir -p "$out"
xcrun --sdk iphoneos clang -target arm64-apple-ios17.0 -isysroot "$(xcrun --sdk iphoneos --show-sdk-path)" \
    -fobjc-arc -fblocks -Wall -Wextra -Werror -O2 -dynamiclib encode27.m pool27.m \
    -framework Foundation -framework CoreGraphics -framework CoreImage -framework CoreMedia \
    -framework CoreVideo -framework ImageIO -framework VideoToolbox \
    -install_name @rpath/libx9encode27.dylib -o "$out/libx9encode27.dylib"
