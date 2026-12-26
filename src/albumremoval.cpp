#include "albumremoval.h"

#include <QCoreApplication>
#include <QPointer>
#include <QSet>
#include <QThreadPool>

#include <utility>

#include "albumwrite.h"
#include "catalogdb.h"
#include "syncbridge.h"

namespace chitra {

AlbumRemoval::AlbumRemoval(QThreadPool *pool, CatalogDb *db, ICloudSource *source, Hooks hooks, QObject *parent)
    : QObject(parent), m_pool(pool), m_db(db), m_source(source), m_hooks(std::move(hooks)) {
    connect(source, &ICloudSource::albumRemoved, this, &AlbumRemoval::answered);
    connect(source, &ICloudSource::workStopped, this, [this] { // no answer will come any more
        if (removing())
            finish({}, {}, true);
    });
    connect(source, &ICloudSource::commandFailed, this, [this](int requestId, const QString &) {
        if (removing() && requestId == m_request)
            finish({}, {}, false);
    });
    // Another account's library: neither these photos nor this album are in it.
    connect(source, &ICloudSource::libraryCleared, this, [this] {
        m_undoIds.clear();
        if (checking() || asking())
            reset();
        else
            emit changed();
    });
}

QString AlbumRemoval::title() const {
    return shortAlbumTitle(m_target.title);
}

void AlbumRemoval::recheck() {
    if (!m_hooks.canAlbums())
        endUndo();
    if ((checking() || asking()) && (!m_hooks.canSharedAlbums() || !m_hooks.listed(m_target.albumId)))
        reset();
}

void AlbumRemoval::messageChanged(const QString &text) {
    m_message = text;
    if (text != m_undoNotice)
        endUndo();
}

void AlbumRemoval::endUndo() {
    if (m_undoIds.isEmpty())
        return;
    m_undoIds.clear();
    emit changed();
}

bool AlbumRemoval::refused() {
    if (m_state != State::Idle)
        return true;
    if (!m_hooks.busy())
        return false;
    m_hooks.notice(tr("Still saving your last change. Try again in a moment."), false);
    return true;
}

void AlbumRemoval::start() {
    if (refused())
        return;
    const Target target = m_hooks.target();
    if (target.ids.isEmpty())
        return;
    m_target = target;
    emit chosen();
    if (!target.shared) {
        send();
        return;
    }
    m_state = State::Checking;
    emit changed();
    m_pool->start([self = QPointer<AlbumRemoval>(this), db = m_db, target, generation = ++m_generation] {
        const QStringList removable = db->removablePosts(target.albumId, target.ids);
        QMetaObject::invokeMethod(qApp, [self, removable, generation] {
            if (self && self->checking() && self->m_generation == generation)
                self->checked(removable);
        }, Qt::QueuedConnection);
    });
}

void AlbumRemoval::checked(const QStringList &removable) {
    if (removable.isEmpty()) {
        reset();
        m_hooks.notice(tr("You can only remove photos you posted."), false);
        return;
    }
    m_leftOut = count() - int(removable.size());
    m_target.ids = removable;
    m_state = State::Asking;
    emit changed();
}

void AlbumRemoval::removeFrom(const QString &albumId, const QString &title, const QStringList &ids) {
    if (ids.isEmpty() || refused())
        return;
    m_target = {ids, albumId, title, false};
    emit chosen();
    send();
}

void AlbumRemoval::confirm() {
    if (asking())
        send();
}

void AlbumRemoval::cancel() {
    if (checking() || asking())
        reset();
}

void AlbumRemoval::send() {
    m_state = State::Removing;
    m_request = m_target.shared ? m_source->removeFromSharedAlbum(m_target.albumId, m_target.ids)
                                : m_source->removeFromAlbum(m_target.albumId, m_target.ids);
    emit changed();
    if (!m_request) // the session was lost in between
        finish({}, {}, false);
}

void AlbumRemoval::answered(int requestId, const QStringList &confirmed, const QMap<QString, QString> &failed,
                            const QString &code) {
    if (!removing() || requestId != m_request)
        return;
    // Turned down before anything went to iCloud: these come without a word on any photo.
    const bool turnedDown = confirmed.isEmpty() && failed.isEmpty()
        && (code == QLatin1String("write_busy") || code == QLatin1String("album_unavailable")
            || code == QLatin1String("writes_unavailable") || code == QLatin1String("invalid_request"));
    finish(confirmed, failed, !turnedDown);
}

void AlbumRemoval::finish(const QStringList &confirmed, const QMap<QString, QString> &failed, bool wasSent) {
    const Target target = m_target;
    const QSet<QString> gone(confirmed.begin(), confirmed.end());
    QStringList done;
    bool unsure = false; // of some, iCloud may have removed them all the same
    for (const QString &id : target.ids) {
        if (gone.contains(id)) {
            done << id;
            continue;
        }
        const QString why = failed.value(id);
        unsure = unsure || (wasSent && why != QLatin1String("refused") && why != QLatin1String("not_yours"));
    }
    const int missing = int(target.ids.size() - done.size());
    m_undoIds.clear();
    reset();
    emit finished(target.albumId, target.shared, done, missing == 0);

    const QString title = shortAlbumTitle(target.title);
    if (missing > 0) {
        const QString problem = (unsure
            ? tr("iCloud didn’t confirm removing %Ln photos from “%1”. Check the album before trying again.", "", missing)
            : tr("%Ln photos couldn’t be removed from “%1”.", "", missing)).arg(title);
        // After what else is said about a sidecar that stopped, which would replace it.
        QMetaObject::invokeMethod(this, [this, problem, target, done] {
            m_hooks.error(problem);
            if (!target.shared)
                offerUndo(target.albumId, done); // of those that did leave
        }, Qt::QueuedConnection);
        return;
    }
    m_hooks.notice(tr("Removed %Ln photos from “%1”.", "", int(done.size())).arg(title), !target.shared);
    if (!target.shared)
        offerUndo(target.albumId, done);
}

void AlbumRemoval::offerUndo(const QString &albumId, const QStringList &ids) {
    if (ids.isEmpty() || !m_hooks.canAlbums())
        return;
    m_undoAlbum = albumId;
    m_undoIds = ids;
    m_undoNotice = m_message;
    emit changed();
}

void AlbumRemoval::undo() {
    if (!canUndo())
        return;
    const QString album = m_undoAlbum;
    const QStringList ids = std::exchange(m_undoIds, {});
    emit changed();
    if (!m_hooks.putBack(album, ids))
        offerUndo(album, ids); // with the message that says why not yet
}

void AlbumRemoval::reset() {
    m_state = State::Idle;
    m_request = 0;
    m_target = {};
    m_leftOut = 0;
    emit changed();
}

} // namespace chitra
