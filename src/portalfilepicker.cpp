#include "portalfilepicker.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QGuiApplication>
#include <QWindow>
#include <QUrl>

namespace chitra {

namespace {

constexpr auto kPortalService = "org.freedesktop.portal.Desktop";
constexpr auto kPortalPath = "/org/freedesktop/portal/desktop";
constexpr auto kFileChooserIface = "org.freedesktop.portal.FileChooser";
constexpr auto kRequestIface = "org.freedesktop.portal.Request";

// The app's own top-level window: the focused one, or the one a popup belongs to.
QString parentWindowHandle() {
    QWindow *window = QGuiApplication::focusWindow();
    if (!window)
        return {};
    while (window->transientParent())
        window = window->transientParent();
    return portalParentWindow(QGuiApplication::platformName(), window->winId());
}

// No portal on the bus, or one without a file chooser backend for this desktop.
bool noFileChooser(const QDBusError &error) {
    switch (error.type()) {
    case QDBusError::ServiceUnknown:
    case QDBusError::UnknownObject:
    case QDBusError::UnknownInterface:
    case QDBusError::UnknownMethod:
        return true;
    default:
        return false;
    }
}

} // namespace

QString portalParentWindow(const QString &platformName, WId window) {
    if (platformName != QLatin1String("xcb") || window == 0)
        return {};
    return QStringLiteral("x11:%1").arg(window, 0, 16);
}

PortalFilePicker::PortalFilePicker(QObject *parent)
    : PortalFilePicker(QDBusConnection::sessionBus(), QString::fromLatin1(kPortalService), parent) {}

PortalFilePicker::PortalFilePicker(const QDBusConnection &bus, const QString &service, QObject *parent)
    : FilePicker(parent),
      m_bus(bus),
      m_service(service),
      m_watcher(service, bus, QDBusServiceWatcher::WatchForUnregistration, this) {
    // Survive a portal that exits or restarts mid-dialog without leaving the app hung.
    connect(&m_watcher, &QDBusServiceWatcher::serviceUnregistered, this, [this](const QString &) {
        if (!m_pendingPath.isEmpty()) {
            cleanupPending(false);
            emit failed(tr("The desktop file picker closed unexpectedly."));
        }
    });
}

PortalFilePicker::~PortalFilePicker() {
    cleanupPending(true);
}

void PortalFilePicker::pickDirectory(const QString &title) {
    QVariantMap options;
    options.insert(QStringLiteral("directory"), true);
    options.insert(QStringLiteral("modal"), true);
    startRequest(QStringLiteral("OpenFile"), title, options, Mode::Directory);
}

void PortalFilePicker::openFiles(const QString &title) {
    QVariantMap options;
    options.insert(QStringLiteral("multiple"), true);
    options.insert(QStringLiteral("modal"), true);
    startRequest(QStringLiteral("OpenFile"), title, options, Mode::Files);
}

void PortalFilePicker::saveFile(const QString &title, const QString &suggestedName) {
    QVariantMap options;
    options.insert(QStringLiteral("current_name"), suggestedName);
    options.insert(QStringLiteral("modal"), true);
    startRequest(QStringLiteral("SaveFile"), title, options, Mode::Save);
}

void PortalFilePicker::startRequest(const QString &method, const QString &title,
                                    const QVariantMap &options, Mode mode) {
    // Ignore overlapping picker requests while a portal dialog is already active.
    if (!m_pendingPath.isEmpty())
        return;

    QDBusConnection &bus = m_bus;
    if (!bus.isConnected()) {
        emit failed(tr("Desktop portal D-Bus session is unavailable."));
        return;
    }

    const QString token = QStringLiteral("chitra_%1_%2")
        .arg(QCoreApplication::applicationPid())
        .arg(++m_tokenCounter);
    QString sender = bus.baseService();
    sender.remove(0, 1);
    sender.replace(QLatin1Char('.'), QLatin1Char('_'));

    m_pendingPath = QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2").arg(sender, token);
    m_pendingMode = mode;

    QVariantMap opts = options;
    opts.insert(QStringLiteral("handle_token"), token);

    bus.connect(m_service,
                m_pendingPath,
                QString::fromLatin1(kRequestIface),
                QStringLiteral("Response"),
                this,
                SLOT(onPortalResponse(uint, QVariantMap)));

    QDBusMessage msg = QDBusMessage::createMethodCall(
        m_service,
        QString::fromLatin1(kPortalPath),
        QString::fromLatin1(kFileChooserIface),
        method);
    msg << parentWindowHandle() << title << opts;

    const QString expectedPath = m_pendingPath;
    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(msg), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, expectedPath](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        // Guard against an early Response signal having already completed & cleared m_pendingPath.
        if (m_pendingPath != expectedPath)
            return;

        QDBusPendingReply<QDBusObjectPath> reply = *w;
        if (reply.isError()) {
            const QDBusError error = reply.error();
            cleanupPending(false);
            emit failed(noFileChooser(error)
                            ? tr("No file chooser is available. Install xdg-desktop-portal and a backend for "
                                 "your desktop, such as xdg-desktop-portal-gtk or xdg-desktop-portal-kde, "
                                 "then try again.")
                            : tr("Could not open file chooser: %1").arg(error.message()));
            return;
        }
        const QString returnedPath = reply.value().path();
        if (!returnedPath.isEmpty() && returnedPath != m_pendingPath) {
            QDBusConnection &bus = m_bus;
            bus.disconnect(m_service, m_pendingPath,
                           QString::fromLatin1(kRequestIface), QStringLiteral("Response"),
                           this, SLOT(onPortalResponse(uint, QVariantMap)));
            m_pendingPath = returnedPath;
            bus.connect(m_service, m_pendingPath,
                        QString::fromLatin1(kRequestIface), QStringLiteral("Response"),
                        this, SLOT(onPortalResponse(uint, QVariantMap)));
        }
    });
}

void PortalFilePicker::onPortalResponse(uint response, const QVariantMap &results) {
    const Mode mode = m_pendingMode;
    cleanupPending(false);

    if (response != 0) {
        emit cancelled();
        return;
    }

    const QStringList uris = results.value(QStringLiteral("uris")).toStringList();
    if (uris.isEmpty()) {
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

    if (mode == Mode::Files)
        emit filesPicked(localPaths);
    else if (mode == Mode::Save)
        emit savePathPicked(localPaths.constFirst());
    else
        emit directoryPicked(localPaths.constFirst());
}

void PortalFilePicker::cleanupPending(bool closeRemote) {
    if (!m_pendingPath.isEmpty()) {
        QDBusConnection &bus = m_bus;
        bus.disconnect(
            m_service,
            m_pendingPath,
            QString::fromLatin1(kRequestIface),
            QStringLiteral("Response"),
            this,
            SLOT(onPortalResponse(uint, QVariantMap)));
        if (closeRemote && bus.isConnected()) {
            QDBusMessage closeMsg = QDBusMessage::createMethodCall(
                m_service,
                m_pendingPath,
                QString::fromLatin1(kRequestIface),
                QStringLiteral("Close"));
            bus.asyncCall(closeMsg);
        }
        m_pendingPath.clear();
    }
}

} // namespace chitra
