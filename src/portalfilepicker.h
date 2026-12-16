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
    void openFiles(const QString &title) override;

private slots:
    void onPortalResponse(uint response, const QVariantMap &results);

private:
    enum class Mode { Directory, Save, Files };
    void startRequest(const QString &method, const QString &title,
                      const QVariantMap &options, Mode mode);
    void cleanupPending(bool closeRemote = false);

    QDBusServiceWatcher m_watcher;
    QString m_pendingPath;
    Mode m_pendingMode = Mode::Directory;
    int m_tokenCounter = 0;
};

} // namespace chitra
