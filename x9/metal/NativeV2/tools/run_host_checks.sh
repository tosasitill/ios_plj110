#!/bin/sh
# Host-side checks of the NativeMetal V2 line (no iOS SDK needed).
set -eu
cd "$(dirname "$0")/.."
PATH="$HOME/.cargo/bin:$PATH"
python3 tools/gen_schema.py --verify
python3 tools/check_ffi_header.py
python3 tools/reconcile.py --check
(cd rust && RUSTFLAGS="-D warnings" cargo test -q 2>&1 | grep -E 'test result|FAILED|panicked' )
echo "host checks ok"
