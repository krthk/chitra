#include "singleinstance.h"

#include <QCryptographicHash>
#include <QDBusAbstractAdaptor>
#include <QDBusConnection>
#include <QDBusMessage>
#include <QDir>
#include <QFileInfo>
#include <QUrl>
#include <QStandardPaths>

namespace chitra {

namespace {

constexpr auto kInterface = "org.freedesktop.Application";
constexpr int kForwardTimeoutMs = 3000;

QString objectPath() {
    return QLatin1Char('/') + SingleInstance::serviceName().replace(QLatin1Char('.'), QLatin1Char('/'));
}

} // namespace

// org.freedesktop.Application: https://specifications.freedesktop.org/desktop-entry-spec/latest/dbus.html
class ApplicationAdaptor : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.freedesktop.Application")
public:
    explicit ApplicationAdaptor(SingleInstance *parent) : QDBusAbstractAdaptor(parent), m_owner(parent) {}

public slots:
    void Activate(const QVariantMap &platformData) { m_owner->handleActivate(platformData); }
    void Open(const QStringList &uris, const QVariantMap &platformData) { m_owner->handleOpen(uris, platformData); }
    void ActivateAction(const QString &, const QVariantList &, const QVariantMap &platformData) {
        m_owner->handleActivate(platformData);
    }

private:
    SingleInstance *m_owner;
};

QString SingleInstance::serviceName() {
    const QString dataDir = QDir(QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation))
                                .filePath(QStringLiteral("chitra"));
    const QByteArray id = QCryptographicHash::hash(QDir::cleanPath(dataDir).toUtf8(), QCryptographicHash::Sha1)
                              .toHex().left(12);
    // Name elements may not start with a digit.
    return QStringLiteral("org.chitra.Chitra.i") + QString::fromLatin1(id);
}

QString activationTokenFrom(const QVariantMap &platformData) {
    return platformData.value(QStringLiteral("activation-token")).toString();
}

QStringList urisFromArguments(const QStringList &args, const QString &workingDir) {
    QStringList uris;
    for (const QString &arg : args) {
        if (arg.isEmpty() || arg.startsWith(QLatin1Char('-')))
            continue;
        const QUrl url(arg);
        if (url.isValid() && !url.scheme().isEmpty() && url.scheme().size() > 1) {
            uris << url.toString(QUrl::FullyEncoded);
            continue;
        }
        const QFileInfo info(QDir(workingDir), arg);
        if (info.exists())
            uris << QUrl::fromLocalFile(info.absoluteFilePath()).toString(QUrl::FullyEncoded);
    }
    return uris;
}

SingleInstance::~SingleInstance() {
    // Also frees the name for a successor in this process; exiting does the same.
    release();
}

void SingleInstance::release() {
    if (!m_claimed)
        return;
    m_claimed = false;
    QDBusConnection bus = QDBusConnection::sessionBus();
    bus.unregisterService(serviceName());
    bus.unregisterObject(objectPath());
}

bool SingleInstance::claim() {
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return true;
    new ApplicationAdaptor(this);
    // The object is exported before the name, so a launch that loses the race
    // never finds a name without a listener behind it.
    if (!bus.registerObject(objectPath(), this, QDBusConnection::ExportAdaptors))
        return true;
    m_claimed = bus.registerService(serviceName());
    return m_claimed;
}

bool SingleInstance::forward(const QStringList &uris, const QString &token) {
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return false;
    QVariantMap platformData;
    if (!token.isEmpty())
        platformData.insert(QStringLiteral("activation-token"), token);

    QDBusMessage msg = QDBusMessage::createMethodCall(serviceName(), objectPath(),
                                                      QString::fromLatin1(kInterface),
                                                      uris.isEmpty() ? QStringLiteral("Activate")
                                                                     : QStringLiteral("Open"));
    if (uris.isEmpty())
        msg << platformData;
    else
        msg << uris << platformData;
    return bus.call(msg, QDBus::Block, kForwardTimeoutMs).type() == QDBusMessage::ReplyMessage;
}

void SingleInstance::handleActivate(const QVariantMap &platformData) {
    emit activateRequested(activationTokenFrom(platformData));
}

void SingleInstance::handleOpen(const QStringList &uris, const QVariantMap &platformData) {
    const QString token = activationTokenFrom(platformData);
    emit openRequested(uris, token);
    emit activateRequested(token);
}

} // namespace chitra

#include "singleinstance.moc"
