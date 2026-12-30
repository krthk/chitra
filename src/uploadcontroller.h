// Adding photos to iCloud (F3.7, Q29): the UI half of the sidecar's upload queue. Each batch (drop, Import, paste) is
// read off the GUI thread and handed to the sidecar, which shows every file as a placeholder at once. Ordinary batches
// wait out a 5-second Undo window; folders, big batches, new albums and Shared Albums ask first. Files for a Shared Album
// upload to the library, and the sidecar then posts them (#670, Q74). See docs/sync-protocol.md#uploads-v8.

#pragma once

#include <QDateTime>
#include <QList>
#include <QMap>
#include <QObject>
#include <QStringList>
#include <QTimer>
#include <QUrl>
#include <QVariant>
#include <QVector>

#include <functional>

class QThreadPool;

namespace chitra {

class ICloudSource;

namespace uploads {

inline constexpr int kUndoMs = 5000;
inline constexpr int kConfirmOver = 50; // more files than this ask first (Q29)
// Stands for "an album to create" where an album id goes; never an iCloud record name.
inline const QString kNewAlbum = QStringLiteral("\x01new-album");

struct File {
    QString path;
    qint64 captureMs = 0;
    int tzOffsetSec = 0;
    int width = 0;
    int height = 0;
};

struct Scan {
    QVector<File> files;
    QStringList skipped; // names of files that aren't photos or videos
    QString folderName;  // set when a folder was added: it asks first
};

// Whether the sidecar takes this file, by extension (sync/src/chitra_sync/uploads.py).
bool isUploadable(const QString &path);
// The capture time and size the placeholder shows: EXIF DateTimeOriginal (JPEG) or else the
// file's modification time. Reads the file: worker threads only.
File describe(const QString &path);
// Files and folders (subfolders included, hidden entries skipped) to what will be uploaded,
// in name order. Reads the disk: worker threads only.
Scan scan(const QStringList &paths);

} // namespace uploads

class UploadController : public QObject {
    Q_OBJECT
    Q_PROPERTY(int pendingCount READ pendingCount NOTIFY changed)
    Q_PROPERTY(int failedCount READ failedCount NOTIFY changed)
    // Images pasted into Chitra among them, or still being saved: it may hold the only copy.
    Q_PROPERTY(int pastedCount READ pastedCount NOTIFY changed)
    Q_PROPERTY(bool uploading READ uploading NOTIFY changed)
    Q_PROPERTY(QString statusText READ statusText NOTIFY changed)
    Q_PROPERTY(QVariantList failed READ failed NOTIFY changed)
    // Placeholder asset id ("u<upload_id>") -> "waiting", "paused" (nothing can upload now),
    // "uploading" or "failed", for tile badges.
    Q_PROPERTY(QVariantMap tileStates READ tileStates NOTIFY changed)
    Q_PROPERTY(QString undoText READ undoText NOTIFY undoChanged)
    Q_PROPERTY(QString confirmText READ confirmText NOTIFY confirmChanged)
    // Set when the question creates an album: the name to suggest in its name field.
    Q_PROPERTY(QString confirmAlbumName READ confirmAlbumName NOTIFY confirmChanged)
    // The question is about posting to a Shared Album, which other people see.
    Q_PROPERTY(bool confirmPost READ confirmPost NOTIFY confirmChanged)
public:
    struct Hooks {
        std::function<bool()> canUpload;     // the sidecar's canUpload, right now
        std::function<bool()> writesEnabled; // the icloud.writes switch
        std::function<void(const QString &)> notice;
        std::function<void(const QString &)> error;
        // Open a file dialog; false when one is already open.
        std::function<bool()> pickFiles;
        std::function<bool()> pickFolder;
        // An album's title if files can go into it, else "" with *why set (folders, albums that are
        // gone, Shared Albums that take no posts, or album writes unavailable).
        std::function<QString(const QString &albumId, QString *why)> albumTitle;
        std::function<bool()> canAlbums; // the sidecar's canAlbums: adding to and creating albums
        // Only the Shared Library is on show, so files bound for the Personal one won't appear.
        std::function<bool()> showsSharedLibraryOnly;
        // A Shared Album: its files upload to the library, then each is posted to it (#670, Q74).
        std::function<bool(const QString &albumId)> postsTo;
    };

    UploadController(QThreadPool *pool, const QString &pasteDir, Hooks hooks, QObject *parent = nullptr);

    void setSource(ICloudSource *source);
    // The library is about to be removed: a paste or scan still running ends with nothing.
    void dropUnfinished() { ++m_generation; }

    int pendingCount() const;
    int failedCount() const;
    int pastedCount() const;
    bool uploading() const;
    QString statusText() const;
    QVariantList failed() const;
    QVariantMap tileStates() const { return m_tileStates; }
    QString undoText() const { return m_undoText; }
    QString confirmText() const { return m_confirmText; }
    QString confirmAlbumName() const { return m_confirmAlbumName; }
    bool confirmPost() const { return m_confirmPost; }

    // Ways in, into the Library or (albumId) a user album or a Shared Album, which always asks first.
    // Each refuses with the reason, and sends nothing, while uploads (or that album) are unavailable.
    Q_INVOKABLE void addUrls(const QList<QUrl> &urls, const QString &albumId = {}); // a drop
    // A drop on New Album: always asks first, with a name field (Q29, #237). Add creates the
    // album in iCloud, then queues the files into it; Cancel sends nothing.
    Q_INVOKABLE void addUrlsToNewAlbum(const QList<QUrl> &urls) { addUrls(urls, uploads::kNewAlbum); }
    Q_INVOKABLE void addPaths(const QStringList &paths, const QString &albumId = {});
    Q_INVOKABLE void importFiles(const QString &albumId = {}) { openPicker(m_hooks.pickFiles, albumId); }
    Q_INVOKABLE void importFolder(const QString &albumId = {}) { openPicker(m_hooks.pickFolder, albumId); }
    Q_INVOKABLE void paste(const QString &albumId = {});
    // What the file picker returned, for the album Import was asked for.
    void addPicked(const QStringList &paths) { addPaths(paths, m_pickAlbum); }

    // A drop that carried no files (an image dragged out of a web page): says why.
    Q_INVOKABLE void dropWithoutFiles();
    // Uploads the catalog still holds, for when no sidecar has said (offline, or before it starts).
    struct PendingUpload {
        qint64 uploadId = 0;
        QString path;
        QString state;
        QString errorCode;
    };
    void restore(const QVector<PendingUpload> &rows);

    // Takes back the batch still in its Undo window; false when there is none.
    // Only while the sidecar runs: a stopped one couldn't hear it.
    Q_INVOKABLE bool undo();
    // While the pointer rests on the Undo toast its time stands still; leaving restarts it.
    Q_INVOKABLE void holdUndo(bool held);
    // Answers the question a folder, a big batch, a new album or a Shared Album asked; albumName names
    // the new album.
    Q_INVOKABLE void confirm(bool accepted, const QString &albumName = {});
    // Failed uploads by id; every failed one when ids is empty.
    Q_INVOKABLE void retry(const QVariantList &uploadIds = {});
    Q_INVOKABLE void discard(const QVariantList &uploadIds = {});
    // The upload a placeholder asset ("u<upload_id>") stands for, or 0.
    Q_INVOKABLE qint64 uploadIdForAsset(const QString &assetId) const;
    // The file a placeholder stands for, or "" if it isn't one this UI knows.
    QString pathForAsset(const QString &assetId) const;

signals:
    void changed();
    void undoChanged();
    void confirmChanged();

private:
    struct Item {
        QString path;
        QString state; // held, queued, uploading, failed
        QString code;
    };

    bool refuse(const QString &albumId = {});
    bool isPost(const QString &albumId) const;
    void update();
    void reset();
    bool isPasted(const QString &path) const;
    void dropPasted(const QVector<uploads::File> &files);
    void scanned(const uploads::Scan &scan, const QString &albumId);
    void send(const QVector<uploads::File> &files, bool hold, const QString &albumId);
    void openPicker(const std::function<bool()> &pick, const QString &albumId);
    QList<qint64> takeHeld(); // ends the Undo window
    void releaseHeld();
    void setUndo(const QString &text);
    void setConfirm(const QString &text);
    void onQueued(int requestId, bool ok, const QString &code, const QList<qint64> &ids);
    void createAlbumFor(const QVector<uploads::File> &files, const QString &title);
    void onAlbumCreated(int requestId, bool ok, const QString &albumId, const QString &code);
    void dropCreate();
    void onState(qint64 id, const QString &state, const QString &code, const QString &path);
    void forget(const QList<qint64> &ids);
    QList<qint64> idsOrFailed(const QVariantList &uploadIds) const;

    QThreadPool *m_pool = nullptr;
    QString m_pasteDir;
    Hooks m_hooks;
    ICloudSource *m_source = nullptr;
    QMap<qint64, Item> m_items;
    QVariantMap m_tileStates;
    int m_generation = 0; // bumped when the library is replaced
    int m_pasting = 0;    // pasted images still being saved

    int m_request = 0;                   // the upload command awaiting upload_queued
    QVector<uploads::File> m_requestFiles;
    bool m_requestHold = false;
    QString m_requestAlbum;
    QList<qint64> m_held;                // the batch in its Undo window
    QTimer m_undoTimer;
    QString m_undoText;
    QVector<uploads::File> m_confirmFiles; // the batch waiting for confirm()
    QString m_confirmAlbum;
    QString m_confirmText;
    QString m_confirmAlbumName;
    bool m_confirmPost = false;
    int m_create = 0;                     // the album_create awaiting albumCreated
    QVector<uploads::File> m_createFiles; // what goes into it once it exists
    QString m_createTitle;
    QString m_pickAlbum; // the album the open file picker adds to
};

} // namespace chitra
