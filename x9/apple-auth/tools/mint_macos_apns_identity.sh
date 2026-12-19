#!/usr/bin/env bash
# mint_macos_apns_identity.sh -- One-shot isolated macOS APNs identity minter.
#
# Runs on a SIP-disabled macOS VM or Mac to mint a brand-new, dedicated,
# extractable Apple Push certificate + RSA-1024 private key (`apns_identity.p12`,
# `identity.der`, `activation-private.der`) for a standalone non-SEP iOS device
# WITHOUT modifying `/Library/Keychains/apsd.keychain` or the live macOS `apsd`.
#
# Usage:
#   ./mint_macos_apns_identity.sh --out-dir "$HOME/.local/share/nx789j-apns"
#   ./mint_macos_apns_identity.sh --out-dir /secure/dir [--arch x86_64|arm64|arm64e] [--timeout 30]
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SRC="$SCRIPT_DIR/macos_apns_mint.m"
APSD_SRC="/System/Library/PrivateFrameworks/ApplePushService.framework/apsd"
OUT_DIR=""
ARCH=""
TIMEOUT_SEC="30"
P12_PASS_FILE=""

usage() {
  cat <<'EOF'
Usage: mint_macos_apns_identity.sh --out-dir <DIR_OUTSIDE_GIT> [options]

Options:
  --out-dir <DIR>         Output directory outside Git for apns_identity.p12 (0600),
                          identity.der (0644), and activation-private.der (0600)
  --arch <x86_64|arm64|arm64e>
                          Target slice to thin from apsd (default: host uname -m,
                          auto-falling back to arm64e when apsd has no arm64 slice)
  --timeout <SEC>         Albert provisioning timeout in seconds (default: 30)
  --p12-pass-file <PATH>  Optional single-line passphrase file for apns_identity.p12
                          (default: empty passphrase, matching inject_store26.m default)
  -h, --help              Show this help
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --out-dir) OUT_DIR="${2:-}"; shift 2 ;;
    --arch) ARCH="${2:-}"; shift 2 ;;
    --timeout) TIMEOUT_SEC="${2:-}"; shift 2 ;;
    --p12-pass-file) P12_PASS_FILE="${2:-}"; shift 2 ;;
    -h|--help) usage; exit 0 ;;
    *) echo "Unknown argument: $1" >&2; usage >&2; exit 2 ;;
  esac
done

if [ -z "$OUT_DIR" ]; then
  echo "ERROR: --out-dir is required (choose a protected directory outside Git)" >&2
  exit 2
fi
if [ "$(uname -s)" != "Darwin" ]; then
  echo "ERROR: This script must run on macOS (Darwin)" >&2
  exit 1
fi
if [ ! -f "$SRC" ]; then
  echo "ERROR: Missing source file: $SRC" >&2
  exit 1
fi
if [ ! -f "$APSD_SRC" ]; then
  echo "ERROR: Missing macOS apsd binary: $APSD_SRC" >&2
  exit 1
fi
# Prefer Apple clang: a Homebrew LLVM earlier on PATH (login shells) emits
# objc_msgSendClass$... selector stubs that the system ld cannot synthesize,
# and -fno-objc-msgsend-selector-stubs does not stop it. /usr/bin/clang works.
CLANG=clang
[ -x /usr/bin/clang ] && CLANG=/usr/bin/clang
for bin in "$CLANG" lipo codesign openssl shasum; do
  if ! command -v "$bin" >/dev/null 2>&1; then
    echo "ERROR: Missing required tool on PATH: $bin" >&2
    exit 1
  fi
done

if [ -z "$ARCH" ]; then
  ARCH="$(uname -m)"
fi
case "$ARCH" in
  x86_64|arm64|arm64e) ;;
  *) echo "ERROR: Unsupported --arch: $ARCH" >&2; exit 2 ;;
esac

# Newer macOS (seen on 27.3) ships apsd with only arm64e / arm64e.x1 slices,
# no plain arm64, while uname -m still reports arm64. Thinning arm64 then
# fails in lipo, and an arm64 dylib cannot be injected into an arm64e
# process anyway. Probe the actual slices and fall back to arm64e.
APSD_ARCHS="$(lipo -archs "$APSD_SRC" 2>/dev/null || true)"
case " $APSD_ARCHS " in
  *" $ARCH "*) ;;
  *)
    if [ "$ARCH" = "arm64" ]; then
      case " $APSD_ARCHS " in
        *" arm64e "*)
          echo "[apns-mint] apsd has no arm64 slice (slices: $APSD_ARCHS); using arm64e"
          ARCH="arm64e"
          ;;
        *)
          echo "ERROR: apsd has no $ARCH slice (slices: $APSD_ARCHS)" >&2
          exit 1
          ;;
      esac
    else
      echo "ERROR: apsd has no $ARCH slice (slices: $APSD_ARCHS)" >&2
      exit 1
    fi
    ;;
esac

if command -v csrutil >/dev/null 2>&1; then
  CSR_STATE="$(csrutil status 2>&1 || true)"
  echo "[apns-mint] $CSR_STATE"
fi

mkdir -p "$OUT_DIR"
chmod 700 "$OUT_DIR"

WORKDIR="$(mktemp -d /tmp/nx789j_apns_mint.XXXXXX)"
KC_PATH="$WORKDIR/ephemeral.keychain-db"
cleanup() {
  rm -rf "$WORKDIR"
}
trap cleanup EXIT

echo "[apns-mint] Compiling macos_apns_mint.m ($ARCH)..."
compile_mint() {
  "$CLANG" -arch "$ARCH" -dynamiclib -fobjc-arc -O2 -Wall -Wextra -Werror \
    "$@" \
    -framework Foundation -framework Security \
    "$SRC" -o "$WORKDIR/macos_apns_mint.dylib"
}
# Old Apple clang (e.g. Xcode 15) paired with a much newer CLT SDK fails to
# link: the SDK .tbd files name architectures the old tapi/ld do not know.
# Try known-compatible SDKs first (selector stubs off), then the default.
COMPILED=0
for SDK in \
  /Library/Developer/CommandLineTools/SDKs/MacOSX26.5.sdk \
  "$HOME/Library/Developer/PLJ110-Xcode-15.0.1.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX14.0.sdk" \
  "$(xcode-select -p 2>/dev/null)/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk"; do
  if [ -d "$SDK" ] && compile_mint -fno-objc-msgsend-selector-stubs -isysroot "$SDK" 2>/dev/null; then
    echo "[apns-mint] Compiled with $CLANG, SDK: $SDK"
    COMPILED=1
    break
  fi
done
if [ "$COMPILED" != "1" ] && compile_mint; then
  COMPILED=1
fi
if [ "$COMPILED" != "1" ]; then
  echo "ERROR: Failed to compile macos_apns_mint.m with compatible and default SDKs" >&2
  exit 1
fi

cp "$APSD_SRC" "$WORKDIR/apsd_fat"
if lipo -info "$WORKDIR/apsd_fat" 2>/dev/null | grep -q "Non-fat"; then
  cp "$WORKDIR/apsd_fat" "$WORKDIR/apsd_thin"
else
  lipo "$WORKDIR/apsd_fat" -thin "$ARCH" -output "$WORKDIR/apsd_thin"
fi
codesign -f -s - "$WORKDIR/apsd_thin" >/dev/null 2>&1

echo "[apns-mint] Running isolated APSCertificateProvisioner (zero touch to /Library/Keychains/apsd.keychain)..."
RW_APNS_MINT_OUT_DIR="$WORKDIR" \
RW_APNS_MINT_KC_PATH="$KC_PATH" \
RW_APNS_MINT_TIMEOUT_SEC="$TIMEOUT_SEC" \
DYLD_INSERT_LIBRARIES="$WORKDIR/macos_apns_mint.dylib" \
  "$WORKDIR/apsd_thin"

if [ ! -s "$WORKDIR/cert.raw" ] || [ ! -s "$WORKDIR/priv.raw" ]; then
  echo "ERROR: Provisioning did not produce cert.raw and priv.raw" >&2
  exit 1
fi

if grep -q "CERTIFICATE" "$WORKDIR/cert.raw"; then
  openssl x509 -in "$WORKDIR/cert.raw" -outform DER -out "$WORKDIR/identity.der"
  cp "$WORKDIR/cert.raw" "$WORKDIR/cert.pem"
else
  cp "$WORKDIR/cert.raw" "$WORKDIR/identity.der"
  openssl x509 -inform DER -in "$WORKDIR/cert.raw" -out "$WORKDIR/cert.pem"
fi

if grep -q "KEY" "$WORKDIR/priv.raw"; then
  cp "$WORKDIR/priv.raw" "$WORKDIR/priv.pem"
else
  openssl rsa -inform DER -in "$WORKDIR/priv.raw" -out "$WORKDIR/priv.pem"
fi
chmod 600 "$WORKDIR/priv.pem"
openssl pkey -in "$WORKDIR/priv.pem" -outform DER -out "$WORKDIR/activation-private.der"
chmod 600 "$WORKDIR/activation-private.der"

CERT_MOD_SHA="$(openssl x509 -in "$WORKDIR/cert.pem" -noout -modulus | shasum -a 256 | awk '{print substr($1,1,12)}')"
KEY_MOD_SHA="$(openssl rsa -in "$WORKDIR/priv.pem" -noout -modulus 2>/dev/null | shasum -a 256 | awk '{print substr($1,1,12)}')"
if [ -z "$CERT_MOD_SHA" ] || [ "$CERT_MOD_SHA" != "$KEY_MOD_SHA" ]; then
  echo "ERROR: Certificate and private key modulus mismatch (cert=$CERT_MOD_SHA key=$KEY_MOD_SHA)" >&2
  exit 1
fi

PASS_ARG="pass:"
if [ -n "$P12_PASS_FILE" ]; then
  if [ ! -f "$P12_PASS_FILE" ]; then
    echo "ERROR: Passphrase file not found: $P12_PASS_FILE" >&2
    exit 1
  fi
  PASS_ARG="file:$P12_PASS_FILE"
fi

# Apple Security.framework (iOS 26 SecPKCS12Import) compatible 3DES + SHA-1 MAC PKCS#12
openssl pkcs12 -export \
  -inkey "$WORKDIR/priv.pem" \
  -in "$WORKDIR/cert.pem" \
  -out "$WORKDIR/apns_identity.p12" \
  -passout "$PASS_ARG" \
  -certpbe PBE-SHA1-3DES -keypbe PBE-SHA1-3DES -macalg sha1
chmod 600 "$WORKDIR/apns_identity.p12"

openssl pkcs12 -in "$WORKDIR/apns_identity.p12" -passin "$PASS_ARG" -info -noout >/dev/null 2>&1

install -m 0600 "$WORKDIR/apns_identity.p12" "$OUT_DIR/apns_identity.p12"
install -m 0644 "$WORKDIR/identity.der" "$OUT_DIR/identity.der"
install -m 0600 "$WORKDIR/activation-private.der" "$OUT_DIR/activation-private.der"

ISSUER="$(openssl x509 -in "$WORKDIR/cert.pem" -noout -issuer)"
DATES="$(openssl x509 -in "$WORKDIR/cert.pem" -noout -dates)"
echo "[apns-mint] PASS: modulus_match=YES mod_sha12=$CERT_MOD_SHA"
echo "[apns-mint] $ISSUER"
echo "[apns-mint] $DATES"
echo "[apns-mint] Saved (0600): $OUT_DIR/apns_identity.p12 ($(wc -c < "$OUT_DIR/apns_identity.p12" | tr -d ' ') B)"
echo "[apns-mint] Saved (0644): $OUT_DIR/identity.der ($(wc -c < "$OUT_DIR/identity.der" | tr -d ' ') B)"
echo "[apns-mint] Saved (0600): $OUT_DIR/activation-private.der ($(wc -c < "$OUT_DIR/activation-private.der" | tr -d ' ') B)"
