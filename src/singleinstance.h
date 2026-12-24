// One Chitra per catalog: the first process owns a session-bus name, a later
// launch hands its arguments over and exits (F0.5).
//
// The service speaks the freedesktop.org Application interface (Activate / Open),
// so file managers and launchers can call it directly (the file-manager entry is #238),
// and one interface of its own for `chitra export` (#18), `chitra propose` (#436) and
// `chitra mcp` (#490).

#pragma once

#include <QDBusPendingCall>
#include <QObject>
#include <QStringList>
#include <QVariantMap>

#include <functional>

namespace chitra {

// What the app answers to a download request that can't arrive now, or no longer can.
// As a tier: the display image, for `chitra index` to read once. It makes way before what the user opened.
inline constexpr QLatin1StringView kIndexTier{"index"};
inline constexpr QLatin1StringView kOfflineAnswer{"Chitra is offline or signed out of iCloud"};
inline constexpr QLatin1StringView kWentOfflineAnswer{"Chitra went offline or signed out of iCloud"};

class SingleInstance : public QObject {
    Q_OBJECT
public:
    // Ends one download request: empty, or why it failed. Call it exactly once.
    using DownloadAnswer = std::function<void(const QString &)>;
    // Ends one link request with its outcome as JSON (see requestLink). Call it exactly once.
    using LinkAnswer = std::function<void(const QString &)>;
    // Ends one album proposal with its outcome as JSON (see AlbumProposal). Call it exactly once.
    using ProposalAnswer = std::function<void(const QString &)>;

    // The account's own catalog (~/.local/share/chitra of the login's home) gets the
    // plain name org.chitra.Chitra, so a file manager can activate Chitra by name
    // (#238). Any other data directory (a sandboxed XDG_DATA_HOME or HOME, a bench,
    // a test) gets a name scoped to it, so it never reaches the installed app, and
    // the installed app never loses its name.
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

    // Asks the running instance to download one photo into the cache, for `chitra export`
    // and `chitra index --fetch`.
    // The reply comes when that has ended: an empty string, or why it failed. Never starts
    // an instance.
    static QDBusPendingCall requestDownload(const QString &sourceId, const QString &assetId, const QString &tier);

    // Asks the running instance for iCloud's short-lived download link to the photo's original,
    // for the MCP server's `get`. The reply is JSON: "url", "size" and, when known, "expires"
    // (Unix seconds); or "error". Never starts an instance.
    static QDBusPendingCall requestLink(const QString &sourceId, const QString &assetId);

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
    // `caller` is the asking program's bus name; callerGone() follows when it leaves the bus.
    void downloadRequested(const QString &sourceId, const QString &assetId, const QString &tier,
                           const QString &caller, const chitra::SingleInstance::DownloadAnswer &answer);
    void callerGone(const QString &caller);
    void linkRequested(const QString &sourceId, const QString &assetId, const chitra::SingleInstance::LinkAnswer &answer);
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

// Platform data of the freedesktop Application interface carries the token under this key.
QString activationTokenFrom(const QVariantMap &platformData);

} // namespace chitra
