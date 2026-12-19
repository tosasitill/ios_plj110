#!/bin/bash
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Adapted from UniXNU scripts/build-firehose.sh at 7b123793.
# Compile the public libfirehose kernel object with the prepared XNU headers.
set -euo pipefail
unixnu=$1
source="$unixnu/refer/libdispatch"
sdkroot="$unixnu/.cache/fakeroot"
iphone_sdk=$(xcrun --sdk iphoneos --show-sdk-path)
object="$unixnu/build/firehose/obj/firehose_buffer.o"
library="$sdkroot/usr/local/lib/kernel/libfirehose_kernel.a"
header="$sdkroot/usr/local/include/kernel/os/firehose_buffer_private.h"
mkdir -p "$(dirname "$object")" "$(dirname "$library")" "$(dirname "$header")"
"$CC" -target arm64e-apple-ios27.0 -std=gnu11 -Os -g -mkernel -nostdinc -Wno-packed \
    -DKERNEL=1 -DDISPATCH_USE_DTRACE=0 -DOS_ATOMIC_CONFIG_MEMORY_ORDER_DEPENDENCY=1 \
    -DOS_ATOMIC_CONFIG_STARVATION_FREE_ONLY=0 \
    -I"$source" -I"$sdkroot/System/Library/Frameworks/Kernel.framework/PrivateHeaders" \
    -I"$sdkroot/System/Library/Frameworks/Kernel.framework/Headers" \
    -I"$sdkroot/usr/local/include/os" -I"$sdkroot/usr/local/include/firehose" \
    -I"$sdkroot/usr/include" -I"$sdkroot/usr/local/include" \
    -I"$unixnu/.cache/xnu-work/EXTERNAL_HEADERS" -isystem "$iphone_sdk/usr/include" \
    -c "$source/src/firehose/firehose_buffer.c" -o "$object"
unifdef -DKERNEL=1 -DOS_FIREHOSE_SPI=1 -DOS_VOUCHER_ACTIVITY_SPI_TYPES=1 \
    -UOS_VOUCHER_ACTIVITY_SPI -o "$header" "$source/os/firehose_buffer_private.h" || [ "$?" -eq 1 ]
xcrun libtool -static -o "$library" "$object"
