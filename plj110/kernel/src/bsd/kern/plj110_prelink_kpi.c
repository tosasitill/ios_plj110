/*
 * KPI surface for the prelinked 20H392 APFS closure (2026-11-28).
 *
 * 1. vfs_getvfs_with_vfsops: the one kernel export the closure
 *    (com.apple.filesystems.apfs) imports that XNU 8796 lacks.  Semantics
 *    copied from the 20H392 kernelcache (0xfffffff00734c520): under the
 *    mount list lock, find the FIRST mount whose f_fsid matches, then return
 *    it only if its mnt_op is the caller's vfsops, else NULL.
 *
 * 2. Prelink decline shims.  The closure starts three kexts whose start
 *    routines install process-global kernel interfaces that this kernel
 *    deliberately owns or leaves empty:
 *      kec.corecrypto  -> register_and_init_prng      (PLJ110 already installed
 *                         its HMAC-DRBG at EARLY_BOOT; a second call trips
 *                         assert(!prng_ready) on DEVELOPMENT and would swap the
 *                         live per-CPU generators mid-flight).  The shim still
 *                         initialises the kext's own ctx (see below).
 *      AppleImage4     -> img4_interface_register     (img4if stays NULL: the
 *                         trust-cache runtime was resolved NULL at boot)
 *      AppleImage4     -> mac_policy_register         (no late MAC policy)
 *      CoreTrust       -> coretrust_interface_register (PLJ110 AMFI owns trust)
 *    plj110/build/scripts/prelink_rebind.py rebinds exactly those imports to the
 *    shims below at prelink time.  Nothing in the native kernel calls them.
 *    register_crypto_functions is NOT declined: g_crypto_funcs is NULL in
 *    this kernel and the stock registration is the intended behaviour.
 */
#include <sys/param.h>
#include <sys/systm.h>
#include <sys/mount_internal.h>
#include <libkern/libkern.h>

mount_t vfs_getvfs_with_vfsops(fsid_t *fsid, const struct vfsops * const ops);

mount_t
vfs_getvfs_with_vfsops(fsid_t *fsid, const struct vfsops * const ops)
{
	mount_t mp;

	if (fsid == NULL) {
		return NULL;
	}
	mount_list_lock();
	TAILQ_FOREACH(mp, &mountlist, mnt_list) {
		if (mp->mnt_vfsstat.f_fsid.val[0] == fsid->val[0] &&
		    mp->mnt_vfsstat.f_fsid.val[1] == fsid->val[1]) {
			mount_list_unlock();
			return (mp->mnt_op == ops) ? mp : NULL;
		}
	}
	mount_list_unlock();
	return NULL;
}

/* Opaque prototypes: the prelinker binds by symbol address, not type. */
void plj110_prelink_decline_prng(void *ctx, const void *funcs);
void plj110_prelink_decline_img4(const void *i4);
void plj110_prelink_decline_coretrust(const void *ct);
int plj110_prelink_decline_mac_policy(void *mpc, unsigned int *handlep, void *xd);

static int plj110_prelink_declined;

static void
plj110_prelink_note(const char *what)
{
	if (plj110_prelink_declined++ < 8) {
		printf("PLJ110 PRELINK: declined %s (kernel-owned interface)\n", what);
	}
}

/*
 * Not a pure decline: corecrypto uses its own cckprng ctx right after this
 * call (log 449: NULL generator -> instruction fetch abort at pc 0).  Mirror
 * only the ctx-initialisation half of register_and_init_prng, with the exact
 * arguments of the prebuilt prng_random.o (disassembled 2026-11-28):
 *   funcs+0x28 init_with_getentropy(ctx, 8, 32, seed, 8, &nonce, getentropy, NULL)
 *   funcs+0x08 initgen(ctx, master_cpu)
 * prng_ctx/prng_funcs stay PLJ110's.  entropy_provide() has a single consumer
 * (the kernel PRNG), so this instance gets a no-sample callback; its seed is
 * 32 bytes from the live kernel PRNG.  All 8 generators are initialised
 * because random_cpu_init() only ever reaches the kernel's ctx.
 */
struct plj110_cckprng_funcs {            /* corecrypto cckprng_funcs, 48 B */
	void (*init)(void);
	void (*initgen)(void *ctx, unsigned gen_idx);
	void (*reseed)(void);
	void (*refresh)(void);
	void (*generate)(void);
	void (*init_with_getentropy)(void *ctx, unsigned max_ngens, size_t seed_nbytes,
	    const void *seed, size_t nonce_nbytes, const void *nonce,
	    int32_t (*getentropy)(size_t *, void *, void *), void *arg);
};
_Static_assert(__builtin_offsetof(struct plj110_cckprng_funcs, initgen) == 0x08, "initgen");
_Static_assert(__builtin_offsetof(struct plj110_cckprng_funcs, init_with_getentropy) == 0x28, "iwge");

#define PLJ110_KPRNG_NGENS 8u            /* MAX_CPUS as passed by prng_random.o */

extern void read_frandom(void *buffer, u_int numBytes);
extern uint64_t ml_get_timebase(void);

static int32_t
plj110_prelink_no_entropy(size_t *nbytes, void *entropy, void *arg)
{
	(void)entropy; (void)arg;
	*nbytes = 0;
	return 0;
}

void
plj110_prelink_decline_prng(void *ctx, const void *funcs_)
{
	static void *foreign_ctx;
	const struct plj110_cckprng_funcs *funcs = funcs_;
	uint8_t seed[32];

	if (ctx == NULL || funcs == NULL || funcs->init_with_getentropy == NULL ||
	    funcs->initgen == NULL) {
		panic("PLJ110 PRELINK: corecrypto kprng registration without ctx/funcs");
	}
	if (foreign_ctx != NULL) {
		printf("PLJ110 PRELINK: repeated register_and_init_prng ignored\n");
		return;
	}
	foreign_ctx = ctx;
	/*
	 * Log 450: read_random() faulted here with prng_ctx == prng_funcs == 0.
	 * read_frandom() checks prng_ready first: if the kernel PRNG is not
	 * installed it uses the early boot DRBG (seed obtained -> "seed ok"); if it
	 * is installed but zeroed, it faults in read_random_generate instead.
	 */
	printf("PLJ110 PRELINK: kprng shim enter ctx=%p funcs=%p; seed via read_frandom\n",
	    ctx, funcs_);
	read_frandom(seed, sizeof(seed));
	printf("PLJ110 PRELINK: kprng seed ok\n");
	uint64_t nonce = ml_get_timebase();
	funcs->init_with_getentropy(ctx, PLJ110_KPRNG_NGENS, sizeof(seed), seed,
	    sizeof(nonce), &nonce, plj110_prelink_no_entropy, NULL);
	printf("PLJ110 PRELINK: kprng init_with_getentropy ok\n");
	for (unsigned i = 0; i < PLJ110_KPRNG_NGENS; i++) {
		funcs->initgen(ctx, i);
	}
	bzero(seed, sizeof(seed));
	printf("PLJ110 PRELINK: register_and_init_prng -> kext ctx initialised "
	    "(%u gens), kernel PRNG kept\n", PLJ110_KPRNG_NGENS);
}

void
plj110_prelink_decline_img4(const void *i4)
{
	(void)i4;
	plj110_prelink_note("img4_interface_register");
}

void
plj110_prelink_decline_coretrust(const void *ct)
{
	(void)ct;
	plj110_prelink_note("coretrust_interface_register");
}

/* Reports success with an out-of-range handle so the kext's start path
 * proceeds; the policy is never added to the MAC framework.  The closure
 * kexts are never unloaded, so the handle is never passed back. */
int
plj110_prelink_decline_mac_policy(void *mpc, unsigned int *handlep, void *xd)
{
	(void)mpc; (void)xd;
	if (handlep != NULL) {
		*handlep = 0xffffffffu;
	}
	plj110_prelink_note("mac_policy_register");
	return 0;
}
