// SPDX-License-Identifier: MIT
// Memory only. No device calls, real credentials, MMIO or live hardware.
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/param.h>
#include "plj110_torch.h"
#ifdef NDEBUG
#error Assertions required
#endif
#define DEVFS_CLONE_ALLOC 1
#define DEVFS_CHAR 0
#define UID_ROOT 0
#define GID_WHEEL 0
struct proc { uid_t uid; uint64_t id; const char *name; };
struct uio { uint32_t level; size_t size; };
static struct proc caller;
static bool locked;
static uint64_t now = 1;
static unsigned en, writes, turns_off, temp;
static bool off_failed, stale, chip_fault;
static int perms;
static int (*clone_fn)(dev_t, int);

#define plj110_torch_lock locked
#define lck_mtx_lock(p) do { assert(!*(p)); *(p) = true; } while (0)
#define lck_mtx_unlock(p) do { assert(*(p)); *(p) = false; } while (0)
#define kauth_cred_getuid(cred) (caller.uid)
#define current_proc() (&caller)
#define proc_pid(p) ((p)->id)
#define proc_uniqueid(p) ((p)->id)
#define proc_name(id,buf,len) ((void)(id), (void)strlcpy((buf), caller.name, (len)))
#define uio_resid(u) ((u)->size)
#define uiomove(b,n,u) (memcpy((b), &(u)->level, (n)), 0)
#define cdevsw_add(m,cdev) 7
#define cdevsw_remove(m,cdev) 0
#define devfs_make_node_clone(d,k,u,g,p,fn,s) fixture_node(d,k,u,g,p,fn,s)
#define devfs_make_node(d,k,u,g,p,s) fixture_node(d,k,u,g,p,NULL,s)
static void *fixture_node(dev_t d, int kind, int uid, int gid, int mode,
                  int (*fn)(dev_t,int), const char *name)
{
    assert(d == makedev(7,0) && !kind && !uid && !gid && !strcmp(name,"plj110-torch"));
    clone_fn = fn; perms = mode; return &perms;
}
static uint64_t now_ns(void) { return now; }
static int PLJ110PMIFAcquire(void) { assert(locked); return 0; }
static void PLJ110PMIFRelease(void) { assert(locked); }
static int PLJ110BatteryTorchTemperature(int *t) { *t = temp; return stale; }
static int snapshot(void);
static int get_byte(unsigned r, uint8_t *x) { assert(r == 0x20e); *x = en; return 0; }
static int put_byte(unsigned r, uint8_t x)
{
    assert(r == 0x204 || r == 0x20e);
    writes++;
    if (r == 0x20e) {
        if (!(x & 0x10)) { turns_off++; if (off_failed) return EIO; }
        en = x;
    }
    return 0;
}

#include "driver.inc"
static int snapshot(void) { st.enable = en; st.fault = chip_fault ? 0xe8 : 0; return 0; }
static void init(unsigned mode)
{
    st = (struct plj110_torch_status){.version=1, .mode=mode, .max_seconds=15, .max_current_ua=100000};
    enable_mask = 0x14;
    en = 0x20;
    register_node(mode);
    assert(perms == (mode == 3 ? 0666 : 0444));
}
static dev_t lookup(void)
{
    int m = clone_fn ? clone_fn(makedev(7,0), DEVFS_CLONE_ALLOC) : 0;
    assert(m >= 0);
    return makedev(7,m);
}
static int acquire(dev_t d, int f) { return torch_open(d, f, 0, &caller); }
static int send_level(dev_t d, unsigned level)
{
    struct uio u = {level, sizeof(level)};
    return torch_write(d, &u, 0);
}
static int release(dev_t d, int f) { return torch_close(d, f, 0, &caller); }

int main(void)
{
    caller = (struct proc){0, 101, "test"};
    for (int mode = 1; mode <= 2; mode++) {
        init(mode); assert(!clone_fn);
        assert(acquire(lookup(), FWRITE) == EPERM);
        dev_t r = lookup(); assert(!acquire(r,FREAD) && !release(r,FREAD) && !writes);
    }
    init(3);
    dev_t w = lookup(), r = lookup();
    assert(!acquire(w,FWRITE) && !acquire(r,FREAD));
    assert(!send_level(w,250) && en == 0x34);
    // spec_close_internal calls d_close only for last device reference
    // (or revoke). A single shared vnode loses the writer's close here.
    if (w != r) assert(!release(w,FWRITE));
    bool promptly_dark = !owned && !st.current_ua && en == 0x20 && turns_off == 1;
    assert(!release(r,FREAD));
    dev_t second = lookup();
    int reopen = acquire(second,FWRITE);
    if (!promptly_dark || reopen) {
        fprintf(stderr,"writer-before-reader: dark=%d reopen_errno=%d\n",promptly_dark,reopen);
        return 1;
    }

    assert(clone_fn && clone_fn(0,0) == -1);
    assert(!send_level(second,500));
    assert(acquire(second,FREAD) == EBUSY && acquire(second,FWRITE) == EBUSY);
    dev_t observer = lookup();
    assert(!acquire(observer,FREAD));
    unsigned before = writes;
    assert(send_level(observer,0) == EPERM && send_level(w,250) == EPERM);
    assert(acquire(lookup(),FWRITE) == EBUSY);
    caller.id++;
    assert(send_level(second,0) == EPERM); // copied ID, wrong owner
    caller.id--;
    caller.uid = 501;
    assert(send_level(second,0) == EPERM && acquire(lookup(),FWRITE) == EPERM);
    assert(!release(observer,FREAD) && !release(w,FWRITE));
    assert(writes == before && en == 0x34 && owned);
    assert(!release(second,FWRITE) && !owned && en == 0x20);
    assert(send_level(second,250) == EPERM);
    caller = (struct proc){501, 103, "mediaserverd"};
    dev_t third = lookup(); assert(!acquire(third,FWRITE));
    stale = true; assert(send_level(third,250) == EAGAIN); stale = false;
    temp = 4500; assert(send_level(third,250) == EAGAIN); temp = 0;
    assert(send_level(third,1001) == EINVAL);
    assert(!send_level(third,1000) && st.current_ua == 100000);
    now += 15000000000ULL;
    assert(send_level(third,250) == ETIMEDOUT && !owned);
    assert(send_level(third,250) == EIO && !send_level(third,0));
    assert(!send_level(third,250));
    off_failed = true;
    assert(release(third,FWRITE) == EIO && owned && (st.flags & PLJ110_TORCH_OFF_FAILED));
    assert(st.flags & PLJ110_TORCH_LATCHED);
    off_failed = false;
    lck_mtx_lock(&locked); assert(!dark()); lck_mtx_unlock(&locked);
    assert(!owned && en == 0x20 && (st.flags & PLJ110_TORCH_LATCHED));
    dev_t fourth = lookup(); assert(!acquire(fourth,FWRITE));
    assert(send_level(fourth,250) == EIO && !release(fourth,FWRITE));
    caller = (struct proc){501, 104, "cameracaptured"};
    dev_t fifth = lookup(); assert(!acquire(fifth,FWRITE));
    assert(!release(fifth,FWRITE));
    caller = (struct proc){501, 105, "SpringBoard"};
    assert(acquire(lookup(),FWRITE) == EPERM);
    assert(!locked);
    puts("torch owner: last-writer shutdown, reader isolation, stale IDs and guards OK (memory only)");
    return 0;
}
