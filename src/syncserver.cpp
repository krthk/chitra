#include "syncserver.h"

#include <QFile>
#include <QJsonDocument>

#include <cerrno>
#include <csignal>
#include <cstdio>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#include <chrono>
#include <thread>

#include "processfd.h"

namespace chitra::syncserver {

namespace {

constexpr int kAnswerMs = 5000;
constexpr int kGlanceMs = 500; // it takes less than one
constexpr int kLockTries = 60, kLockTryMs = 50; // a server ends within 2.5 s of closing its socket
constexpr int kStopMs = 10000; // it takes 2.5 s with a request to iCloud under way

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
    *process = Fd(int(::syscall(SYS_pidfd_open, peer.pid, 0)));
    return sock;
}

QJsonObject ask(int sock, const QByteArray &role, int answerMs = kAnswerMs) {
    const QByteArray line = "{\"role\":\"" + role + "\"}\n";
    if (::send(sock, line.constData(), size_t(line.size()), MSG_NOSIGNAL) != line.size())
        return {};
    QByteArray answer;
    while (!answer.contains('\n') && ready(sock, answerMs)) {
        char part[4096];
        const ssize_t n = ::recv(sock, part, sizeof part, 0);
        if (n <= 0)
            break;
        answer.append(part, n);
    }
    return QJsonDocument::fromJson(answer).object();
}

// Of chitra-sync, which locks with flock().
bool isHeld(const QString &dataDir, const char *name) {
    const Fd lock(::open(QFile::encodeName(dataDir + QLatin1Char('/') + QLatin1String(name)).constData(), O_RDWR | O_CLOEXEC));
    return lock.fd >= 0 && ::flock(lock.fd, LOCK_EX | LOCK_NB) != 0 && errno == EWOULDBLOCK;
}

} // namespace

// A server closes its socket first and lets go of this last.
bool isRunning(const QString &dataDir) { return isHeld(dataDir, "chitra-sync.lock"); }

bool isSyncing(const QString &dataDir) {
    Fd process;
    if (const Fd sock = connectTo(dataDir, &process); sock.fd >= 0)
        return ask(sock.fd, "status", kGlanceMs).value(QStringLiteral("sync")).toObject().value(QStringLiteral("reading")).toBool();
    return isHeld(dataDir, "chitra-sync.start.lock");
}

std::optional<QJsonObject> report(const QString &dataDir) {
    Fd process;
    const Fd sock = connectTo(dataDir, &process);
    if (sock.fd < 0)
        return std::nullopt;
    return ask(sock.fd, "status");
}

Stop stop(const QString &dataDir, bool insist) {
    Fd process;
    Fd sock = connectTo(dataDir, &process);
    for (int tries = 0; sock.fd < 0; ++tries) { // none, or one that starts or ends just now
        if (!isRunning(dataDir))
            return tries ? Stop::Stopped : Stop::NotRunning;
        if (tries == kLockTries)
            return Stop::Failed;
        std::this_thread::sleep_for(std::chrono::milliseconds(kLockTryMs));
        sock = connectTo(dataDir, &process);
    }
    const QJsonObject answer = ask(sock.fd, "stop");
    if (answer.value(QStringLiteral("app")).toBool())
        return Stop::AppOpen;
    if (process.fd < 0)
        return Stop::Failed;
    // Without an answer it may still be one that was ending already.
    if ((!answer.isEmpty() || !insist) && ready(process.fd, kStopMs))
        return Stop::Stopped;
    if (!insist)
        return Stop::Failed;
    ::syscall(SYS_pidfd_send_signal, process.fd, SIGTERM, nullptr, 0);
    return ready(process.fd, kStopMs) ? Stop::Stopped : Stop::Failed;
}

} // namespace chitra::syncserver
