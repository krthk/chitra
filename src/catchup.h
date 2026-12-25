// The scheduled catch-up (#622, Q62): a systemd user timer that runs `chitra sync` every hour or
// day, set up from icloud.catch_up. Chitra itself has no part in a run and nothing of it stays.

#pragma once

#include <QMutex>
#include <QString>

namespace chitra::catchup {

// "hourly" or "daily", as the timer file says; empty: nothing is scheduled. Runs nothing.
QString scheduled(const QString &unitDir);

// Whether systemctl reaches a user manager. Blocks: not for the GUI thread.
bool isAvailable(const QString &systemctl);

enum class Result { Unchanged, Changed, NoSystemd, Failed };

// Makes the unit files and the timer say what is wanted ("off", "hourly" or "daily"); runs nothing
// when the files do already. program: what the timer starts, with "sync". Blocks, as above.
Result apply(const QString &unitDir, const QString &systemctl, const QString &program, const QString &wanted, QString *error);

// apply() for the app, whose jobs run on a pool and may overtake each other: the newest want() wins.
class Schedule {
public:
    // An empty unitDir: never does anything.
    Schedule(const QString &unitDir, const QString &systemctl) : m_unitDir(unitDir), m_systemctl(systemctl) {}
    // startNew: false leaves nothing scheduled if nothing is.
    void want(const QString &interval, bool startNew);
    Result run(QString *error); // on a worker thread

private:
    const QString m_unitDir;
    const QString m_systemctl;
    QMutex m_wantedMutex;
    QString m_wanted = QStringLiteral("off");
    bool m_startNew = false;
    QMutex m_runMutex;
    QString m_program; // under m_runMutex. Found once: an update may move the link on while this runs
};

} // namespace chitra::catchup
