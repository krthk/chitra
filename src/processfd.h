// A file descriptor that closes itself, and waiting for one: a pidfd is readable once its process is gone.

#pragma once

#include <cerrno>
#include <utility>

#include <poll.h>
#include <unistd.h>

namespace chitra {

struct Fd {
    int fd = -1;
    Fd() = default;
    explicit Fd(int f) : fd(f) {}
    Fd(Fd &&other) noexcept : fd(std::exchange(other.fd, -1)) {}
    Fd &operator=(Fd &&other) noexcept {
        std::swap(fd, other.fd);
        return *this;
    }
    ~Fd() {
        if (fd >= 0)
            ::close(fd);
    }
};

inline bool ready(int fd, int timeoutMs) {
    pollfd p{fd, POLLIN, 0};
    int n;
    do {
        n = ::poll(&p, 1, timeoutMs);
    } while (n < 0 && errno == EINTR);
    return n > 0;
}

} // namespace chitra
