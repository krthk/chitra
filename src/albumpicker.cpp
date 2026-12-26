#include "albumpicker.h"

#include <QCoreApplication>
#include <QPointer>
#include <QThreadPool>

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
}

QString AlbumPicker::blocked() const {
    return m_hooks.canAlbums() ? QString() : tr("Connecting to iCloud…");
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

bool AlbumPicker::addDropped(const QString &albumId, const Target &target) {
    if (m_state == State::Checking) { // an earlier drop's photos are being looked up
        m_hooks.notice(tr("Still adding the last photos. Try again in a moment."));
        return false;
    }
    if (stillAdding() || m_state != State::Idle)
        return false;
    m_state = State::Checking;
    m_leftOut = target.leftOut;
    m_dropAlbum = albumId;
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
    m_albums = m_hooks.albums();
    m_state = State::Asking;
    if (!m_dropAlbum.isEmpty()) {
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
    for (const QVariant &value : std::as_const(m_albums)) {
        const QVariantMap album = value.toMap();
        if (album.value(QStringLiteral("albumId")).toString() != albumId)
            continue;
        const QString title = album.value(QStringLiteral("title")).toString();
        if (m_write.add(albumId, m_ids))
            sent(title, false, tr("Adding %Ln photos to “%1”…", "", count()).arg(title));
        return;
    }
}

void AlbumPicker::create(const QString &title) {
    const QString name = title.trimmed();
    if (m_state != State::Asking || !titleOk(name) || !m_hooks.canAlbums())
        return;
    if (m_write.create(name, m_ids)) {
        if (m_ids.isEmpty())
            m_hooks.makingEmpty();
        sent(name, true, tr("Creating “%1” in iCloud…").arg(name));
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
    const bool creating = m_creating;
    const int missing = int(result.left.size());
    const int leftOut = m_dropAlbum.isEmpty() ? 0 : m_leftOut; // the sheet has said it already
    reset();

    QString problem;
    if (result.createProblem == QLatin1String("interrupted")
        || result.createProblem == QLatin1String("album_create_failed")) {
        // iCloud may have made it all the same.
        problem = tr("iCloud didn’t confirm “%1”. Check your albums before trying again.").arg(title);
    } else if (!result.createProblem.isEmpty()) {
        problem = tr("Couldn’t create “%1” in iCloud. Nothing was added.").arg(title);
    } else if (result.unconfirmed > 0) {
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
    if (!creating && leftOut > 0) {
        m_hooks.notice(tr("Added to “%1”; %Ln photos were left out.", "", leftOut).arg(title));
    } else if (!creating) {
        m_hooks.notice(tr("Added %Ln photos to “%1”.", "", result.added).arg(title));
    } else if (result.added > 0) {
        m_hooks.notice(tr("Created “%1” with %Ln items.", "", result.added).arg(title));
    } else {
        m_hooks.notice(tr("Created “%1”.").arg(title));
        m_hooks.madeEmpty(result.albumId);
    }
}

void AlbumPicker::reset() {
    m_state = State::Idle;
    m_ids.clear();
    m_leftOut = 0;
    m_albums.clear();
    m_title.clear();
    m_dropAlbum.clear();
    m_creating = false;
    emit changed();
}

} // namespace chitra
