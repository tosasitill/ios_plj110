/*
 * 24A446 SystemOS is union-mounted read-only over /.  Its VFS statistics
 * are not those of window 0 or necessarily of the user data directory.
 * Keep these boot measurements separate from the resize operation itself.
 * No path, filesystem identity, contents or caller credentials are logged.
 */
static int
plj110_storage_measure(mount_t mp, uint64_t *total, uint64_t *free_bytes, uint64_t *available)
{
	struct vfs_attr va;
	VFSATTR_INIT(&va);
	VFSATTR_WANTED(&va, f_bsize);
	VFSATTR_WANTED(&va, f_blocks);
	VFSATTR_WANTED(&va, f_bfree);
	VFSATTR_WANTED(&va, f_bavail);
	int error = vfs_getattr(mp, &va, vfs_context_kernel());
	if (error) {
		return error;
	}
	/* A missing field is unknown, not a zero or an earlier cached value. */
	if (!VFSATTR_IS_SUPPORTED(&va, f_bsize) || !VFSATTR_IS_SUPPORTED(&va, f_blocks) ||
	    !VFSATTR_IS_SUPPORTED(&va, f_bfree) || !VFSATTR_IS_SUPPORTED(&va, f_bavail)) {
		return ENOTSUP;
	}
	if (!va.f_bsize || !va.f_blocks || va.f_bavail > va.f_bfree || va.f_bfree > va.f_blocks) {
		return EINVAL;
	}
	if (va.f_blocks > UINT64_MAX / va.f_bsize) {
		return EOVERFLOW;
	}
	*total = va.f_blocks * va.f_bsize;
	*free_bytes = va.f_bfree * va.f_bsize;
	*available = va.f_bavail * va.f_bsize;
	return 0;
}

static void
plj110_storage_snapshot(vnode_t root, const char *phase)
{
	/* The directory itself may be present in the union's top layer while
	 * its writable db child resolves to a different lower filesystem. */
	static const char *const paths[] = { NULL, "/private/var", "/private/var/db" };
	static const char *const labels[] = { "root", "var", "db" };
	for (unsigned i = 0; i < sizeof(paths) / sizeof(paths[0]); i++) {
		vnode_t vp = root;
		if (paths[i]) {
			int error = vnode_lookup(paths[i], 0, &vp, vfs_context_kernel());
			if (error) {
				printf("PLJ110 STORAGE: %s %s lookup errno=%d\n", phase, labels[i], error);
				continue;
			}
		}
		mount_t mp = vnode_mount(vp);
		uint64_t total, free_bytes, available;
		int error = mp ? plj110_storage_measure(mp, &total, &free_bytes, &available) : ENXIO;
		if (error) {
			printf("PLJ110 STORAGE: %s %s capacity errno=%d\n", phase, labels[i], error);
		} else {
			printf("PLJ110 STORAGE: %s %s same_root=%d ro=%d bytes=%llu free=%llu avail=%llu\n",
			    phase, labels[i], mp == vnode_mount(root), !!vfs_isrdonly(mp),
			    (unsigned long long)total, (unsigned long long)free_bytes, (unsigned long long)available);
		}
		if (paths[i]) {
			vnode_put(vp);
		}
	}
}
