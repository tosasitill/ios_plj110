/* SPDX-License-Identifier: MIT
 * Run the actual CLI with a non-mutating status minor and a busy control fd.
 * A successful observer must never acquire the control node, even as a fallback.
 */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdbool.h>
#include <string.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include "../kernel/src/bsd/dev/plj110_camera.h"

#include <TargetConditionals.h>
#if !TARGET_OS_OSX || defined(NDEBUG)
#error macOS test only, requires assertions
#endif

static unsigned controls, status_opens, closes, queries;
static int status_error;

static int fake_open(const char *path, int flags)
{
    assert(flags == (O_RDONLY | O_CLOEXEC));
    if (!strcmp(path, PLJ110_CAMERA_DEVICE)) {
        controls++;
        errno = EBUSY;
        return -1;
    }
    assert(!strcmp(path, PLJ110_CAMERA_STATUS_DEVICE));
    status_opens++;
    if (status_error) { errno = status_error; return -1; }
    return 73;
}

static int fake_ioctl(int fd, unsigned long request, void *data)
{
    assert(fd == 73);
    queries++;
    switch (request) {
    case PLJ110_CAMERA_GET_STATUS:
        *(struct plj110_camera_status *)data = (struct plj110_camera_status){
            .version=1, .mode=2, .sensor=1, .generation=4, .frames=27,
            .flags=PLJ110_CAMERA_READY|PLJ110_CAMERA_STREAMING, .supported_mask=PLJ110_CAMERA_DUAL_MASK,
            .chip_id={0x9186,0x0615}};
        return 0;
    case PLJ110_CAMERA_GET_LENSES:
        *(struct plj110_camera_lenses *)data = (struct plj110_camera_lenses){
            .version=1, .count=PLJ110_CAMERA_SENSOR_COUNT, .supported_mask=PLJ110_CAMERA_DUAL_MASK,
            .lens={{1,0x9186,PLJ110_CAMERA_READY|PLJ110_CAMERA_PROBED,0},
                   {2,0x0615,PLJ110_CAMERA_READY|PLJ110_CAMERA_PROBED,0},{3,0,0,0},{4,0,0,0}}};
        return 0;
    case PLJ110_CAMERA_GET_STOP:
        errno = ENOTTY; // Old driver: no historical receipt.
        return -1;
    default:
        assert(!"observer attempted a disallowed request");
        return -1;
    }
}

static int fake_close(int fd) { assert(fd == 73); closes++; return 0; }
static ssize_t no_read(int fd, void *p, size_t n)
{ (void)fd; (void)p; (void)n; assert(!"unexpected read"); return -1; }
static ssize_t no_write(int fd, const void *p, size_t n)
{ (void)fd; (void)p; (void)n; assert(!"unexpected write"); return -1; }

#define open fake_open
#define ioctl fake_ioctl
#define close fake_close
#define read no_read
#define write no_write
#define main camera_cli
#include "cameractl.c"
#undef main
#undef write
#undef read
#undef close
#undef ioctl
#undef open

int main(void)
{
    char *argv[] = {"cameractl", "status", NULL};
    assert(camera_cli(2, argv) == 0);
    assert(camera_cli(1, argv) == 0);
    assert(controls == 0 && status_opens == 2 && queries == 6 && closes == 2);
    status_error = EACCES;
    assert(camera_cli(2, argv) == 1);
    assert(controls == 0 && status_opens == 3 && queries == 6 && closes == 2);
    argv[1] = "history";
    assert(camera_cli(2, argv) == 1);
    assert(controls == 1 && status_opens == 3 && queries == 6 && closes == 2);
    puts("status: exclusive capture untouched, no fallback on permission failure");
}
