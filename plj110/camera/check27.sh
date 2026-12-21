#!/bin/bash
# Offline only. Build an isolated factory, or exercise the macOS consumers.
set -euo pipefail
cd "$(dirname "$0")"
mkdir -p ../out
d=$(mktemp -d ../out/camera27.XXXXXXXX)
echo "output: $d"
flags=(-O2 -fblocks -fobjc-arc -Wall -Wextra -Werror -framework Foundation -framework CoreMedia
       -framework CoreVideo -framework CoreImage -framework CoreGraphics -framework AVFoundation
       -framework VideoToolbox -framework ImageIO -framework IOSurface)
media=(record27.m ../hevc/encode27/encode27.m ../hevc/export27/export27.m)
if [[ ${1:-} == --app ]]; then
    : "${DEVELOPER_DIR:?set DEVELOPER_DIR to the iPhoneOS Xcode developer directory}"
    app="$d/CameraCheck.app"
    mkdir "$app"
    xcrun --sdk iphoneos clang -isysroot "$(xcrun --sdk iphoneos --show-sdk-path)" -target arm64-apple-ios17.0 \
        "${flags[@]}" -framework UIKit -framework AVKit -framework Photos CameraCheck/main.m \
        "${media[@]}" ../hevc/export27/photos27.m -o "$app/CameraCheck"
    python3 - "$app/Info.plist" <<'PYAPP'
import plistlib,sys
with open('CameraCheck/Info.plist','rb') as f:
    info=plistlib.load(f)
info.update(CFBundleExecutable='CameraCheck', CFBundleIdentifier='org.plj110.CameraCheck',
            MinimumOSVersion='17.0', UIDeviceFamily=[1], CFBundleSupportedPlatforms=['iPhoneOS'])
with open(sys.argv[1],'wb') as f:
    plistlib.dump(info,f)
PYAPP
    /usr/bin/plutil -lint "$app/Info.plist" CameraCheck/CameraCheck.xcodeproj/project.pbxproj
    echo "Built local app only; no provisioning, installation or device operations."
    exit 0
fi
if [[ ${1:-} == --ios ]]; then
    : "${DEVELOPER_DIR:?set DEVELOPER_DIR to the iPhoneOS Xcode developer directory}"
    python3 -I build.py --entry27 --developer-dir "$DEVELOPER_DIR" --out "$d"
    xcrun --sdk iphoneos clang -isysroot "$(xcrun --sdk iphoneos --show-sdk-path)" -target arm64e-apple-ios17.0 \
        "${flags[@]}" -framework Photos -framework UIKit -dynamiclib "${media[@]}" ../hevc/export27/photos27.m \
        -install_name @rpath/libPLJ110Recording27.dylib -o "$d/libPLJ110Recording27.dylib"
    exit 0
fi
export DEVELOPER_DIR=/Library/Developer/CommandLineTools
export SDKROOT="$DEVELOPER_DIR/SDKs/MacOSX.sdk"
xcrun clang -O2 -Wall -Wextra -Werror -fsanitize=address,undefined test_entry27_profile.c -o "$d/test-layout"
"$d/test-layout"
xcrun clang -O2 -Wall -Wextra -Werror -fsanitize=address,undefined test_switch27.c -o "$d/test-switch27"
"$d/test-switch27"
xcrun clang -O2 -Wall -Wextra -Werror -fsanitize=address,undefined test_burst27.c -o "$d/test-burst27"
"$d/test-burst27"
python3 -I build.py --hs-tables --developer-dir "$DEVELOPER_DIR" --out "$d" \
    --vendor-root "${1:-../../.local/vendor/oppo-camera-imgsensor-common}"
xcrun clang "${flags[@]}" -Wno-deprecated-declarations -fsanitize=address,undefined -I"$d" \
    "${media[@]}" camera_isp.c test_graph27.c test_record27.m -o "$d/test"
mkdir "$d/media"
"$d/test" "$d/media"
