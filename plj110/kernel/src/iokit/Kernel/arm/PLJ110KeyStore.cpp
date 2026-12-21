/*
 * Built-in AppleKeyStore for PLJ110: a device without a passcode whose
 * system keybag is always loaded and unlocked.
 *
 * Apple's AppleKeyStore kext (closed, SEP-backed) owns the keybags behind
 * data protection. libaks (AppleKeyStore.framework, statically in keybagd)
 * opens IOServiceMatching("AppleKeyStore") with type 0, calls selector 0,
 * then one selector per aks_* function (iOS 16.7 numbering below). keybagd
 * --init asks for the system bag (14) and only loads systembag.kb when the
 * answer is kIOReturnNotFound; answering with a handle is the path a
 * userspace reboot takes, so no bag file is needed.
 *
 * Every call is logged (selector, caller, argument shapes, result) so the
 * next selectors the system needs show up on the console; unknown ones fail
 * with kIOReturnUnsupported.
 */
#include <pexpert/arm64/board_config.h>

#if defined(PLJ110)
#include <IOKit/IOService.h>
#include <arm64/plj110_early.h>
#include <IOKit/IOUserClient.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <libkern/c++/OSString.h>
#include <sys/proc.h>
#include <libkern/OSAtomic.h>
#include <pexpert/pexpert.h>
#include <sys/random.h>
#include <sys/mount.h>
#include <sys/vnode.h>

/*
 * Selector 43 (aks_ref_key_*) + persistent identity file: adapted from
 * UniXNU/AppleKeyStoreState (NativeKeyStoreRefKey.h /
 * NativeKeyStoreIdentityFile.h, BSD-2-Clause-Patent; see
 * NativeKeyStoreState.LICENSE beside this file). Only the ref-key engine
 * and identity safeguard are taken: no soft screen-lock (8/32), and the
 * existing HKwr wrap/unwrap below is unchanged so stored keychain items
 * keep unwrapping. akpu (class 12) still answers NotFound in the engine,
 * so Apple-auth akpu->cku downgrade stays required. This is software
 * key storage keyed by a Data-volume identity file, not SEP hardware
 * protection and not attestation.
 */
#include "NativeKeyStoreRefKey.h"
#include "NativeKeyStoreIdentityFile.h"

/* libaks selectors (AppleKeyStore.framework, iOS 16.7). */
enum {
	kAKSOpen             = 0,
	kAKSCreateBag        = 2,
	kAKSSaveBag          = 3,
	kAKSUnloadBag        = 4,
	kAKSSetSystem        = 5,
	kAKSLoadBag          = 6,
	kAKSGetLockState     = 7,
	kAKSUnlockDevice     = 9,
	kAKSWrapKey          = 10,
	kAKSUnwrapKey        = 11,
	kAKSUnlockBag        = 12,
	kAKSLockBag          = 13,
	kAKSGetSystem        = 14,
	kAKSGetDeviceState   = 17,
	kAKSGetConfiguration = 31,
	kAKSGetExtDeviceState = 35,     /* aks_get_extended_device_state */
	kAKSAssertHold       = 26,
	kAKSAssertDrop       = 27,
	kAKSUnloadSessionBags = 55,
	kAKSNotifyStateSet   = 102,
	kAKSNotifyStateIsSet = 103,
	kAKSAssertConsume    = 101,     /* aks_assert_consume */
	kAKSRefKey           = 43,      /* aks_ref_key_* */
	kAKSVerifyPassword   = 42,      /* _aks_verify_password (24A446 0x23ecd9bd0) */
};

/* The system (device) bag handle. */
#define PLJ110_AKS_SYSTEM_HANDLE 0

/*
 * aks lock state bits (aks_get_lock_state): bit 2 is "unlocked since boot"
 * (MobileKeyBag MKBDeviceUnlockedSinceBoot); clear lock bits = unlocked.
 */
#define PLJ110_AKS_LOCK_STATE    0x4

class AppleKeyStore : public IOService {
	OSDeclareDefaultStructors(AppleKeyStore);

public:
	bool start(IOService *provider) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleKeyStore, IOService);

bool
AppleKeyStore::start(IOService *provider)
{
	if (!IOService::start(provider)) {
		return false;
	}
	setProperty(kIOUserClientClassKey, "AppleKeyStoreUserClient");
	registerService();
	IOLog("PLJ110 AKS: AppleKeyStore registered (no passcode, unlocked)\n");
	return true;
}

class AppleKeyStoreUserClient : public IOUserClient {
	OSDeclareDefaultStructors(AppleKeyStoreUserClient);

public:
	IOReturn clientClose(void) APPLE_KEXT_OVERRIDE;
	IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
	    IOExternalMethodDispatch *dispatch, OSObject *target,
	    void *reference) APPLE_KEXT_OVERRIDE;
};

OSDefineMetaClassAndStructors(AppleKeyStoreUserClient, IOUserClient);

IOReturn
AppleKeyStoreUserClient::clientClose(void)
{
	terminate();
	return kIOReturnSuccess;
}

/* Copy len bytes to the caller's output structure (inband or descriptor). */
static IOReturn
plj110_aks_struct_out(IOExternalMethodArguments *args, const void *buf, uint32_t len)
{
	if (args->structureOutputDescriptor != NULL) {
		if (len > args->structureOutputDescriptor->getLength()) {
			return kIOReturnNoSpace;
		}
		IOMemoryDescriptor *out = args->structureOutputDescriptor;
		IOReturn result = out->prepare();
		if (result != kIOReturnSuccess) return result;
		IOByteCount written = out->writeBytes(0, buf, len);
		IOReturn completed = out->complete();
		if (written != len) return kIOReturnUnderrun;
		if (completed != kIOReturnSuccess) return completed;
		args->structureOutputDescriptorSize = len;
		return kIOReturnSuccess;
	}
	if (args->structureOutput == NULL || len > args->structureOutputSize) {
		return kIOReturnNoSpace;
	}
	memcpy(args->structureOutput, buf, len);
	args->structureOutputSize = len;
	return kIOReturnSuccess;
}

/* Append SEQUENCE { UTF8String key, INTEGER value } (short forms only). */
static uint32_t
plj110_aks_der_pair(uint8_t *p, const char *key, uint8_t value)
{
	uint32_t klen = (uint32_t)strlen(key);
	uint32_t n = 0;
	p[n++] = 0x30;
	p[n++] = (uint8_t)(2 + klen + 3);
	p[n++] = 0x0c;
	p[n++] = (uint8_t)klen;
	memcpy(p + n, key, klen);
	n += klen;
	p[n++] = 0x02;
	p[n++] = 0x01;
	p[n++] = value;
	return n;
}

/*
 * Device state (selector 17): a DER SET of key/INTEGER pairs that libaks
 * decode_extended_state reads: ss state, sls lock state (MKBGetDeviceLockState:
 * 0 = unlocked), sb backoff, sfa failed attempts, sgs generation, sas
 * assertions, sgpe grace period, srcd recovery countdown.
 */
static IOReturn
plj110_aks_device_state(IOExternalMethodArguments *args)
{
	static const struct {
		const char *key;
		uint8_t value;
	} fields[] = {
		{ "ss", PLJ110_AKS_LOCK_STATE }, { "sls", 0 }, { "sb", 0 }, { "sfa", 0 },
		{ "sgs", 0 }, { "sas", 0 }, { "sgpe", 0 }, { "srcd", 0 },
	};
	uint8_t buf[128];
	uint32_t n = 2;
	for (unsigned int i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
		n += plj110_aks_der_pair(buf + n, fields[i].key, fields[i].value);
	}
	buf[0] = 0x31;
	buf[1] = (uint8_t)(n - 2);
	return plj110_aks_struct_out(args, buf, n);
}

/*
 * Selector 31 (aks_get_configuration), full form from UniXNU
 * AppleKeyStoreState 5b99277 (PR #4, bumped by UniXNU #404): DER SET of
 * SEQUENCE{UTF8String, INTEGER|OCTET STRING} -- etp/epp expiry, mua, cf,
 * bd, gp=0/cpg=0 grace periods, plus guuid/uuuid derived from the device
 * identity when it is available (omitted before Data is ready, matching
 * upstream). Replaces the earlier hackios 3-field (bd/gp/mua) answer.
 * Upstream's per-user-bag kIOReturnNotFound and -6 systemKeychain
 * exemption are macOS-only (perUserNotFoundEnabled); on iOS every handle
 * is answered, so they are not ported. bd stays 0 (no passcode, no
 * backoff, consistent with selector 17 sb=0) instead of upstream's
 * macOS default 5. No key material is exposed: the uuids are one-way
 * SHA-256 derivations, same construction as upstream.
 */
static bool plj110_aks_config_uuids(uint8_t guuid[16], uint8_t uuuid[16]);

/* Append SEQUENCE { UTF8String key, INTEGER value } for multi-byte values. */
static uint32_t
plj110_aks_der_pair_u32(uint8_t *p, const char *key, uint32_t value)
{
	uint8_t enc[5];
	uint32_t elen = 0;
	if (value == 0) {
		enc[elen++] = 0;
	} else {
		uint8_t rev[4];
		uint32_t rlen = 0;
		while (value != 0) {
			rev[rlen++] = (uint8_t)value;
			value >>= 8;
		}
		if ((rev[rlen - 1] & 0x80) != 0) {
			enc[elen++] = 0;
		}
		while (rlen != 0) {
			enc[elen++] = rev[--rlen];
		}
	}
	uint32_t klen = (uint32_t)strlen(key);
	uint32_t n = 0;
	p[n++] = 0x30;
	p[n++] = (uint8_t)(2 + klen + 2 + elen);
	p[n++] = 0x0c;
	p[n++] = (uint8_t)klen;
	memcpy(p + n, key, klen);
	n += klen;
	p[n++] = 0x02;
	p[n++] = (uint8_t)elen;
	memcpy(p + n, enc, elen);
	n += elen;
	return n;
}

/* Append SEQUENCE { UTF8String key, OCTET STRING value } (short forms). */
static uint32_t
plj110_aks_der_pair_octet(uint8_t *p, const char *key, const uint8_t *value,
    uint32_t vlen)
{
	uint32_t klen = (uint32_t)strlen(key);
	uint32_t n = 0;
	p[n++] = 0x30;
	p[n++] = (uint8_t)(2 + klen + 2 + vlen);
	p[n++] = 0x0c;
	p[n++] = (uint8_t)klen;
	memcpy(p + n, key, klen);
	n += klen;
	p[n++] = 0x04;
	p[n++] = (uint8_t)vlen;
	memcpy(p + n, value, vlen);
	n += vlen;
	return n;
}

static IOReturn
plj110_aks_configuration(IOExternalMethodArguments *args)
{
	/* Scalar shape is not tightened to upstream's macOS validation
	 * (<=1 in, 0 out): the iOS libaks caller already works against the
	 * previous answer, so extra scalars are ignored, not rejected. */
	uint8_t guuid[16], uuuid[16];
	bool have_uuids = plj110_aks_config_uuids(guuid, uuuid);
	uint8_t buf[192];
	uint32_t n = 2;
	n += plj110_aks_der_pair_u32(buf + n, "etp", 172800);
	n += plj110_aks_der_pair_u32(buf + n, "epp", 604800);
	if (have_uuids) {
		n += plj110_aks_der_pair_octet(buf + n, "guuid", guuid, 16);
	}
	n += plj110_aks_der_pair(buf + n, "mua", 10);
	n += plj110_aks_der_pair(buf + n, "cf", 1);
	n += plj110_aks_der_pair(buf + n, "bd", 0);
	if (have_uuids) {
		n += plj110_aks_der_pair_octet(buf + n, "uuuid", uuuid, 16);
	}
	n += plj110_aks_der_pair(buf + n, "gp", 0);
	n += plj110_aks_der_pair(buf + n, "cpg", 0);
	buf[0] = 0x31;
	buf[1] = (uint8_t)(n - 2);
	return plj110_aks_struct_out(args, buf, n);
}

/*
 * kAKSWrapKey / kAKSUnwrapKey, as HakiOS MiniAppleKeyStore (same iOS 16 D22
 * userland). securityd wraps every item's key with its class key; log 330
 * (unified log): every wrap was answered e00002c7, so no keychain item could
 * be stored and bluetoothd exited "restarting reason=130" after "Failed to
 * set new identity root" (SecItemAdd -25291), every 10 s. There is no SEP and
 * no secret: the wrapped key is the key mixed with a fixed pattern, 8 bytes
 * longer as with AES key wrap (RFC 3394) which callers size for. Fixed, so
 * items stored on the persistent root unwrap again after a reboot.
 */
static const uint8_t plj110_aks_wrap_mark[4] = { 'H', 'K', 'w', 'r' };
static void
plj110_aks_wrap_mix(uint8_t *bytes, uint32_t length)
{
	for (uint32_t i = 0; i < length; i++) {
		bytes[i] ^= (uint8_t)(0x5a + 37 * i);
	}
}
static IOReturn
plj110_aks_struct_in(IOExternalMethodArguments *args, uint8_t *buf, uint32_t cap, uint32_t *len)
{
	if (args->structureInputDescriptor != NULL) {
		IOMemoryDescriptor *in = args->structureInputDescriptor;
		IOByteCount n = in->getLength();
		if (n == 0 || n > cap) return kIOReturnBadArgument;
		IOReturn r = in->prepare();
		if (r != kIOReturnSuccess) return r;
		IOByteCount got = in->readBytes(0, buf, n);
		in->complete();
		if (got != n) return kIOReturnUnderrun;
		*len = (uint32_t)n;
		return kIOReturnSuccess;
	}
	if (args->structureInput == NULL || args->structureInputSize == 0 ||
	    args->structureInputSize > cap) {
		return kIOReturnBadArgument;
	}
	memcpy(buf, args->structureInput, args->structureInputSize);
	*len = args->structureInputSize;
	return kIOReturnSuccess;
}
static IOReturn
plj110_aks_wrap(IOExternalMethodArguments *args)
{
	uint8_t wrapped[8 + 64];
	uint32_t length = 0;
	if (args->scalarInputCount < 2) return kIOReturnBadArgument;
	IOReturn r = plj110_aks_struct_in(args, wrapped + 8, 64, &length);
	if (r != kIOReturnSuccess) return r;
	memcpy(wrapped, plj110_aks_wrap_mark, sizeof(plj110_aks_wrap_mark));
	wrapped[4] = (uint8_t)args->scalarInput[1];
	wrapped[5] = wrapped[6] = wrapped[7] = 0;
	plj110_aks_wrap_mix(wrapped + 8, length);
	r = plj110_aks_struct_out(args, wrapped, 8 + length);
	if (r != kIOReturnSuccess) return r;
	if (args->scalarOutputCount >= 1) {
		args->scalarOutput[0] = args->scalarInput[1];
		args->scalarOutputCount = 1;
	} else {
		args->scalarOutputCount = 0;
	}
	return kIOReturnSuccess;
}
static IOReturn
plj110_aks_unwrap(IOExternalMethodArguments *args)
{
	uint8_t wrapped[8 + 64];
	uint32_t length = 0;
	IOReturn r = plj110_aks_struct_in(args, wrapped, sizeof(wrapped), &length);
	if (r != kIOReturnSuccess) return r;
	if (length <= 8 || memcmp(wrapped, plj110_aks_wrap_mark, sizeof(plj110_aks_wrap_mark)) != 0) {
		return kIOReturnBadArgument;
	}
	plj110_aks_wrap_mix(wrapped + 8, length - 8);
	args->scalarOutputCount = 0;
	return plj110_aks_struct_out(args, wrapped + 8, length - 8);
}

static uint32_t
plj110_aks_struct_out_size(IOExternalMethodArguments *args)
{
	return args->structureOutputDescriptor != NULL ?
	       (uint32_t)args->structureOutputDescriptor->getLength() : args->structureOutputSize;
}

/* ---- Selector 43 ref-key engine glue (AppleKeyStoreState) ---- */

/* Self-contained SHA-256 (from AppleKeyStoreState NativeKeyStoreEvents.cpp)
 * so ref-key crypto does not depend on kernel crypto provider timing. */
class PLJ110AksSha256 {
	uint32_t h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
	    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
	uint8_t buffer[64];
	uint64_t total = 0;
	size_t fill = 0;
	static uint32_t rotate(uint32_t v, unsigned n) { return (v >> n) | (v << (32 - n)); }
	void block(const uint8_t *p) {
		static const uint32_t k[64] = {
		    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
		    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
		    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
		    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
		    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
		    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
		    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
		    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
		uint32_t w[64];
		for (unsigned i = 0; i < 16; ++i)
			w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 |
			    (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
		for (unsigned i = 16; i < 64; ++i) {
			uint32_t s0 = rotate(w[i - 15], 7) ^ rotate(w[i - 15], 18) ^ (w[i - 15] >> 3);
			uint32_t s1 = rotate(w[i - 2], 17) ^ rotate(w[i - 2], 19) ^ (w[i - 2] >> 10);
			w[i] = w[i - 16] + s0 + w[i - 7] + s1;
		}
		uint32_t t[8];
		for (unsigned i = 0; i < 8; ++i) t[i] = h[i];
		for (unsigned i = 0; i < 64; ++i) {
			uint32_t t1 = t[7] + (rotate(t[4], 6) ^ rotate(t[4], 11) ^ rotate(t[4], 25)) +
			    ((t[4] & t[5]) ^ (~t[4] & t[6])) + k[i] + w[i];
			uint32_t t2 = (rotate(t[0], 2) ^ rotate(t[0], 13) ^ rotate(t[0], 22)) +
			    ((t[0] & t[1]) ^ (t[0] & t[2]) ^ (t[1] & t[2]));
			for (unsigned j = 7; j > 0; --j) t[j] = t[j - 1];
			t[4] += t1;
			t[0] = t1 + t2;
		}
		for (unsigned i = 0; i < 8; ++i) h[i] += t[i];
	}
public:
	void update(const void *data, size_t n) {
		const uint8_t *p = (const uint8_t *)data;
		total += n;
		while (n) {
			if (!fill && n >= sizeof buffer) { block(p); p += sizeof buffer; n -= sizeof buffer; continue; }
			size_t take = sizeof buffer - fill < n ? sizeof buffer - fill : n;
			for (size_t i = 0; i < take; ++i) buffer[fill + i] = p[i];
			fill += take; p += take; n -= take;
			if (fill == sizeof buffer) { block(buffer); fill = 0; }
		}
	}
	void final(uint8_t out[32]) {
		uint64_t bits = total * 8;
		const uint8_t one = 0x80, zero = 0;
		update(&one, 1);
		while (fill != 56) update(&zero, 1);
		uint8_t length[8];
		for (unsigned i = 0; i < 8; ++i) length[i] = (uint8_t)(bits >> (56 - 8 * i));
		update(length, 8);
		for (unsigned i = 0; i < 8; ++i)
			for (unsigned j = 0; j < 4; ++j) out[i * 4 + j] = (uint8_t)(h[i] >> (24 - 8 * j));
	}
};

/* Expected Data device = block device backing /private/var itself, so the
 * identity file must live on the same mount as its parent directory. */
static bool
plj110_aks_data_device(dev_t *devOut)
{
	vfs_context_t context = vfs_context_kernel();
	vnode_t dir = NULL;
	if (vnode_lookup(unixnu::aks_identity::kDefaultIdentityDir,
	    VNODE_LOOKUP_NOFOLLOW_ANY, &dir, context) != 0) {
		return false;
	}
	vnode_t device = vfs_devvp(vnode_mount(dir));
	bool ok = device != NULL;
	if (ok) {
		*devOut = vnode_specrdev(device);
		vnode_put(device);
	}
	vnode_put(dir);
	return ok;
}

/*
 * Device key from the persistent identity file
 * (/private/var/.unixnu-aks-identity-v1, root 0600, created on first use).
 * Success is cached; failure is not, so an early call before Data is ready
 * retries on the next selector 43 instead of latching a wrong identity.
 * No identity -> fail closed (ref-key call errors), never a fixed pattern.
 */
static bool
plj110_aks_ref_device_key(uint8_t key[32])
{
	static uint8_t cached[32];
	static volatile bool ready;
	if (!ready) {
		dev_t dataDev = 0;
		uint8_t identity[unixnu::aks_identity::kIdentityBytes];
		if (!plj110_aks_data_device(&dataDev)) {
			return false;
		}
		int error = unixnu::aks_identity::loadOrCreateDataIdentity(
		    dataDev, identity, true);
		if (error != 0) {
			static SInt32 identity_logs;
			if (OSIncrementAtomic(&identity_logs) < 8) {
				IOLog("PLJ110 AKS: ref-key identity load/create errno %d\n", error);
			}
			return false;
		}
		static const char domain[] = "UniXNU AppleKeyStore v1";
		PLJ110AksSha256 hash;
		hash.update(domain, sizeof domain - 1);
		hash.update(identity, sizeof identity);
		hash.final(cached);
		unixnu::aks_refkey::wipeBytes(identity, sizeof identity);
		ready = true;
		IOLog("PLJ110 AKS: ref-key identity ready\n");
	}
	memcpy(key, cached, 32);
	return true;
}

/* guuid/uuuid for selector 31: SHA256(deviceKey || 'G'/'U')[0:16],
 * upstream AppleKeyStoreState construction. False (uuids omitted) when
 * the identity is not available yet; never a fixed pattern. */
static bool
plj110_aks_config_uuids(uint8_t guuid[16], uint8_t uuuid[16])
{
	uint8_t key[32];
	if (!plj110_aks_ref_device_key(key)) {
		return false;
	}
	const uint8_t gl = 'G', ul = 'U';
	uint8_t digest[32];
	PLJ110AksSha256 hg, hu;
	hg.update(key, 32);
	hg.update(&gl, 1);
	hg.final(digest);
	memcpy(guuid, digest, 16);
	hu.update(key, 32);
	hu.update(&ul, 1);
	hu.final(digest);
	memcpy(uuuid, digest, 16);
	unixnu::aks_refkey::wipeBytes(key, sizeof key);
	unixnu::aks_refkey::wipeBytes(digest, sizeof digest);
	return true;
}

static void
plj110_aks_ref_wrap_tag(const uint8_t key[32], const uint8_t *plain, size_t n,
    uint8_t tag[unixnu::aks_refkey::kRefTagSize])
{
	uint8_t digest[32];
	const uint8_t label = 'T';
	PLJ110AksSha256 hash;
	hash.update(key, 32);
	hash.update(&label, 1);
	if (plain && n) hash.update(plain, n);
	hash.final(digest);
	memcpy(tag, digest, unixnu::aks_refkey::kRefTagSize);
}

static void
plj110_aks_ref_wrap_stream(const uint8_t key[32],
    const uint8_t tag[unixnu::aks_refkey::kRefTagSize],
    const uint8_t *in, uint8_t *out, size_t n)
{
	const uint8_t label = 'S';
	for (size_t at = 0; at < n; at += 32) {
		uint8_t counter[4] = {(uint8_t)(at >> 5), (uint8_t)(at >> 13),
		    (uint8_t)(at >> 21), (uint8_t)(at >> 29)};
		uint8_t digest[32];
		PLJ110AksSha256 hash;
		hash.update(key, 32);
		hash.update(&label, 1);
		hash.update(tag, unixnu::aks_refkey::kRefTagSize);
		hash.update(counter, 4);
		hash.final(digest);
		for (size_t i = 0; i < 32 && at + i < n; ++i) {
			out[at + i] = in[at + i] ^ digest[i];
		}
	}
}

static void
plj110_aks_ref_sha256_parts(const uint8_t *p0, size_t n0, const uint8_t *p1, size_t n1,
    const uint8_t *p2, size_t n2, const uint8_t *p3, size_t n3, uint8_t digestOut[32])
{
	PLJ110AksSha256 hash;
	if (p0 && n0) hash.update(p0, n0);
	if (p1 && n1) hash.update(p1, n1);
	if (p2 && n2) hash.update(p2, n2);
	if (p3 && n3) hash.update(p3, n3);
	hash.final(digestOut);
}

static bool
plj110_aks_ref_random(uint8_t *dst, size_t len)
{
	read_random(dst, (unsigned int)len);
	return true;
}

/* Pin the exact ref-key op/kt ctkd sends (EC sepkey generation): log the
 * first 64 selector-43 outcomes with op spelling and key type. */
static void
plj110_aks_ref_diag(const char *op, int64_t keyType, int32_t rc)
{
	static SInt32 diag_logs;
	if (OSIncrementAtomic(&diag_logs) < 64) {
		IOLog("PLJ110 AKS: refkey op=%s kt=%lld -> 0x%x\n", op,
		    (long long)keyType, rc);
	}
}

static bool
plj110_aks_ref_key_enabled(void)
{
	uint32_t arg = 1;
	(void)PE_parse_boot_argn("aks-refkey", &arg, sizeof arg);
	return arg != 0;
}

#define PLJ110_AKS_REF_IN_CAP  8192
#define PLJ110_AKS_REF_OUT_CAP 6144

static IOReturn
plj110_aks_ref_key(IOExternalMethodArguments *args)
{
	if (!plj110_aks_ref_key_enabled()) {
		return kIOReturnUnsupported;
	}
	if (args->scalarInputCount != 1) {
		return kIOReturnBadArgument;
	}
	args->scalarOutputCount = 0;
	uint8_t *inRaw = (uint8_t *)IOMallocData(PLJ110_AKS_REF_IN_CAP);
	uint8_t *outRaw = (uint8_t *)IOMallocData(PLJ110_AKS_REF_OUT_CAP);
	/* EC sepkey blob construction work area (off the IOKit stack). */
	uint8_t *scratch = (uint8_t *)IOMallocData(16384);
	if (inRaw == NULL || outRaw == NULL || scratch == NULL) {
		if (inRaw) IOFreeData(inRaw, PLJ110_AKS_REF_IN_CAP);
		if (outRaw) IOFreeData(outRaw, PLJ110_AKS_REF_OUT_CAP);
		if (scratch) IOFreeData(scratch, 16384);
		return kIOReturnNoMemory;
	}
	uint32_t inLen = 0;
	IOReturn ret = plj110_aks_struct_in(args, inRaw, PLJ110_AKS_REF_IN_CAP, &inLen);
	if (ret == kIOReturnSuccess) {
		const unixnu::aks_refkey::CryptoOps crypto = {
			plj110_aks_ref_device_key,
			plj110_aks_ref_sha256_parts,
			plj110_aks_ref_wrap_tag,
			plj110_aks_ref_wrap_stream,
			plj110_aks_ref_random,
			plj110_aks_ref_diag,
			scratch,
			16384,
		};
		unixnu::aks_refkey::DerBuf outBuf{outRaw, PLJ110_AKS_REF_OUT_CAP};
		int32_t bag = (int32_t)(uint32_t)args->scalarInput[0];
		int32_t rc = unixnu::aks_refkey::handleRefKeyMethod(
		    crypto, bag, inRaw, inLen, outBuf);
		if (rc != unixnu::aks_refkey::kReturnSuccess) {
			ret = (IOReturn)rc;
		} else if (outBuf.len > 0) {
			ret = plj110_aks_struct_out(args, outBuf.data, (uint32_t)outBuf.len);
		} else if (args->structureOutputDescriptor != NULL) {
			args->structureOutputDescriptorSize = 0;
		} else {
			args->structureOutputSize = 0;
		}
	}
	unixnu::aks_refkey::wipeBytes(inRaw, PLJ110_AKS_REF_IN_CAP);
	unixnu::aks_refkey::wipeBytes(outRaw, PLJ110_AKS_REF_OUT_CAP);
	unixnu::aks_refkey::wipeBytes(scratch, 16384);
	IOFreeData(inRaw, PLJ110_AKS_REF_IN_CAP);
	IOFreeData(outRaw, PLJ110_AKS_REF_OUT_CAP);
	IOFreeData(scratch, 16384);
	return ret;
}

IOReturn
AppleKeyStoreUserClient::externalMethod(uint32_t selector, IOExternalMethodArguments *args,
    __unused IOExternalMethodDispatch *dispatch, __unused OSObject *target,
    __unused void *reference)
{
	IOReturn ret = kIOReturnSuccess;
	uint32_t in_scalars = args->scalarInputCount;
	uint32_t in_struct = args->structureInputDescriptor != NULL ?
	    (uint32_t)args->structureInputDescriptor->getLength() : args->structureInputSize;
	uint32_t out_scalars = args->scalarOutputCount;
	uint32_t out_struct = plj110_aks_struct_out_size(args);
	uint64_t arg0 = in_scalars > 0 ? args->scalarInput[0] : 0;

	switch (selector) {
	case kAKSOpen:
	case kAKSUnloadBag:
	case kAKSSetSystem:
	case kAKSUnlockDevice:
	case kAKSUnlockBag:
	case kAKSLockBag:
	case kAKSAssertHold:
	case kAKSAssertDrop:
	case kAKSAssertConsume:
	case kAKSUnloadSessionBags:
	case kAKSNotifyStateSet:
		args->scalarOutputCount = 0;
		break;
	case kAKSGetSystem:
		if (out_scalars < 1) {
			ret = kIOReturnBadArgument;
			break;
		}
		args->scalarOutput[0] = PLJ110_AKS_SYSTEM_HANDLE;
		args->scalarOutputCount = 1;
		break;
	case kAKSGetLockState:
		if (out_scalars < 1) {
			ret = kIOReturnBadArgument;
			break;
		}
		args->scalarOutput[0] = PLJ110_AKS_LOCK_STATE;
		args->scalarOutputCount = 1;
		break;
	case kAKSNotifyStateIsSet:
		/* Nothing was ever set: answer "not set". */
		if (out_scalars < 1) {
			ret = kIOReturnBadArgument;
			break;
		}
		args->scalarOutput[0] = 0;
		args->scalarOutputCount = 1;
		break;
	case kAKSGetConfiguration:
		args->scalarOutputCount = 0;
		ret = plj110_aks_configuration(args);
		break;
	case kAKSGetDeviceState:
	case kAKSGetExtDeviceState:
		args->scalarOutputCount = 0;
		ret = plj110_aks_device_state(args);
		break;
	case kAKSWrapKey:
		ret = plj110_aks_wrap(args);
		break;
	case kAKSUnwrapKey:
		ret = plj110_aks_unwrap(args);
		break;
	case kAKSVerifyPassword:
		/*
		 * 24A446 _aks_verify_password(bag, flags, pass_ptr, pass_len, opt):
		 * PLJ110 has no passcode configured (unlocked system keybag 0), so
		 * treat a well-formed 5-scalar check against the system bag as
		 * satisfied instead of failing with kIOReturnUnsupported.
		 */
		if (in_scalars != 5 || (arg0 != 0 && arg0 != PLJ110_AKS_SYSTEM_HANDLE)) {
			ret = kIOReturnBadArgument;
			break;
		}
		args->scalarOutputCount = 0;
		break;
	case kAKSRefKey:
		ret = plj110_aks_ref_key(args);
		break;
	default:
		ret = kIOReturnUnsupported;
		break;
	}

	/* Selector 17 succeeds thousands of times during normal PLJ110 UI work. */
	/* Wrap/unwrap run once per keychain item: log the first few successes. */
	static SInt32 wrap_logs;
	bool quiet = plj110_early_is() && ret == kIOReturnSuccess &&
	    (selector == 17 || ((selector == kAKSWrapKey || selector == kAKSUnwrapKey ||
	    selector == kAKSRefKey) && OSIncrementAtomic(&wrap_logs) >= 8));
	if (!quiet) {
		char name[32];
		proc_selfname(name, sizeof(name));
		IOLog("PLJ110 AKS: %s sel %u arg0 %llu in %u/%u out %u/%u -> 0x%x\n", name, selector,
		    arg0, in_scalars, in_struct, out_scalars, out_struct, ret);
	}
	return ret;
}
#endif /* PLJ110 */
