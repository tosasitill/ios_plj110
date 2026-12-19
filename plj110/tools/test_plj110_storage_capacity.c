/*
 * Host-only VFS model for the actual ROOTGROW observation path. No mount,
 * resize, storage service, installation database or device access.
 */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdarg.h>
#include <string.h>

enum { bit_f_bsize = 1, bit_f_blocks = 2, bit_f_bavail = 4, bit_f_bfree = 8 };
struct vfs_attr {
	unsigned f_active, f_supported;
	uint32_t f_bsize;
	uint64_t f_blocks, f_bavail, f_bfree;
};
struct mount { struct vfs_attr stats; int readonly, error; };
typedef struct mount *mount_t;
struct node { mount_t mp; int refs; };
typedef struct node *vnode_t;
#define VFSATTR_INIT(a) memset((a), 0, sizeof(*(a)))
#define VFSATTR_WANTED(a, k) ((a)->f_active |= bit_##k)
#define VFSATTR_IS_SUPPORTED(a, k) ((a)->f_supported & bit_##k)
#define vfs_context_kernel() NULL
#define vfs_isrdonly(m) ((m)->readonly)
#define vnode_mount(v) ((v)->mp)

static struct mount top = {{0, 15, 4096, 5744U * 256U, 175U * 256U, 176U * 256U}, 1, 0};
static struct mount lower = {{0, 15, 4096, 8388608, 5200000, 5423140}, 0, 0};
static struct node root = {&top, 1}, var = {&lower, 0}, db = {&lower, 0};
static int lookup_error;
static int vnode_lookup(const char *path, int flags, vnode_t *vp, void *ctx)
{
	assert(flags == 0 && !ctx);
	if (strcmp(path, "/private/var") == 0) {
		if (lookup_error) return lookup_error;
		*vp = &var;
	} else {
		assert(!strcmp(path, "/private/var/db"));
		*vp = &db;
	}
	(*vp)->refs++;
	return 0;
}
static void vnode_put(vnode_t vp) { assert(vp->refs == 1 && vp != &root); vp->refs--; }
static int vfs_getattr(mount_t mp, struct vfs_attr *va, void *ctx)
{
	assert(!ctx && va->f_active == 15);
	*va = mp->stats; /* stale fields must not survive an error or a partial reply */
	return mp->error;
}
static char capture[1024];
static int record(const char *fmt, ...)
{
	size_t start = strlen(capture);
	va_list args;
	va_start(args, fmt);
	int n = vsnprintf(capture + start, sizeof(capture) - start, fmt, args);
	va_end(args);
	assert(n >= 0 && (size_t)n < sizeof(capture) - start);
	return n;
}

#define printf record
#include "../kernel/src/bsd/kern/plj110_storage_capacity.inc"
#undef printf

static void bad(struct mount m, int expected)
{
	uint64_t t = 11, f = 12, a = 13;
	assert(plj110_storage_measure(&m, &t, &f, &a) == expected);
	assert(t == 11 && f == 12 && a == 13);
}
static void snapshot(void)
{
	capture[0] = '\0';
	plj110_storage_snapshot(&root, "pre");
	assert(root.refs == 1 && !var.refs && !db.refs);
}
int main(void)
{
	uint64_t t, f, a;
	snapshot();
	assert(strstr(capture, "pre root same_root=1 ro=1 bytes=6023020544 free=184549376 avail=183500800\n"));
	assert(strstr(capture, "pre var same_root=0 ro=0 bytes=34359738368 free=22213181440 avail=21299200000\n"));
	var.mp = &top;
	snapshot();
	assert(strstr(capture, "pre var same_root=1 ro=1 bytes=6023020544 "));
	assert(strstr(capture, "pre db same_root=0 ro=0 bytes=34359738368 "));
	lookup_error = ENOENT;
	lower.error = EIO;
	snapshot();
	assert(strstr(capture, "pre var lookup errno=") && strstr(capture, "pre db capacity errno="));
	assert(!strstr(capture, "34359738368"));
	bad(lower, EIO);
	lookup_error = 0;
	lower.error = 0;
	db.mp = NULL;
	snapshot();
	assert(strstr(capture, "pre db capacity errno="));
	db.mp = &lower;
	for (unsigned i = 1; i <= 8; i *= 2) {
		struct mount tmp = lower;
		tmp.stats.f_supported &= ~i;
		bad(tmp, ENOTSUP);
	}
	struct mount m = lower;
	m.stats.f_bsize = 0; bad(m, EINVAL);
	m = lower; m.stats.f_blocks = 0; bad(m, EINVAL);
	m = lower; m.stats.f_bavail = m.stats.f_bfree + 1; bad(m, EINVAL);
	m = lower; m.stats.f_bfree = m.stats.f_blocks + 1; bad(m, EINVAL);
	m = lower; m.stats.f_blocks = UINT64_MAX / m.stats.f_bsize + 1; bad(m, EOVERFLOW);
	m = lower; m.stats.f_bavail = 0; m.stats.f_bsize = 16384;
	assert(!plj110_storage_measure(&m, &t, &f, &a));
	assert(t == (128ULL << 30) && f == 5423140ULL * 16384 && a == 0);
	puts("PLJ110 storage: union layers, independent free/avail, errors, references and overflow passed");
	return 0;
}
