// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <fcntl.h>
#include <sys/file.h>
#include <unistd.h>

// Lock the unsuffixed base before either update moves or seeds a save. Keep
// the descriptor until process exit (including shutdown flushes). Never unlink
// the file: a second opener must always contend on the same inode.
inline bool lock_linux_saves(const std::filesystem::path& base) {
    namespace fs = std::filesystem;
    std::error_code ec;
    auto path = fs::weakly_canonical(base, ec);
    if (!ec) {
        if (path.filename().empty()) path = path.parent_path();
        if (!path.parent_path().empty()) fs::create_directories(path.parent_path(), ec);
    }
    if (!ec) {
        path += ".lock";
        const int fd = open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd >= 0) {
            int result;
            do {
                result = flock(fd, LOCK_EX | LOCK_NB);
            } while (result != 0 && errno == EINTR);
            if (result == 0) return true;
            const int error = errno;
            close(fd);
            if (error == EWOULDBLOCK) return false;
            ec.assign(error, std::generic_category());
        } else {
            ec.assign(errno, std::generic_category());
        }
    }
    NXLOG_W("boot", "Cannot lock saves at %s (%s). Do not run a second copy of the game.", base.c_str(), ec.message().c_str());
    return true;
}
