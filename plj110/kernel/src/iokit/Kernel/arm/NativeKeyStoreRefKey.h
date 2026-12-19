// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room AppleKeyStore selector 43 (0x2b, aks_ref_key_*) DER codec, ACL policy evaluator,
// and authenticated software ref-key engine for UniXNU.
//
// Kernel-safe freestanding C++ (no STL containers, no exceptions, bounded buffers).
// Ref-key blobs ('UXRK') and ciphertexts ('UXRC') are encrypted and authenticated via the
// caller-provided CryptoOps callbacks (backed by AppleKeyStoreState's deviceKey, Sha256,
// wrapTag, and wrapStream) so payloads are never stored in plaintext.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace unixnu::aks_refkey {

// AppleKeyStore / IOKit status codes matching libaks and securityd expectations.
constexpr int32_t kReturnSuccess = 0;
constexpr int32_t kReturnError = static_cast<int32_t>(0xe00002bc);
constexpr int32_t kReturnBadArgument = static_cast<int32_t>(0xe00002c2);
constexpr int32_t kReturnUnsupported = static_cast<int32_t>(0xe00002c7);
constexpr int32_t kReturnNoSpace = static_cast<int32_t>(0xe00002bd);
constexpr int32_t kReturnNotFound = static_cast<int32_t>(0xe00002f0);
constexpr int32_t kReturnPolicyError = static_cast<int32_t>(0xe007c008);
constexpr int32_t kReturnPolicyInvalid = static_cast<int32_t>(0xe007c009);
constexpr int32_t kReturnDecodeError = static_cast<int32_t>(0xe007c013);

// Protection class WhenPasscodeSetThisDeviceOnly (key_class_akpu): rejected when no passcode exists.
constexpr uint32_t kKeyClassAkpu = 12;

// Symmetric ref-key type (key_type_sym = 0). Small nonzero types are EC
// P-256 sepkeys (see EC section below); attestation types stay unsupported.
constexpr int64_t kKeyTypeSym = 0;
inline bool isEcKeyType(int64_t kt);

// Software ref-key ('UXRK') and ciphertext ('UXRC') envelope layout.
constexpr uint32_t kRefKeyMagic = 0x4b525855u;     // 'UXRK'
constexpr uint32_t kRefCipherMagic = 0x43525855u;  // 'UXRC'
constexpr size_t kRefKeyIdSize = 16;
constexpr size_t kRefTagSize = 8;
constexpr size_t kRefKeyIdFieldSize = 4 + kRefKeyIdSize + kRefTagSize;      // magic + key_id + mac
constexpr size_t kCipherHeaderSize = 4 + 4 + kRefKeyIdSize + kRefTagSize;   // magic + class + key_id + tag
constexpr size_t kMaxDictEntries = 64;
constexpr size_t kMaxPlaintextSize = 2048;

constexpr uint8_t kTagBool = 0x01;
constexpr uint8_t kTagInt = 0x02;
constexpr uint8_t kTagOctet = 0x04;
constexpr uint8_t kTagUtf8 = 0x0c;
constexpr uint8_t kTagSeq = 0x30;
constexpr uint8_t kTagSet = 0x31;

struct DerView {
    const uint8_t *data = nullptr;
    size_t len = 0;
};

struct DerBuf {
    uint8_t *data = nullptr;
    size_t cap = 0;
    size_t len = 0;
    bool ok = true;

    void reset() {
        len = 0;
        ok = true;
    }
    void putByte(uint8_t b) {
        if (ok && len < cap) data[len++] = b;
        else ok = false;
    }
    void putBytes(const uint8_t *src, size_t n) {
        if (!n) return;
        if (ok && n <= cap - len) {
            memcpy(data + len, src, n);
            len += n;
        } else {
            ok = false;
        }
    }
    DerView view() const { return {data, len}; }
};

inline void wipeBytes(void *ptr, size_t n) {
    volatile uint8_t *p = static_cast<volatile uint8_t *>(ptr);
    while (n--) *p++ = 0;
}

inline uint32_t loadLe32(const uint8_t p[4]) {
    return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

inline void storeLe32(uint8_t p[4], uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xffu);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xffu);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xffu);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xffu);
}

inline bool constantTimeEq(const uint8_t *a, const uint8_t *b, size_t n) {
    uint8_t diff = 0;
    for (size_t i = 0; i < n; ++i) diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    return diff == 0;
}

// ---- Canonical ASN.1 DER reader -------------------------------------------------------------

inline bool readTlv(DerView in, uint8_t &tag, DerView &val, size_t &elemLen) {
    if (!in.data || in.len < 2) return false;
    tag = in.data[0];
    size_t off = 2;
    size_t body = in.data[1];
    if (body & 0x80u) {
        const size_t n = body & 0x7fu;
        if (n == 0 || n > 4 || in.len < 2 + n) return false;
        if (in.data[2] == 0) return false;  // reject non-minimal long length
        body = 0;
        for (size_t i = 0; i < n; ++i) body = (body << 8) | in.data[2 + i];
        if (body < 0x80u) return false;     // must use short form
        off = 2 + n;
    }
    if (body > in.len - off) return false;
    val = {in.data + off, body};
    elemLen = off + body;
    return true;
}

inline bool readExactTlv(DerView in, uint8_t expectedTag, DerView &val) {
    uint8_t tag = 0;
    size_t elemLen = 0;
    return readTlv(in, tag, val, elemLen) && tag == expectedTag && elemLen == in.len;
}

inline bool readBool(DerView in, bool &out) {
    DerView val;
    if (!readExactTlv(in, kTagBool, val) || val.len != 1) return false;
    if (val.data[0] == 0x00) {
        out = false;
        return true;
    }
    if (val.data[0] == 0xff || val.data[0] == 0x01) {
        out = true;
        return true;
    }
    return false;
}

inline bool readInt(DerView in, int64_t &out) {
    DerView val;
    if (!readExactTlv(in, kTagInt, val) || val.len == 0 || val.len > 8) return false;
    if (val.len > 1) {
        const bool redundantZero = val.data[0] == 0x00 && (val.data[1] & 0x80u) == 0;
        const bool redundantOnes = val.data[0] == 0xff && (val.data[1] & 0x80u) != 0;
        if (redundantZero || redundantOnes) return false;
    }
    uint64_t acc = (val.data[0] & 0x80u) ? ~uint64_t{0} : 0;
    for (size_t i = 0; i < val.len; ++i) acc = (acc << 8) | val.data[i];
    out = static_cast<int64_t>(acc);
    return true;
}

inline bool strEq(DerView s, const char *lit) {
    const size_t n = strlen(lit);
    return s.len == n && (n == 0 || memcmp(s.data, lit, n) == 0);
}

inline bool viewEq(DerView a, DerView b) {
    return a.len == b.len && (a.len == 0 || memcmp(a.data, b.data, a.len) == 0);
}

template <typename Fn>
inline bool dictWalk(DerView dict, Fn &&fn) {
    DerView body;
    if (!readExactTlv(dict, kTagSet, body)) return false;
    DerView seenKeys[kMaxDictEntries];
    size_t seenCount = 0;
    size_t at = 0;
    while (at < body.len) {
        uint8_t entryTag = 0;
        DerView entryBody;
        size_t entryLen = 0;
        if (!readTlv({body.data + at, body.len - at}, entryTag, entryBody, entryLen) ||
            entryTag != kTagSeq) {
            return false;
        }
        uint8_t keyTag = 0, valTag = 0;
        DerView keyStr, valBody;
        size_t keyLen = 0, valLen = 0;
        if (!readTlv(entryBody, keyTag, keyStr, keyLen) || keyTag != kTagUtf8) return false;
        if (seenCount >= kMaxDictEntries) return false;
        for (size_t i = 0; i < seenCount; ++i) {
            if (viewEq(seenKeys[i], keyStr)) return false;
        }
        seenKeys[seenCount++] = keyStr;
        DerView valSlice{entryBody.data + keyLen, entryBody.len - keyLen};
        if (!readTlv(valSlice, valTag, valBody, valLen) || keyLen + valLen != entryBody.len) {
            return false;
        }
        if (!fn(keyStr, DerView{valSlice.data, valLen})) return false;
        at += entryLen;
    }
    return true;
}

inline bool dictValidate(DerView dict) {
    return dictWalk(dict, [](DerView, DerView) { return true; });
}

inline bool dictFind(DerView dict, const char *key, DerView &outVal) {
    bool found = false;
    outVal = {};
    const bool valid = dictWalk(dict, [&](DerView k, DerView v) {
        if (!found && strEq(k, key)) {
            found = true;
            outVal = v;
        }
        return true;
    });
    return valid && found;
}

// ---- Canonical ASN.1 DER writer (sorted SET) ------------------------------------------------

inline size_t derLengthBytes(size_t len) {
    if (len < 0x80u) return 1;
    size_t n = 0;
    for (size_t tmp = len; tmp; tmp >>= 8) ++n;
    return 1 + n;
}

inline void writeLen(DerBuf &out, size_t len) {
    if (len < 0x80u) {
        out.putByte(static_cast<uint8_t>(len));
        return;
    }
    uint8_t tmpBuf[sizeof(size_t)];
    size_t n = 0;
    for (size_t tmp = len; tmp; tmp >>= 8) tmpBuf[n++] = static_cast<uint8_t>(tmp & 0xffu);
    out.putByte(static_cast<uint8_t>(0x80u | n));
    while (n--) out.putByte(tmpBuf[n]);
}

inline void writeTlv(DerBuf &out, uint8_t tag, const uint8_t *data, size_t len) {
    out.putByte(tag);
    writeLen(out, len);
    out.putBytes(data, len);
}

inline void writeInt(DerBuf &out, int64_t v) {
    uint8_t buf[8];
    uint64_t uv = static_cast<uint64_t>(v);
    for (int i = 7; i >= 0; --i) {
        buf[i] = static_cast<uint8_t>(uv & 0xffu);
        uv >>= 8;
    }
    size_t start = 0;
    while (start < 7) {
        const bool dropZero = buf[start] == 0x00 && (buf[start + 1] & 0x80u) == 0;
        const bool dropOnes = buf[start] == 0xff && (buf[start + 1] & 0x80u) != 0;
        if (!dropZero && !dropOnes) break;
        ++start;
    }
    writeTlv(out, kTagInt, buf + start, 8 - start);
}

inline void writeUtf8(DerBuf &out, const char *s) {
    writeTlv(out, kTagUtf8, reinterpret_cast<const uint8_t *>(s), strlen(s));
}

inline void writeOctet(DerBuf &out, const uint8_t *data, size_t len) {
    writeTlv(out, kTagOctet, data, len);
}

struct DictEntrySpec {
    const char *key;
    DerView valDer;
};

inline bool encodeDictEntry(DerBuf &arena, const DictEntrySpec &spec, DerView &encoded) {
    const size_t keyLen = strlen(spec.key);
    const size_t pairLen = 1 + derLengthBytes(keyLen) + keyLen + spec.valDer.len;
    const size_t start = arena.len;
    arena.putByte(kTagSeq);
    writeLen(arena, pairLen);
    writeUtf8(arena, spec.key);
    arena.putBytes(spec.valDer.data, spec.valDer.len);
    if (!arena.ok) return false;
    encoded = {arena.data + start, arena.len - start};
    return true;
}

inline int lexCompare(DerView a, DerView b) {
    const size_t minLen = a.len < b.len ? a.len : b.len;
    if (minLen) {
        int c = memcmp(a.data, b.data, minLen);
        if (c != 0) return c;
    }
    if (a.len < b.len) return -1;
    if (a.len > b.len) return 1;
    return 0;
}

// Encodes `entries` into a canonical DER SET (lexicographically sorted SEQUENCE elements).
inline bool writeSortedDict(DerBuf &out, const DictEntrySpec *entries, size_t count,
                            uint8_t *scratch, size_t scratchCap) {
    if (count > 16) return false;
    DerBuf arena{scratch, scratchCap, 0, true};
    DerView encoded[16];
    size_t bodyLen = 0;
    for (size_t i = 0; i < count; ++i) {
        if (!encodeDictEntry(arena, entries[i], encoded[i])) return false;
        bodyLen += encoded[i].len;
    }
    // Insertion sort for canonical DER SET order.
    for (size_t i = 1; i < count; ++i) {
        DerView cur = encoded[i];
        size_t j = i;
        while (j > 0 && lexCompare(cur, encoded[j - 1]) < 0) {
            encoded[j] = encoded[j - 1];
            --j;
        }
        encoded[j] = cur;
    }
    out.putByte(kTagSet);
    writeLen(out, bodyLen);
    for (size_t i = 0; i < count; ++i) out.putBytes(encoded[i].data, encoded[i].len);
    return out.ok;
}

// ---- ACL & protection class policy ----------------------------------------------------------

inline bool isSupportedAclOp(DerView k) {
    return strEq(k, "dacl") || strEq(k, "oe") || strEq(k, "od") || strEq(k, "odel") ||
           strEq(k, "os") || strEq(k, "ov") || strEq(k, "ok") || strEq(k, "oex") ||
           strEq(k, "odh") || strEq(k, "og") || strEq(k, "op") || strEq(k, "opk");
}

inline int32_t checkKeyClass(int64_t keyClass, int32_t rangeErr) {
    if (keyClass < 0 || keyClass > 0xffffffffll) return rangeErr;
    if ((static_cast<uint32_t>(keyClass) & 0x1fu) == kKeyClassAkpu) return kReturnNotFound;
    return kReturnSuccess;
}

inline bool findExternalData(DerView dict, DerView &outEd) {
    DerView ed{}, ad{};
    const bool hasEd = dictFind(dict, "ed", ed);
    const bool hasAd = dictFind(dict, "ad", ad);
    if (hasEd && hasAd) return false;
    outEd = hasEd ? ed : ad;
    return true;
}

inline int32_t checkAcl(DerView ed, const char *op) {
    if (!ed.data) return kReturnSuccess;
    DerView dict = ed;
    if (ed.len >= 2 && ed.data[0] == kTagOctet) {
        if (!readExactTlv(ed, kTagOctet, dict)) return kReturnPolicyInvalid;
        if (dict.len == 0) return kReturnSuccess;
    }
    if (!dictValidate(dict)) return kReturnPolicyInvalid;

    DerView acl;
    if (!dictFind(dict, "acl", acl)) return kReturnSuccess;
    if (!dictValidate(acl)) return kReturnPolicyInvalid;

    bool hasPrp = false;
    bool hasPrpTrue = false;
    bool badPrp = false;
    bool hasUnsupportedOrFalse = false;
    size_t opEntries = 0;
    DerView opConstraint{};
    DerView daclConstraint{};

    dictWalk(acl, [&](DerView k, DerView v) {
        if (strEq(k, "prp")) {
            hasPrp = true;
            bool req = false;
            if (!readBool(v, req)) badPrp = true;
            else if (req) hasPrpTrue = true;
            return true;
        }
        ++opEntries;
        if (!isSupportedAclOp(k)) {
            hasUnsupportedOrFalse = true;
            return true;
        }
        bool b = false;
        if (!readBool(v, b) || !b) hasUnsupportedOrFalse = true;
        if (op && strEq(k, op)) opConstraint = v;
        if (strEq(k, "dacl")) daclConstraint = v;
        return true;
    });

    if (badPrp) return kReturnPolicyInvalid;
    if (hasPrpTrue || hasUnsupportedOrFalse) return kReturnPolicyError;
    if (opEntries == 0) return hasPrp ? kReturnPolicyError : kReturnSuccess;
    if (!op) return kReturnSuccess;

    DerView chosen = opConstraint.data ? opConstraint : daclConstraint;
    bool allowed = false;
    if (!chosen.data || !readBool(chosen, allowed) || !allowed) return kReturnPolicyError;
    return kReturnSuccess;
}

// ---- Crypto callbacks supplied by AppleKeyStoreState ----------------------------------------

struct CryptoOps {
    // Returns 32-byte device key derived from native_aks_device_id().
    bool (*getDeviceKey)(uint8_t keyOut[32]);
    // Computes SHA-256 over up to 4 contiguous spans (nullptr/0 entries skipped).
    void (*sha256Parts)(const uint8_t *p0, size_t n0, const uint8_t *p1, size_t n1,
                        const uint8_t *p2, size_t n2, const uint8_t *p3, size_t n3,
                        uint8_t digestOut[32]);
    // AppleKeyStoreState's existing authenticated tag & keystream primitives.
    void (*wrapTag)(const uint8_t key[32], const uint8_t *plain, size_t n, uint8_t tag[kRefTagSize]);
    void (*wrapStream)(const uint8_t key[32], const uint8_t tag[kRefTagSize],
                       const uint8_t *in, uint8_t *out, size_t n);
    // Random bytes for 16-byte ref-key identifiers.
    bool (*randomBytes)(uint8_t *dst, size_t len);
    // Optional diagnostic hook: op string, kt (-1 if none), result code.
    // Lets the kernel log pin the exact EC kt/op ctkd sends. May be null.
    void (*diag)(const char *op, int64_t keyType, int32_t rc);
    // Caller-owned work area (>= 16 KiB) for EC blob construction, so the
    // kernel path keeps big buffers off the IOKit thread stack. Required
    // for EC key generation; symmetric paths do not use it.
    uint8_t *scratch;
    size_t scratchCap;
};

inline bool deriveRefKeySubkey(const CryptoOps &crypto, uint32_t keyClass,
                               const uint8_t keyId[kRefKeyIdSize], const char *label,
                               uint8_t subkeyOut[32]) {
    uint8_t devKey[32];
    if (!crypto.getDeviceKey(devKey)) return false;
    uint8_t clsLe[4];
    storeLe32(clsLe, keyClass);
    crypto.sha256Parts(devKey, sizeof devKey,
                       reinterpret_cast<const uint8_t *>(label), strlen(label),
                       clsLe, sizeof clsLe, keyId, kRefKeyIdSize, subkeyOut);
    wipeBytes(devKey, sizeof devKey);
    return true;
}

// Authenticates the ref-key metadata (magic, class, type, key_id, external_data) with deviceKey.
inline bool computeRefKeyBlobTag(const CryptoOps &crypto, int64_t keyClass, int64_t keyType,
                                 const uint8_t keyId[kRefKeyIdSize], DerView ed,
                                 uint8_t tagOut[kRefTagSize]) {
    uint8_t authKey[32];
    if (!deriveRefKeySubkey(crypto, static_cast<uint32_t>(keyClass), keyId, "UXRK-AUTH", authKey)) {
        return false;
    }
    uint8_t header[12];
    storeLe32(header + 0, kRefKeyMagic);
    storeLe32(header + 4, static_cast<uint32_t>(keyClass));
    storeLe32(header + 8, static_cast<uint32_t>(keyType));
    uint8_t edDigest[32];
    crypto.sha256Parts(ed.data, ed.len, nullptr, 0, nullptr, 0, nullptr, 0, edDigest);
    uint8_t msg[sizeof(header) + sizeof(edDigest)];
    memcpy(msg, header, sizeof header);
    memcpy(msg + sizeof header, edDigest, sizeof edDigest);
    crypto.wrapTag(authKey, msg, sizeof msg, tagOut);
    wipeBytes(authKey, sizeof authKey);
    wipeBytes(edDigest, sizeof edDigest);
    wipeBytes(msg, sizeof msg);
    return true;
}

// ---- Ref-key blob & authenticated encrypted cipher envelope ---------------------------------

struct ParsedRefKey {
    int64_t keyClass = 0;
    int64_t keyType = 0;
    uint8_t keyId[kRefKeyIdSize]{};
    DerView ed{};
};

inline int32_t parseRefKeyBlob(const CryptoOps &crypto, DerView blob, ParsedRefKey &parsed) {
    if (!dictValidate(blob)) return kReturnDecodeError;
    DerView innerRk;
    if (!dictFind(blob, "rk", innerRk) || !dictValidate(innerRk)) return kReturnDecodeError;

    DerView bcDer, ktDer, kvDer, idDer, idBytes;
    int64_t kv = 0;
    if (!dictFind(innerRk, "bc", bcDer) || !readInt(bcDer, parsed.keyClass)) return kReturnDecodeError;
    if (!dictFind(innerRk, "kt", ktDer) || !readInt(ktDer, parsed.keyType)) return kReturnDecodeError;
    if (!dictFind(innerRk, "kv", kvDer) || !readInt(kvDer, kv) || kv != 1) return kReturnDecodeError;
    if (!dictFind(innerRk, "id", idDer) || !readExactTlv(idDer, kTagOctet, idBytes) ||
        idBytes.len != kRefKeyIdFieldSize) {
        return kReturnDecodeError;
    }

    if (loadLe32(idBytes.data) != kRefKeyMagic) return kReturnDecodeError;
    memcpy(parsed.keyId, idBytes.data + 4, kRefKeyIdSize);

    DerView ed;
    if (!findExternalData(blob, ed)) return kReturnDecodeError;
    parsed.ed = ed;
    if (parsed.keyType != kKeyTypeSym && !isEcKeyType(parsed.keyType)) return kReturnUnsupported;
    if (int32_t r = checkKeyClass(parsed.keyClass, kReturnDecodeError)) return r;

    uint8_t expectedTag[kRefTagSize];
    if (!computeRefKeyBlobTag(crypto, parsed.keyClass, parsed.keyType, parsed.keyId, parsed.ed, expectedTag)) {
        return kReturnError;
    }
    const bool macOk = constantTimeEq(expectedTag, idBytes.data + 4 + kRefKeyIdSize, kRefTagSize);
    wipeBytes(expectedTag, sizeof expectedTag);
    return macOk ? kReturnSuccess : kReturnDecodeError;
}

// ---- EC P-256 ref keys (ctkd sepkey generation) ---------------------------------------------
//
// ctkd/TKSEPKey asks selector 43 to generate an EC key (aks_key_type for
// p256; the exact numeric kt is not yet pinned from a device log, so any
// small nonzero kt is treated as EC P-256 and preserved verbatim in the
// blob -- the diag callback logs op+kt so the next boot pins it). The
// private scalar is derived deterministically from the device identity
// (deviceKey || "UXEC-PRIV" || class || key_id), so the blob alone is
// sufficient and no key material is stored anywhere. This is software
// key storage, not SEP hardware protection and not attestation: the
// public key is returned in external data under "pubk" (X9.63
// uncompressed, the key TKSEPKey reads back), signing is ECDSA over a
// caller-supplied digest, and ECDH returns the raw shared X coordinate.
//
// Arithmetic is deliberately simple double-and-add over 4x64 limbs:
// keygen/sign/verify/ECDH are rare operations and this keeps the
// freestanding kernel code auditable. Not constant-time; the scalar
// never leaves the kernel and the threat model here is a software
// keystore on a device without a SEP, documented as such.

constexpr int64_t kKeyTypeEcMax = 16;
inline bool isEcKeyType(int64_t kt) { return kt >= 1 && kt <= kKeyTypeEcMax; }

struct EcInt {
    uint64_t w[4];  // little-endian limbs
};

inline EcInt ecFromBytes(const uint8_t b[32]) {
    EcInt r{};
    for (int i = 0; i < 32; ++i) r.w[i / 8] |= static_cast<uint64_t>(b[31 - i]) << (8 * (i % 8));
    return r;
}
inline void ecToBytes(const EcInt &a, uint8_t b[32]) {
    for (int i = 0; i < 32; ++i) b[31 - i] = static_cast<uint8_t>(a.w[i / 8] >> (8 * (i % 8)));
}
inline int ecCmp(const EcInt &a, const EcInt &b) {
    for (int i = 3; i >= 0; --i) {
        if (a.w[i] != b.w[i]) return a.w[i] > b.w[i] ? 1 : -1;
    }
    return 0;
}
inline bool ecIsZero(const EcInt &a) { return !(a.w[0] | a.w[1] | a.w[2] | a.w[3]); }
// a - b, requires a >= b.
inline EcInt ecSubRaw(const EcInt &a, const EcInt &b) {
    EcInt r{};
    uint64_t borrow = 0;
    for (int i = 0; i < 4; ++i) {
        __uint128_t cur = static_cast<__uint128_t>(a.w[i]) - b.w[i] - borrow;
        r.w[i] = static_cast<uint64_t>(cur);
        borrow = (cur >> 64) & 1 ? 1 : 0;
    }
    return r;
}
// (a + b) mod m, requires a, b < m.
inline EcInt ecAddMod(const EcInt &a, const EcInt &b, const EcInt &m) {
    EcInt r{};
    __uint128_t carry = 0;
    for (int i = 0; i < 4; ++i) {
        carry += static_cast<__uint128_t>(a.w[i]) + b.w[i];
        r.w[i] = static_cast<uint64_t>(carry);
        carry >>= 64;
    }
    if (carry || ecCmp(r, m) >= 0) r = ecSubRaw(r, m);
    return r;
}
// (a - b) mod m, requires a, b < m.
inline EcInt ecSubMod(const EcInt &a, const EcInt &b, const EcInt &m) {
    if (ecCmp(a, b) >= 0) return ecSubRaw(a, b);
    return ecAddMod(a, ecSubRaw(m, b), m);  // b > 0 here, so m-b < m
}
// (a * b) mod m by double-and-add, requires a, b < m.
inline EcInt ecMulMod(const EcInt &a, const EcInt &b, const EcInt &m) {
    EcInt r{};
    EcInt cur = a;
    for (int i = 0; i < 256; ++i) {
        if ((b.w[i / 64] >> (i % 64)) & 1) r = ecAddMod(r, cur, m);
        cur = ecAddMod(cur, cur, m);
    }
    return r;
}
// a^e mod m (e as 256-bit), requires a < m.
inline EcInt ecPowMod(const EcInt &a, const EcInt &e, const EcInt &m) {
    EcInt r{{1, 0, 0, 0}};
    EcInt cur = a;
    for (int i = 0; i < 256; ++i) {
        if ((e.w[i / 64] >> (i % 64)) & 1) r = ecMulMod(r, cur, m);
        cur = ecMulMod(cur, cur, m);
    }
    return r;
}
// Reduce a 256-bit value mod m (m close to 2^256 for both p and n).
inline EcInt ecReduce(const EcInt &a, const EcInt &m) {
    EcInt r{};
    for (int i = 255; i >= 0; --i) {
        r = ecAddMod(r, r, m);
        if ((a.w[i / 64] >> (i % 64)) & 1) {
            EcInt one{{1, 0, 0, 0}};
            r = ecAddMod(r, one, m);
        }
    }
    return r;
}

inline EcInt ecP() {
    static const uint8_t b[32] = {0xff,0xff,0xff,0xff,0x00,0x00,0x00,0x01,0x00,0x00,0x00,0x00,
                                  0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xff,0xff,0xff,0xff,
                                  0xff,0xff,0xff,0xff,0xff,0xff,0xff,0xff};
    return ecFromBytes(b);
}
inline EcInt ecN() {
    static const uint8_t b[32] = {0xff,0xff,0xff,0xff,0x00,0x00,0x00,0x00,0xff,0xff,0xff,0xff,
                                  0xff,0xff,0xff,0xff,0xbc,0xe6,0xfa,0xad,0xa7,0x17,0x9e,0x84,
                                  0xf3,0xb9,0xca,0xc2,0xfc,0x63,0x25,0x51};
    return ecFromBytes(b);
}
inline EcInt ecB() {
    static const uint8_t b[32] = {0x5a,0xc6,0x35,0xd8,0xaa,0x3a,0x93,0xe7,0xb3,0xeb,0xbd,0x55,
                                  0x76,0x98,0x86,0xbc,0x65,0x1d,0x06,0xb0,0xcc,0x53,0xb0,0xf6,
                                  0x3b,0xce,0x3c,0x3e,0x27,0xd2,0x60,0x4b};
    return ecFromBytes(b);
}

struct EcPoint {
    EcInt x, y, z;  // Jacobian; z == 0 is infinity
};

inline EcPoint ecGenerator() {
    static const uint8_t gx[32] = {0x6b,0x17,0xd1,0xf2,0xe1,0x2c,0x42,0x47,0xf8,0xbc,0xe6,0xe5,
                                   0x63,0xa4,0x40,0xf2,0x77,0x03,0x7d,0x81,0x2d,0xeb,0x33,0xa0,
                                   0xf4,0xa1,0x39,0x45,0xd8,0x98,0xc2,0x96};
    static const uint8_t gy[32] = {0x4f,0xe3,0x42,0xe2,0xfe,0x1a,0x7f,0x9b,0x8e,0xe7,0xeb,0x4a,
                                   0x7c,0x0f,0x9e,0x16,0x2b,0xce,0x33,0x57,0x6b,0x31,0x5e,0xce,
                                   0xcb,0xb6,0x40,0x68,0x37,0xbf,0x51,0xf5};
    EcPoint g{ecFromBytes(gx), ecFromBytes(gy), EcInt{{1, 0, 0, 0}}};
    return g;
}

inline EcPoint ecDouble(const EcPoint &pt) {
    const EcInt p = ecP();
    if (ecIsZero(pt.z) || ecIsZero(pt.y)) return EcPoint{{}, {}, {}};
    // a = -3 curve: M = 3 (X - Z^2)(X + Z^2), S = 4 X Y^2
    EcInt z2 = ecMulMod(pt.z, pt.z, p);
    EcInt m = ecMulMod(ecSubMod(pt.x, z2, p), ecAddMod(pt.x, z2, p), p);
    m = ecAddMod(ecAddMod(m, m, p), m, p);
    EcInt y2 = ecMulMod(pt.y, pt.y, p);
    EcInt s = ecMulMod(pt.x, y2, p);
    s = ecAddMod(ecAddMod(s, s, p), ecAddMod(s, s, p), p);  // 4XY^2
    EcInt x3 = ecSubMod(ecMulMod(m, m, p), ecAddMod(s, s, p), p);
    EcInt y4 = ecMulMod(y2, y2, p);
    EcInt eightY4 = ecAddMod(ecAddMod(y4, y4, p), ecAddMod(y4, y4, p), p);
    eightY4 = ecAddMod(eightY4, eightY4, p);  // 8Y^4
    EcInt y3 = ecSubMod(ecMulMod(m, ecSubMod(s, x3, p), p), eightY4, p);
    EcInt z3 = ecMulMod(ecAddMod(pt.y, pt.y, p), pt.z, p);
    return EcPoint{x3, y3, z3};
}

inline EcPoint ecAdd(const EcPoint &a, const EcPoint &b) {
    const EcInt p = ecP();
    if (ecIsZero(a.z)) return b;
    if (ecIsZero(b.z)) return a;
    EcInt z1z1 = ecMulMod(a.z, a.z, p);
    EcInt z2z2 = ecMulMod(b.z, b.z, p);
    EcInt u1 = ecMulMod(a.x, z2z2, p);
    EcInt u2 = ecMulMod(b.x, z1z1, p);
    EcInt s1 = ecMulMod(ecMulMod(a.y, b.z, p), z2z2, p);
    EcInt s2 = ecMulMod(ecMulMod(b.y, a.z, p), z1z1, p);
    if (ecCmp(u1, u2) == 0) {
        if (ecCmp(s1, s2) != 0) return EcPoint{{}, {}, {}};
        return ecDouble(a);
    }
    EcInt h = ecSubMod(u2, u1, p);
    EcInt r = ecSubMod(s2, s1, p);
    EcInt h2 = ecMulMod(h, h, p);
    EcInt h3 = ecMulMod(h, h2, p);
    EcInt x3 = ecSubMod(ecSubMod(ecMulMod(r, r, p), h3, p),
                        ecAddMod(ecMulMod(u1, h2, p), ecMulMod(u1, h2, p), p), p);
    EcInt y3 = ecSubMod(ecMulMod(r, ecSubMod(ecMulMod(u1, h2, p), x3, p), p),
                        ecMulMod(s1, h3, p), p);
    EcInt z3 = ecMulMod(ecMulMod(h, a.z, p), b.z, p);
    return EcPoint{x3, y3, z3};
}

inline EcPoint ecScalarMul(const EcInt &k, const EcPoint &pt) {
    EcPoint r{{}, {}, {}};
    for (int i = 255; i >= 0; --i) {
        r = ecDouble(r);
        if ((k.w[i / 64] >> (i % 64)) & 1) r = ecAdd(r, pt);
    }
    return r;
}

// Affine (x, y); false for infinity.
inline bool ecAffine(const EcPoint &pt, EcInt &xOut, EcInt &yOut) {
    if (ecIsZero(pt.z)) return false;
    const EcInt p = ecP();
    EcInt pMinus2 = ecSubRaw(p, EcInt{{2, 0, 0, 0}});
    EcInt zInv = ecPowMod(pt.z, pMinus2, p);
    EcInt zInv2 = ecMulMod(zInv, zInv, p);
    xOut = ecMulMod(pt.x, zInv2, p);
    yOut = ecMulMod(pt.y, ecMulMod(zInv2, zInv, p), p);
    return true;
}

inline bool ecOnCurve(const EcInt &x, const EcInt &y) {
    const EcInt p = ecP();
    if (ecCmp(x, p) >= 0 || ecCmp(y, p) >= 0) return false;
    EcInt lhs = ecMulMod(y, y, p);
    EcInt rhs = ecMulMod(ecMulMod(x, x, p), x, p);
    EcInt threeX = ecAddMod(ecAddMod(x, x, p), x, p);
    rhs = ecAddMod(ecSubMod(rhs, threeX, p), ecB(), p);
    return ecCmp(lhs, rhs) == 0;
}

// Private scalar for (class, key_id): derived, never stored.
inline bool ecPrivateScalar(const CryptoOps &crypto, int64_t keyClass,
                            const uint8_t keyId[kRefKeyIdSize], EcInt &scalarOut) {
    uint8_t subkey[32];
    if (!deriveRefKeySubkey(crypto, static_cast<uint32_t>(keyClass), keyId, "UXEC-PRIV", subkey)) {
        return false;
    }
    EcInt n = ecN();
    EcInt v = ecReduce(ecFromBytes(subkey), ecSubRaw(n, EcInt{{1, 0, 0, 0}}));
    wipeBytes(subkey, sizeof subkey);
    scalarOut = ecAddMod(v, EcInt{{1, 0, 0, 0}}, n);
    return !ecIsZero(scalarOut);
}

// X9.63 uncompressed public key (0x04 || X || Y) for a ref key.
inline bool ecPublicKey(const CryptoOps &crypto, int64_t keyClass,
                        const uint8_t keyId[kRefKeyIdSize], uint8_t pubOut[65]) {
    EcInt priv;
    if (!ecPrivateScalar(crypto, keyClass, keyId, priv)) return false;
    EcInt x, y;
    bool ok = ecAffine(ecScalarMul(priv, ecGenerator()), x, y);
    wipeBytes(&priv, sizeof priv);
    if (!ok) return false;
    pubOut[0] = 0x04;
    ecToBytes(x, pubOut + 1);
    ecToBytes(y, pubOut + 33);
    return true;
}

inline bool ecParsePublic(const uint8_t *data, size_t len, EcPoint &ptOut) {
    if (len != 65 || data[0] != 0x04) return false;
    EcInt x = ecFromBytes(data + 1);
    EcInt y = ecFromBytes(data + 33);
    if (!ecOnCurve(x, y)) return false;
    ptOut = EcPoint{x, y, EcInt{{1, 0, 0, 0}}};
    return true;
}

// ECDSA sign over a 32-byte digest; DER SEQUENCE { INTEGER r, INTEGER s }, low-s.
inline int32_t ecSignDigest(const CryptoOps &crypto, const ParsedRefKey &rk,
                            const uint8_t digest[32], DerBuf &sigDer) {
    EcInt priv;
    if (!ecPrivateScalar(crypto, rk.keyClass, rk.keyId, priv)) return kReturnError;
    const EcInt n = ecN();
    EcInt e = ecReduce(ecFromBytes(digest), n);
    for (uint8_t counter = 0; counter < 16; ++counter) {
        uint8_t kHash[32];
        uint8_t privBytes[32];
        ecToBytes(priv, privBytes);
        crypto.sha256Parts(privBytes, 32, digest, 32, &counter, 1, nullptr, 0, kHash);
        wipeBytes(privBytes, sizeof privBytes);
        EcInt k = ecReduce(ecFromBytes(kHash), ecSubRaw(n, EcInt{{1, 0, 0, 0}}));
        wipeBytes(kHash, sizeof kHash);
        k = ecAddMod(k, EcInt{{1, 0, 0, 0}}, n);
        EcInt x, y;
        if (!ecAffine(ecScalarMul(k, ecGenerator()), x, y)) continue;
        EcInt r = ecReduce(x, n);
        if (ecIsZero(r)) continue;
        EcInt kInv = ecPowMod(k, ecSubRaw(n, EcInt{{2, 0, 0, 0}}), n);
        EcInt s = ecMulMod(kInv, ecAddMod(e, ecMulMod(r, priv, n), n), n);
        wipeBytes(&k, sizeof k);
        wipeBytes(&kInv, sizeof kInv);
        if (ecIsZero(s)) continue;
        EcInt halfN = n;
        // halfN >>= 1
        for (int i = 0; i < 3; ++i) halfN.w[i] = (halfN.w[i] >> 1) | (halfN.w[i + 1] << 63);
        halfN.w[3] >>= 1;
        if (ecCmp(s, halfN) > 0) s = ecSubRaw(n, s);
        uint8_t rBytes[32], sBytes[32];
        ecToBytes(r, rBytes);
        ecToBytes(s, sBytes);
        // DER integers: strip leading zeros, prepend 0x00 if high bit set.
        auto derIntLen = [](const uint8_t b[32]) {
            size_t i = 0;
            while (i < 31 && b[i] == 0) ++i;
            return (32 - i) + ((b[i] & 0x80) ? 1 : 0);
        };
        auto writeDerInt = [](DerBuf &out, const uint8_t b[32]) {
            size_t i = 0;
            while (i < 31 && b[i] == 0) ++i;
            out.putByte(kTagInt);
            writeLen(out, (32 - i) + ((b[i] & 0x80) ? 1 : 0));
            if (b[i] & 0x80) out.putByte(0);
            out.putBytes(b + i, 32 - i);
        };
        uint8_t seqRaw[80];
        DerBuf seq{seqRaw, sizeof seqRaw};
        seq.putByte(kTagSeq);
        writeLen(seq, (2 + derIntLen(rBytes)) + (2 + derIntLen(sBytes)));
        writeDerInt(seq, rBytes);
        writeDerInt(seq, sBytes);
        wipeBytes(&priv, sizeof priv);
        if (!seq.ok) return kReturnNoSpace;
        sigDer.reset();
        writeOctet(sigDer, seqRaw, seq.len);
        return sigDer.ok ? kReturnSuccess : kReturnNoSpace;
    }
    wipeBytes(&priv, sizeof priv);
    return kReturnError;
}

inline bool ecVerifyDigest(const uint8_t pub[65], const uint8_t digest[32],
                           const uint8_t *sig, size_t sigLen) {
    EcPoint q;
    if (!ecParsePublic(pub, 65, q)) return false;
    DerView body;
    if (!readExactTlv(DerView{sig, sigLen}, kTagSeq, body)) return false;
    uint8_t tag = 0;
    DerView rVal, sVal;
    size_t rLen = 0, sLen = 0;
    if (!readTlv(body, tag, rVal, rLen) || tag != kTagInt) return false;
    if (!readTlv(DerView{body.data + rLen, body.len - rLen}, tag, sVal, sLen) ||
        tag != kTagInt || rLen + sLen != body.len) return false;
    auto toScalar = [](DerView v, EcInt &out) {
        if (v.len == 0 || v.len > 33) return false;
        if (v.len == 33 && v.data[0] != 0) return false;
        uint8_t b[32] = {};
        size_t n = v.len == 33 ? 32 : v.len;
        memcpy(b + (32 - n), v.data + (v.len - n), n);
        out = ecFromBytes(b);
        return true;
    };
    EcInt r, s;
    if (!toScalar(rVal, r) || !toScalar(sVal, s)) return false;
    const EcInt n = ecN();
    if (ecIsZero(r) || ecIsZero(s) || ecCmp(r, n) >= 0 || ecCmp(s, n) >= 0) return false;
    EcInt e = ecReduce(ecFromBytes(digest), n);
    EcInt sInv = ecPowMod(s, ecSubRaw(n, EcInt{{2, 0, 0, 0}}), n);
    EcInt u1 = ecMulMod(e, sInv, n);
    EcInt u2 = ecMulMod(r, sInv, n);
    EcInt x, y;
    if (!ecAffine(ecAdd(ecScalarMul(u1, ecGenerator()), ecScalarMul(u2, q)), x, y)) return false;
    return ecCmp(ecReduce(x, n), r) == 0;
}

// Merge "pubk" into external data, preserving the caller's dict entries
// and the octet-wrapped shape if that is how it arrived.
// work layout: [merged 4096][dict 2048][sort 2048]; workCap >= 8192.
inline int32_t ecMergePubk(DerView ed, const uint8_t pub[65], uint8_t *work, size_t workCap,
                           DerView &mergedOut) {
    if (!work || workCap < 8192) return kReturnNoSpace;
    uint8_t pubRaw[80];
    DerBuf pubDer{pubRaw, sizeof pubRaw};
    writeOctet(pubDer, pub, 65);
    if (!pubDer.ok) return kReturnNoSpace;

    bool wrapped = false;
    DerView dict = ed;
    if (ed.data && ed.len >= 2 && ed.data[0] == kTagOctet) {
        if (!readExactTlv(ed, kTagOctet, dict)) return kReturnPolicyInvalid;
        wrapped = dict.len != 0;
        if (!wrapped) dict = {};
    }
    // Collect existing entries (raw value DER), dropping any stale pubk.
    struct RawEntry { DerView key; DerView val; char keyBuf[16]; };
    RawEntry entries[16];
    size_t count = 0;
    if (dict.data) {
        bool ok = dictWalk(dict, [&](DerView k, DerView v) {
            if (strEq(k, "pubk")) return true;
            if (count >= 15 || k.len >= sizeof entries[0].keyBuf) return false;
            memcpy(entries[count].keyBuf, k.data, k.len);
            entries[count].keyBuf[k.len] = 0;
            entries[count].key = k;
            entries[count].val = v;
            ++count;
            return true;
        });
        if (!ok) return kReturnPolicyInvalid;
    }
    DictEntrySpec specs[16];
    for (size_t i = 0; i < count; ++i) specs[i] = {entries[i].keyBuf, entries[i].val};
    specs[count] = {"pubk", pubDer.view()};

    uint8_t *dictRaw = work + 4096;
    uint8_t *sortScratch = work + 6144;
    DerBuf dictBuf{dictRaw, 2048};
    if (!writeSortedDict(dictBuf, specs, count + 1, sortScratch, 2048)) {
        return kReturnNoSpace;
    }
    DerBuf merged{work, 4096};
    if (wrapped) writeOctet(merged, dictRaw, dictBuf.len);
    else merged.putBytes(dictRaw, dictBuf.len);
    if (!merged.ok) return kReturnNoSpace;
    mergedOut = merged.view();
    return kReturnSuccess;
}


inline int32_t buildRefKeyBlob(const CryptoOps &crypto, int64_t keyClass, int64_t keyType, DerView ed,
                               uint8_t keyIdOut[kRefKeyIdSize], DerBuf &blobOut) {
    if (keyType != kKeyTypeSym && !isEcKeyType(keyType)) return kReturnUnsupported;
    if (int32_t r = checkKeyClass(keyClass, kReturnBadArgument)) return r;
    if (int32_t r = checkAcl(ed, nullptr)) return r;
    if (!crypto.randomBytes(keyIdOut, kRefKeyIdSize)) return kReturnError;

    // EC sepkey: derive the keypair and return the public key in external
    // data ("pubk", X9.63), merged over the caller's params dict. Big
    // buffers live in the caller's scratch, not on the kernel stack.
    if (isEcKeyType(keyType)) {
        if (!crypto.scratch || crypto.scratchCap < 16384) return kReturnNoSpace;
        uint8_t pub[65];
        if (!ecPublicKey(crypto, keyClass, keyIdOut, pub)) return kReturnError;
        DerView merged;
        if (int32_t r = ecMergePubk(ed, pub, crypto.scratch, 8192, merged)) return r;
        ed = merged;
    }

    uint8_t idBuf[kRefKeyIdFieldSize];
    storeLe32(idBuf, kRefKeyMagic);
    memcpy(idBuf + 4, keyIdOut, kRefKeyIdSize);
    if (!computeRefKeyBlobTag(crypto, keyClass, keyType, keyIdOut, ed, idBuf + 4 + kRefKeyIdSize)) {
        return kReturnError;
    }

    uint8_t bcRaw[16], ktRaw[16], kvRaw[16], idRaw[48];
    DerBuf bcBuf{bcRaw, sizeof bcRaw}, ktBuf{ktRaw, sizeof ktRaw},
           kvBuf{kvRaw, sizeof kvRaw}, idDerBuf{idRaw, sizeof idRaw};
    writeInt(bcBuf, keyClass);
    writeInt(ktBuf, keyType);
    writeInt(kvBuf, 1);
    writeOctet(idDerBuf, idBuf, sizeof idBuf);
    if (!bcBuf.ok || !ktBuf.ok || !kvBuf.ok || !idDerBuf.ok) return kReturnError;

    uint8_t innerRaw[192], innerScratch[192];
    DerBuf innerRk{innerRaw, sizeof innerRaw};
    const DictEntrySpec innerSpecs[4] = {
        {"bc", bcBuf.view()},
        {"kt", ktBuf.view()},
        {"kv", kvBuf.view()},
        {"id", idDerBuf.view()},
    };
    if (!writeSortedDict(innerRk, innerSpecs, 4, innerScratch, sizeof innerScratch)) {
        return kReturnNoSpace;
    }

    // Outer dict contains "rk" and optional "ed".
    uint8_t outerScratchStack[1024];
    uint8_t *outerScratch = outerScratchStack;
    size_t outerScratchCap = sizeof outerScratchStack;
    if (isEcKeyType(keyType)) {  // scratch[8192..16384] (checked above)
        outerScratch = crypto.scratch + 8192;
        outerScratchCap = 8192;
    }
    DictEntrySpec outerSpecs[2];
    size_t outerCount = 0;
    outerSpecs[outerCount++] = {"rk", innerRk.view()};
    if (ed.data) outerSpecs[outerCount++] = {"ed", ed};
    blobOut.reset();
    if (!writeSortedDict(blobOut, outerSpecs, outerCount, outerScratch, outerScratchCap)) {
        return kReturnNoSpace;
    }
    return kReturnSuccess;
}

// Seals plaintext into a DER OCTET STRING carrying:
//   ['UXRC' (4B) || le32(keyClass) (4B) || keyId (16B) || wrapTag (8B) || wrapStream(plain) (N)]
// keyed by SHA-256(deviceKey || "UXRC-KEY" || le32(keyClass) || keyId).
inline int32_t sealPayload(const CryptoOps &crypto, int64_t keyClass,
                           const uint8_t keyId[kRefKeyIdSize], DerView plain, DerBuf &cipherDer) {
    if (plain.len > kMaxPlaintextSize) return kReturnNoSpace;
    const size_t envLen = kCipherHeaderSize + plain.len;
    const size_t needed = 1 + derLengthBytes(envLen) + envLen;
    if (needed > cipherDer.cap) return kReturnNoSpace;

    uint8_t subkey[32];
    if (!deriveRefKeySubkey(crypto, static_cast<uint32_t>(keyClass), keyId, "UXRC-KEY", subkey)) {
        return kReturnError;
    }

    uint8_t header[kCipherHeaderSize];
    storeLe32(header + 0, kRefCipherMagic);
    storeLe32(header + 4, static_cast<uint32_t>(keyClass));
    memcpy(header + 8, keyId, kRefKeyIdSize);
    crypto.wrapTag(subkey, plain.data, plain.len, header + 24);

    cipherDer.reset();
    cipherDer.putByte(kTagOctet);
    writeLen(cipherDer, envLen);
    cipherDer.putBytes(header, kCipherHeaderSize);
    if (plain.len) {
        if (!cipherDer.ok || plain.len > cipherDer.cap - cipherDer.len) {
            wipeBytes(subkey, sizeof subkey);
            return kReturnNoSpace;
        }
        crypto.wrapStream(subkey, header + 24, plain.data, cipherDer.data + cipherDer.len, plain.len);
        cipherDer.len += plain.len;
    }
    wipeBytes(subkey, sizeof subkey);
    wipeBytes(header, sizeof header);
    return cipherDer.ok ? kReturnSuccess : kReturnNoSpace;
}

inline int32_t unsealPayload(const CryptoOps &crypto, const ParsedRefKey &rk,
                             DerView cipherDer, DerBuf &plainDer) {
    DerView env;
    if (!readExactTlv(cipherDer, kTagOctet, env) || env.len < kCipherHeaderSize) {
        return kReturnDecodeError;
    }
    if (loadLe32(env.data + 0) != kRefCipherMagic ||
        loadLe32(env.data + 4) != static_cast<uint32_t>(rk.keyClass) ||
        !constantTimeEq(env.data + 8, rk.keyId, kRefKeyIdSize)) {
        return kReturnDecodeError;
    }

    const size_t plainLen = env.len - kCipherHeaderSize;
    if (plainLen > kMaxPlaintextSize) return kReturnNoSpace;
    const size_t needed = 1 + derLengthBytes(plainLen) + plainLen;
    if (needed > plainDer.cap) return kReturnNoSpace;

    uint8_t subkey[32];
    if (!deriveRefKeySubkey(crypto, static_cast<uint32_t>(rk.keyClass), rk.keyId, "UXRC-KEY", subkey)) {
        return kReturnError;
    }

    const uint8_t *tag = env.data + 24;
    const uint8_t *cipher = env.data + kCipherHeaderSize;

    plainDer.reset();
    plainDer.putByte(kTagOctet);
    writeLen(plainDer, plainLen);
    if (!plainDer.ok || plainLen > plainDer.cap - plainDer.len) {
        wipeBytes(subkey, sizeof subkey);
        return kReturnNoSpace;
    }
    uint8_t *plainDst = plainDer.data + plainDer.len;
    if (plainLen) crypto.wrapStream(subkey, tag, cipher, plainDst, plainLen);

    uint8_t expectedTag[kRefTagSize];
    crypto.wrapTag(subkey, plainDst, plainLen, expectedTag);
    const bool tagOk = constantTimeEq(expectedTag, tag, kRefTagSize);
    wipeBytes(subkey, sizeof subkey);
    wipeBytes(expectedTag, sizeof expectedTag);
    if (!tagOk) {
        if (plainLen) wipeBytes(plainDst, plainLen);
        plainDer.reset();
        return kReturnDecodeError;
    }
    plainDer.len += plainLen;
    return kReturnSuccess;
}

// ---- Selector 43 multiplexer ----------------------------------------------------------------

inline int32_t handleRefKeyMethod(const CryptoOps &crypto, int32_t /*keybagHandle*/,
                                  const uint8_t *in, size_t inLen, DerBuf &out) {
    out.reset();
    const DerView req{in, inLen};
    if (!dictValidate(req)) return kReturnBadArgument;

    DerView opDer, opStr;
    if (!dictFind(req, "o", opDer) || !readExactTlv(opDer, kTagUtf8, opStr)) {
        return kReturnBadArgument;
    }

    if (strEq(opStr, "oc")) {
        DerView bcDer, ktDer, edDer;
        int64_t keyClass = 0, keyType = 0;
        if (!dictFind(req, "bc", bcDer) || !readInt(bcDer, keyClass)) return kReturnBadArgument;
        if (!dictFind(req, "kt", ktDer) || !readInt(ktDer, keyType)) return kReturnBadArgument;
        if (!findExternalData(req, edDer)) return kReturnBadArgument;
        uint8_t keyId[kRefKeyIdSize];
        int32_t rc = buildRefKeyBlob(crypto, keyClass, keyType, edDer, keyId, out);
        wipeBytes(keyId, sizeof keyId);
        if (crypto.diag) crypto.diag("oc", keyType, rc);
        return rc;
    }

    if (strEq(opStr, "oe") || strEq(opStr, "ow")) {
        DerView rkDer, dataDer, plain;
        if (!dictFind(req, "rk", rkDer) || !dictFind(req, "d", dataDer) ||
            !readExactTlv(dataDer, kTagOctet, plain)) {
            return kReturnBadArgument;
        }
        ParsedRefKey rk;
        if (int32_t r = parseRefKeyBlob(crypto, rkDer, rk)) return r;
        if (rk.keyType != kKeyTypeSym) return kReturnUnsupported;
        if (int32_t r = checkAcl(rk.ed, "oe")) return r;
        return sealPayload(crypto, rk.keyClass, rk.keyId, plain, out);
    }

    if (strEq(opStr, "od") || strEq(opStr, "ouw")) {
        DerView rkDer, dataDer;
        if (!dictFind(req, "rk", rkDer) || !dictFind(req, "d", dataDer)) return kReturnBadArgument;
        ParsedRefKey rk;
        if (int32_t r = parseRefKeyBlob(crypto, rkDer, rk)) return r;
        if (rk.keyType != kKeyTypeSym) return kReturnUnsupported;
        if (int32_t r = checkAcl(rk.ed, "od")) return r;
        return unsealPayload(crypto, rk, dataDer, out);
    }

    if (strEq(opStr, "ocwe") || strEq(opStr, "ocww")) {
        DerView bcDer, ktDer, dataDer, plain, edDer;
        int64_t keyClass = 0, keyType = 0;
        if (!dictFind(req, "bc", bcDer) || !readInt(bcDer, keyClass)) return kReturnBadArgument;
        if (!dictFind(req, "kt", ktDer) || !readInt(ktDer, keyType)) return kReturnBadArgument;
        if (!dictFind(req, "d", dataDer) || !readExactTlv(dataDer, kTagOctet, plain)) {
            return kReturnBadArgument;
        }
        if (!findExternalData(req, edDer)) return kReturnBadArgument;
        if (keyType != kKeyTypeSym) return kReturnUnsupported;
        if (int32_t r = checkKeyClass(keyClass, kReturnBadArgument)) return r;
        if (int32_t r = checkAcl(edDer, "oe")) return r;

        uint8_t keyId[kRefKeyIdSize];
        uint8_t blobRaw[1024];
        uint8_t cipherRaw[kMaxPlaintextSize + 64];
        DerBuf blobDer{blobRaw, sizeof blobRaw};
        DerBuf cipherDer{cipherRaw, sizeof cipherRaw};
        int32_t r = buildRefKeyBlob(crypto, keyClass, keyType, edDer, keyId, blobDer);
        if (!r) r = sealPayload(crypto, keyClass, keyId, plain, cipherDer);
        wipeBytes(keyId, sizeof keyId);
        if (r) return r;

        // aks_ref_key_create_and_{encrypt,wrap} expects SEQUENCE { OCTET(cipher_der), OCTET(blob_der) }.
        const size_t bodyLen = (1 + derLengthBytes(cipherDer.len) + cipherDer.len) +
                               (1 + derLengthBytes(blobDer.len) + blobDer.len);
        out.reset();
        out.putByte(kTagSeq);
        writeLen(out, bodyLen);
        writeOctet(out, cipherDer.data, cipherDer.len);
        writeOctet(out, blobDer.data, blobDer.len);
        return out.ok ? kReturnSuccess : kReturnNoSpace;
    }

    if (strEq(opStr, "odel")) {
        DerView rkDer;
        if (!dictFind(req, "rk", rkDer)) return kReturnBadArgument;
        ParsedRefKey rk;
        if (int32_t r = parseRefKeyBlob(crypto, rkDer, rk)) return r;
        if (int32_t r = checkAcl(rk.ed, "odel")) return r;
        return kReturnSuccess;
    }


    // EC sepkey operations. Op spellings beyond generation are not yet
    // pinned from a device log; the diag hook records what actually
    // arrives so an unknown spelling is evidence, not a silent failure.
    if (strEq(opStr, "os") || strEq(opStr, "ov") || strEq(opStr, "ok") ||
        strEq(opStr, "oex") || strEq(opStr, "odh") || strEq(opStr, "og") ||
        strEq(opStr, "op") || strEq(opStr, "opk")) {
        DerView rkDer;
        if (!dictFind(req, "rk", rkDer)) return kReturnBadArgument;
        ParsedRefKey rk;
        if (int32_t r = parseRefKeyBlob(crypto, rkDer, rk)) return r;
        if (!isEcKeyType(rk.keyType)) return kReturnUnsupported;
        char opBuf[5] = {};
        memcpy(opBuf, opStr.data, opStr.len < 4 ? opStr.len : 4);
        int32_t rc = kReturnUnsupported;
        if (strEq(opStr, "og") || strEq(opStr, "op") || strEq(opStr, "opk")) {
            uint8_t pub[65];
            if (!ecPublicKey(crypto, rk.keyClass, rk.keyId, pub)) rc = kReturnError;
            else {
                out.reset();
                writeOctet(out, pub, sizeof pub);
                rc = out.ok ? kReturnSuccess : kReturnNoSpace;
            }
        } else {
            DerView dataDer, data;
            if (!dictFind(req, "d", dataDer) || !readExactTlv(dataDer, kTagOctet, data)) {
                return kReturnBadArgument;
            }
            if (int32_t r = checkAcl(rk.ed, opBuf)) return r;
            if (strEq(opStr, "os")) {
                uint8_t digest[32];
                if (data.len == 32) memcpy(digest, data.data, 32);
                else crypto.sha256Parts(data.data, data.len, nullptr, 0, nullptr, 0,
                                        nullptr, 0, digest);
                rc = ecSignDigest(crypto, rk, digest, out);
                wipeBytes(digest, sizeof digest);
            } else if (strEq(opStr, "ov")) {
                DerView sigDer, sig;
                if ((!dictFind(req, "s", sigDer) && !dictFind(req, "sig", sigDer)) ||
                    !readExactTlv(sigDer, kTagOctet, sig)) {
                    return kReturnBadArgument;
                }
                uint8_t pub[65];
                uint8_t digest[32];
                if (data.len == 32) memcpy(digest, data.data, 32);
                else crypto.sha256Parts(data.data, data.len, nullptr, 0, nullptr, 0,
                                        nullptr, 0, digest);
                rc = ecPublicKey(crypto, rk.keyClass, rk.keyId, pub) &&
                             ecVerifyDigest(pub, digest, sig.data, sig.len)
                         ? kReturnSuccess
                         : kReturnError;
                wipeBytes(digest, sizeof digest);
            } else {  // ECDH: d is the peer X9.63 public key
                EcPoint peer;
                EcInt priv;
                if (!ecParsePublic(data.data, data.len, peer)) rc = kReturnBadArgument;
                else if (!ecPrivateScalar(crypto, rk.keyClass, rk.keyId, priv)) rc = kReturnError;
                else {
                    EcInt x, y;
                    if (!ecAffine(ecScalarMul(priv, peer), x, y)) rc = kReturnError;
                    else {
                        uint8_t shared[32];
                        ecToBytes(x, shared);
                        out.reset();
                        writeOctet(out, shared, sizeof shared);
                        wipeBytes(shared, sizeof shared);
                        rc = out.ok ? kReturnSuccess : kReturnNoSpace;
                    }
                    wipeBytes(&priv, sizeof priv);
                }
            }
        }
        if (crypto.diag) crypto.diag(opBuf, rk.keyType, rc);
        return rc;
    }

    if (crypto.diag) {
        char opBuf[9] = {};
        memcpy(opBuf, opStr.data, opStr.len < 8 ? opStr.len : 8);
        crypto.diag(opBuf, -1, kReturnUnsupported);
    }
    return kReturnUnsupported;
}

}  // namespace unixnu::aks_refkey
