#include "portalfilepicker.h"

#include <QCoreApplication>
#include <QDBusConnection>
#include <QDBusInterface>
#include <QDBusMessage>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QUrl>

namespace chitra {

namespace {

constexpr auto kPortalService = "org.freedesktop.portal.Desktop";
constexpr auto kPortalPath = "/org/freedesktop/portal/desktop";
constexpr auto kFileChooserIface = "org.freedesktop.portal.FileChooser";
constexpr auto kRequestIface = "org.freedesktop.portal.Request";

} // namespace

PortalFilePicker::PortalFilePicker(QObject *parent)
    : FilePicker(parent),
      m_watcher(QString::fromLatin1(kPortalService),
                QDBusConnection::sessionBus(),
                QDBusServiceWatcher::WatchForUnregistration,
                this) {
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

    QDBusConnection bus = QDBusConnection::sessionBus();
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

    bus.connect(QString::fromLatin1(kPortalService),
                m_pendingPath,
                QString::fromLatin1(kRequestIface),
                QStringLiteral("Response"),
                this,
                SLOT(onPortalResponse(uint, QVariantMap)));

    QDBusMessage msg = QDBusMessage::createMethodCall(
        QString::fromLatin1(kPortalService),
        QString::fromLatin1(kPortalPath),
        QString::fromLatin1(kFileChooserIface),
        method);
    msg << QString() << title << opts;

    const QString expectedPath = m_pendingPath;
    auto *watcher = new QDBusPendingCallWatcher(bus.asyncCall(msg), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, expectedPath](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        // Guard against an early Response signal having already completed & cleared m_pendingPath.
        if (m_pendingPath != expectedPath)
            return;

        QDBusPendingReply<QDBusObjectPath> reply = *w;
        if (reply.isError()) {
            const QString err = reply.error().message();
            cleanupPending(false);
            emit failed(tr("Could not open file chooser: %1").arg(err));
            return;
        }
        const QString returnedPath = reply.value().path();
        if (!returnedPath.isEmpty() && returnedPath != m_pendingPath) {
            QDBusConnection bus = QDBusConnection::sessionBus();
            bus.disconnect(QString::fromLatin1(kPortalService), m_pendingPath,
                           QString::fromLatin1(kRequestIface), QStringLiteral("Response"),
                           this, SLOT(onPortalResponse(uint, QVariantMap)));
            m_pendingPath = returnedPath;
            bus.connect(QString::fromLatin1(kPortalService), m_pendingPath,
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
        QDBusConnection bus = QDBusConnection::sessionBus();
        bus.disconnect(
            QString::fromLatin1(kPortalService),
            m_pendingPath,
            QString::fromLatin1(kRequestIface),
            QStringLiteral("Response"),
            this,
            SLOT(onPortalResponse(uint, QVariantMap)));
        if (closeRemote && bus.isConnected()) {
            QDBusMessage closeMsg = QDBusMessage::createMethodCall(
                QString::fromLatin1(kPortalService),
                m_pendingPath,
                QString::fromLatin1(kRequestIface),
                QStringLiteral("Close"));
            bus.asyncCall(closeMsg);
        }
        m_pendingPath.clear();
    }
}

} // namespace chitra
