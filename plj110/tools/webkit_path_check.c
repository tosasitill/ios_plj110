/*
 * Read-only WebContent path observation using standard POSIX calls.
 * Authorized, ordinary diagnostic context only. No device instructions,
 * privilege changes, process interposition, filesystem/LS writes or private
 * APIs. Results describe this observer only (not another process's access).
 *
 * Compile-time PLJ110_FIXTURE_ROOT is for synthetic host fixtures; default "".
 * Run in the same authorized boot/capture as the BrowserEngineKit query.
 */
#define _POSIX_C_SOURCE 200809L

#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#ifndef PLJ110_FIXTURE_ROOT
#define PLJ110_FIXTURE_ROOT ""
#endif
#define EXT "/System/Library/ExtensionKit/Extensions"
#define WEB EXT "/WebContentExtension.appex/Info.plist"

struct probe {
    const char *label, *path;
    bool readable;
    dev_t device;
    ino_t inode;
};

static bool io_failure(const char *name, const char *stage, int error)
{
    printf("%s %s_errno=%d\n", name, stage, error);
    return false;
}

static bool read_probe(struct probe *p)
{
    struct stat st;
    if (stat(p->path, &st) < 0)
        return io_failure(p->label, "stat", errno);
    if (!S_ISREG(st.st_mode)) {
        printf("%s not_regular\n", p->label);
        return false;
    }
    int fd = open(p->path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0)
        return io_failure(p->label, "open", errno);
    if (fstat(fd, &st) < 0) {
        int error = errno;
        (void)close(fd);
        return io_failure(p->label, "fstat", error);
    }
    if (!S_ISREG(st.st_mode)) {
        (void)close(fd);
        printf("%s not_regular\n", p->label);
        return false;
    }
    unsigned char unused;
    ssize_t n;
    do {
        n = read(fd, &unused, 1);
    } while (n < 0 && errno == EINTR);
    if (n < 0) {
        int error = errno;
        (void)close(fd);
        return io_failure(p->label, "read", error);
    }
    if (close(fd) < 0)
        return io_failure(p->label, "close", errno);
    if (n == 0) {
        printf("%s empty\n", p->label);
        return false;
    }
    p->device = st.st_dev;
    p->inode = st.st_ino;
    printf("%s readable\n", p->label);
    return true;
}

static void relation(const struct probe *a, const struct probe *b)
{
    if (!a->readable || !b->readable)
        return;
    printf("%s/%s same_file=%s\n", a->label, b->label,
           a->device == b->device && a->inode == b->inode ? "yes" : "no");
}

int main(int argc, char **argv)
{
    if (argc != 1) {
        (void)argv;
        fputs("No arguments accepted\n", stderr);
        return 2;
    }
    struct probe probes[] = {
        { "control", PLJ110_FIXTURE_ROOT EXT "/SiriAUSP.appex/Info.plist", false, 0, 0 },
        { "extension", PLJ110_FIXTURE_ROOT WEB, false, 0, 0 },
        { "canonical", PLJ110_FIXTURE_ROOT "/System/Cryptexes/OS" WEB, false, 0, 0 },
        { "preboot", PLJ110_FIXTURE_ROOT "/private/preboot/Cryptexes/OS" WEB, false, 0, 0 },
    };
    int failures = 0;
    for (size_t i = 0; i < sizeof(probes) / sizeof(probes[0]); ++i) {
        probes[i].readable = read_probe(&probes[i]);
        failures += !probes[i].readable;
    }
    relation(&probes[1], &probes[2]);
    relation(&probes[2], &probes[3]);
    return failures ? 1 : 0;
}
