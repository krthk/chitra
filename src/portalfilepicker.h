// Native xdg-desktop-portal FileChooser over D-Bus (per Omarchy conventions, never QFileDialog).

#pragma once

#include <QDBusConnection>
#include <QVariantMap>
#include <qwindowdefs.h>

#include "filepicker.h"
#include "portalrequest.h"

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

    void pickDirectory(const QString &title) override;
    void saveFile(const QString &title, const QString &suggestedName) override;
    void openFiles(const QString &title) override;

private:
    enum class Mode { Directory, Save, Files };
    void start(const QString &method, const QString &title, QVariantMap options, Mode mode);
    void onAnswered(uint response, const QVariantMap &results);
    void onFailed(const QDBusError &error);

    PortalRequest m_request;
    Mode m_mode = Mode::Directory;
};

} // namespace chitra
