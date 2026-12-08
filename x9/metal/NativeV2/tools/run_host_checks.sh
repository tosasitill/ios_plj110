#!/bin/sh
# Host-side checks of the NativeMetal V2 line (no iOS SDK needed).
set -eu
cd "$(dirname "$0")/.."
PATH="$HOME/.cargo/bin:$PATH"
python3 tools/gen_schema.py --verify
python3 tools/check_ffi_header.py
python3 tools/reconcile.py --check
MESA_SRC="${MESA_SRC:-/root/ref/mesa}"
if [ -f "$MESA_SRC/src/panfrost/genxml/v14.xml" ]; then python3 tools/gen_mali_desc.py --check --xml "$MESA_SRC/src/panfrost/genxml/v14.xml" --out rust/x9nm-plan/src/mali_v14.rs; else echo "mali_v14.rs: Mesa source not found, regeneration check skipped"; fi
LOG="$(mktemp)"
if ! (cd rust && RUSTFLAGS="-D warnings" cargo test -q >"$LOG" 2>&1); then cat "$LOG"; rm -f "$LOG"; echo "cargo test FAILED"; exit 1; fi
grep -E 'test result: ok\. [1-9]' "$LOG"; rm -f "$LOG"
REPO="$(cd ../../.. && pwd)"
OUT="$(mktemp -d)"
c++ -std=c++17 -Wall -Wextra -Werror -I "$REPO/x9/kernel/src/iokit/Kernel/arm" "$REPO/x9/tools/tests/x9_render_v2_host.cpp" -o "$OUT/v2host" && "$OUT/v2host"
cc -std=c99 -Wall -Werror -I objc tools/tests/record_header_test.c -o "$OUT/record_header_test" && "$OUT/record_header_test"
rm -rf "$OUT"
MESA_BUILD="${MESA_BUILD:-$MESA_SRC/build-x9}"
if [ -f "$MESA_BUILD/src/compiler/nir/libnir.a" ]; then
  make -s -C cpp -j8 MESA_SRC="$MESA_SRC" MESA_BUILD="$MESA_BUILD" >/dev/null
  for t in test_x9nm_unit test_x9nm_cache test_x9nm_capi; do
    cpp/build/$t >"$LOG" 2>&1 || { tail -40 "$LOG"; rm -f "$LOG"; echo "$t FAILED"; exit 1; }
    tail -1 "$LOG"
  done
  cpp/build/smoke >/dev/null 2>&1 || { echo "compiler smoke FAILED"; exit 1; }
  python3 cpp/tools/gen_primelist.py --self-test
  rm -f "$LOG"
else echo "compiler: Mesa build not found, compiler tests skipped"; fi
echo "host checks ok"
