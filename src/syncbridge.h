// Chitra's iCloud Photos source: a client of the library's chitra-sync server, over its socket
// (docs/sync-protocol.md). Starts that server, through `chitra-sync start`, when none listens.

#pragma once

#include <QByteArray>
#include <QHash>
#include <QJsonArray>
#include <QJsonObject>
#include <QMap>
#include <QObject>
#include <QProcess>
#include <QSet>
#include <QString>
#include <QStringList>
#include <QTimer>

#include <memory>

#include "processfd.h"
#include "types.h"

class QSocketNotifier;

namespace chitra {

// Sync Protocol version this UI speaks (docs/sync-protocol.md).
inline constexpr int kSyncProtocolVersion = 33;
// Photos one setFavorite(), deleteAssets(), removeFromAlbum() or removeFromSharedAlbum() takes (the sidecar
// refuses more).
inline constexpr int kMaxAssetWrite = 500;

// The iCloud writes the sidecar says the UI may offer right now (`capabilities` event).
// Everything is off until a v2 sidecar says otherwise, and again whenever it stops.
struct SyncCapabilities {
    bool favorite = false;
    bool hide = false;
    bool remove = false; // canDelete
    bool upload = false;
    bool albums = false;
    bool sharedAlbums = false;

    bool operator==(const SyncCapabilities &o) const {
        return favorite == o.favorite && hide == o.hide && remove == o.remove
            && upload == o.upload && albums == o.albums && sharedAlbums == o.sharedAlbums;
    }
    bool operator!=(const SyncCapabilities &o) const { return !(*this == o); }
};

class CacheManager;
class CatalogDb;

class ICloudSource : public QObject {
    Q_OBJECT
public:
    ICloudSource(CatalogDb *db, CacheManager *cache,
                 const QString &sessionDir, const QString &syncExecutable,
                 bool icloudWrites = false, QObject *parent = nullptr);
    ~ICloudSource() override;

    QString sourceId() const { return QStringLiteral("icloud"); }

    // Connected, or still connecting: commands sent before the server welcomes this client wait
    // for that, and a failed start ends every request through workStopped.
    bool isRunning() const { return m_link != Link::Off; }
    QString authState() const { return m_authState; }
    QString authHint() const { return m_authHint; }
    // The connection ended without this app asking, and nothing has started another since.
    bool endedUnexpectedly() const { return m_endedUnexpectedly; }
    QString appleId() const { return m_appleId; }
    SyncCapabilities capabilities() const { return m_capabilities; }
    // Signed in, and the sidecar hasn't said that opening the libraries failed (canAlbums waits
    // for them). False once it failed, although a later sync may still open them.
    bool librariesOpening() const { return m_librariesOpening; }
    // The sidecar's hello said it posts uploaded files to a Shared Album (v30): an older one would
    // upload them and post nothing.
    bool uploadPosts() const { return m_uploadPosts; }

    // Translates structured sidecar auth hint / error codes, falling back to the raw text.
    static QString localizedAuthHint(const QString &hintCode, const QString &fallback);
    static QString localizedError(const QString &reason, const QString &fallback);
    QString retranslateAuthHint();
    QString retranslateLastError() const;

    // Before start(): chitra-sync only resumes the saved session, downloads (#500) and syncs when asked to
    // (#621). It never signs in or writes to iCloud.
    void setDownloadsOnly();
    // Before start(): only a server that runs is joined. Where none listens, it ends as one that ended (#759).
    void setStartsNoServer() { m_startsNoServer = true; }
    // For the commands, once signed in: one sync, unless the last one ended less than unlessWithinSec ago.
    // syncEnded answers. Without the app, the passes after it go on if setWorkAfterClose(true) (#707).
    void requestSync(int unlessWithinSec);
    void start(bool autoResume = true);
    void stop();

    void resumeAuth(const QString &appleId = QString());
    void signIn(const QString &appleId, const QString &password);
    void submit2FA(const QString &code);
    // removeLibrary: also delete the library from this computer (never from iCloud). Works signed
    // out too, for a library kept earlier.
    void signOut(bool removeLibrary = false);
    // Answers `account_mismatch`: replace the other account's library with the new one's.
    void clearLibrary();
    // Follow the deletions the mass-delete guard holds (v10); the sidecar refuses and asks again
    // if it holds another set than `revision` by now.
    void applyDeletions(int revision);

    void refresh(bool fromFocus = false);
    // Pause Sync: while paused, refresh() never starts a catalog sync, and pausing stops a
    // running one at its next checkpoint. Downloads (thumbnails, viewer) keep working.
    // Paused, refresh() only asks for the libraries while canAlbums waits for them (#269).
    void setSyncPaused(bool paused);
    // Whether a running sync and uploads go on once this app has closed (icloud.work_after_close).
    void setWorkAfterClose(bool on);
    // diagnostics.record: hello asks the server to record what it does too. Before start().
    void setRecord(bool on) { m_record = on; }
    bool syncPaused() const { return m_syncPaused; }
    void requestAsset(const QString &assetId, CacheTier tier, bool highPriority);
    void requestAssets(const QStringList &assetIds, CacheTier tier, bool highPriority);
    // For the commands: behind everything the window waits for, and never dropped. makeWay: the
    // image index reads a display image once, so a full cache drops it before what the user opened.
    void requestForExport(const QString &assetId, CacheTier tier, bool makeWay);
    void cancelAssetRequests(const QStringList &assetIds, CacheTier tier);
    bool requestVideoStream(const QString &assetId);
    void cancelVideoStream();
    // Has iCloud's own download link for the original looked up (v15). Returns the request id
    // its assetLink answer carries, or 0 when nothing was sent.
    int requestLink(const QString &assetId);
    // One of the two at a time; false when nothing was sent. favoriteFinished or deleteFinished answers.
    bool setFavorite(const QStringList &assetIds, bool favorite);
    bool deleteAssets(const QStringList &assetIds);
    // Uploads (v8, docs/sync-protocol.md#uploads-v8). upload() returns the request id that
    // its uploadQueued answer carries, or 0 when nothing was sent.
    // albumId: a user album to add the files to (needs canAlbums), else the Library. With post, a
    // Shared Album to post each photo to once iCloud holds it (v30, needs canSharedAlbums and uploadPosts).
    int upload(const QJsonArray &files, bool hold, const QString &albumId = {}, bool post = false);
    // Creates a user album at the top of the Personal library (needs canAlbums). Returns the
    // request id its albumCreated answer carries, or 0 when nothing was sent.
    int createAlbum(const QString &title);
    // Adds photos already in iCloud to a user album (v13, needs canAlbums). Returns the request
    // id its albumAdded answer carries, or 0 when nothing was sent.
    int addToAlbum(const QString &albumId, const QStringList &assetIds);
    // Deletes a user album, not its photos (v24, needs canAlbums). Returns the request id its
    // albumDeleted answer carries, or 0 when nothing was sent.
    int deleteAlbum(const QString &albumId);
    // Renames a user album (v33, needs canAlbums), unless iCloud no longer has it under oldTitle. Returns
    // the request id its albumRenamed answer carries, or 0 when nothing was sent.
    int renameAlbum(const QString &albumId, const QString &title, const QString &oldTitle);
    // Posts them to a Shared Album (v26, needs canSharedAlbums), where other people see them. Returns
    // the request id that sharedAlbumProgress and its albumAdded answer carry, or 0 when nothing was sent.
    int postToSharedAlbum(const QString &albumId, const QStringList &assetIds);
    // Has that request stop before its next post. Its albumAdded still comes.
    void cancelSharedAlbumPost(int requestId);
    // Takes photos out of a user album (v29, needs canAlbums); they stay in the library. Returns the
    // request id its albumRemoved answer carries, or 0 when nothing was sent.
    int removeFromAlbum(const QString &albumId, const QStringList &assetIds);
    // The same for posts of a Shared Album (v29, needs canSharedAlbums): they go for everyone in it.
    int removeFromSharedAlbum(const QString &albumId, const QStringList &assetIds);
    // Forgets the Shared Library photos waiting to be added to albums (v27); albumWaiting answers.
    void cancelWaitingAlbumAdds();
    void releaseUploads(const QList<qint64> &uploadIds);
    void retryUploads(const QList<qint64> &uploadIds);
    void discardUploads(const QList<qint64> &uploadIds);

signals:
    // rowsDeleted: the batch removed rows, so new ones may reuse their rowids.
    void catalogChanged(bool rowsDeleted, bool editFound = false); // editFound: by a download, so no sync ends after it
    void assetReady(const QString &sourceId, const QString &assetId, chitra::CacheTier tier, const QString &localPath);
    void assetProgress(const QString &sourceId, const QString &assetId, chitra::CacheTier tier, qint64 receivedBytes, qint64 totalBytes);
    void assetFailed(const QString &sourceId, const QString &assetId, chitra::CacheTier tier, const QString &reason);
    void syncProgress(const QString &sourceId, int synced, int total, const QString &phase);
    // What goes on after a sync's idle; "" when nothing does.
    void backgroundProgress(const QString &phase, int done, int total);
    void authRequired(const QString &state, const QString &hint);
    void errorOccurred(const QString &message);
    void commandFailed(int requestId, const QString &message); // one of this process's own, which gets no other answer; before errorOccurred
    void assetRequestsCancelled(const QStringList &assetIds, CacheTier tier);
    void debugLogLine(const QString &line);
    // Nothing requested so far will arrive: the sidecar stopped or the user signed out.
    void workStopped();
    void libraryCleared();
    void libraryRemovalProgress(int percent);
    // The mass-delete guard holds this many deletions; revision names exactly that set;
    // notify: ask the user (again).
    void deletionsHeld(int count, int revision, bool notify);
    void albumsChanged();
    void capabilitiesChanged();
    // done: the photos iCloud confirmed, of those asked for. The rest are unchanged, or not known to be.
    void favoriteFinished(const QStringList &done);
    void deleteFinished(const QStringList &done);
    // Empty URL requests the existing complete-download fallback.
    void uploadQueued(int requestId, bool ok, const QString &code, const QList<qint64> &uploadIds);
    void albumCreated(int requestId, bool ok, const QString &albumId, const QString &code);
    // Every photo asked for is in one of the three: added, waiting (Shared Library photos that a
    // later sync adds, v27), or failed (asset id -> code). None has any when the sidecar turned the
    // whole command down (code) and sent nothing. Answers addToAlbum and postToSharedAlbum.
    void albumAdded(int requestId, const QStringList &added, const QStringList &waiting,
                    const QMap<QString, QString> &failed, const QString &code);
    // How many photos wait to be added to albums, and to which albums (v27).
    void albumWaiting(int count, const QStringList &albumIds);
    // code when not ok: not_confirmed if iCloud may have deleted it all the same.
    void albumDeleted(int requestId, const QString &albumId, bool ok, const QString &code);
    // code when not ok: not_confirmed if iCloud may have renamed it all the same; renamed_elsewhere if it
    // has another name since, which title then is.
    void albumRenamed(int requestId, bool ok, const QString &code, const QString &title);
    // removed: out of the album, in the catalog too. failed: asset id -> code. Neither has any when the
    // sidecar turned the whole command down (code) and sent nothing. Answers removeFromAlbum and
    // removeFromSharedAlbum.
    void albumRemoved(int requestId, const QStringList &removed, const QMap<QString, QString> &failed,
                      const QString &code);
    void sharedAlbumProgress(int requestId, int done, int total);
    // The same for the photos uploaded to be posted to a Shared Album (v30, #670), which no request
    // of this process asked for: how far a batch is, and how it ended (as albumAdded, with the file
    // names of the failed photos that the catalog has, and the photos that wait to be posted later).
    // last: the album's last answer in the sidecar's pass.
    void uploadPostProgress(const QString &albumId, int done, int total);
    void uploadPostFinished(const QString &albumId, const QStringList &added, const QStringList &waiting,
                            const QMap<QString, QString> &failed, const QMap<QString, QString> &names,
                            const QString &code, bool last);
    void uploadStateChanged(qint64 uploadId, const QString &state, const QString &code, const QString &path);
    // The upload's placeholder became this iCloud photo (a new one, or the one iCloud already had).
    void uploadReplaced(qint64 uploadId, const QString &assetId);
    void videoStreamReady(const QString &sourceId, const QString &assetId, const QString &url);
    // link: "url", "size" and, when known, "expires" (Unix seconds); or "error". Don't log or keep it.
    void assetLink(int requestId, const QJsonObject &link);
    // How the last sync ended: the library is up to date, or something in it couldn't be read.
    void syncOutcome(bool ok);
    // "reason": empty when the photos' changes were read; docs/sync-protocol.md, "A guest's sync".
    void syncEnded(const QJsonObject &answer);

private:
    enum class Link {
        Off,
        Greeting, // connected, until the server's welcome
        Starting, // `chitra-sync start` runs, because nobody welcomed this client
        Open,
    };
    void connectToServer();
    void startServer();
    void onReadable();
    void writeUnsent();
    void onStarterFinished(int exitCode, QProcess::ExitStatus exitStatus);
    void onStarterError(QProcess::ProcessError error);
    void starterOutput(bool stdErr);
    // The connection ended, as `chitra-sync serve` once exited with status.
    void ended(int status);
    void closeLink();
    void sendCommand(const QString &cmd, const QJsonObject &extra = {});
    int ask(const QString &cmd, const QJsonObject &args); // the same; returns the id its answer carries
    // Thumbnails are asked for and given up one by one as tiles scroll past, so those of a frame go out together,
    // each as it was last wanted. Any other command sends them first: the server hears everything in order.
    enum class ThumbWish { Cancelled, Normal, High };
    void wishForThumbs(const QStringList &assetIds, ThumbWish wish);
    void sendThumbWishes();
    void sendResume();
    void setAuthState(const QString &state); // without a hint
    bool canWrite(bool capability) const;
    void sendUploadIds(const QString &cmd, const QList<qint64> &uploadIds);
    void handleMessage(const QJsonObject &obj);
    int sendAlbumRemoval(bool shared, const QString &albumId, const QStringList &assetIds);
    void setCapabilities(const SyncCapabilities &caps);
    bool startAssetWrite(bool deletion, const QStringList &assetIds, QJsonObject args = {});
    void finishAssetWrite(const QStringList &done = {});

    CatalogDb *m_db = nullptr;
    CacheManager *m_cache = nullptr;
    QString m_sessionDir;
    QString m_syncExecutable;
    Link m_link = Link::Off;
    int m_rounds = 0; // of connecting, and starting a server when that found none
    quint64 m_linkGeneration = 0; // one more whenever a connection ends
    Fd m_socket;
    std::unique_ptr<QSocketNotifier> m_reader;
    std::unique_ptr<QSocketNotifier> m_writer;
    QByteArray m_unsent; // every command, until the welcome
    QStringList m_wishedThumbs; // in the order asked
    QHash<QString, ThumbWish> m_thumbWishes;
    QTimer m_thumbWishTimer;
    QByteArray m_received;
    QProcess m_starter;
    QByteArray m_starterOut[2]; // stdout, stderr
    int m_nextId = 1;
    int m_assetWrite = 0; // the request id of the setFavorite or deleteAssets under way
    bool m_assetWriteDeletes = false;
    QStringList m_assetWriteIds;
    QTimer m_assetWriteTimer;
    int m_videoStreamRequest = 0;
    bool m_videoStreaming = false;
    bool m_assetLinks = false;
    bool m_uploadPosts = false;
    bool m_stopping = false;
    bool m_schemaErrorReported = false;
    bool m_alreadyOpen = false; // the server turned this app away: another one is connected
    bool m_endedUnexpectedly = false;
    QString m_authState = QStringLiteral("offline");
    QString m_authHint;
    QString m_authHintCode;
    QString m_authHintFallback;
    QString m_lastErrorReason;
    QString m_lastErrorFallback;
    QString m_appleId;
    bool m_icloudWrites = false;
    bool m_syncPaused = false;
    bool m_workAfterClose = false;
    bool m_record = false;
    bool m_downloadsOnly = false;
    bool m_startsNoServer = false;
    SyncCapabilities m_capabilities;
    bool m_librariesOpening = false;
};

} // namespace chitra
