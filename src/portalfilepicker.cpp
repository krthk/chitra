#include "portalfilepicker.h"

#include <QGuiApplication>
#include <QUrl>
#include <QWindow>

namespace chitra {

QString portalParentWindow(const QString &platformName, WId window) {
    if (platformName != QLatin1String("xcb") || window == 0)
        return {};
    return QStringLiteral("x11:%1").arg(window, 0, 16);
}

QString focusedPortalParentWindow() {
    QWindow *window = QGuiApplication::focusWindow();
    if (!window)
        return {};
    while (window->transientParent())
        window = window->transientParent();
    return portalParentWindow(QGuiApplication::platformName(), window->winId());
}

PortalFilePicker::PortalFilePicker(QObject *parent)
    : PortalFilePicker(QDBusConnection::sessionBus(), QStringLiteral("org.freedesktop.portal.Desktop"), parent) {}

PortalFilePicker::PortalFilePicker(const QDBusConnection &bus, const QString &service, QObject *parent)
    : FilePicker(parent),
      m_request(bus, service) {
    connect(&m_request, &PortalRequest::answered, this, &PortalFilePicker::onAnswered);
    connect(&m_request, &PortalRequest::failed, this, &PortalFilePicker::onFailed);
    connect(&m_request, &PortalRequest::lost, this,
            [this] { emit failed(tr("The desktop file picker closed unexpectedly.")); });
}

void PortalFilePicker::pickDirectory(const QString &title) {
    start(QStringLiteral("OpenFile"), title, {{QStringLiteral("directory"), true}}, Mode::Directory);
}

void PortalFilePicker::openFiles(const QString &title) {
    start(QStringLiteral("OpenFile"), title, {{QStringLiteral("multiple"), true}}, Mode::Files);
}

void PortalFilePicker::saveFile(const QString &title, const QString &suggestedName) {
    start(QStringLiteral("SaveFile"), title, {{QStringLiteral("current_name"), suggestedName}}, Mode::Save);
}

void PortalFilePicker::start(const QString &method, const QString &title, QVariantMap options, Mode mode) {
    if (m_request.pending()) // a dialog is already open
        return;
    m_mode = mode;
    options.insert(QStringLiteral("modal"), true);
    m_request.start(QStringLiteral("org.freedesktop.portal.FileChooser"), method, title, options);
}

void PortalFilePicker::onFailed(const QDBusError &error) {
    if (error.type() == QDBusError::Disconnected)
        emit failed(tr("Desktop portal D-Bus session is unavailable."));
    else if (PortalRequest::isMissing(error))
        emit failed(tr("No file chooser is available. Install xdg-desktop-portal and a backend for "
                       "your desktop, such as xdg-desktop-portal-gtk or xdg-desktop-portal-kde, "
                       "then try again."));
    else
        emit failed(tr("Could not open file chooser: %1").arg(error.message()));
}

void PortalFilePicker::onAnswered(uint response, const QVariantMap &results) {
    const QStringList uris = results.value(QStringLiteral("uris")).toStringList();
    if (response != 0 || uris.isEmpty()) {
        emit cancelled();
        return;
    }

    QStringList localPaths;
    for (const QString &uri : uris) {
        const QString path = QUrl(uri).toLocalFile();
        if (path.isEmpty()) {
            emit failed(tr("Selected location is not a local file path."));
            return;
        }
        localPaths << path;
    }

    if (m_mode == Mode::Files)
        emit filesPicked(localPaths);
    else if (m_mode == Mode::Save)
        emit savePathPicked(localPaths.constFirst());
    else
        emit directoryPicked(localPaths.constFirst());
}

} // namespace chitra
