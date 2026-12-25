#include "catchup.h"

#include <QDir>
#include <QFile>
#include <QMutexLocker>
#include <QProcess>
#include <QSaveFile>

#include "cli.h"

namespace chitra::catchup {

namespace {

constexpr int kSystemctlMs = 10000; // takes about 0.1 s

const QString kTimer = QStringLiteral("chitra-catch-up.timer");

QString servicePath(const QString &unitDir) { return QDir(unitDir).filePath(QStringLiteral("chitra-catch-up.service")); }
QString timerPath(const QString &unitDir) { return QDir(unitDir).filePath(kTimer); }

QByteArray serviceText(QString program) {
    // The quotes are for spaces. systemd takes no quote or backslash in a program's path, however escaped.
    program.replace(u'%', QStringLiteral("%%"));
    // KillMode: getting search ready goes on after `chitra sync` has ended, and an app opened meanwhile may
    // use the chitra-sync that it started. By default systemd would kill both as the command ends.
    return QStringLiteral("# Written by Chitra (icloud.catch_up), which replaces or removes it.\n"
                          "[Unit]\n"
                          "Description=Chitra: catch up with iCloud Photos\n"
                          "\n"
                          "[Service]\n"
                          "Type=oneshot\n"
                          "ExecStart=\"%1\" sync\n"
                          "Nice=19\n"
                          "IOSchedulingClass=idle\n"
                          "KillMode=process\n").arg(program).toUtf8();
}

QByteArray timerText(const QString &interval) {
    return QStringLiteral("# Written by Chitra (icloud.catch_up), which replaces or removes it.\n"
                          "[Unit]\n"
                          "Description=Chitra: catch up with iCloud Photos (%1)\n"
                          "\n"
                          "[Timer]\n"
                          "OnCalendar=%1\n"
                          "Persistent=true\n"
                          "RandomizedDelaySec=5min\n"
                          "\n"
                          "[Install]\n"
                          "WantedBy=timers.target\n").arg(interval).toUtf8();
}

QByteArray contents(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

bool save(const QString &path, const QByteArray &text, QString *error) {
    QSaveFile file(path);
    if (file.open(QIODevice::WriteOnly) && file.write(text) == text.size() && file.commit())
        return true;
    *error = QStringLiteral("Couldn't write %1: %2").arg(path, file.errorString());
    return false;
}

bool remove(const QString &path, QString *error) {
    QFile file(path);
    if (!file.exists() || file.remove())
        return true;
    *error = QStringLiteral("Couldn't remove %1: %2").arg(path, file.errorString());
    return false;
}

bool systemctlRuns(const QString &systemctl, const QStringList &args, QString *error) {
    QProcess process;
    process.setStandardInputFile(QProcess::nullDevice());
    process.setStandardOutputFile(QProcess::nullDevice());
    process.start(systemctl, QStringList{QStringLiteral("--user")} + args);
    if (process.waitForFinished(kSystemctlMs) && process.exitStatus() == QProcess::NormalExit && process.exitCode() == 0)
        return true;
    const QString said = QString::fromLocal8Bit(process.readAllStandardError()).trimmed();
    *error = QStringLiteral("systemctl --user %1 failed: %2").arg(args.join(u' '), said.isEmpty() ? process.errorString() : said);
    return false; // ~QProcess kills one that still runs
}

} // namespace

QString scheduled(const QString &unitDir) {
    if (unitDir.isEmpty())
        return {};
    const QByteArray timer = contents(timerPath(unitDir));
    for (const char *interval : {"hourly", "daily"})
        if (timer.contains(QByteArray("\nOnCalendar=") + interval + '\n'))
            return QLatin1String(interval);
    return {};
}

bool isAvailable(const QString &systemctl) {
    QString error;
    return !systemctl.isEmpty() && systemctlRuns(systemctl, {QStringLiteral("show"), QStringLiteral("--property=Version")}, &error);
}

Result apply(const QString &unitDir, const QString &systemctl, const QString &program, const QString &wanted, QString *error) {
    const QString service = servicePath(unitDir), timer = timerPath(unitDir);
    const QStringList reload{QStringLiteral("daemon-reload")};
    if (wanted == QLatin1String("off")) {
        const bool hasTimer = QFile::exists(timer);
        if (!hasTimer && !QFile::exists(service))
            return Result::Unchanged;
        if (!isAvailable(systemctl))
            return Result::NoSystemd; // the files stay, so the next start tries again
        // systemctl needs the file to disable its timer.
        if ((hasTimer && !systemctlRuns(systemctl, {QStringLiteral("disable"), QStringLiteral("--now"), kTimer}, error))
            || !remove(timer, error) || !remove(service, error) || !systemctlRuns(systemctl, reload, error))
            return Result::Failed;
        return Result::Changed;
    }
    const QByteArray serviceWanted = serviceText(program), timerWanted = timerText(wanted);
    if (contents(service) == serviceWanted && contents(timer) == timerWanted)
        return Result::Unchanged;
    if (!isAvailable(systemctl))
        return Result::NoSystemd;
    if (!QDir().mkpath(unitDir)) {
        *error = QStringLiteral("Couldn't make %1").arg(unitDir);
        return Result::Failed;
    }
    if (save(service, serviceWanted, error) && save(timer, timerWanted, error) && systemctlRuns(systemctl, reload, error)
        && systemctlRuns(systemctl, {QStringLiteral("enable"), QStringLiteral("--now"), kTimer}, error))
        return Result::Changed;
    QFile::remove(timer); // it would say that all is well: the next start tries again
    return Result::Failed;
}

void Schedule::want(const QString &interval, bool startNew) {
    QMutexLocker lock(&m_wantedMutex);
    m_wanted = interval;
    m_startNew = startNew;
}

Result Schedule::run(QString *error) {
    QMutexLocker runLock(&m_runMutex);
    QMutexLocker lock(&m_wantedMutex);
    const QString wanted = m_wanted;
    const bool startNew = m_startNew;
    lock.unlock();
    if (m_unitDir.isEmpty() || (!startNew && wanted != QLatin1String("off") && scheduled(m_unitDir).isEmpty()))
        return Result::Unchanged;
    if (m_program.isEmpty())
        m_program = cli::ownPath();
    return apply(m_unitDir, m_systemctl, m_program, wanted, error);
}

} // namespace chitra::catchup
