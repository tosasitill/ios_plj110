// SPDX-License-Identifier: MIT
// Directory initialization only; neither the Mesa compiler nor a GPU is required.
// Build from cpp/ on macOS: clang++ -std=c++20 -O2 -Wl,-dead_strip -Iinclude
//   -Iair-to-nir/include -Iair-to-nir/src tests/test_plj110nm_cache_dirs.cpp
//   air-to-nir/src/plj110nm_cache.cpp -o /tmp/test_plj110nm_cache_dirs
#include "plj110nm_cache_dirs.hpp"
#include "plj110nm_compiler.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <unistd.h>

namespace fs = std::filesystem;
static int failures;
static void check(bool ok, const char *msg) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", msg); ++failures; }
}

int main() {
    char dir[] = "/tmp/plj110nm-cache-dirs-XXXXXX";
    if (!::mkdtemp(dir)) return 1;
    const std::string root = dir;
    const std::string leaf = root + "/v3";
    int stats = 0, creates = 0;
    auto leaf_stat = [&](const char *path, struct stat *st) {
        if (++stats == 1) { errno = EINTR; return -1; }
        if (leaf != path) { errno = EACCES; return -1; }
        return ::stat(path, st);
    };
    auto leaf_mkdir = [&](const char *path, mode_t mode) {
        check(leaf == path && mode == 0700, "only the requested private directory may be created");
        if (++creates == 1) { errno = EINTR; return -1; }
        return ::mkdir(path, mode);
    };
    check(plj110nmc::ensure_cache_dir(leaf, leaf_stat, leaf_mkdir) && creates == 2,
          "leaf works without ancestor metadata; retry interrupted stat and mkdir");
    check(plj110nmc::ensure_cache_dir(leaf, leaf_stat, leaf_mkdir) && creates == 2,
          "opening an existing cache does not create anything");

    auto missing = [](const char *, struct stat *) { errno = ENOENT; return -1; };
    auto denied = [](const char *, mode_t) { errno = EACCES; return -1; };
    check(!plj110nmc::ensure_cache_dir(leaf, missing, denied) && errno == EACCES,
          "permission errors are not converted into success");
    auto exists = [](const char *, mode_t) { errno = EEXIST; return -1; };
    for (bool directory : {false, true}) {
        bool first = true;
        auto racing_stat = [&](const char *, struct stat *st) {
            if (first) { first = false; errno = ENOENT; return -1; }
            st->st_mode = directory ? S_IFDIR : S_IFREG;
            return 0;
        };
        check(plj110nmc::ensure_cache_dir(leaf, racing_stat, exists) == directory,
              "EEXIST must refer to a directory");
    }
    int calls = 0;
    auto vanished = [&](const char *, mode_t) {
        if (++calls == 2) return 0;
        errno = calls > 3 ? EIO : ENOENT;
        return -1;
    };
    auto unstable = [](const char *path, struct stat *st) {
        if (std::strcmp(path, "a") == 0) { st->st_mode = S_IFDIR; return 0; }
        errno = ENOENT; return -1;
    };
    check(!plj110nmc::ensure_cache_dir("a/b", unstable, vanished) && errno == ENOENT && calls == 3,
          "a disappearing parent cannot cause a retry loop");

    PLJ110NmCacheConfig cfg{};
    const std::string user = root + "/missing//nested/";
    cfg.user_dir = user.c_str();
    PLJ110NmCache *cache = nullptr;
    check(plj110nm_cache_open(&cfg, &cache) == PLJ110NMC_OK && cache && fs::is_directory(user + "v3"),
          "real cache open creates a missing suffix");
    plj110nm_cache_close(cache);
    const std::string blocked = root + "/file";
    if (auto *f = std::fopen(blocked.c_str(), "wb")) std::fclose(f);
    cfg.user_dir = blocked.c_str();
    check(plj110nm_cache_open(&cfg, &cache) == PLJ110NMC_ERR_IO && !cache && errno == ENOTDIR,
          "real cache open preserves the filesystem error on a non-directory");
    fs::remove_all(root);
    if (!failures) std::puts("PASS: shader cache directory initialization");
    return failures ? EXIT_FAILURE : EXIT_SUCCESS;
}
