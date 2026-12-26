#include "uploadcontroller.h"

#include "albumwrite.h"
#include "exifreader.h"
#include "syncbridge.h"

#include <QClipboard>
#include <QDir>
#include <QDirIterator>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonObject>
#include <QMimeData>
#include <QPointer>
#include <QSet>
#include <QThreadPool>
#include <QTimeZone>

#include <algorithm>

namespace chitra {

namespace uploads {

namespace {

// The sidecar's UPLOAD_EXTENSIONS and VIDEO_EXTENSIONS (sync/src/chitra_sync/uploads.py).
const QSet<QString> &photoSuffixes() {
    static const QSet<QString> s{QStringLiteral("jpg"), QStringLiteral("jpeg"), QStringLiteral("png"),
                                 QStringLiteral("heic"), QStringLiteral("heif"), QStringLiteral("dng"),
                                 QStringLiteral("webp")};
    return s;
}

const QSet<QString> &videoSuffixes() {
    static const QSet<QString> s{QStringLiteral("mov"), QStringLiteral("mp4"), QStringLiteral("m4v")};
    return s;
}

bool isVideo(const QString &path) {
    return videoSuffixes().contains(QFileInfo(path).suffix().toLower());
}

// "+02:00" -> 7200; false when it isn't an offset.
bool parseOffset(const QString &text, int *seconds) {
    const QString t = text.trimmed();
    if (t.size() != 6 || (t[0] != QLatin1Char('+') && t[0] != QLatin1Char('-')) || t[3] != QLatin1Char(':'))
        return false;
    bool okH = false, okM = false;
    const int h = t.mid(1, 2).toInt(&okH);
    const int m = t.mid(4, 2).toInt(&okM);
    if (!okH || !okM || h > 14 || m > 59)
        return false;
    *seconds = (t[0] == QLatin1Char('-') ? -1 : 1) * (h * 3600 + m * 60);
    return true;
}

} // namespace

bool isUploadable(const QString &path) {
    const QString suffix = QFileInfo(path).suffix().toLower();
    return photoSuffixes().contains(suffix) || videoSuffixes().contains(suffix);
}

File describe(const QString &path) {
    File f;
    f.path = QFileInfo(path).absoluteFilePath();
    if (!isVideo(path)) {
        QImageReader reader(path);
        reader.setAutoTransform(true);
        QSize size = reader.size();
        if (size.isValid()) {
            if (reader.transformation() & QImageIOHandler::TransformationRotate90)
                size.transpose();
            f.width = size.width();
            f.height = size.height();
        }
        const ExifInfo exif = ExifReader::readFile(path);
        const QDateTime local = QDateTime::fromString(exif.dateTimeOriginal.trimmed(), QStringLiteral("yyyy:MM:dd HH:mm:ss"));
        if (local.isValid()) {
            int offset = 0;
            const QDateTime when = parseOffset(exif.offsetTimeOriginal, &offset)
                ? QDateTime(local.date(), local.time(), QTimeZone::fromSecondsAheadOfUtc(offset))
                : QDateTime(local.date(), local.time(), QTimeZone::LocalTime);
            if (when.isValid()) {
                f.captureMs = when.toMSecsSinceEpoch();
                f.tzOffsetSec = when.offsetFromUtc();
                return f;
            }
        }
    }
    // Without a capture time in the file, iCloud dates it by the file; so does the placeholder.
    const QDateTime modified = QFileInfo(path).lastModified();
    f.captureMs = modified.toMSecsSinceEpoch();
    f.tzOffsetSec = modified.offsetFromUtc();
    return f;
}

Scan scan(const QStringList &paths) {
    Scan out;
    QStringList files;
    for (const QString &p : paths) {
        const QFileInfo info(p);
        if (info.isDir()) {
            if (out.folderName.isEmpty())
                out.folderName = info.fileName();
            QStringList inFolder;
            QDirIterator it(info.absoluteFilePath(), QDir::Files | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
            while (it.hasNext())
                inFolder << it.next();
            std::sort(inFolder.begin(), inFolder.end());
            files << inFolder;
        } else if (info.isFile()) {
            files << info.absoluteFilePath();
        }
    }
    QSet<QString> seen;
    for (const QString &path : std::as_const(files)) {
        if (seen.contains(path))
            continue;
        seen.insert(path);
        if (isUploadable(path))
            out.files.push_back(describe(path));
        else
            out.skipped << QFileInfo(path).fileName();
    }
    return out;
}

} // namespace uploads

UploadController::UploadController(QThreadPool *pool, const QString &pasteDir, Hooks hooks, QObject *parent)
    : QObject(parent), m_pool(pool), m_pasteDir(pasteDir), m_hooks(std::move(hooks)) {
    m_undoTimer.setSingleShot(true);
    m_undoTimer.setInterval(uploads::kUndoMs);
    connect(&m_undoTimer, &QTimer::timeout, this, &UploadController::releaseHeld);
}

void UploadController::setSource(ICloudSource *source) {
    m_source = source;
    if (!source)
        return;
    connect(source, &ICloudSource::uploadQueued, this, &UploadController::onQueued);
    connect(source, &ICloudSource::uploadStateChanged, this, &UploadController::onState);
    connect(source, &ICloudSource::albumCreated, this, &UploadController::onAlbumCreated);
    connect(source, &ICloudSource::capabilitiesChanged, this, &UploadController::update);
    // A new account's library: nothing waiting belongs to it.
    connect(source, &ICloudSource::libraryCleared, this, &UploadController::reset);
    // A stopped sidecar finishes nothing; the next one says where each file stands.
    connect(source, &ICloudSource::workStopped, this, [this] {
        bool any = false;
        for (Item &item : m_items) {
            if (item.state == QLatin1String("uploading")) {
                item.state = QStringLiteral("queued");
                any = true;
            }
        }
        if (m_request) {
            m_request = 0;
            m_requestFiles.clear();
            m_requestAlbum.clear();
        }
        dropCreate();
        // Undo can't reach a stopped sidecar, and the next one lets held files go: stop offering it.
        if (!m_held.isEmpty()) {
            m_undoTimer.stop();
            m_held.clear();
            setUndo({});
        }
        if (any)
            update();
    });
}

int UploadController::pendingCount() const {
    return int(std::count_if(m_items.cbegin(), m_items.cend(),
                             [](const Item &i) { return i.state != QLatin1String("failed"); }));
}

int UploadController::failedCount() const {
    return int(m_items.size()) - pendingCount();
}

int UploadController::pastedCount() const {
    return m_pasting + int(std::count_if(m_items.cbegin(), m_items.cend(), [this](const Item &i) { return isPasted(i.path); }));
}

bool UploadController::uploading() const {
    return std::any_of(m_items.cbegin(), m_items.cend(),
                       [](const Item &i) { return i.state == QLatin1String("uploading"); });
}

QString UploadController::statusText() const {
    const int pending = pendingCount();
    if (pending == 0)
        return {};
    if (uploading())
        return tr("Uploading %Ln files to iCloud…", "", pending);
    if (!m_hooks.canUpload())
        return m_hooks.writesEnabled() ? tr("%Ln uploads waiting for iCloud", "", pending)
                                       : tr("%Ln uploads waiting: changes to iCloud are off", "", pending);
    const bool offline = std::any_of(m_items.cbegin(), m_items.cend(), [](const Item &i) {
        return i.state == QLatin1String("queued") && !i.code.isEmpty();
    });
    return offline ? tr("%Ln uploads waiting for iCloud", "", pending)
                   : tr("%Ln files waiting to upload", "", pending);
}

QVariantList UploadController::failed() const {
    QVariantList out;
    for (auto it = m_items.cbegin(); it != m_items.cend(); ++it) {
        if (it->state != QLatin1String("failed"))
            continue;
        out.push_back(QVariantMap{
            {QStringLiteral("uploadId"), it.key()},
            {QStringLiteral("name"), QFileInfo(it->path).fileName()},
            {QStringLiteral("reason"), it->code == QLatin1String("file_missing")
                                           ? tr("The file is no longer there.")
                                       : it->code == QLatin1String("album_failed") // after Chitra had closed
                                           ? tr("%1 was added to iCloud, but not to the album.").arg(QFileInfo(it->path).fileName())
                                           : tr("iCloud didn’t accept this file.")},
        });
    }
    return out;
}

// Built once per change, not per tile: every visible placeholder reads it.
void UploadController::update() {
    // One file waiting for the network or the library stops the whole queue: all of it is paused.
    const bool paused = !m_hooks.canUpload() || std::any_of(m_items.cbegin(), m_items.cend(), [](const Item &i) {
        return i.state == QLatin1String("queued") && !i.code.isEmpty();
    });
    QVariantMap states;
    for (auto it = m_items.cbegin(); it != m_items.cend(); ++it) {
        QString state = it->state;
        if (state == QLatin1String("held") || state == QLatin1String("queued"))
            state = paused ? QStringLiteral("paused") : QStringLiteral("waiting");
        states.insert(QStringLiteral("u%1").arg(it.key()), state);
    }
    m_tileStates = states;
    emit changed();
}

void UploadController::restore(const QVector<PendingUpload> &rows) {
    bool any = false;
    for (const PendingUpload &row : rows) {
        if (m_items.contains(row.uploadId))
            continue; // the sidecar already said where it stands
        m_items.insert(row.uploadId, {row.path, row.state == QLatin1String("failed") ? row.state : QStringLiteral("queued"),
                                      row.errorCode});
        any = true;
    }
    if (any)
        update();
}

void UploadController::reset() {
    ++m_generation; // scans and pastes still running were for the old library
    m_undoTimer.stop();
    m_held.clear();
    setUndo({});
    m_confirmFiles.clear();
    m_confirmAlbum.clear();
    m_confirmAlbumName.clear();
    m_confirmPost = false;
    setConfirm({});
    if (m_create) { // its album, if made, belongs to the old account
        m_create = 0;
        m_createFiles.clear();
        m_createTitle.clear();
    }
    m_request = 0;
    m_requestFiles.clear();
    m_requestAlbum.clear();
    m_items.clear();
    update();
}

bool UploadController::isPasted(const QString &path) const {
    return path.startsWith(QDir(m_pasteDir).absolutePath() + QLatin1Char('/'));
}

// A batch that never reached the queue: a pasted image existed only to be uploaded.
void UploadController::dropPasted(const QVector<uploads::File> &files) {
    QStringList gone;
    for (const uploads::File &f : files) {
        if (isPasted(f.path))
            gone << f.path;
    }
    if (!gone.isEmpty())
        m_pool->start([gone] {
            for (const QString &path : gone)
                QFile::remove(path);
        });
}

qint64 UploadController::uploadIdForAsset(const QString &assetId) const {
    bool ok = false;
    const qint64 id = assetId.startsWith(QLatin1Char('u')) ? assetId.mid(1).toLongLong(&ok) : 0;
    return ok && m_items.contains(id) ? id : 0;
}

QString UploadController::pathForAsset(const QString &assetId) const {
    const qint64 id = uploadIdForAsset(assetId);
    return id ? m_items.value(id).path : QString();
}

bool UploadController::isPost(const QString &albumId) const {
    return !albumId.isEmpty() && albumId != uploads::kNewAlbum && m_hooks.postsTo(albumId);
}

bool UploadController::refuse(const QString &albumId) {
    if (m_source && m_hooks.canUpload()) {
        if (albumId == uploads::kNewAlbum) {
            if (m_hooks.canAlbums())
                return false;
            m_hooks.error(tr("iCloud can’t take new albums from Chitra right now."));
            return true;
        }
        QString why;
        if (albumId.isEmpty() || !m_hooks.albumTitle(albumId, &why).isEmpty())
            return false;
        m_hooks.error(why);
        return true;
    }
    m_hooks.error(m_hooks.writesEnabled()
                      ? tr("Can’t add photos while iCloud isn’t connected. Sign in or check the connection, then try again.")
                      : tr("Changes to iCloud are off. Turn on “Allow changes to iCloud” in Preferences, then restart Chitra."));
    return true;
}

void UploadController::dropWithoutFiles() {
    m_hooks.error(tr("Only files on this computer can be added. Save the image first, then add the file."));
}

void UploadController::addUrls(const QList<QUrl> &urls, const QString &albumId) {
    QStringList paths;
    for (const QUrl &url : urls) {
        if (url.isLocalFile())
            paths << url.toLocalFile();
    }
    if (paths.isEmpty() && !urls.isEmpty()) {
        dropWithoutFiles();
        return;
    }
    addPaths(paths, albumId);
}

void UploadController::addPaths(const QStringList &paths, const QString &albumId) {
    if (paths.isEmpty() || refuse(albumId))
        return;
    QPointer<UploadController> self(this);
    const int generation = m_generation;
    m_pool->start([self, paths, albumId, generation] {
        uploads::Scan result = uploads::scan(paths);
        QMetaObject::invokeMethod(qApp, [self, albumId, generation, result = std::move(result)] {
            if (!self)
                return;
            if (generation != self->m_generation) // the library changed meanwhile
                self->dropPasted(result.files);
            else
                self->scanned(result, albumId);
        }, Qt::QueuedConnection);
    });
}

void UploadController::importFiles(const QString &albumId) {
    if (refuse(albumId))
        return;
    const QString open = std::exchange(m_pickAlbum, albumId);
    if (!m_hooks.pickFiles())
        m_pickAlbum = open; // a dialog already open keeps its album
}

void UploadController::importFolder(const QString &albumId) {
    if (refuse(albumId))
        return;
    const QString open = std::exchange(m_pickAlbum, albumId);
    if (!m_hooks.pickFolder())
        m_pickAlbum = open; // a dialog already open keeps its album
}

void UploadController::paste(const QString &albumId) {
    if (refuse(albumId))
        return;
    const QMimeData *mime = QGuiApplication::clipboard()->mimeData();
    if (mime && mime->hasUrls()) {
        QList<QUrl> local;
        for (const QUrl &url : mime->urls()) {
            if (url.isLocalFile())
                local << url;
        }
        if (!local.isEmpty()) {
            addUrls(local, albumId);
            return;
        }
    }
    // Image data keeps the bytes the other app copied when it offers a format iCloud takes;
    // anything else is saved as PNG.
    QByteArray bytes;
    QString suffix = QStringLiteral("png");
    QImage image;
    if (mime) {
        static const QList<QPair<QString, QString>> formats{
            {QStringLiteral("image/png"), QStringLiteral("png")},
            {QStringLiteral("image/jpeg"), QStringLiteral("jpg")},
            {QStringLiteral("image/heic"), QStringLiteral("heic")},
            {QStringLiteral("image/webp"), QStringLiteral("webp")},
        };
        for (const auto &[format, ext] : formats) {
            if (mime->hasFormat(format)) {
                bytes = mime->data(format);
                suffix = ext;
                break;
            }
        }
        if (bytes.isEmpty() && mime->hasImage())
            image = qvariant_cast<QImage>(mime->imageData());
    }
    if (bytes.isEmpty() && image.isNull()) {
        m_hooks.notice(tr("Nothing to paste. Copy a photo or a photo file first."));
        return;
    }
    const QString stem = tr("Pasted image") + QLatin1Char(' ')
        + QDateTime::currentDateTime().toString(QStringLiteral("yyyy-MM-dd HH.mm.ss"));
    const QString dir = m_pasteDir;
    QPointer<UploadController> self(this);
    ++m_pasting;
    emit changed();
    m_pool->start([self, dir, stem, suffix, bytes, image, albumId, generation = m_generation] {
        QDir().mkpath(dir);
        // A file of its own, even for two pastes in the same second.
        QFile file;
        for (int n = 1; n < 1000 && !file.isOpen(); ++n) {
            file.setFileName(QDir(dir).filePath(stem + (n > 1 ? QStringLiteral(" (%1)").arg(n) : QString())
                                                + QLatin1Char('.') + suffix));
            if (file.open(QIODevice::WriteOnly | QIODevice::NewOnly))
                break;
        }
        const bool created = file.isOpen();
        const bool ok = created && (bytes.isEmpty() ? image.save(&file, "PNG") : file.write(bytes) == bytes.size());
        file.close();
        const QString path = file.fileName();
        if (created && !ok)
            QFile::remove(path);
        QMetaObject::invokeMethod(qApp, [self, path, ok, albumId, generation] {
            if (!self)
                return;
            --self->m_pasting;
            emit self->changed();
            if (!ok)
                self->m_hooks.error(tr("Couldn’t save the pasted image."));
            else if (generation != self->m_generation) // the library was removed meanwhile
                self->dropPasted({uploads::File{path}});
            else
                self->addPaths({path}, albumId);
        }, Qt::QueuedConnection);
    });
}

void UploadController::scanned(const uploads::Scan &scan, const QString &albumId) {
    if (!scan.skipped.isEmpty()) {
        m_hooks.notice(scan.skipped.size() == 1
                           ? tr("Skipped %1: iCloud doesn’t take this kind of file.").arg(scan.skipped.constFirst())
                           : tr("Skipped %1 and %Ln others: iCloud doesn’t take these kinds of file.", "", int(scan.skipped.size()) - 1)
                                 .arg(scan.skipped.constFirst()));
    }
    if (scan.files.isEmpty()) {
        if (scan.skipped.isEmpty())
            m_hooks.notice(tr("No photos or videos to add."));
        return;
    }
    // Image data pasted from another app is dated now, whatever its own EXIF says (Q29).
    QVector<uploads::File> files = scan.files;
    for (uploads::File &f : files) {
        if (isPasted(f.path)) {
            const QDateTime now = QDateTime::currentDateTime();
            f.captureMs = now.toMSecsSinceEpoch();
            f.tzOffsetSec = now.offsetFromUtc();
        }
    }
    if (refuse(albumId)) {
        dropPasted(files);
        return;
    }
    // Other people see a post as soon as it is made: always asked, with no Undo window (#670).
    const bool post = isPost(albumId);
    if (post || albumId == uploads::kNewAlbum || !scan.folderName.isEmpty() || files.size() > uploads::kConfirmOver) {
        if (!m_confirmFiles.isEmpty()) { // one question at a time
            m_hooks.notice(tr("Answer the open question first, then add these files again."));
            dropPasted(files);
            return;
        }
        m_confirmFiles = files;
        m_confirmAlbum = albumId;
        const int n = int(files.size());
        if (albumId == uploads::kNewAlbum) {
            m_confirmAlbumName = scan.folderName.isEmpty() ? tr("New Album") : scan.folderName;
            setConfirm(tr("Add %Ln files to a new album?", "", n));
            return;
        }
        QString unused; // a title from iCloud has up to 4096 bytes; the sheet's buttons must stay in the window
        const QString album = albumId.isEmpty() ? QString() : shortAlbumTitle(m_hooks.albumTitle(albumId, &unused));
        if (post) {
            m_confirmPost = true;
            setConfirm(tr("Post %Ln files to “%1”?", "", n).arg(album));
        } else if (album.isEmpty()) {
            setConfirm(scan.folderName.isEmpty() ? tr("Add %Ln files to iCloud?", "", n)
                                                 : tr("Add %Ln files from “%1” to iCloud?", "", n).arg(scan.folderName));
        } else {
            setConfirm(scan.folderName.isEmpty()
                           ? tr("Add %Ln files to “%1”?", "", n).arg(album)
                           : tr("Add %Ln files from “%1” to “%2”?", "", n).arg(scan.folderName, album));
        }
        return;
    }
    send(files, true, albumId);
}

void UploadController::confirm(bool accepted, const QString &albumName) {
    const QVector<uploads::File> files = std::exchange(m_confirmFiles, {});
    const QString albumId = std::exchange(m_confirmAlbum, {});
    m_confirmAlbumName.clear();
    m_confirmPost = false;
    setConfirm({});
    if (!accepted || files.isEmpty() || refuse(albumId))
        dropPasted(files);
    else if (albumId == uploads::kNewAlbum)
        createAlbumFor(files, albumName.trimmed().isEmpty() ? tr("New Album") : albumName.trimmed());
    else
        send(files, false, albumId); // asked first, so no Undo window as well
}

void UploadController::createAlbumFor(const QVector<uploads::File> &files, const QString &title) {
    if (m_create || m_request) {
        m_hooks.notice(tr("Still adding the last files. Try again in a moment."));
        dropPasted(files);
        return;
    }
    m_create = m_source ? m_source->createAlbum(title) : 0;
    if (!m_create) {
        refuse(uploads::kNewAlbum);
        dropPasted(files);
        return;
    }
    m_createFiles = files;
    m_createTitle = title;
    m_hooks.notice(tr("Creating “%1” in iCloud…").arg(title));
}

void UploadController::onAlbumCreated(int requestId, bool ok, const QString &albumId, const QString &code) {
    if (!m_create || requestId != m_create)
        return;
    m_create = 0;
    const QVector<uploads::File> files = std::exchange(m_createFiles, {});
    const QString title = std::exchange(m_createTitle, {});
    if (!ok || albumId.isEmpty()) {
        dropPasted(files);
        if (code == QLatin1String("writes_unavailable"))
            refuse(uploads::kNewAlbum);
        else
            m_hooks.error(tr("Couldn’t create “%1” in iCloud. Nothing was added.").arg(title));
        return;
    }
    send(files, false, albumId); // confirmed already: no Undo window
    if (m_request)
        m_hooks.notice(tr("Adding %Ln files to “%1”", "", int(files.size())).arg(title));
}

// The answer to an album_create can't come any more (the sidecar stopped, or the library changed).
void UploadController::dropCreate() {
    if (!m_create)
        return;
    m_create = 0;
    dropPasted(std::exchange(m_createFiles, {}));
    m_hooks.error(tr("Couldn’t create “%1” in iCloud. Nothing was added.").arg(std::exchange(m_createTitle, {})));
}

void UploadController::send(const QVector<uploads::File> &files, bool hold, const QString &albumId) {
    if (m_request) {
        m_hooks.notice(tr("Still adding the last files. Try again in a moment."));
        dropPasted(files);
        return;
    }
    QJsonArray json;
    for (const uploads::File &f : files) {
        QJsonObject o{{QStringLiteral("path"), f.path},
                      {QStringLiteral("capture_ms"), f.captureMs},
                      {QStringLiteral("tz_offset_sec"), f.tzOffsetSec}};
        if (f.width > 0 && f.height > 0) {
            o.insert(QStringLiteral("width"), f.width);
            o.insert(QStringLiteral("height"), f.height);
        }
        json.append(o);
    }
    m_request = m_source ? m_source->upload(json, hold, albumId, isPost(albumId)) : 0;
    if (!m_request) {
        refuse(albumId);
        dropPasted(files);
        return;
    }
    m_requestFiles = files;
    m_requestHold = hold;
    m_requestAlbum = albumId;
    if (hold)
        releaseHeld(); // only the newest batch can be undone
}

void UploadController::onQueued(int requestId, bool ok, const QString &code, const QList<qint64> &ids) {
    if (!m_request || requestId != m_request)
        return;
    m_request = 0;
    const QVector<uploads::File> files = std::exchange(m_requestFiles, {});
    const bool hold = std::exchange(m_requestHold, false);
    const QString albumId = std::exchange(m_requestAlbum, {});
    const bool post = isPost(albumId);
    if (!ok) {
        dropPasted(files);
        if (code == QLatin1String("writes_unavailable"))
            refuse(albumId);
        else if (code == QLatin1String("album_unavailable"))
            m_hooks.error(post ? tr("This Shared Album doesn’t take photos from Chitra.")
                               : tr("This album can’t take photos. Choose an album of your own."));
        else
            m_hooks.error(tr("Couldn’t add these files to iCloud."));
        return;
    }
    // The sidecar answers in the order it was asked, so ids line up with the files.
    for (int i = 0; i < ids.size() && i < files.size(); ++i)
        m_items.insert(ids.at(i), {files.at(i).path, hold ? QStringLiteral("held") : QStringLiteral("queued"), {}});
    update();
    // A post is seen in its album whichever library is on show.
    const bool outOfView = !post && m_hooks.showsSharedLibraryOnly();
    if (!hold && !outOfView)
        return;
    QString unused;
    const QString album = albumId.isEmpty() ? QString() : shortAlbumTitle(m_hooks.albumTitle(albumId, &unused));
    const int n = int(ids.size());
    // Uploads go to the Personal Library (Q29). Say so where they won't show up (#22).
    const QString text = outOfView
        ? (album.isEmpty() ? tr("Adding %Ln files to your Personal Library", "", n)
                           : tr("Adding %Ln files to “%1” in your Personal Library", "", n).arg(album))
        : (album.isEmpty() ? tr("Adding %Ln files to iCloud", "", n)
                           : tr("Adding %Ln files to “%1”", "", n).arg(album));
    if (!hold) {
        m_hooks.notice(text);
        return;
    }
    m_held = ids;
    setUndo(text);
    m_undoTimer.start();
}

void UploadController::onState(qint64 id, const QString &state, const QString &code, const QString &path) {
    if (state == QLatin1String("done") || state == QLatin1String("duplicate") || state == QLatin1String("discarded")) {
        const QString file = m_items.contains(id) ? m_items.value(id).path : path;
        m_items.remove(id);
        m_held.removeAll(id);
        if (code == QLatin1String("album_failed"))
            m_hooks.notice(tr("%1 was added to iCloud, but not to the album.").arg(QFileInfo(file).fileName()));
        else if (state == QLatin1String("duplicate"))
            m_hooks.notice(tr("%1 is already in iCloud.").arg(QFileInfo(file).fileName()));
        // A pasted image only existed to be uploaded.
        if (!file.isEmpty() && isPasted(file))
            m_pool->start([file] { QFile::remove(file); });
        update();
        return;
    }
    Item &item = m_items[id];
    if (!path.isEmpty())
        item.path = path;
    item.state = state;
    item.code = code;
    update();
}

void UploadController::releaseHeld() {
    m_undoTimer.stop();
    const QList<qint64> ids = std::exchange(m_held, {});
    setUndo({});
    if (ids.isEmpty())
        return;
    for (qint64 id : ids) {
        if (m_items.contains(id))
            m_items[id].state = QStringLiteral("queued");
    }
    if (m_source)
        m_source->releaseUploads(ids);
    update();
}

bool UploadController::undo() {
    if (m_held.isEmpty() || !m_source || !m_source->isRunning())
        return false;
    m_undoTimer.stop();
    const QList<qint64> ids = std::exchange(m_held, {});
    setUndo({});
    if (m_source)
        m_source->discardUploads(ids);
    forget(ids);
    m_hooks.notice(tr("Didn’t add %Ln files.", "", int(ids.size())));
    return true;
}

void UploadController::holdUndo(bool held) {
    if (m_held.isEmpty())
        return;
    if (held)
        m_undoTimer.stop();
    else
        m_undoTimer.start();
}

QList<qint64> UploadController::idsOrFailed(const QVariantList &uploadIds) const {
    QList<qint64> ids;
    if (uploadIds.isEmpty()) {
        for (auto it = m_items.cbegin(); it != m_items.cend(); ++it) {
            if (it->state == QLatin1String("failed"))
                ids << it.key();
        }
    } else {
        for (const QVariant &v : uploadIds)
            ids << v.toLongLong();
    }
    return ids;
}

void UploadController::retry(const QVariantList &uploadIds) {
    const QList<qint64> ids = idsOrFailed(uploadIds);
    if (ids.isEmpty() || refuse())
        return;
    m_source->retryUploads(ids);
}

void UploadController::discard(const QVariantList &uploadIds) {
    const QList<qint64> ids = idsOrFailed(uploadIds);
    if (ids.isEmpty() || !m_source || !m_source->isRunning())
        return;
    m_source->discardUploads(ids);
    forget(ids);
}

void UploadController::forget(const QList<qint64> &ids) {
    for (qint64 id : ids)
        m_items.remove(id);
    update();
}

void UploadController::setUndo(const QString &text) {
    if (m_undoText == text)
        return;
    m_undoText = text;
    emit undoChanged();
}

void UploadController::setConfirm(const QString &text) {
    if (m_confirmText == text)
        return;
    m_confirmText = text;
    emit confirmChanged();
}

} // namespace chitra
