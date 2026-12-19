// SPDX-License-Identifier: MIT
// Exercise the actual direct CLI parser, status checks, request and cleanup.
// Only this macOS translation unit substitutes device I/O. Never open a light.
#import <Foundation/Foundation.h>
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <unistd.h>
#include "../kernel/src/bsd/dev/plj110_torch.h"
#if !TARGET_OS_OSX || defined(NDEBUG)
#error A macOS host and enabled assertions are required.
#endif

enum { Reader = 77, Writer = 78 };
static struct {
    unsigned readers, writers, closes, queries, ons, offs, waits;
    int fd, openError, closeError, failQuery, onError, offError;
    bool shortWrite, noLight, stale, wrongChannel, unknownOff, switched;
    bool changedOnStop, changedOnWait, changedAfterStop;
    struct plj110_torch_status status;
} device;

static void reset(void)
{
    assert(!device.fd);
    memset(&device, 0, sizeof(device));
    device.status = (struct plj110_torch_status){
        .version=1, .mode=3, .channel=0, .device_info=0x75, .enable=0x20,
        .flags=PLJ110_TORCH_READY, .max_current_ua=100000, .max_seconds=15
    };
}
static int test_open(const char *path, int flags)
{
    assert(!device.fd && !strcmp(path, PLJ110_TORCH_DEVICE));
    assert(flags == (O_RDONLY | O_CLOEXEC) || flags == (O_WRONLY | O_CLOEXEC));
    if (flags & O_WRONLY) ++device.writers; else ++device.readers;
    if (device.openError) { errno = device.openError; return -1; }
    return device.fd = flags & O_WRONLY ? Writer : Reader;
}
static int test_close(int fd)
{
    assert(fd && fd == device.fd);
    device.fd = 0;
    ++device.closes;
    if (device.closeError) { errno = device.closeError; return -1; }
    return 0;
}
static int test_ioctl(int fd, unsigned long command, void *data)
{
    assert(fd && fd == device.fd && command == PLJ110_TORCH_GET_STATUS);
    if ((int)++device.queries == device.failQuery) { errno = EIO; return -1; }
    memcpy(data, &device.status, sizeof(device.status));
    return 0;
}
static ssize_t test_write(int fd, const void *data, size_t size)
{
    assert(fd == Writer && fd == device.fd && size == sizeof(uint32_t));
    uint32_t n;
    memcpy(&n, data, sizeof(n));
    if (n) {
        ++device.ons;
        if (device.onError) { errno = device.onError; return -1; }
        if (device.noLight) return sizeof(n);
        // Fixtures, not the implementation's quantization formula.
        assert(n == 1 || n == 250 || n == 537);
        device.status.current_ua = n == 537 ? 50000 : 25000;
        device.status.level = n == 537 ? 500 : 250;
        device.status.enable = device.wrongChannel || device.switched ? 0x32 : 0x34;
        if (device.switched) device.status.channel = 1;
        if (device.shortWrite) return 1;
    } else {
        ++device.offs;
        if (device.offError) { errno = device.offError; return -1; }
        device.status.current_ua = device.status.level = 0;
        device.status.enable = 0x20;
        device.status.flags &= ~PLJ110_TORCH_NEEDS_ZERO;
        if (device.changedOnStop) device.status.channel = 1;
        if (device.unknownOff) device.status.flags |= PLJ110_TORCH_OFF_FAILED;
    }
    return sizeof(n);
}
static int test_wait(useconds_t us)
{
    assert(us == 1000000);
    ++device.waits;
    if (device.changedOnWait) device.status.device_info = 0x76;
    if (device.changedAfterStop) device.status.max_current_ua = 50000;
    if (device.stale) {
        device.status.flags |= PLJ110_TORCH_NEEDS_ZERO;
        device.status.current_ua = device.status.level = 0;
        device.status.enable = 0x20;
    }
    return 0;
}
#define PLJ110_TORCH_STANDALONE
#define open test_open
#define close test_close
#define ioctl test_ioctl
#define write test_write
#define usleep test_wait
#define main run_cli
#include "torchctl.m"
#undef main
#undef usleep
#undef write
#undef ioctl
#undef close
#undef open

#define RUN(...) run_cli((int)(sizeof((char *[]){__VA_ARGS__}) / sizeof(char *)), \
                        (char *[]){__VA_ARGS__,NULL})

static void check_failed_on(void)
{
    assert(RUN("torchctl27","raw","250","wait","1") == 1);
    assert(!device.fd && device.writers == 1 && device.closes == 1);
    assert(!device.readers && device.ons == 1 && device.offs == 1 && !device.waits);
}

int main(void)
{
    reset();
    assert(RUN("torchctl27") == 0 && device.readers == 1 && device.closes == 1);
    assert(!device.writers && !device.ons && !device.offs);
    reset(); device.openError = EACCES;
    assert(RUN("torchctl27","status") == 1 && !device.writers && !device.closes);
    reset(); device.failQuery = 1;
    assert(RUN("torchctl27","status") == 1 && device.closes == 1 && !device.writers);
    reset(); device.closeError = EIO;
    assert(RUN("torchctl27") == 1 && device.closes == 1);
    reset(); device.status.version = 2;
    assert(RUN("torchctl27") == 1 && device.closes == 1);
    reset(); device.status.flags |= PLJ110_TORCH_LEVEL_UNKNOWN;
    assert(RUN("torchctl27","status") == 0 && !device.ons && !device.offs);
    reset();
    assert(RUN("torchctl27","raw","250","wait","31") == 2);
    assert(RUN("torchctl27","raw","1","av","0") == 2);
    assert(RUN("torchctl27","raw","nan") == 2);
    assert(RUN("torchctl27","raw","1.2") == 2);
    assert(RUN("torchctl27","raw","1001") == 2);
    assert(RUN("torchctl27","raw") == 2);
    assert(!device.readers && !device.writers);
    reset();
    assert(RUN("torchctl27","raw","1","status","raw","537","wait","1","raw","0","status") == 0);
    assert(device.writers == 1 && !device.readers && device.ons == 2 && device.offs == 1);
    assert(device.waits == 1 && device.closes == 1 && !device.status.current_ua);
    reset(); device.openError = EPERM;
    assert(RUN("torchctl27","raw","250") == 1 && !device.readers && !device.ons && !device.offs);
    reset(); device.status.flags |= PLJ110_TORCH_LATCHED;
    assert(RUN("torchctl27","raw","250") == 1 && !device.ons && device.offs == 1);
    reset(); device.failQuery = 1;
    assert(RUN("torchctl27","raw","250") == 1 && !device.ons && device.offs == 1);
    reset(); device.noLight = true; check_failed_on();
    reset(); device.wrongChannel = true; check_failed_on();
    reset(); device.switched = true; check_failed_on();
    reset(); device.shortWrite = true; check_failed_on();
    reset(); device.failQuery = 2; check_failed_on();
    reset(); device.onError = EAGAIN; check_failed_on();
    reset(); device.stale = true;
    assert(RUN("torchctl27","raw","250","wait","1") == 1);
    assert(device.ons == 1 && device.offs == 1 && device.closes == 1);
    // A valid snapshot from a different channel must not acknowledge off.
    reset(); device.changedOnStop = true;
    assert(RUN("torchctl27","raw","250","raw","0") == 1);
    assert(!device.fd && device.ons == 1 && device.offs == 1 && device.closes == 1);
    reset(); device.changedOnStop = true;
    assert(RUN("torchctl27","raw","250") == 1);
    assert(!device.fd && device.offs == 1 && device.closes == 1);
    // Same output, different identity while waiting. Never issue the update.
    reset(); device.changedOnWait = true;
    assert(RUN("torchctl27","raw","250","wait","1","raw","537") == 1);
    assert(!device.fd && device.ons == 1 && device.offs == 1 && device.closes == 1);
    // A standalone zero also binds its first confirmed snapshot.
    reset(); device.changedAfterStop = true;
    assert(RUN("torchctl27","raw","0","wait","1","raw","250") == 1);
    assert(!device.fd && device.ons == 0 && device.offs == 1 && device.closes == 1);
    // A verified zero must still be confirmed after waiting, even when
    // identity is unchanged. Do not confuse it with no previous request.
    reset(); device.stale = true;
    assert(RUN("torchctl27","raw","0","wait","1","raw","250") == 1);
    assert(!device.fd && !device.ons && device.offs == 1 && device.closes == 1);
    reset();
    assert(RUN("torchctl27","raw","0","wait","1","raw","250","raw","0") == 0);
    assert(!device.fd && device.ons == 1 && device.offs == 2 && device.closes == 1);
    reset(); device.unknownOff = true;
    assert(RUN("torchctl27","raw","250") == 1 && device.offs == 1 && device.closes == 1);
    reset(); device.offError = EIO;
    assert(RUN("torchctl27","raw","250","raw","0") == 1 && device.offs == 1 && device.closes == 1);
    reset(); device.closeError = EIO;
    assert(RUN("torchctl27","raw","250") == 1 && device.offs == 1 && device.closes == 1);
    assert(!device.fd);
    puts("torchctl27: non-consuming status, explicit on/update/off, faults and cleanup OK (memory only)");
    return 0;
}
