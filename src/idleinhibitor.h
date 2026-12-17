// Keeps the screen from blanking or locking while a slideshow runs (F1.18), through the
// xdg-desktop-portal Inhibit interface. Never waits for the portal, and does nothing
// without one.

#pragma once

#include <QDBusConnection>
#include <QDBusServiceWatcher>
#include <QObject>
#include <QPointer>
#include <QString>

class QDBusPendingCallWatcher;

namespace chitra {

class IdleInhibitor : public QObject {
    Q_OBJECT
public:
    // Asks the portal (service: org.freedesktop.portal.Desktop; tests pass a fake's) to hold
    // idle off for as long as this exists.
    IdleInhibitor(const QDBusConnection &bus, const QString &service, const QString &reason,
                  QObject *parent = nullptr);
    // Lets go, also of an inhibition the portal grants only after this is gone.
    ~IdleInhibitor() override;

    // The portal granted the inhibition and still holds it.
    bool active() const { return !m_handle.isEmpty(); }

signals:
    void activeChanged();

private:
    QDBusConnection m_bus;
    QString m_service;
    QDBusServiceWatcher m_watcher;
    QPointer<QDBusPendingCallWatcher> m_pending; // the Inhibit call, until the portal answers
    QString m_handle; // the granted inhibition's request object
};

} // namespace chitra
