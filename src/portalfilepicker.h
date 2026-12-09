// Native xdg-desktop-portal FileChooser over D-Bus (per Omarchy conventions, never QFileDialog).

#pragma once

#include <QDBusObjectPath>
#include <QDBusServiceWatcher>
#include <QVariantMap>

#include "filepicker.h"

namespace chitra {

class PortalFilePicker : public FilePicker {
    Q_OBJECT
public:
    explicit PortalFilePicker(QObject *parent = nullptr);
    ~PortalFilePicker() override;

    void pickDirectory(const QString &title) override;
    void saveFile(const QString &title, const QString &suggestedName) override;

private slots:
    void onPortalResponse(uint response, const QVariantMap &results);

private:
    void startRequest(const QString &method, const QString &title,
                      const QVariantMap &options, bool isSave);
    void cleanupPending(bool closeRemote = false);

    QDBusServiceWatcher m_watcher;
    QString m_pendingPath;
    bool m_pendingIsSave = false;
    int m_tokenCounter = 0;
};

} // namespace chitra
