#pragma once

#include <QDir>
#include <QFileInfo>
#include <QFileSystemWatcher>
#include <QTimer>

#include <functional>

// Tells of changes to the desktop's own files, which come in bursts and mostly replace them.
class PathWatcher {
public:
    explicit PathWatcher(std::function<void()> changed) {
        m_debounce.setSingleShot(true);
        m_debounce.setInterval(80);
        // Don't restart an armed timer: continuous churn in a watched parent directory
        // must not starve `changed` indefinitely (#515).
        const auto schedule = [this] {
            if (!m_debounce.isActive())
                m_debounce.start();
        };
        QObject::connect(&m_watcher, &QFileSystemWatcher::directoryChanged, &m_debounce, schedule);
        QObject::connect(&m_watcher, &QFileSystemWatcher::fileChanged, &m_debounce, schedule);
        QObject::connect(&m_debounce, &QTimer::timeout, &m_debounce, std::move(changed));
    }

    // Those that exist, instead of what was watched before: a file that was replaced is no longer watched.
    // Not a root shared with other apps (~/.local/state, ~/.config, $HOME), whose writes would wake this one.
    void watch(const QStringList &paths) {
        const QStringList before = m_watcher.files() + m_watcher.directories();
        if (!before.isEmpty())
            m_watcher.removePaths(before);
        for (const QString &path : paths) {
            if (QFileInfo::exists(path) && !isSharedRoot(QDir::cleanPath(path)))
                m_watcher.addPath(path);
        }
    }

    static QString nearestExisting(QString path) {
        while (!QFileInfo::exists(path) && path != "/")
            path = QFileInfo(path).absolutePath();
        return path;
    }

private:
    static bool isSharedRoot(const QString &path) {
        const QString home = QDir::cleanPath(QDir::homePath());
        const QString runtime = qEnvironmentVariable("XDG_RUNTIME_DIR");
        return QStringList{"/", "/tmp", "/var/tmp", "/var", "/home", "/run", QDir::cleanPath(QDir::tempPath()),
                           home, home + "/.config", home + "/.local", home + "/.local/state"}.contains(path)
            || (!runtime.isEmpty() && path == QDir::cleanPath(runtime));
    }

    QFileSystemWatcher m_watcher;
    QTimer m_debounce;
};
