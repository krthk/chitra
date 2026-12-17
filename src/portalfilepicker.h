// Native xdg-desktop-portal FileChooser over D-Bus (per Omarchy conventions, never QFileDialog).

#pragma once

#include <QDBusConnection>
#include <QDBusObjectPath>
#include <QDBusServiceWatcher>
#include <QVariantMap>
#include <qwindowdefs.h>

#include "filepicker.h"

namespace chitra {

// The portal's parent_window for a window, so the dialog opens over Chitra: "x11:<hex id>"
// on X11. Wayland needs an xdg-foreign export, which Qt offers only as private API, so it
// gets "" and the portal places the dialog itself.
QString portalParentWindow(const QString &platformName, WId window);
// portalParentWindow for the app's own top-level window: the focused one, or the one a
// popup belongs to. Empty when no Chitra window has focus.
QString focusedPortalParentWindow();

class PortalFilePicker : public FilePicker {
    Q_OBJECT
public:
    explicit PortalFilePicker(QObject *parent = nullptr);
    // Tests talk to a fake portal of their own instead of the desktop's.
    PortalFilePicker(const QDBusConnection &bus, const QString &service, QObject *parent = nullptr);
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

    QDBusConnection m_bus;
    QString m_service;
    QDBusServiceWatcher m_watcher;
    QString m_pendingPath;
    Mode m_pendingMode = Mode::Directory;
    int m_tokenCounter = 0;
};

} // namespace chitra
