// The app's own state in settings.ini (view, zoom, info drawer, sync pause). The user's
// settings live in config.toml instead (config.h).

#pragma once

#include <QMutex>
#include <QString>
#include <QTimer>
#include <QVariant>
#include <QVariantMap>

class QThreadPool;

namespace chitra {

// Reads the file once, then answers from memory. Changes reach the disk on `pool`, in order,
// changes made close together in one write. Only the keys set here are written, so the ones
// other code keeps in the file stay. Used on one thread.
class SettingsStore {
public:
    SettingsStore(const QString &path, QThreadPool *pool);
    // Saves what is still unsaved. The owner waits for `pool` first: a write there uses this.
    ~SettingsStore();
    SettingsStore(const SettingsStore &) = delete;
    SettingsStore &operator=(const SettingsStore &) = delete;

    QVariant value(const QString &key, const QVariant &fallback = {}) const { return m_values.value(key, fallback); }
    void setValue(const QString &key, const QVariant &value);

private:
    void startWrite();
    void writeUnsaved();

    const QString m_path;
    QThreadPool *const m_pool;
    QVariantMap m_values;
    QTimer m_saveTimer; // zooming changes a value on every step: save where it stops

    QMutex m_mutex; // guards the two below
    QVariantMap m_unsaved;
    bool m_writing = false; // one write at a time keeps them in order
};

} // namespace chitra
