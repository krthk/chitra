// One Chitra per catalog: the first process owns a session-bus name, a later
// launch hands its arguments over and exits (F0.5).
//
// The service speaks the freedesktop.org Application interface (Activate / Open),
// so file managers and launchers can call it directly (the file-manager entry is #238),
// and one interface of its own for `chitra propose` (#436).

#pragma once

#include <QDBusPendingCall>
#include <QObject>
#include <QStringList>
#include <QVariantMap>

#include <functional>
#include <optional>

namespace chitra {

class SingleInstance : public QObject {
    Q_OBJECT
public:
    // Ends one album proposal with its outcome as JSON (see AlbumProposal). Call it exactly once.
    using ProposalAnswer = std::function<void(const QString &)>;

    // org.chitra.Chitra for the account's own catalog, so a file manager can activate Chitra by name (#238). Any other data
    // directory (a sandbox, a bench, a test) gets a name of its own, so it never reaches the installed app or takes its name.
    static QString serviceName();

    ~SingleInstance() override;

    // Becomes the running instance. False when another process already holds the
    // name. With no session bus at all it succeeds without registering, so the app
    // still starts (and forward() then has nobody to talk to).
    bool claim();

    // Hands `uris` (empty: just bring the window forward) and the activation token
    // to the running instance, and returns true once it has accepted them.
    // `token` is typically XDG_ACTIVATION_TOKEN. Blocking: call before the window exists.
    static bool forward(const QStringList &uris, const QString &token);

    // Whether an instance for this catalog holds the name. Never starts one.
    static bool isRunning();

    // Asks the running instance to propose an album to the user, for `chitra propose album`.
    // The reply comes when the user has answered and iCloud has too: the outcome as JSON.
    // Never starts an instance.
    static QDBusPendingCall requestAlbum(const QString &title, const QStringList &assetIds, const QString &token);

    // Called by the bus adaptors.
    void handleActivate(const QVariantMap &platformData);
    void handleOpen(const QStringList &uris, const QVariantMap &platformData);

private:
    bool m_claimed = false;

signals:
    // The user launched Chitra again: bring the window forward.
    void activateRequested(const QString &activationToken);
    // The user launched Chitra again with files or URLs.
    void openRequested(const QStringList &uris, const QString &activationToken);
    void albumProposed(const QString &title, const QStringList &assetIds, const QString &activationToken,
                       const chitra::SingleInstance::ProposalAnswer &answer);
};

// The positional arguments of a launch as URIs: existing paths become file:// URLs
// (absolute, so they mean the same in the running instance), URLs pass through,
// flags and anything else are dropped.
QStringList urisFromArguments(const QStringList &args, const QString &workingDir);

// "chitra:show/<source|id>": the argument and Open() URI that asks the app to show a photo.
QString showUri(const QString &compositeKey);
// The key in such a URI; empty for any other.
QString showUriKey(const QString &uri);

// What asks the app to add files to iCloud: "chitra:import/<album id>" (none: the library), then a file:// URI for each.
QStringList importUris(const QStringList &paths, const QString &albumId);
// The album id in the first of such URIs, maybe empty; nullopt for any other.
std::optional<QString> importUriAlbum(const QString &uri);

// Platform data of the freedesktop Application interface carries the token under this key.
QString activationTokenFrom(const QVariantMap &platformData);

} // namespace chitra
