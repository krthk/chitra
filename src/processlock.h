// A record lock on a file, held for as long as a process does something: whoever wants to know whether it
// still does asks the kernel who holds it. Closing any descriptor of the file gives up this process's lock.

#pragma once

#include <fcntl.h>
#include <sys/types.h>
#include <unistd.h>

namespace chitra {

inline struct flock wholeFile() {
    struct flock lock{};
    lock.l_type = F_WRLCK;
    lock.l_whence = SEEK_SET;
    return lock;
}

inline bool takeLock(int fd) {
    struct flock lock = wholeFile();
    return fd >= 0 && ::fcntl(fd, F_SETLK, &lock) == 0;
}

// Which other process holds it; 0 for none.
inline pid_t lockHolder(int fd) {
    struct flock lock = wholeFile();
    return fd >= 0 && ::fcntl(fd, F_GETLK, &lock) == 0 && lock.l_type != F_UNLCK ? lock.l_pid : 0;
}

} // namespace chitra
