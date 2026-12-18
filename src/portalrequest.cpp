#include "portalrequest.h"

#include <QCoreApplication>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>

#include "portalfilepicker.h"

namespace chitra {

namespace {
constexpr auto kPortalPath = "/org/freedesktop/portal/desktop";
constexpr auto kRequestIface = "org.freedesktop.portal.Request";
} // namespace

PortalRequest::PortalRequest(const QDBusConnection &bus, const QString &service, QObject *parent)
    : QObject(parent),
      m_bus(bus),
      m_service(service),
      m_watcher(service, bus, QDBusServiceWatcher::WatchForUnregistration, this) {
    // Survive a portal that exits or restarts mid-dialog without leaving the app hung.
    connect(&m_watcher, &QDBusServiceWatcher::serviceUnregistered, this, [this](const QString &) {
        if (!pending())
            return;
        forget();
        emit lost();
    });
}

PortalRequest::~PortalRequest() {
    if (!pending())
        return;
    const QString path = m_path;
    forget();
    if (m_bus.isConnected())
        m_bus.asyncCall(QDBusMessage::createMethodCall(m_service, path, QString::fromLatin1(kRequestIface),
                                                       QStringLiteral("Close")));
}

bool PortalRequest::isMissing(const QDBusError &error) {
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

void PortalRequest::start(const QString &interface, const QString &method, const QVariant &argument,
                          const QVariantMap &options) {
    if (pending())
        return;
    if (!m_bus.isConnected()) {
        emit failed(QDBusError(QDBusError::Disconnected, QStringLiteral("no session bus")));
        return;
    }

    static int tokenCounter = 0;
    const QString token = QStringLiteral("chitra_%1_%2").arg(QCoreApplication::applicationPid()).arg(++tokenCounter);
    QString sender = m_bus.baseService();
    sender.remove(0, 1);
    sender.replace(QLatin1Char('.'), QLatin1Char('_'));
    // Listening before the call: the answer can come before the call returns.
    listen(QStringLiteral("/org/freedesktop/portal/desktop/request/%1/%2").arg(sender, token));

    QVariantMap opts = options;
    opts.insert(QStringLiteral("handle_token"), token);
    QDBusMessage msg = QDBusMessage::createMethodCall(m_service, QString::fromLatin1(kPortalPath), interface, method);
    msg << focusedPortalParentWindow() << argument << opts;

    const QString expectedPath = m_path;
    auto *watcher = new QDBusPendingCallWatcher(m_bus.asyncCall(msg), this);
    connect(watcher, &QDBusPendingCallWatcher::finished, this, [this, expectedPath](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        if (m_path != expectedPath)
            return; // answered already
        const QDBusPendingReply<QDBusObjectPath> reply = *w;
        if (reply.isError()) {
            const QDBusError error = reply.error();
            forget();
            emit failed(error);
            return;
        }
        // Portals before 0.9 choose the request's path themselves.
        if (const QString path = reply.value().path(); !path.isEmpty() && path != m_path) {
            forget();
            listen(path);
        }
    });
}

void PortalRequest::onResponse(uint response, const QVariantMap &results) {
    forget();
    emit answered(response, results);
}

void PortalRequest::listen(const QString &path) {
    m_path = path;
    m_bus.connect(m_service, m_path, QString::fromLatin1(kRequestIface), QStringLiteral("Response"), this,
                  SLOT(onResponse(uint, QVariantMap)));
}

void PortalRequest::forget() {
    m_bus.disconnect(m_service, m_path, QString::fromLatin1(kRequestIface), QStringLiteral("Response"), this,
                     SLOT(onResponse(uint, QVariantMap)));
    m_path.clear();
}

} // namespace chitra
