/*
 * Built-in AMFI interface for PLJ110.
 *
 * On Apple platforms AppleMobileFileIntegrity registers this interface and
 * provides entitlements through the closed CoreEntitlements library. PLJ110
 * has neither, and code signing reaches it on every exec (ubc_cs_blob_add).
 *
 * Entitlements: when a code signature is added, its XML entitlements blob
 * (already checked against the code directory) is parsed into a
 * PLJ110Entitlements object (iokit/Kernel/arm/PLJ110Entitlements.cpp), set as
 * the blob's csb_entitlements, and every query is answered from it. DER-only
 * signatures get none. Code signature and page hash validation stay with the
 * kernel. Trust caches remain unavailable (no Image4), so the TrustCache
 * interface is left at version 0.
 *
 * Platform binaries: AMFI marks binaries whose cdhash is in a trust cache
 * as platform binaries from its vnode_check_signature MAC hook. Without
 * trust caches, the PLJ110 policy below marks every binary on the root
 * filesystem instead (the iOS system binaries are ad-hoc signed and are
 * platform binaries only through the static trust cache).
 *
 * Interfaces no kernel path uses on PLJ110 (they serve other Apple kexts)
 * panic with a clear message instead of being NULL.
 */
#if defined(ARM64_BOARD_CONFIG_PLJ110)
#include <kern/debug.h>
#include <kern/startup.h>
#include <kern/task.h>
#include <libkern/amfi/amfi.h>
#include <mach/kern_return.h>
#include <mach/vm_param.h>
#include <pexpert/pexpert.h>
#include <sys/codesign.h>
#include <sys/mount.h>
#include <sys/priv.h>
#include <sys/proc.h>
#include <sys/proc_internal.h>
#include <sys/systm.h>
#include <sys/ubc_internal.h>
#include <sys/vnode.h>
#include <security/mac_policy.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
#include <arm64/plj110_early.h>

/* iokit/Kernel/arm/PLJ110Entitlements.cpp */
void *plj110_entitlements_create(const CS_GenericBlob *blob, size_t blob_len);
void *plj110_entitlements_copy_dict(const void *ent);
bool plj110_entitlements_copy_xml(const void *ent, CS_GenericBlob **out);
bool plj110_entitlements_bool(const void *ent, const char *name);
bool plj110_entitlements_string(const void *ent, const char *name, const char *value);
void *plj110_entitlements_copy_object(const void *ent, const char *name);
unsigned int plj110_entitlements_count(const void *ent);
extern void osobject_release(void *object);

/* boot-arg plj110_amfi_debug=1: log the entitlements attached to each signature. */
static TUNABLE(uint32_t, plj110_amfi_debug, "plj110_amfi_debug", 0);

/* The entitlements object of a process's main binary, or NULL. */
static void *
plj110_proc_entitlements(proc_t proc)
{
	struct cs_blob *blob = csproc_get_blob(proc);
	return blob != NULL ? csblob_os_entitlements_get(blob) : NULL;
}

static void
plj110_amfi_entitlements_invalidate(__unused void *os_entitlements)
{
	/* Queries already require a valid signature (csblob_get_entitlements). */
}

static void *
plj110_amfi_entitlements_as_dict(void *os_entitlements)
{
	return plj110_entitlements_copy_dict(os_entitlements);
}

static CEError_t
plj110_amfi_entitlements_query(__unused void *os_entitlements,
    __unused uint8_t cdhash[CS_CDHASH_LEN], __unused CEQuery_t query,
    __unused size_t query_length)
{
	panic("PLJ110 AMFI: CoreEntitlements queries are not implemented");
}

static bool
plj110_amfi_entitlements_get_transmuted(__unused void *os_entitlements,
    __unused const CS_GenericBlob **blob)
{
	return false;
}

static bool
plj110_amfi_entitlements_get_xml(void *os_entitlements, CS_GenericBlob **blob)
{
	return plj110_entitlements_copy_xml(os_entitlements, blob);
}

static bool
plj110_amfi_get_legacy_profile_exemptions(__unused const uint8_t **profile,
    __unused size_t *profile_length)
{
	return false;
}

static bool
plj110_amfi_get_udid(__unused const uint8_t **udid, __unused size_t *udid_length)
{
	return false;
}

static void *
plj110_amfi_query_context_to_object(__unused CEQueryContext_t ctx)
{
	panic("PLJ110 AMFI: CoreEntitlements query contexts are not implemented");
}

static kern_return_t
plj110_amfi_adjust_with_monitor(__unused void *os_entitlements,
    __unused const CEQueryContext_t ce_ctx, __unused const void *monitor_sig_obj,
    __unused const char *identity, __unused const uint32_t code_signing_flags)
{
	/* PLJ110 has no code signing monitor. */
	return KERN_NOT_SUPPORTED;
}

/*
 * Attach the parsed XML entitlements to a code signature being added. This
 * must happen in the vnode_check_signature MAC hook, like AMFI does: later,
 * converting a 4K-page signature to multilevel hashes drops the XML blob.
 * Nothing is granted when the blob is missing, unreadable or does not match
 * its code directory hash.
 */
static void
plj110_amfi_attach_entitlements(struct cs_blob *code_signing_blob)
{
	void *xml = NULL;
	size_t xml_len = 0;

	if (csblob_get_entitlements(code_signing_blob, &xml, &xml_len) != 0) {
		printf("PLJ110 AMFI: %s: entitlements do not match the code directory, granting none\n",
		    csblob_get_identity(code_signing_blob));
		return;
	}
	if (xml == NULL) {
		return;                 /* no XML entitlements */
	}
	void *ent = plj110_entitlements_create(xml, xml_len);
	if (ent == NULL) {
		printf("PLJ110 AMFI: %s: unreadable entitlements (%zu bytes), granting none\n",
		    csblob_get_identity(code_signing_blob), xml_len);
		return;
	}
	if (plj110_amfi_debug) {
		/* The test keys only exist in tools/mkinit.py test signatures. */
		printf("PLJ110 AMFI: %s: %u entitlements (test: bool %d string %d array %d)\n",
		    csblob_get_identity(code_signing_blob), plj110_entitlements_count(ent),
		    plj110_entitlements_bool(ent, "com.apple.private.plj110.test-bool"),
		    plj110_entitlements_string(ent, "com.apple.private.plj110.test-string", "hello"),
		    plj110_entitlements_string(ent, "com.apple.private.plj110.test-array", "two"));
	}
	csblob_os_entitlements_set(code_signing_blob, ent);    /* takes a reference */
	osobject_release(ent);
}

static kern_return_t
plj110_amfi_adjust_without_monitor(__unused void *os_entitlements,
    __unused struct cs_blob *code_signing_blob)
{
	/* Entitlements were attached in plj110_amfi_vnode_check_signature. */
	return KERN_SUCCESS;
}

static kern_return_t
plj110_amfi_query_boolean(const void *os_entitlements, const char *entitlement_name)
{
	return plj110_entitlements_bool(os_entitlements, entitlement_name) ? KERN_SUCCESS : KERN_DENIED;
}

static kern_return_t
plj110_amfi_query_boolean_with_proc(const proc_t proc, const char *entitlement_name)
{
	return plj110_amfi_query_boolean(plj110_proc_entitlements(proc), entitlement_name);
}

static kern_return_t
plj110_amfi_query_string(const void *os_entitlements,
    const char *entitlement_name, const char *entitlement_value)
{
	return plj110_entitlements_string(os_entitlements, entitlement_name, entitlement_value) ?
	       KERN_SUCCESS : KERN_DENIED;
}

static kern_return_t
plj110_amfi_query_string_with_proc(const proc_t proc,
    const char *entitlement_name, const char *entitlement_value)
{
	return plj110_amfi_query_string(plj110_proc_entitlements(proc), entitlement_name,
	           entitlement_value);
}

static kern_return_t
plj110_amfi_copy_object(const void *os_entitlements,
    const char *entitlement_name, void **entitlement_object)
{
	void *obj = plj110_entitlements_copy_object(os_entitlements, entitlement_name);
	if (entitlement_object) {
		*entitlement_object = obj;
	} else if (obj) {
		osobject_release(obj);
	}
	return obj ? KERN_SUCCESS : KERN_NOT_FOUND;
}

static kern_return_t
plj110_amfi_copy_object_with_proc(const proc_t proc,
    const char *entitlement_name, void **entitlement_object)
{
	return plj110_amfi_copy_object(plj110_proc_entitlements(proc), entitlement_name,
	           entitlement_object);
}

static const amfi_t plj110_amfi = {
	.OSEntitlements_invalidate = plj110_amfi_entitlements_invalidate,
	.OSEntitlements_asdict = plj110_amfi_entitlements_as_dict,
	.OSEntitlements_query = plj110_amfi_entitlements_query,
	.OSEntitlements_get_transmuted = plj110_amfi_entitlements_get_transmuted,
	.OSEntitlements_get_xml = plj110_amfi_entitlements_get_xml,
	/* CoreEntitlements is only used by the PMAP_CS code signing monitor. */
	.get_legacy_profile_exemptions = plj110_amfi_get_legacy_profile_exemptions,
	.get_udid = plj110_amfi_get_udid,
	.query_context_to_object = plj110_amfi_query_context_to_object,
	/* .TrustCache stays version 0: trust caches are unavailable without Image4. */
	.OSEntitlements = {
		.version = OSENTITLEMENTS_INTERFACE_VERSION,
		.adjustContextWithMonitor = plj110_amfi_adjust_with_monitor,
		.adjustContextWithoutMonitor = plj110_amfi_adjust_without_monitor,
		.queryEntitlementBoolean = plj110_amfi_query_boolean,
		.queryEntitlementBooleanWithProc = plj110_amfi_query_boolean_with_proc,
		.queryEntitlementString = plj110_amfi_query_string,
		.queryEntitlementStringWithProc = plj110_amfi_query_string_with_proc,
		.copyEntitlementAsOSObject = plj110_amfi_copy_object,
		.copyEntitlementAsOSObjectWithProc = plj110_amfi_copy_object_with_proc,
	},
};

__startup_func
static void
plj110_amfi_register(void)
{
	amfi_interface_register(&plj110_amfi);
	printf("PLJ110 AMFI: built-in interface registered (XML entitlements)\n");
}
STARTUP(EARLY_BOOT, STARTUP_RANK_MIDDLE, plj110_amfi_register);

/*
 * The signature reached this hook validated, so mark it CS_SIGNED like AMFI
 * does: exec copies the flag to the process, and csproc_get_blob() (csops
 * status, cdhash, platform and entitlement queries by process) ignores
 * processes without it. Every signed binary on the root filesystem is a
 * platform binary. New signatures (ubc_cs_blob_add passes its writable copy;
 * revalidation passes the read-only blob itself) get their entitlements here.
 */
static int
plj110_amfi_vnode_check_signature(struct vnode *vp, __unused struct label *label,
    __unused cpu_type_t cpu_type, struct cs_blob *cs_blob,
    unsigned int *cs_flags, __unused unsigned int *signer_type,
    __unused int flags, __unused unsigned int platform,
    __unused char **fatal_failure_desc, __unused size_t *fatal_failure_desc_len)
{
	mount_t mp = vnode_mount(vp);
	*cs_flags |= CS_SIGNED;
	if (mp != NULL && (vfs_flags(mp) & MNT_ROOTFS)) {
		*cs_flags |= CS_PLATFORM_BINARY;
	}
	/* Bring-up diag, gated behind plj110_amfi_debug: unconditional it logs one
	 * line per signed binary and floods the small (~256 KB) pstore ring. */
	if (plj110_amfi_debug) {
		const char *nm = vnode_getname(vp);
		printf("PLJ110 AMFI: sig %s rootfs=%d cs_flags=0x%x\n",
		    nm ? nm : "?", (mp && (vfs_flags(mp) & MNT_ROOTFS)) ? 1 : 0, *cs_flags);
		if (nm) {
			vnode_putname(nm);
		}
	}
	if (cs_blob != cs_blob->csb_ro_addr && cs_blob->csb_entitlements == NULL) {
		plj110_amfi_attach_entitlements(cs_blob);
	}
	return 0;
}

/*
 * Policy "Sandbox": libsystem_sandbox calls __mac_syscall("Sandbox", op,
 * arg). Without a policy of that name every call fails with ENOPOLICY and
 * launchd reports mach lookups as "error = 159: Sandbox restriction"
 * (backboardd cannot reach mobilegestalt or iohideventsystem; tccd:
 * "profile not found"). PLJ110 runs without a sandbox: operations succeed
 * (checks allow, profile init is accepted). The first use of each operation
 * number is logged.
 *
 * Request 4 is the one that needs an answer: sandbox_container_path_for_pid()
 * and sandbox_container_path_for_audit_token() ask which container a process
 * is in, and an application extension hosted by PlugInKit does not start
 * without one -[PKService checkEnvironment:] pre-fills the buffer with "?"
 * and raises "plugin has invalid sandbox or container" unless a longer path
 * comes back. The launcher that started the process (RunningBoard for an
 * app, pkd for an extension) got the path from containermanagerd and passed
 * it on in CFFIXED_USER_HOME, which stays among the strings exec placed at
 * the top of the process stack; answer with that. A process without the
 * variable has no container and gets success with the buffer untouched.
 * Ported from hackios-xnu-kernel bsd/kern/kern_minimac.c
 * (minisandbox_container_path, c84b4634277a70beac73921029b1fb6afc2530af).
 *
 * The extension operations (5 issue, 6 consume): tccd issues a sandbox
 * extension with every grant (sandbox_extension_issue_generic(
 * "com.apple.tcc.kTCCServicePhotos")); with the old ENOENT answer it
 * replied "server error: Failed to issue Sandbox Extension" (kTCCErrorDomain
 * 6) and assetsd aborted with "assetsd requires TCCPhotosService access" -
 * the crash loop behind the keyboard number plane and, on the reference
 * ports, behind Photos. rev252q let 5/6 succeed without writing a token or
 * handle; rev252r went back to ENOENT; syncdefaultsd aborted in both (40.txt
 * falsified the rev252q inference), so its abort is independent. The real
 * answers are ported from ios-asteroids xnu 0116 (commit 5f7ff1e "sandbox
 * extensions issue/consume succeed (fixes Photos/assetsd)", hardware
 * verified there) and ios-b0s 0313, which also document the argument
 * layout: libsystem_sandbox __sandbox_extension_issue passes seven 64-bit
 * words, [0] class or path (C string), [1] extension type, [2] target pid
 * or path, [3] flags, [4] output buffer (2048 bytes) for the token string,
 * [5] and [6] unused; sandbox_extension_consume passes {token string,
 * length incl. NUL, int64_t *handle out}. Issue writes an opaque token,
 * consume a non-zero handle: without a sandbox an extension grants nothing,
 * and no consumer validates the format (libsystem_sandbox's consume only
 * rejects a leading "invalid"; nothing in tccd/libTCC parses it).
 * 0x43 container expected keeps ENOENT: iOS 16.7's caller tolerates the
 * error (asteroids 0136 returns 0 with zeroed outputs for the iOS 18
 * libSystem initializer, which aborts on the error).
 */
static uint64_t plj110_sandbox_seen;

#define PLJ110_SANDBOX_CONTAINER_PATH    4
#define PLJ110_SANDBOX_CONTAINER_VAR     "CFFIXED_USER_HOME="
#define PLJ110_SANDBOX_LOG_MAX           24
/* op 4 asks the container question for every appex/container path and alone
 * filled the whole 24-line budget in 40.txt, so ops 5/6/0x43 were never
 * named. Give op 4 its own smaller budget. */
#define PLJ110_SANDBOX_CONTAINER_LOG_MAX  8

/* plj110_sandbox_ops=1: one line per (process, operation) for ops 4/5/6/0x43,
 * and the container answer's errno/length. Bounded so the console stays
 * readable; the first-seen line above still covers every other op. */
static struct {
	int pid;
	int call;
} plj110_sandbox_logged[PLJ110_SANDBOX_LOG_MAX + PLJ110_SANDBOX_CONTAINER_LOG_MAX];
static unsigned int plj110_sandbox_logged_total;
static unsigned int plj110_sandbox_logged_count;
static unsigned int plj110_sandbox_container_logged;
static int plj110_sandbox_ops_on = -1;
static size_t plj110_sandbox_container_len;

static int
plj110_sandbox_boot_arg(const char *name)
{
	int on = 0;
	return PE_parse_boot_argn(name, &on, sizeof(on)) && on != 0;
}

static void
plj110_sandbox_op_log(struct proc *p, int call, int ret)
{
	int pid = proc_pid(p);
	unsigned int i, count, limit;
	char name[32];

	if (plj110_sandbox_ops_on < 0) {
		plj110_sandbox_ops_on = plj110_sandbox_boot_arg("plj110_sandbox_ops");
	}
	if (!plj110_sandbox_ops_on) {
		return;
	}
	if (call == PLJ110_SANDBOX_CONTAINER_PATH) {
		count = plj110_sandbox_container_logged;
		limit = PLJ110_SANDBOX_CONTAINER_LOG_MAX;
	} else {
		count = plj110_sandbox_logged_count;
		limit = PLJ110_SANDBOX_LOG_MAX;
	}
	if (count >= limit ||
	    plj110_sandbox_logged_total >=
	    sizeof(plj110_sandbox_logged) / sizeof(plj110_sandbox_logged[0])) {
		return;
	}
	for (i = 0; i < plj110_sandbox_logged_total; i++) {
		if (plj110_sandbox_logged[i].pid == pid &&
		    plj110_sandbox_logged[i].call == call) {
			return;
		}
	}
	plj110_sandbox_logged[plj110_sandbox_logged_total].pid = pid;
	plj110_sandbox_logged[plj110_sandbox_logged_total].call = call;
	plj110_sandbox_logged_total++;
	if (call == PLJ110_SANDBOX_CONTAINER_PATH) {
		plj110_sandbox_container_logged++;
	} else {
		plj110_sandbox_logged_count++;
	}
	proc_name(pid, name, sizeof(name));
	printf("PLJ110 Sandbox op: %s[%d] op %d ret=%d len=%lu\n", name, pid,
	    call, ret, (unsigned long)plj110_sandbox_container_len);
}

extern int plj110_arg(const char *name, int def);

static int
plj110_sandbox_container_path(struct proc *caller, user_addr_t arg)
{
	struct {
		int64_t     pid;
		uint64_t    pidversion;
		user_addr_t buffer;
		user_size_t size;
		uint64_t    check_pidversion;
	} args;
	const size_t prefix_len = sizeof(PLJ110_SANDBOX_CONTAINER_VAR) - 1;
	proc_t p;
	task_t task;
	vm_map_t map;
	vm_map_copy_t copy = NULL;
	vm_offset_t strings = 0;
	vm_size_t strings_size;
	user_addr_t user_stack;
	size_t argslen, len;
	const char *s, *end;
	int error;

	error = copyin(arg, &args, sizeof(args));
	if (error) {
		return error;
	}
	p = proc_find((int)args.pid);
	if (p == PROC_NULL || (args.check_pidversion &&
	    (uint64_t)proc_pidversion(p) != args.pidversion)) {
		/*
		 * wifip2pd (user/501) asks this at init and treats ESRCH as
		 * fatal ("Sandbox check failed with error: No such process",
		 * exit(1), launchd respawn every 10s; 2026-12-18 unified log,
		 * the only daemon failing this way, so AirDrop/AWDL never
		 * starts). PLJ110 has no containers to report; answer ENOENT
		 * (no container, the answer callers already tolerate) instead
		 * of ESRCH. plj110_sbcont=0 restores ESRCH.
		 */
		static int esrch_logged;
		if (esrch_logged < 8) {
			char cname[32];
			esrch_logged++;
			proc_name(proc_pid(caller), cname, sizeof(cname));
			printf("PLJ110 Sandbox: %s[%d] container path target=%lld "
			    "check_pidversion=%llu found=%d -> ENOENT\n", cname,
			    proc_pid(caller), (long long)args.pid,
			    (unsigned long long)args.check_pidversion,
			    p != PROC_NULL);
		}
		if (p != PROC_NULL) {
			proc_rele(p);
		}
		return plj110_arg("plj110_sbcont", 1) == 1 ? ENOENT : ESRCH;
	}
	user_stack = p->user_stack;
	argslen = p->p_argslen;
	task = proc_task(p);
	if (user_stack == 0 || argslen == 0 || task == TASK_NULL) {
		proc_rele(p);
		return 0;
	}
	/* sysctl_procargsx() order: the task keeps the map alive after proc_rele */
	task_reference(task);
	proc_rele(p);
	map = get_task_map_reference(task);
	task_deallocate(task);
	if (map == VM_MAP_NULL) {
		return 0;
	}
	strings_size = vm_map_round_page((vm_map_offset_t)argslen,
	    vm_map_page_mask(map));
	if (kmem_alloc(kernel_map, &strings, strings_size,
	    KMA_DATA | KMA_ZERO, VM_KERN_MEMORY_BSD) != KERN_SUCCESS) {
		vm_map_deallocate(map);
		return ENOMEM;
	}
	if (vm_map_copyin(map, (vm_map_address_t)(user_stack - strings_size),
	    strings_size, FALSE, &copy) != KERN_SUCCESS) {
		copy = NULL;
	}
	vm_map_deallocate(map);
	if (copy == NULL || vm_map_copy_overwrite(kernel_map, strings, copy,
	    strings_size, FALSE) != KERN_SUCCESS) {
		if (copy != NULL) {
			vm_map_copy_discard(copy);
		}
		kmem_free(kernel_map, strings, strings_size);
		return 0;               /* process exiting or stack unmapped */
	}
	end = (const char *)(strings + strings_size);
	for (s = end - argslen; s < end; s += len + 1) {
		len = strnlen(s, (size_t)(end - s));
		if (len > prefix_len && s + len < end &&
		    strncmp(s, PLJ110_SANDBOX_CONTAINER_VAR, prefix_len) == 0) {
			s += prefix_len;
			len -= prefix_len;
			plj110_sandbox_container_len = len;
			error = len < args.size ?
			    copyout(s, args.buffer, len + 1) : ENAMETOOLONG;
			break;
		}
	}
	kmem_free(kernel_map, strings, strings_size);
	/* No CFFIXED_USER_HOME: the process has no container. Answer that like
	 * the real Sandbox does instead of "success, buffer untouched": SafariCore
	 * (_safari_getMobileSafariContainerDirectoryURL) trusts a zero return and
	 * builds a URL from the uninitialised buffer, so every Safari service
	 * aborted on initFileURLWithPath:nil and downloads said "storage not
	 * available"; on error it asks LaunchServices instead. plj110_sbcont=0 keeps
	 * the old answer. */
	if (error == 0 && plj110_sandbox_container_len == 0 &&
	    plj110_arg("plj110_sbcont", 1) == 1) {
		error = ENOENT;
	}
	return error;
}

static int
plj110_sandbox_extension_issue(struct proc *p, user_addr_t arg)
{
	uint64_t a[7];
	int error = copyin(arg, a, sizeof(a));
	if (error != 0) {
		return error;
	}
	if (a[4] == 0) {
		return EINVAL;
	}
	char name[96] = "";
	size_t done = 0;
	if (a[0] != 0) {
		/* a longer class is cut: the token only carries a prefix */
		(void)copyinstr((user_addr_t)a[0], name, sizeof(name), &done);
		name[sizeof(name) - 1] = '\0';
	}
	static uint64_t plj110_sandbox_ext_serial;
	static int plj110_sandbox_ext_logged;
	uint64_t serial = os_atomic_inc_orig(&plj110_sandbox_ext_serial, relaxed) + 1;
	char token[160];
	snprintf(token, sizeof(token), "PLJ110-%llu;%llu;%s",
	    (unsigned long long)serial, (unsigned long long)a[1], name);
	if (os_atomic_load(&plj110_sandbox_ext_logged, relaxed) < 8 &&
	    os_atomic_inc_orig(&plj110_sandbox_ext_logged, relaxed) < 8) {
		char pname[32];
		proc_name(proc_pid(p), pname, sizeof(pname));
		printf("PLJ110 Sandbox: %s issued extension type %llu '%s'\n", pname,
		    (unsigned long long)a[1], name);
	}
	return copyout(token, (user_addr_t)a[4], strlen(token) + 1);
}

/* Consume: { token string, length incl. NUL, int64_t *handle }. Handles are
 * never 0 or -1; a race would only hand out a reused meaningless number. */
static int
plj110_sandbox_extension_consume(user_addr_t arg)
{
	uint64_t a[3];
	int error = copyin(arg, a, sizeof(a));
	if (error != 0) {
		return error;
	}
	if (a[0] == 0 || a[2] == 0) {
		return EINVAL;
	}
	static uint64_t plj110_sandbox_ext_handle;
	uint64_t handle = os_atomic_inc_orig(&plj110_sandbox_ext_handle, relaxed) + 1;
	return copyout(&handle, (user_addr_t)a[2], sizeof(handle));
}

/*
 * Op 2 = sandbox_check(). libsystem_sandbox (20H392 sandbox_check_common)
 * passes {[0] user pointer to a 64-bit result, [1] target pid, [2] operation
 * name or NULL, ...}; after a successful syscall it returns (*result != 0),
 * i.e. nonzero result = "denied". sandbox_check(pid, NULL, 0) with no
 * operation is the "is this process sandboxed" idiom and answers 1 only for
 * a sandboxed target. PLJ110 has no sandbox, so everything reads as
 * unsandboxed -- and MessagesBlastDoorService (BlastDoor/Sandbox.swift)
 * fatalErrors "BlastDoor cannot run unsandboxed." at launch (475), so imagent
 * cannot parse any incoming message and SMS never reach sms.db. Report
 * BlastDoor processes as sandboxed for the NULL-operation query only; every
 * real operation check still answers allowed. plj110_bd_sandboxed=0 disables.
 */
static int
plj110_sandbox_check(user_addr_t arg)
{
	struct {
		uint64_t result;
		int64_t  pid;
		uint64_t operation;
	} a;
	char name[32];

	if (!plj110_arg("plj110_bd_sandboxed", 1) || copyin(arg, &a, sizeof(a))) {
		return 0;
	}
	if (a.operation != 0 || a.result == 0 || a.pid <= 0 || a.pid > INT32_MAX) {
		return 0;
	}
	bool is_blastdoor = false;
	name[0] = '\0';
	proc_name((int)a.pid, name, sizeof(name));
	if (strnstr(name, "BlastDoo", sizeof(name)) != NULL) {
		is_blastdoor = true;
	} else {
		/*
		 * MAXCOMLEN (15 chars + NUL) truncates longer service names
		 * such as UnknownSendersBlastDoorService -> "UnknownSendersBl".
		 * Check the full code-signing identity before giving up.
		 */
		proc_t target = proc_find((int)a.pid);
		if (target != PROC_NULL) {
			struct cs_blob *blob = csproc_get_blob(target);
			const char *csid = blob ? csblob_get_identity(blob) : NULL;
			if (csid != NULL && strnstr(csid, "BlastDoor", 128) != NULL) {
				is_blastdoor = true;
			}
			proc_rele(target);
		}
	}
	if (!is_blastdoor) {
		return 0;
	}
	uint64_t sandboxed = 1;
	int e = copyout(&sandboxed, (user_addr_t)a.result, sizeof(sandboxed));
	static int logged;
	if (logged++ < 8) {
		printf("PLJ110 Sandbox: %s[%d] reported sandboxed to sandbox_check(NULL) errno=%d\n",
		    name, (int)a.pid, e);
	}
	return 0;
}

static int
plj110_sandbox_syscall(struct proc *p, int call, user_addr_t arg)
{
	int ret;

	if (call >= 0 && call < 64 && !(plj110_sandbox_seen & (1ULL << call))) {
		plj110_sandbox_seen |= 1ULL << call;
		char name[32];
		proc_name(proc_pid(p), name, sizeof(name));
		if (call == PLJ110_SANDBOX_CONTAINER_PATH) {
			printf("PLJ110 Sandbox: %s op %d container path\n", name, call);
		} else {
			printf("PLJ110 Sandbox: %s op %d\n", name, call);
		}
	}
	plj110_sandbox_container_len = 0;
	if (call == PLJ110_SANDBOX_CONTAINER_PATH) {
		ret = plj110_sandbox_container_path(p, arg);
		plj110_sandbox_op_log(p, call, ret);
		return ret;
	}
	switch (call) {
	case 5:         /* extension issue (asteroids 0116 / b0s 0313) */
		/* rev252cn diagnostics: with plj110_sandbox_ops=1, dump the first 64
		 * bytes of the op-5 argument once per boot to confirm the layout
		 * on this userland matches what 0116/0313 documented. */
		if (plj110_sandbox_ops_on == 1 &&
		    !(plj110_sandbox_seen & (1ULL << 62))) {
			plj110_sandbox_seen |= 1ULL << 62;
			uint32_t w[16];
			if (copyin(arg, w, sizeof(w)) == KERN_SUCCESS) {
				printf("PLJ110 Sandbox op5 arg: "
				    "%08x %08x %08x %08x %08x %08x %08x %08x "
				    "%08x %08x %08x %08x %08x %08x %08x %08x\n",
				    w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7],
				    w[8], w[9], w[10], w[11], w[12], w[13], w[14], w[15]);
			} else {
				printf("PLJ110 Sandbox op5 arg: copyin failed\n");
			}
		}
		ret = plj110_sandbox_extension_issue(p, arg);
		plj110_sandbox_op_log(p, call, ret);
		break;
	case 6:         /* extension consume (asteroids 0116 / b0s 0313) */
		ret = plj110_sandbox_extension_consume(arg);
		plj110_sandbox_op_log(p, call, ret);
		break;
	case 0x43:      /* container expected: iOS 16.7 tolerates the error */
		ret = ENOENT;
		plj110_sandbox_op_log(p, call, ret);
		break;
	case 2:         /* sandbox_check */
		ret = plj110_sandbox_check(arg);
		break;
	default:
		ret = 0;
		break;
	}
	return ret;
}

/* hackios reports the actual no-enforcement state via policy AMFI 0x60.
 * PLJ110 already runs PLJ110's root-platform compatibility policy; do not alter
 * vnode signature checks, other boards, or return success for unknown ops. */
static int
plj110_amfi_policy_syscall(struct proc *p,int call,user_addr_t arg)
{
 if(!plj110_early_is())return ENOPOLICY;
 if(call==0x60){uint64_t state=0x86;return copyout(&state,arg,sizeof(state));}
 if(call==0x5a){
  struct {uint64_t input_flags;user_addr_t output_flags;} req;
  uint64_t flags=0x3ff;int error=copyin(arg,&req,sizeof(req));
  if(!error)error=copyout(&flags,req.output_flags,sizeof(flags));
  static unsigned int dyld_logged;
  char name[32];proc_name(proc_pid(p),name,sizeof(name));
  if(!strcmp(name,"bluetoothd")||!strcmp(name,"MobileSafari")||os_atomic_inc_orig(&dyld_logged,relaxed)<16)
   printf("PLJ110 AMFI: %s[%d] dyld policy in=0x%llx out=0x3ff errno=%d\n",name,proc_pid(p),(unsigned long long)req.input_flags,error);
  return error;
 }
 /*
  * 0x66: match a lightweight code requirement (LWCR) against a process. iOS 27
  * libxpc (24A446 0x1805ecc04) validates each peer requirement with it and
  * aborts with "matched == (match_result.error_code == AICMR_MATCH)" when the
  * call fails without filling the result (analyticsd, deviceconfigurationd,
  * r35). PLJ110 enforces no code requirements, as with the Sandbox stand-in, so
  * a well-formed request is reported as a match (0); a bad size is invalid (5).
  */
 if(call==0x66){
  struct {uint32_t token[8];user_addr_t lwcr;uint32_t lwcr_len,pad0;
   user_addr_t result;uint32_t result_size,pad1;} req;
  _Static_assert(sizeof(req)==0x40,"AMFI 0x66 argument layout");
  int error=copyin(arg,&req,sizeof(req));
  if(error)return error;
  if(!req.result||req.result_size<sizeof(uint32_t))return EINVAL;
  uint32_t code=req.lwcr&&req.lwcr_len&&req.lwcr_len<=0x4000?0:5;
  error=copyout(&code,req.result,sizeof(code));
  static unsigned int logged;
  if(os_atomic_inc_orig(&logged,relaxed)<16){
   char name[32];proc_name(proc_pid(p),name,sizeof(name));
   printf("PLJ110 AMFI: %s[%d] code requirement target=%u len=%u -> %u errno=%d (not enforced)\n",
    name,proc_pid(p),req.token[5],req.lwcr_len,code,error);
  }
  return error;
 }
 return ENOPOLICY;
}

static const struct mac_policy_ops plj110_amfi_mac_ops = {
	.mpo_vnode_check_signature = plj110_amfi_vnode_check_signature,
	.mpo_policy_syscall = plj110_amfi_policy_syscall,
};

/*
 * Privileges for non-root processes come from MAC policies (priv_check_cred
 * -> mac_priv_grant); on iOS Sandbox/AMFI grant them. Without a grant UIKit
 * apps die in CoreAnimation setup: work_interval_create(CA_CLIENT) needs
 * PRIV_WORK_INTERVAL ("Failed to create work interval", SpringBoard).
 * Grant that one; log the first denial of each other privilege per process.
 */
#define PLJ110_PRIV_LOG_MAX      64
static struct {
	int  priv;
	char name[20];
} plj110_priv_logged[PLJ110_PRIV_LOG_MAX];
static int plj110_priv_logged_count;

static int
plj110_sandbox_priv_grant(kauth_cred_t cred __unused, int priv)
{
	if (priv == PRIV_WORK_INTERVAL) {
		return 0;
	}
	/*
	 * rev252cm4: networking privileges (PRIV_NET_* 10000-10008, PRIV_NETINET_* 11000-11001) that iOS grants
	 * through entitlements. 98.txt: com.apple.WebKit.Networking was denied PRIV_NET_PRIVILEGED_SOCKET_DELEGATE
	 * (10001), so its delegated sockets (Safari, the captive-portal sheet) fail; cloudd/translationd too.
	 */
	if ((priv >= 10000 && priv <= 10008) || priv == 11000 || priv == 11001) {
		static int plj110_net_priv_logged;
		if (plj110_net_priv_logged < 16) {
			char n2[20];
			proc_selfname(n2, sizeof(n2));
			plj110_net_priv_logged++;
			printf("PLJ110 Sandbox: %s privilege %d granted (network)\n", n2, priv);
		}
		return 0;
	}
	/*
	 * Skywalk privileges are entitlement-backed on iOS; the privilege <->
	 * entitlement pairs are the ones sk_priv_chk() (skywalk.c) names.
	 * Grant only when the calling process's own signature carries the
	 * entitlement. bt-audio-20261128: bluetoothd (which holds
	 * register-user-pipe) was denied 12000 at boot, so its "Audio skywalk
	 * server channel" was never created; stock code keeps the NULL channel
	 * and the first A2DP/HFP start calls os_channel_get_fd(NULL) -> SIGSEGV.
	 */
	const char *sk_ent = NULL;
	switch (priv) {
	case PRIV_SKYWALK_REGISTER_USER_PIPE:   sk_ent = "com.apple.private.skywalk.register-user-pipe"; break;
	case PRIV_SKYWALK_REGISTER_KERNEL_PIPE: sk_ent = "com.apple.private.skywalk.register-kernel-pipe"; break;
	case PRIV_SKYWALK_REGISTER_NET_IF:      sk_ent = "com.apple.private.skywalk.register-net-if"; break;
	case PRIV_SKYWALK_REGISTER_FLOW_SWITCH: sk_ent = "com.apple.private.skywalk.register-flow-switch"; break;
	case PRIV_SKYWALK_LOW_LATENCY_CHANNEL:  sk_ent = "com.apple.private.skywalk.low-latency-channel"; break;
	case PRIV_SKYWALK_OBSERVE_ALL:          sk_ent = "com.apple.private.skywalk.observe-all"; break;
	case PRIV_SKYWALK_OBSERVE_STATS:        sk_ent = "com.apple.private.skywalk.observe-stats"; break;
	default: break;
	}
	if (sk_ent != NULL &&
	    plj110_amfi_query_boolean_with_proc(current_proc(), sk_ent) == KERN_SUCCESS) {
		static int plj110_sk_priv_logged;
		if (plj110_sk_priv_logged < 16) {
			char n3[20];
			proc_selfname(n3, sizeof(n3));
			plj110_sk_priv_logged++;
			printf("PLJ110 Sandbox: %s privilege %d granted (skywalk entitlement)\n", n3, priv);
		}
		return 0;
	}
	char name[20];
	proc_selfname(name, sizeof(name));
	for (int i = 0; i < plj110_priv_logged_count; i++) {
		if (plj110_priv_logged[i].priv == priv &&
		    strncmp(plj110_priv_logged[i].name, name, sizeof(name)) == 0) {
			return EPERM;
		}
	}
	if (plj110_priv_logged_count < PLJ110_PRIV_LOG_MAX) {
		plj110_priv_logged[plj110_priv_logged_count].priv = priv;
		strlcpy(plj110_priv_logged[plj110_priv_logged_count].name, name, sizeof(name));
		plj110_priv_logged_count++;
		printf("PLJ110 Sandbox: %s privilege %d denied\n", name, priv);
	}
	return EPERM;
}

static const struct mac_policy_ops plj110_sandbox_mac_ops = {
	.mpo_policy_syscall = plj110_sandbox_syscall,
	.mpo_priv_grant = plj110_sandbox_priv_grant,
};

static struct mac_policy_conf plj110_sandbox_mac_conf = {
	.mpc_name = "Sandbox",
	.mpc_fullname = "PLJ110 permissive sandbox stand-in",
	.mpc_ops = &plj110_sandbox_mac_ops,
};

static mac_policy_handle_t plj110_sandbox_mac_handle;

static struct mac_policy_conf plj110_amfi_mac_conf = {
	.mpc_name = "PLJ110 AMFI",
	.mpc_fullname = "PLJ110 built-in Mobile File Integrity",
	.mpc_ops = &plj110_amfi_mac_ops,
};

static mac_policy_handle_t plj110_amfi_mac_handle;

/* Called from bsd_init once MAC policies can register, before any exec. */
void plj110_amfi_policy_register(void);

void
plj110_amfi_policy_register(void)
{
	if (plj110_early_is()) plj110_amfi_mac_conf.mpc_name = "AMFI";
	int error = mac_policy_register(&plj110_amfi_mac_conf, &plj110_amfi_mac_handle, NULL);
	printf("PLJ110 AMFI: platform binary policy %s (%d)\n",
	    error ? "NOT registered" : "registered", error);
	error = mac_policy_register(&plj110_sandbox_mac_conf, &plj110_sandbox_mac_handle, NULL);
	printf("PLJ110 Sandbox: permissive policy %s (%d)\n",
	    error ? "NOT registered" : "registered", error);
}
#endif /* ARM64_BOARD_CONFIG_PLJ110 */
