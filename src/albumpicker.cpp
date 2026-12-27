#include "albumpicker.h"

#include <QCoreApplication>
#include <QPointer>
#include <QSet>
#include <QThreadPool>

#include <algorithm>
#include <utility>

#include "albumproposal.h"
#include "syncbridge.h"

namespace chitra {

AlbumPicker::AlbumPicker(QThreadPool *pool, CatalogDb *db, ICloudSource *source, Hooks hooks, QObject *parent)
    : QObject(parent), m_pool(pool), m_db(db), m_hooks(std::move(hooks)),
      m_write(source, [this](const AlbumWrite::Result &result) { written(result); }) {
    // Another account's library: neither these photos nor these albums are in it.
    connect(source, &ICloudSource::libraryCleared, this, [this] {
        if (m_state == State::Checking || m_state == State::Asking)
            reset();
    });
    connect(&m_write, &AlbumWrite::postProgress, this, [this](int done, int total) {
        m_postDone = done;
        m_postTotal = total;
        emit postChanged();
    });
    connect(source, &ICloudSource::uploadPostProgress, this, &AlbumPicker::uploadPostProgress);
    connect(source, &ICloudSource::uploadPostFinished, this, &AlbumPicker::uploadPostFinished);
    connect(source, &ICloudSource::workStopped, this, [this] { // its answer won't come
        const auto run = std::exchange(m_uploadPost, {});
        if (!run.running)
            return;
        emit postChanged();
        // Some may be in the album, as after the sheet's post: said after what else is said about a
        // sidecar that stopped, which would replace it.
        AlbumWrite::Result unsure;
        unsure.left.fill({QString(), QStringLiteral("not_confirmed")}, run.total);
        const QString problem = postProblem(unsure, run.title);
        if (!problem.isEmpty())
            QMetaObject::invokeMethod(this, [this, problem] { m_hooks.error(problem); }, Qt::QueuedConnection);
    });
}

void AlbumPicker::uploadPostProgress(const QString &albumId, int done, int total) {
    m_uploadPost.running = true;
    m_uploadPost.done = done;
    m_uploadPost.total = total;
    m_uploadPost.title = shortAlbumTitle(m_hooks.albumTitle(albumId));
    emit postChanged();
}

// Said as after a post from the sheet, for the album's batches in the pass so far: a later one's success
// leaves an earlier one's failures said. After the album's last answer, a later pass is said on its own.
void AlbumPicker::uploadPostFinished(const QString &albumId, const QStringList &added, const QStringList &waiting,
                                     const QMap<QString, QString> &failed, const QMap<QString, QString> &names,
                                     const QString &code, bool last) {
    if (std::exchange(m_uploadPost.running, false))
        emit postChanged();
    auto &run = m_uploadPost;
    // A photo an earlier batch left waiting can be settled by a later one: it waits no more, and is
    // counted once.
    const QStringList settled = added + failed.keys();
    const QSet<QString> settledSet(settled.cbegin(), settled.cend());
    run.waiting.removeIf([&settledSet](const QString &id) { return settledSet.contains(id); });
    run.asked += settled + waiting;
    run.asked.removeDuplicates();
    run.added += added;
    run.waiting += waiting;
    run.failed.insert(failed);
    run.names.insert(names);
    if (!code.isEmpty())
        run.code = code;
    const AlbumWrite::Result result = AlbumWrite::resultOf(run.asked, run.added, run.waiting, run.failed, run.code);
    const QString title = shortAlbumTitle(m_hooks.albumTitle(albumId));
    const QString problem = postProblem(result, title, run.names);
    if (last)
        m_uploadPost = {};
    if (!problem.isEmpty())
        m_hooks.error(problem);
    else if (last && !result.waiting.isEmpty()) // the next sync, upload or sign-in posts them
        m_hooks.notice(tr("%Ln photos will be posted to “%1” later.", "", int(result.waiting.size())).arg(title));
    else if (result.added > 0)
        m_hooks.notice(tr("Posted %Ln photos to “%1”.", "", result.added).arg(title));
}

QString AlbumPicker::blocked() const {
    return m_hooks.canAlbums() ? QString() : tr("Connecting to iCloud…");
}

QString AlbumPicker::postBlocked() const {
    return m_hooks.canSharedAlbums() ? QString() : tr("Connecting to iCloud…");
}

QString AlbumPicker::notConnected() const {
    return tr("Can’t add photos while iCloud isn’t connected. Sign in or check the connection, then try again.");
}

void AlbumPicker::connectionChanged() {
    if (m_state == State::Asking && unreachable()) {
        m_hooks.error(notConnected());
        reset();
        return;
    }
    emit blockedChanged();
}

bool AlbumPicker::titleOk(const QString &title) const {
    return AlbumProposal::titleProblem(title).isEmpty();
}

bool AlbumPicker::refused() {
    if (m_state == State::Checking || m_state == State::Asking)
        return true; // the sheet is there, or about to be
    return stillAdding() || !m_hooks.canAlbums();
}

bool AlbumPicker::stillAdding() {
    if (m_state != State::Writing && !m_hooks.busy())
        return false;
    m_hooks.notice(tr("Still adding the last photos. Try again in a moment."));
    return true;
}

void AlbumPicker::open() {
    if (refused())
        return;
    const Target target = m_hooks.target();
    if (target.ids.isEmpty())
        return;
    m_state = State::Checking;
    m_leftOut = target.leftOut;
    emit changed();
    lookUp(target.ids);
}

bool AlbumPicker::addDropped(const QString &albumId, bool shared, const Target &target) {
    if (m_state == State::Checking) { // an earlier drop's photos are being looked up
        m_hooks.notice(tr("Still adding the last photos. Try again in a moment."));
        return false;
    }
    if (stillAdding() || m_state != State::Idle)
        return false;
    m_state = State::Checking;
    m_leftOut = target.leftOut;
    m_dropAlbum = albumId;
    m_dropShared = shared;
    emit changed();
    lookUp(target.ids);
    return true;
}

void AlbumPicker::lookUp(const QStringList &ids) {
    m_pool->start([self = QPointer<AlbumPicker>(this), db = m_db, ids, generation = ++m_generation] {
        const QVector<CatalogDb::AlbumCandidate> candidates = db->albumCandidates(ids);
        QMetaObject::invokeMethod(qApp, [self, candidates, generation] {
            if (self && self->m_state == State::Checking && self->m_generation == generation)
                self->checked(candidates);
        }, Qt::QueuedConnection);
    });
}

void AlbumPicker::checked(const QVector<CatalogDb::AlbumCandidate> &candidates) {
    for (const CatalogDb::AlbumCandidate &photo : candidates) {
        if (photo.problem.isEmpty())
            m_ids << photo.assetId;
        else
            ++m_leftOut;
    }
    if (m_ids.isEmpty() || unreachable()) {
        m_hooks.error(m_ids.isEmpty() ? tr("These photos can’t be added to an album.") : notConnected());
        reset();
        return;
    }
    m_albums = m_hooks.albums(m_dropAlbum);
    m_state = State::Asking;
    if (m_dropShared) {
        if (!offered(m_dropAlbum, true)) { // it stopped taking posts while the photos were looked up
            m_hooks.error(m_hooks.canSharedAlbums() ? tr("This Shared Album doesn’t take photos from Chitra.")
                                                    : notConnected());
            reset();
            return;
        }
        m_dropPost = m_dropAlbum; // other people will see them: the sheet asks first
    } else if (!m_dropAlbum.isEmpty()) {
        addTo(m_dropAlbum);
        if (m_state == State::Asking) { // not sent
            m_hooks.error(m_hooks.canAlbums() ? tr("This album can’t take photos. Choose an album of your own.")
                                              : notConnected());
            reset();
        }
        return;
    }
    emit changed();
    emit blockedChanged();
}

void AlbumPicker::openNew() {
    if (refused())
        return;
    m_state = State::Asking;
    emit changed();
    emit blockedChanged();
}

void AlbumPicker::addTo(const QString &albumId) {
    if (m_state != State::Asking || m_ids.isEmpty() || !m_hooks.canAlbums())
        return;
    const auto title = offered(albumId, false);
    if (title && m_write.add(albumId, m_ids))
        sent(shortAlbumTitle(*title), false, tr("Adding %Ln photos to “%1”…", "", count()).arg(shortAlbumTitle(*title)));
}

void AlbumPicker::postTo(const QString &albumId) {
    if (m_state != State::Asking || m_ids.isEmpty() || !m_hooks.canSharedAlbums())
        return;
    const auto title = offered(albumId, true);
    if (!title || !m_write.post(albumId, m_ids))
        return;
    m_posting = true;
    sent(shortAlbumTitle(*title), false, tr("Posting %Ln photos to “%1”…", "", count()).arg(shortAlbumTitle(*title)));
    emit postChanged();
}

void AlbumPicker::stopPosting() {
    if (!m_posting || m_stopping)
        return;
    m_stopping = true;
    m_write.stopPost();
    emit postChanged();
}

std::optional<QString> AlbumPicker::offered(const QString &albumId, bool shared) const {
    for (const QVariant &value : m_albums) {
        const QVariantMap album = value.toMap();
        if (album.value(QStringLiteral("albumId")).toString() == albumId
            && album.value(QStringLiteral("shared")).toBool() == shared)
            return album.value(QStringLiteral("title")).toString();
    }
    return std::nullopt;
}

void AlbumPicker::create(const QString &title) {
    const QString name = title.trimmed();
    if (m_state != State::Asking || !titleOk(name) || !m_hooks.canAlbums())
        return;
    if (m_write.create(name, m_ids)) {
        if (m_ids.isEmpty())
            m_hooks.makingEmpty();
        sent(shortAlbumTitle(name), true, tr("Creating “%1” in iCloud…").arg(shortAlbumTitle(name)));
    }
}

void AlbumPicker::sent(const QString &title, bool creating, const QString &notice) {
    m_title = title;
    m_creating = creating;
    m_state = State::Writing;
    m_hooks.notice(notice);
    emit changed();
}

void AlbumPicker::cancel() {
    if (m_state == State::Checking || m_state == State::Asking)
        reset();
}

void AlbumPicker::written(const AlbumWrite::Result &result) {
    const QString title = m_title;
    const bool creating = m_creating, posting = m_posting;
    const int missing = int(result.left.size());
    const int leftOut = m_dropAlbum.isEmpty() ? 0 : m_leftOut; // the sheet has said it already
    reset();

    if (posting && missing > 0 && result.count("cancelled") == missing) { // as the user asked
        m_hooks.notice(tr("Stopped: %Ln photos were posted to “%1”.", "", result.added).arg(title));
        return;
    }
    QString problem;
    if (posting) {
        // Turned down while the sidecar posts files dropped on a Shared Album: nothing was sent.
        problem = result.code == QLatin1String("write_busy") ? tr("Still adding the last photos. Try again in a moment.")
                                                              : postProblem(result, title);
    } else if (result.createProblem == QLatin1String("interrupted")
        || result.createProblem == QLatin1String("album_create_failed")) {
        // iCloud may have made it all the same.
        problem = tr("iCloud didn’t confirm “%1”. Check your albums before trying again.").arg(title);
    } else if (!result.createProblem.isEmpty()) {
        problem = tr("Couldn’t create “%1” in iCloud. Nothing was added.").arg(title);
    } else if (result.count("not_confirmed") > 0) {
        // Some may be in the album: the count is of all that aren't known to be, also those turned down.
        problem = (creating ? tr("Created “%1”, but iCloud didn’t confirm adding %Ln items. Check the album before trying again.",
                                 "", missing)
                            : tr("iCloud didn’t confirm adding %Ln photos to “%1”. Check the album before trying again.",
                                 "", missing)).arg(title);
    } else if (missing > 0) {
        // A drop's photos that were left out before it was sent weren't added either.
        problem = (creating ? tr("Created “%1”, but %Ln items couldn’t be added.", "", missing)
                            : tr("%Ln photos couldn’t be added to “%1”.", "", missing + leftOut)).arg(title);
    }
    if (!problem.isEmpty()) {
        // After what else is said about a sidecar that stopped, which would replace it.
        QMetaObject::invokeMethod(this, [this, problem] { m_hooks.error(problem); }, Qt::QueuedConnection);
        return;
    }
    const int waiting = int(result.waiting.size()); // the iCloud menu shows them until then
    if (posting) {
        m_hooks.notice(tr("Posted %Ln photos to “%1”.", "", result.added).arg(title));
    } else if (!creating && leftOut > 0 && result.added == 0 && waiting > 0) { // nothing was added yet
        m_hooks.notice(tr("%Ln photos will be added to “%1” later; the others were left out.", "", waiting).arg(title));
    } else if (!creating && leftOut > 0) {
        m_hooks.notice(tr("Added to “%1”; %Ln photos were left out.", "", leftOut).arg(title));
    } else if (!creating && waiting > 0) {
        m_hooks.notice((result.added > 0 ? tr("Added to “%1”; %Ln photos will be added later.", "", waiting)
                                         : tr("%Ln photos will be added to “%1” later.", "", waiting)).arg(title));
    } else if (!creating) {
        m_hooks.notice(tr("Added %Ln photos to “%1”.", "", result.added).arg(title));
    } else if (waiting > 0) {
        m_hooks.notice(tr("Created “%1”; %Ln items will be added later.", "", waiting).arg(title));
    } else if (result.added > 0) {
        m_hooks.notice(tr("Created “%1” with %Ln items.", "", result.added).arg(title));
    } else {
        m_hooks.notice(tr("Created “%1”.").arg(title));
        m_hooks.madeEmpty(result.albumId);
    }
}

QString AlbumPicker::postProblem(const AlbumWrite::Result &result, const QString &title,
                                 const QMap<QString, QString> &names) {
    const int missing = int(result.left.size()); // each line counts all that aren't known to be posted
    if (missing == 0)
        return {};
    if (result.count("not_confirmed") > 0)
        return tr("iCloud didn’t confirm posting %Ln photos to “%1”. Check the album before trying again.", "", missing).arg(title);
    if (result.count("album_full") > 0)
        return tr("“%1” is full: %Ln photos weren’t posted.", "", missing).arg(title);
    if (result.code == QLatin1String("album_unavailable"))
        return tr("“%1” doesn’t take posts any more.").arg(title);
    const auto named = std::find_if(result.left.cbegin(), result.left.cend(),
                                    [&names](const auto &left) { return names.contains(left.first); });
    if (named == result.left.cend())
        return tr("%Ln photos couldn’t be posted to “%1”.", "", missing).arg(title);
    // A file's name may be long or hold line breaks: on one line and shortened, as album titles are.
    const QString name = shortAlbumTitle(names.value(named->first));
    return missing == 1 ? tr("%1 couldn’t be posted to “%2”.").arg(name, title)
                        : tr("%1 and %Ln others couldn’t be posted to “%2”.", "", missing - 1).arg(name, title);
}

void AlbumPicker::reset() {
    m_state = State::Idle;
    m_ids.clear();
    m_leftOut = 0;
    m_albums.clear();
    m_title.clear();
    m_dropAlbum.clear();
    m_dropShared = false;
    m_dropPost.clear();
    m_creating = false;
    m_postDone = m_postTotal = 0;
    m_stopping = false;
    const bool posted = std::exchange(m_posting, false);
    emit changed();
    if (posted)
        emit postChanged();
}

} // namespace chitra
