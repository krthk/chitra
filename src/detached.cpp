#include "detached.h"

#include <QDir>
#include <QProcess>

#include <cstdio>

#include <sys/socket.h>
#include <unistd.h>

#include "processfd.h"

namespace chitra {

Started startDetached(const QStringList &command, int timeoutMs) {
    QProcess process;
    process.setProgram(command.first());
    process.setArguments(command.mid(1));
    process.setWorkingDirectory(QDir::rootPath());
    // Whoever reads this process's output isn't kept waiting for that one.
    process.setStandardInputFile(QProcess::nullDevice());
    process.setStandardOutputFile(QProcess::nullDevice());
    process.setStandardErrorFile(QProcess::nullDevice());
    int pair[2];
    if (::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) != 0)
        return Started::Ended;
    const Fd here(pair[0]);
    Fd there(pair[1]);
    process.setChildProcessModifier([fd = there.fd] { ::dup2(fd, STDOUT_FILENO); });
    if (!process.startDetached()) {
        std::fprintf(stderr, "chitra: could not start %s\n", qPrintable(process.program()));
        return Started::Ended;
    }
    there = Fd();
    if (!ready(here.fd, timeoutMs))
        return Started::NotYet;
    char byte;
    return ::recv(here.fd, &byte, 1, 0) == 1 ? Started::Yes : Started::Ended;
}

void sayStarted() {
    ::send(STDOUT_FILENO, "", 1, MSG_NOSIGNAL);
    ::dup2(STDERR_FILENO, STDOUT_FILENO);
}

} // namespace chitra
