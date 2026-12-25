#include "syncserver.h"

#include <QFile>
#include <QJsonDocument>

#include <cerrno>
#include <cstdio>
#include <utility>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

namespace chitra::syncserver {

namespace {

constexpr int kAnswerMs = 5000;
constexpr int kStopMs = 10000; // it takes 2.5 s with a request to iCloud under way

struct Fd {
    int fd = -1;
    Fd() = default;
    explicit Fd(int f) : fd(f) {}
    Fd(Fd &&other) noexcept : fd(std::exchange(other.fd, -1)) {}
    ~Fd() {
        if (fd >= 0)
            ::close(fd);
    }
};

bool ready(int fd, int timeoutMs) {
    pollfd p{fd, POLLIN, 0};
    int n;
    do {
        n = ::poll(&p, 1, timeoutMs);
    } while (n < 0 && errno == EINTR);
    return n > 0;
}

// Connected to the library's server, or -1. *process is a pidfd of it.
Fd connectTo(const QString &dataDir, Fd *process) {
    // Through the open folder: the path of the library may be longer than a socket's address.
    const Fd dir(::open(QFile::encodeName(dataDir).constData(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    Fd sock(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (dir.fd < 0 || sock.fd < 0)
        return {};
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    std::snprintf(address.sun_path, sizeof address.sun_path, "/proc/self/fd/%d/chitra-sync.sock", dir.fd);
    ucred peer{};
    socklen_t size = sizeof peer;
    if (::connect(sock.fd, reinterpret_cast<sockaddr *>(&address), sizeof address) != 0
        || ::getsockopt(sock.fd, SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0 || peer.uid != ::getuid())
        return {};
    process->fd = int(::syscall(SYS_pidfd_open, peer.pid, 0));
    return sock;
}

QJsonObject ask(int sock, const QByteArray &role) {
    const QByteArray line = "{\"role\":\"" + role + "\"}\n";
    if (::send(sock, line.constData(), size_t(line.size()), MSG_NOSIGNAL) != line.size())
        return {};
    QByteArray answer;
    while (!answer.contains('\n') && ready(sock, kAnswerMs)) {
        char part[4096];
        const ssize_t n = ::recv(sock, part, sizeof part, 0);
        if (n <= 0)
            break;
        answer.append(part, n);
    }
    return QJsonDocument::fromJson(answer).object();
}

} // namespace

std::optional<QJsonObject> report(const QString &dataDir) {
    Fd process;
    const Fd sock = connectTo(dataDir, &process);
    if (sock.fd < 0)
        return std::nullopt;
    return ask(sock.fd, "status");
}

Stop stop(const QString &dataDir) {
    Fd process;
    const Fd sock = connectTo(dataDir, &process);
    if (sock.fd < 0)
        return Stop::NotRunning;
    const QJsonObject answer = ask(sock.fd, "stop");
    if (answer.value(QStringLiteral("app")).toBool())
        return Stop::AppOpen;
    // Without an answer it may still be one that was ending already.
    return process.fd >= 0 && ready(process.fd, kStopMs) ? Stop::Stopped : Stop::Failed;
}

} // namespace chitra::syncserver
