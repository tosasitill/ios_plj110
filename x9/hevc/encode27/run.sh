#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")"
out=../../out/hevc27-encode
decoder=${DECODE_DIR:-..}
mkdir -p "$out"
flags=(-fobjc-arc -fblocks -Wall -Wextra -Werror -O2 -framework Foundation -framework CoreGraphics -framework CoreImage -framework CoreMedia -framework CoreVideo -framework ImageIO -framework VideoToolbox)
if [[ "${1:-}" == --no-hw ]]; then
    flags+=(-DPLJ110_BENCH_NO_HW)
    xcrun --sdk macosx clang "${flags[@]}" -I"$decoder" bench.m encode27.m pool27.m "$decoder/system_decode.m" -o "$out/bench-no-hw"
    exec "$out/bench-no-hw" video 1080
fi
xcrun --sdk macosx clang "${flags[@]}" -I"$decoder" bench.m encode27.m pool27.m "$decoder/system_decode.m" -o "$out/bench"
if [[ "${1:-}" == --compare ]]; then
    xcrun --sdk macosx clang "${flags[@]}" -DPLJ110_BENCH_POLL -I"$decoder" bench.m encode27.m pool27.m "$decoder/system_decode.m" -o "$out/poll"
    for h in 2160 1080; do
        for mode in poll bench bench poll poll bench; do
            echo "$mode"
            "$out/$mode" video "$h"
        done
    done
    exit 0
fi
for h in 1080 2160; do
    "$out/bench" video "$h"
    "$out/bench" still "$h"
done
