#include "settingsstore.h"

#include <QSettings>
#include <QThreadPool>

#include <utility>

namespace chitra {

SettingsStore::SettingsStore(const QString &path, QThreadPool *pool) : m_path(path), m_pool(pool) {
    const QSettings file(m_path, QSettings::IniFormat);
    const QStringList keys = file.allKeys();
    for (const QString &key : keys)
        m_values.insert(key, file.value(key));
    m_saveTimer.setSingleShot(true);
    m_saveTimer.setInterval(250);
    m_saveTimer.callOnTimeout([this] { startWrite(); });
}

SettingsStore::~SettingsStore() {
    writeUnsaved();
}

void SettingsStore::setValue(const QString &key, const QVariant &value) {
    m_values.insert(key, value);
    {
        QMutexLocker lock(&m_mutex);
        m_unsaved.insert(key, value);
    }
    m_saveTimer.start();
}

void SettingsStore::startWrite() {
    {
        QMutexLocker lock(&m_mutex);
        if (std::exchange(m_writing, true))
            return; // that write also takes what came since
    }
    m_pool->start([this] { writeUnsaved(); });
}

void SettingsStore::writeUnsaved() {
    for (;;) {
        QVariantMap batch;
        {
            QMutexLocker lock(&m_mutex);
            if (m_unsaved.isEmpty()) {
                m_writing = false;
                return;
            }
            batch.swap(m_unsaved);
        }
        QSettings file(m_path, QSettings::IniFormat);
        for (auto it = batch.cbegin(); it != batch.cend(); ++it)
            file.setValue(it.key(), it.value());
    }
}

} // namespace chitra
