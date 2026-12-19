// SPDX-License-Identifier: MIT
#pragma once

#include <cerrno>
#include <string>
#include <sys/stat.h>
#include <vector>

namespace plj110nmc {

// The cache root normally already exists. A client allowed to use that
// directory need not be able to inspect every ancestor individually.
// Only request the leaf, and create parents if mkdir reports them missing.
template <typename Stat, typename Mkdir>
bool ensure_cache_dir(const std::string &path, Stat stat_dir, Mkdir make_dir) {
    if (path.empty()) { errno = EINVAL; return false; }
    auto is_dir = [&](const std::string &p) {
        struct stat st{};
        int rc;
        do { rc = stat_dir(p.c_str(), &st); } while (rc && errno == EINTR);
        if (rc) return false;
        if (S_ISDIR(st.st_mode)) return true;
        errno = ENOTDIR;
        return false;
    };
    if (is_dir(path)) return true;
    if (errno != ENOENT) return false;

    std::vector<size_t> missing;
    std::string current = path;
    while (current.size() > 1 && current.back() == '/') current.pop_back();
    bool restoring = false;
    for (;;) {
        int rc;
        do { rc = make_dir(current.c_str(), 0700); } while (rc && errno == EINTR);
        if (rc && errno == ENOENT && !restoring) {
            // Walk back only through a missing suffix; no unbounded retries
            // if another process keeps deleting a parent.
            const auto slash = current.rfind('/');
            if (slash == std::string::npos || slash == 0) return false;
            missing.push_back(current.size());
            current.resize(slash);
            while (current.size() > 1 && current.back() == '/') current.pop_back();
            continue;
        }
        if (rc && errno != EEXIST) return false;
        if (!is_dir(current)) return false;
        if (missing.empty()) return true;
        restoring = true;
        current.assign(path, 0, missing.back());
        missing.pop_back();
    }
}

} // namespace plj110nmc
