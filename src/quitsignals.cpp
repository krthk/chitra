#include "quitsignals.h"

#include <QCoreApplication>
#include <QSocketNotifier>

#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <unistd.h>

namespace chitra {
namespace {

volatile std::sig_atomic_t g_wake = -1;
volatile std::sig_atomic_t g_app = 0; // its process id

// Only what is safe in a signal handler: the event loop does the rest.
void wakeApp(int signal) {
    const int error = errno;
    for (const int next : {SIGTERM, SIGINT})
        std::signal(next, SIG_DFL); // whichever comes next ends an app that hangs
    if (getpid() != g_app) {
        raise(signal); // a child that is still a copy of the app: it ends
    } else {
        const char byte = 0;
        [[maybe_unused]] const ssize_t written = write(g_wake, &byte, 1);
    }
    errno = error;
}

} // namespace

void quitOnSignals() {
    int ends[2];
    if (pipe2(ends, O_CLOEXEC | O_NONBLOCK) != 0)
        return; // the signals end the app at once, as they do by default
    g_wake = ends[1];
    g_app = getpid();
    auto *woken = new QSocketNotifier(ends[0], QSocketNotifier::Read, qApp);
    QObject::connect(woken, &QSocketNotifier::activated, qApp, [woken] {
        woken->setEnabled(false);
        QCoreApplication::quit();
    });
    struct sigaction action = {};
    action.sa_handler = wakeApp;
    action.sa_flags = SA_RESTART;
    sigemptyset(&action.sa_mask);
    sigaddset(&action.sa_mask, SIGTERM); // the other one waits until both have their default action
    sigaddset(&action.sa_mask, SIGINT);
    sigaction(SIGTERM, &action, nullptr);
    sigaction(SIGINT, &action, nullptr);
}

} // namespace chitra
