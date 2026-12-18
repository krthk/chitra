// One xdg-desktop-portal request at a time: the call, its answer (which comes later, once the
// user is done with the dialog), and a portal that is missing or goes away in between.

#pragma once

#include <QDBusConnection>
#include <QDBusError>
#include <QDBusServiceWatcher>
#include <QObject>
#include <QString>
#include <QVariantMap>

namespace chitra {

class PortalRequest : public QObject {
    Q_OBJECT
public:
    // service: org.freedesktop.portal.Desktop; tests pass a fake's.
    PortalRequest(const QDBusConnection &bus, const QString &service, QObject *parent = nullptr);
    // Closes a dialog that is still open.
    ~PortalRequest() override;

    // Calls interface.method(parent window, argument, options). Ignored while pending().
    void start(const QString &interface, const QString &method, const QVariant &argument, const QVariantMap &options);
    bool pending() const { return !m_path.isEmpty(); }

    // No portal on the bus, or one without this interface (no backend for the desktop has it).
    static bool isMissing(const QDBusError &error);

signals:
    void answered(uint response, const QVariantMap &results); // 0 done, 1 cancelled, 2 ended otherwise
    void failed(const QDBusError &error);                     // the call itself; Disconnected without a bus
    void lost();                                              // the portal went away with the dialog open

private slots:
    void onResponse(uint response, const QVariantMap &results);

private:
    void listen(const QString &path);
    void forget();

    QDBusConnection m_bus;
    QString m_service;
    QDBusServiceWatcher m_watcher;
    QString m_path; // the pending request's object
};

} // namespace chitra
