#include "singleinstance.h"

#include <QCryptographicHash>
#include <QDBusAbstractAdaptor>
#include <QDBusConnection>
#include <QDBusConnectionInterface>
#include <QDBusMessage>
#include <QDBusServiceWatcher>
#include <QDir>
#include <QFileInfo>
#include <QUrl>
#include <QStandardPaths>

#include <pwd.h>
#include <unistd.h>

#include <limits>

namespace chitra {

namespace {

constexpr auto kInterface = "org.freedesktop.Application";
constexpr auto kLibraryInterface = "org.chitra.Library";
constexpr auto kShowPrefix = "chitra:show/";
constexpr int kForwardTimeoutMs = 3000;
constexpr int kLinkTimeoutMs = 60000; // one lookup in iCloud, behind those already asked for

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

// What the freedesktop interface has no call for: `chitra export` waiting for a download,
// `chitra mcp` for a link, and `chitra propose` for the user.
class LibraryAdaptor : public QDBusAbstractAdaptor {
    Q_OBJECT
    Q_CLASSINFO("D-Bus Interface", "org.chitra.Library")
public:
    explicit LibraryAdaptor(SingleInstance *parent) : QDBusAbstractAdaptor(parent), m_owner(parent) {
        m_callers.setConnection(QDBusConnection::sessionBus());
        m_callers.setWatchMode(QDBusServiceWatcher::WatchForUnregistration);
        connect(&m_callers, &QDBusServiceWatcher::serviceUnregistered, this, [this](const QString &caller) {
            m_callers.removeWatchedService(caller);
            emit m_owner->callerGone(caller);
        });
    }

public slots:
    QString Download(const QString &source, const QString &id, const QString &tier, const QDBusMessage &message) {
        message.setDelayedReply(true);
        if (!m_callers.watchedServices().contains(message.service()))
            m_callers.addWatchedService(message.service());
        emit m_owner->downloadRequested(source, id, tier, message.service(), [message](const QString &error) {
            QDBusConnection::sessionBus().send(message.createReply(error));
        });
        return {}; // not sent: the reply is the one above
    }

    QString Link(const QString &source, const QString &id, const QDBusMessage &message) {
        message.setDelayedReply(true);
        emit m_owner->linkRequested(source, id, [message](const QString &link) {
            QDBusConnection::sessionBus().send(message.createReply(link));
        });
        return {};
    }

    QString ProposeAlbum(const QString &title, const QStringList &ids, const QVariantMap &platformData,
                         const QDBusMessage &message) {
        message.setDelayedReply(true);
        emit m_owner->albumProposed(title, ids, activationTokenFrom(platformData), [message](const QString &outcome) {
            QDBusConnection::sessionBus().send(message.createReply(outcome));
        });
        return {};
    }

private:
    SingleInstance *m_owner;
    QDBusServiceWatcher m_callers;
};

QString SingleInstance::serviceName() {
    const QString dataDir = QDir::cleanPath(
        QDir(QStandardPaths::writableLocation(QStandardPaths::GenericDataLocation)).filePath(QStringLiteral("chitra")));
    // The login's home from the password database, not $HOME: QA runs point HOME at a
    // private directory, and those must not take the installed app's name.
    const passwd *account = getpwuid(getuid());
    if (account && account->pw_dir
        && dataDir == QDir::cleanPath(QString::fromLocal8Bit(account->pw_dir) + QStringLiteral("/.local/share/chitra")))
        return QStringLiteral("org.chitra.Chitra");
    const QByteArray id = QCryptographicHash::hash(dataDir.toUtf8(), QCryptographicHash::Sha1).toHex().left(12);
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

QString showUri(const QString &compositeKey) {
    return QLatin1String(kShowPrefix) + QString::fromLatin1(QUrl::toPercentEncoding(compositeKey));
}

QString showUriKey(const QString &uri) {
    const QLatin1String prefix(kShowPrefix);
    return uri.startsWith(prefix) ? QUrl::fromPercentEncoding(uri.mid(prefix.size()).toUtf8()) : QString();
}

SingleInstance::~SingleInstance() {
    // Also frees the name for a successor in this process; exiting does the same.
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (m_claimed) {
        bus.unregisterService(serviceName());
        bus.unregisterObject(objectPath());
    }
}

bool SingleInstance::claim() {
    QDBusConnection bus = QDBusConnection::sessionBus();
    if (!bus.isConnected())
        return true;
    new ApplicationAdaptor(this);
    new LibraryAdaptor(this);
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

bool SingleInstance::isRunning() {
    const QDBusConnection bus = QDBusConnection::sessionBus();
    return bus.isConnected() && bus.interface()->isServiceRegistered(serviceName());
}

QDBusPendingCall SingleInstance::requestDownload(const QString &sourceId, const QString &assetId,
                                                 const QString &tier) {
    QDBusMessage msg = QDBusMessage::createMethodCall(serviceName(), objectPath(),
                                                      QString::fromLatin1(kLibraryInterface),
                                                      QStringLiteral("Download"));
    msg.setAutoStartService(false);
    msg << sourceId << assetId << tier;
    // A big video takes minutes: the caller decides how long to wait.
    return QDBusConnection::sessionBus().asyncCall(msg, std::numeric_limits<int>::max());
}

QDBusPendingCall SingleInstance::requestLink(const QString &sourceId, const QString &assetId) {
    QDBusMessage msg = QDBusMessage::createMethodCall(serviceName(), objectPath(),
                                                      QString::fromLatin1(kLibraryInterface),
                                                      QStringLiteral("Link"));
    msg.setAutoStartService(false);
    msg << sourceId << assetId;
    return QDBusConnection::sessionBus().asyncCall(msg, kLinkTimeoutMs);
}

QDBusPendingCall SingleInstance::requestAlbum(const QString &title, const QStringList &assetIds,
                                              const QString &token) {
    QVariantMap platformData;
    if (!token.isEmpty())
        platformData.insert(QStringLiteral("activation-token"), token);
    QDBusMessage msg = QDBusMessage::createMethodCall(serviceName(), objectPath(),
                                                      QString::fromLatin1(kLibraryInterface),
                                                      QStringLiteral("ProposeAlbum"));
    msg.setAutoStartService(false);
    msg << title << assetIds << platformData;
    // The user answers when they like.
    return QDBusConnection::sessionBus().asyncCall(msg, std::numeric_limits<int>::max());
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
