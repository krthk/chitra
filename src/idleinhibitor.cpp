#include "idleinhibitor.h"

#include <QCoreApplication>
#include <QDBusMessage>
#include <QDBusObjectPath>
#include <QDBusPendingCallWatcher>
#include <QDBusPendingReply>
#include <QVariantMap>

#include "portalfilepicker.h"

namespace chitra {

namespace {

constexpr auto kPortalPath = "/org/freedesktop/portal/desktop";
constexpr auto kInhibitIface = "org.freedesktop.portal.Inhibit";
constexpr auto kRequestIface = "org.freedesktop.portal.Request";
constexpr uint kInhibitIdle = 8;

// The portal drops an inhibition when its request object is closed.
void sendClose(QDBusConnection bus, const QString &service, const QString &handle) {
    if (handle.isEmpty() || !bus.isConnected())
        return;
    bus.send(QDBusMessage::createMethodCall(service, handle, QString::fromLatin1(kRequestIface),
                                            QStringLiteral("Close")));
}

} // namespace

IdleInhibitor::IdleInhibitor(const QDBusConnection &bus, const QString &service, const QString &reason,
                             QObject *parent)
    : QObject(parent),
      m_bus(bus),
      m_service(service),
      m_watcher(service, bus, QDBusServiceWatcher::WatchForUnregistration, this) {
    // A portal that exits takes its inhibitions with it: there is nothing left to close.
    connect(&m_watcher, &QDBusServiceWatcher::serviceUnregistered, this, [this](const QString &) {
        if (m_handle.isEmpty())
            return;
        m_handle.clear();
        emit activeChanged();
    });
    if (!m_bus.isConnected())
        return;

    static int tokenCounter = 0;
    const QString token = QStringLiteral("chitra_inhibit_%1_%2")
        .arg(QCoreApplication::applicationPid())
        .arg(++tokenCounter);
    QDBusMessage msg = QDBusMessage::createMethodCall(m_service, QString::fromLatin1(kPortalPath),
                                                      QString::fromLatin1(kInhibitIface), QStringLiteral("Inhibit"));
    msg << focusedPortalParentWindow() << kInhibitIdle
        << QVariantMap{{QStringLiteral("handle_token"), token}, {QStringLiteral("reason"), reason}};

    m_pending = new QDBusPendingCallWatcher(m_bus.asyncCall(msg), this);
    connect(m_pending, &QDBusPendingCallWatcher::finished, this, [this](QDBusPendingCallWatcher *w) {
        w->deleteLater();
        const QDBusPendingReply<QDBusObjectPath> reply = *w;
        // No portal, or none that inhibits on this desktop: the slideshow runs anyway.
        if (reply.isError())
            return;
        m_handle = reply.value().path();
        emit activeChanged();
    });
}

IdleInhibitor::~IdleInhibitor() {
    if (m_pending) {
        // The portal hasn't answered yet: close what it grants as soon as it does.
        QDBusPendingCallWatcher *pending = m_pending;
        pending->disconnect(this);
        pending->setParent(nullptr);
        connect(pending, &QDBusPendingCallWatcher::finished, pending,
                [bus = m_bus, service = m_service](QDBusPendingCallWatcher *w) {
                    const QDBusPendingReply<QDBusObjectPath> reply = *w;
                    if (!reply.isError())
                        sendClose(bus, service, reply.value().path());
                    w->deleteLater();
                });
    }
    sendClose(m_bus, m_service, m_handle);
}

} // namespace chitra
