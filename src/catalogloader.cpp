#include "catalogloader.h"

#include <QDeadlineTimer>
#include <QFileInfo>
#include <QMetaObject>

#include <climits>
#include <utility>

#include "catalogdb.h"
#include "indexworker.h"

namespace chitra {

namespace {

// Every photo of a filter, into an empty snapshot; for a search those around its town after its own. False: not all.
bool readPhotos(const CatalogDb &db, const CatalogFilter &filter, CatalogSnapshot *into, const std::function<bool()> &cancelled) {
    const auto add = [&](const GridAssetRow &row) {
        into->add(row);
        return !cancelled();
    };
    bool read = db.streamGridAssets(filter, -1, add);
    if (read && filter.hits && filter.hits->nearby) {
        into->nearbyFrom = into->size();
        into->nearbyTown = filter.hits->nearbyTown;
        CatalogFilter nearby = filter;
        nearby.hits = filter.hits->nearby;
        read = db.streamGridAssets(nearby, -1, add);
    }
    into->text.squeeze();
    into->rebuildDays();
    return read;
}

} // namespace

CatalogLoader::CatalogLoader(const QString &dbPath, QObject *parent)
    : QObject(parent), m_dbPath(dbPath) {
    // One thread, so jobs run in order and the connection is never used concurrently.
    m_pool.setMaxThreadCount(1);
    // Kept for the loader's life. A pool thread retires after 30 s idle, and a new one can be
    // handed another malloc arena, so what a load leaves there would be held twice (#138).
    m_pool.setExpiryTimeout(-1);
    m_albumPool.setMaxThreadCount(1);
}

CatalogLoader::~CatalogLoader() {
    m_minGeneration.store(INT_MAX);
    m_pool.waitForDone();
    m_albumPool.waitForDone();
    m_db.reset();
    m_albumDb.reset();
}

void CatalogLoader::startAlbumsRead(Library library) {
    m_albumLibrary.store(library);
    // A read already waiting to start will see whatever changed: don't queue another.
    if (m_albumsQueued.exchange(true))
        return;
    m_albumPool.start([this] {
        m_albumsQueued.store(false);
        if (m_minGeneration.load() == INT_MAX)
            return;
        Message m;
        m.kind = Message::Kind::Albums;
        if (!m_albumDb) {
            m_albumDb = std::make_unique<CatalogDb>(m_dbPath);
            m_albumDb->openReadOnly(&m.error);
        }
        if (m_albumDb->isOpen()) {
            m_albumDb->beginRead();
            const Library library = m_albumDb->effectiveLibrary(m_albumLibrary.load());
            const qint64 revision = m_albumDb->revision();
            if (revision == 0 || revision != m_lastAlbumsRevision || library != m_lastAlbumsLibrary) {
                m_lastAlbums = m_albumDb->listAlbums(QString(), library, &m.error);
                m_lastAlbumsLibrary = library;
                m_lastAlbumsRevision = m_albumDb->readFailed() ? 0 : revision;
            }
            m_albumDb->endRead();
            m.albums = m_lastAlbums;
        } else if (m.error.isEmpty()) {
            m.error = QStringLiteral("catalog not open");
        }
        post(std::move(m));
    });
}

bool CatalogLoader::ensureOpen(QString *error) {
    if (m_db && m_db->isOpen())
        return true;
    // The GUI's CatalogDb has already applied migrations; keep background loaders read-only (#735).
    m_db = std::make_unique<CatalogDb>(m_dbPath);
    return m_db->openReadOnly(error);
}

CatalogCounts CatalogLoader::readCounts(const CatalogFilter &filter, int total, qint64 newCutoffMs,
                                        qint64 recentSinceMs) {
    const QString sideSourceId = filter.isAlbum() ? QString() : filter.sourceId;
    const qint64 revision = m_db->revision();
    if (revision > 0 && revision == m_countsCache.revision
        && filter.library == m_countsCache.library
        && sideSourceId == m_countsCache.sideSourceId
        && newCutoffMs == m_countsCache.newCutoffMs
        && recentSinceMs == m_countsCache.recentSinceMs
        && (!filter.deletedOnly || m_countsCache.hasDeletedExpiry)) {
        CatalogCounts cached = m_countsCache.counts;
        if (!filter.deletedOnly)
            cached.deletedExpiry.clear();
        return cached;
    }

    CatalogCounts c;
    c.hasSharedLibrary = filter.library != Library::Both || m_db->hasSharedLibrary();
    // An album's counts are the library's; a source's are its own.
    CatalogFilter side;
    side.library = filter.library;
    side.sourceId = sideSourceId;
    // The view's own total stands in for the count it is; the others are read.
    const bool narrowed = filter.isAlbum() || filter.mediaKinds != 0 || filter.addedSinceMs > 0 || filter.editedOnly
        || filter.heldDeletionsOnly || filter.deletedOnly || filter.hits || filter.firstDay > 0 || filter.lastDay > 0;
    c.all = !filter.favoritesOnly && !narrowed ? total : m_db->countAssetsForFilter(side);
    CatalogFilter favorites = side;
    favorites.favoritesOnly = true;
    c.favorites = filter.favoritesOnly && !narrowed ? total : m_db->countAssetsForFilter(favorites);
    c.newSince = m_db->countNewSince(side.sourceId, newCutoffMs, &c.newestAddedMs, filter.library);
    c.wholeLibrary = filter.library == Library::Both ? c.all : m_db->countAssets(QString(), false);
    c.geo = m_db->countGeoAssets(filter.library);
    c.mediaKinds = m_db->countMediaKinds(filter.library);
    CatalogFilter recent;
    recent.library = filter.library;
    recent.addedSinceMs = recentSinceMs;
    c.recent = m_db->countAssetsForFilter(recent);
    CatalogFilter edited;
    edited.library = filter.library;
    edited.editedOnly = true;
    c.edited = m_db->countAssetsForFilter(edited);
    CatalogFilter deleted;
    deleted.library = filter.library;
    deleted.deletedOnly = true;
    c.deleted = m_db->countAssetsForFilter(deleted);
    if (filter.deletedOnly)
        c.deletedExpiry = m_db->loadDeletedExpiry();
    c.people = m_db->loadNamedPeople();
    c.sources = m_db->listSources();
    if (filter.library != Library::Both) {
        for (SourceInfo &s : c.sources) {
            if (s.kind != QLatin1String("icloud"))
                continue;
            CatalogFilter source;
            source.library = filter.library;
            source.sourceId = s.sourceId;
            s.itemCount = m_db->countAssetsForFilter(source);
        }
    }
    if (!m_db->readFailed()) // total came from this read too
        m_countsCache = {revision, filter.library, sideSourceId, newCutoffMs, recentSinceMs, filter.deletedOnly, c};
    return c;
}

void CatalogLoader::startFullLoad(int generation, const CatalogFilter &filter, qint64 newCutoffMs,
                                  qint64 recentSinceMs) {
    m_pool.start([this, generation, filter = filter, newCutoffMs, recentSinceMs]() mutable {
        if (cancelled(generation))
            return;
        QString err;
        if (!ensureOpen(&err)) {
            Message m;
            m.kind = Message::Kind::Failed;
            m.generation = generation;
            m.error = err;
            post(std::move(m));
            return;
        }
        m_db->beginRead();
        filter.library = m_db->effectiveLibrary(filter.library);
        SnapshotPtr snap = makeSnapshot();
        const LastRead complete{snap, filter, m_db->revision()}; // once every row has been read
        snap->revision = complete.revision;
        if (filter.hits) { // no index counts them by day, and there are few: all in one part
            snap->ranked = filter.hits->ranked;
            const bool read = readPhotos(*m_db, filter, snap.get(), [&] { return cancelled(generation); });
            snap->loaded = snap->size();
            snap->maxRowid = m_db->maxAssetRowid();
            Message m;
            m.kind = read ? Message::Kind::FirstPart : Message::Kind::Failed;
            m.generation = generation;
            m.hasIndex = indexworker::hasIndex(QFileInfo(m_dbPath).path());
            m.counts = readCounts(filter, snap->size(), newCutoffMs, recentSinceMs);
            m.snapshot = std::move(snap);
            m_db->endRead();
            if (!read)
                m.error = QStringLiteral("could not read the photos a search found");
            if (cancelled(generation))
                return;
            post(std::move(m));
            if (read) {
                if (!m_db->readFailed())
                    noteRead(complete);
                Message done;
                done.kind = Message::Kind::LoadDone;
                done.generation = generation;
                post(std::move(done));
            }
            return;
        }
        snap->setSkeleton(m_db->loadDayCounts(filter));
        snap->maxRowid = m_db->maxAssetRowid();
        const int total = snap->size();
        const CatalogCounts counts = readCounts(filter, total, newCutoffMs, recentSinceMs);

        int idx = 0;
        bool firstSent = false;
        bool overflow = false;
        int chunkFrom = 0;
        SnapshotPtr chunk = makeSnapshot();
        auto sendFirst = [&] {
            snap->text.startArena();
            chunk->text = snap->text;
            snap->loaded = idx;
            Message m;
            m.kind = Message::Kind::FirstPart;
            m.generation = generation;
            m.hasIndex = indexworker::hasIndex(QFileInfo(m_dbPath).path());
            m.snapshot = snap; // the GUI owns it now: never touched here again
            m.counts = counts;
            post(std::move(m));
            snap.reset();
            firstSent = true;
            chunkFrom = idx;
            if (m_afterFirstPart)
                m_afterFirstPart();
        };
        auto sendChunk = [&] {
            Message m;
            m.kind = Message::Kind::Chunk;
            m.generation = generation;
            m.from = chunkFrom;
            chunk->text.startArena(); // one arena per chunk, shared by the later ones
            SnapshotPtr next = makeSnapshot();
            next->text = chunk->text;
            m.snapshot = std::exchange(chunk, std::move(next));
            post(std::move(m));
            chunkFrom = idx;
        };
        m_db->streamGridAssets(filter, -1, [&](const GridAssetRow &row) {
            if (cancelled(generation))
                return false;
            if (idx >= total) {
                overflow = true;
                return false;
            }
            if (!firstSent) {
                snap->items[idx++] = snap->text.add(row);
                snap->noteEditedChecksum(row);
                if (idx >= kFirstPartRows)
                    sendFirst();
            } else {
                chunk->add(row);
                ++idx;
                if (chunk->size() >= kChunkRows)
                    sendChunk();
            }
            return true;
        });
        m_db->endRead();
        if (cancelled(generation))
            return;
        if (!firstSent)
            sendFirst();
        if (!chunk->isEmpty())
            sendChunk();
        Message done;
        done.kind = Message::Kind::LoadDone;
        done.generation = generation;
        done.consistent = !m_db->readFailed() && !overflow && idx == total;
        if (done.consistent)
            noteRead(complete);
        post(std::move(done));
    });
}

void CatalogLoader::noteRead(const LastRead &read) {
    m_lastRead = read;
    CatalogFilter whole;
    whole.library = read.filter.library;
    if (read.filter == whole) // a search, or another view, read since doesn't make it any less the library's
        m_libraryRead = read;
}

void CatalogLoader::startSearchInMemory(int generation, const CatalogFilter &filter, SnapshotPtr library, CatalogCounts counts,
                                        qint64 newCutoffMs, qint64 recentSinceMs) {
    m_pool.start([this, generation, filter, library = std::move(library), counts = std::move(counts), newCutoffMs, recentSinceMs]() mutable {
        if (cancelled(generation))
            return;
        // The library is what the catalog would give only while nothing was written since every row of it was read: a
        // photo deleted or hidden after the search found it, and before its batch is here, isn't in the catalog's read.
        QString err;
        const bool current = m_libraryRead.revision > 0 && m_libraryRead.snapshot.lock() == library && ensureOpen(&err)
            && m_db->revision() == m_libraryRead.revision;
        SnapshotPtr found = current ? pickHits(*library, *filter.hits, filter.firstDay, filter.lastDay) : nullptr;
        library.reset();
        if (!found) { // read the catalog, next on this thread
            startFullLoad(generation, filter, newCutoffMs, recentSinceMs);
            return;
        }
        Message first;
        first.kind = Message::Kind::FirstPart;
        first.generation = generation;
        first.hasIndex = indexworker::hasIndex(QFileInfo(m_dbPath).path());
        first.counts = std::move(counts);
        first.snapshot = std::move(found);
        if (cancelled(generation))
            return;
        // What the catalog would have given at that revision: a sync that brings nothing needn't read it again (startUpdate).
        CatalogFilter read = filter;
        read.library = m_libraryRead.filter.library; // as it was read then
        m_lastRead = {first.snapshot, read, m_libraryRead.revision};
        post(std::move(first));
        Message done;
        done.kind = Message::Kind::LoadDone;
        done.generation = generation;
        post(std::move(done));
    });
}

void CatalogLoader::startUpdate(int generation, const CatalogFilter &filter, qint64 newCutoffMs,
                                qint64 recentSinceMs, SnapshotPtr base, bool verify) {
    m_pool.start([this, generation, filter = filter, newCutoffMs, recentSinceMs, base, verify]() mutable {
        if (cancelled(generation) || !base)
            return;
        QString err;
        if (!ensureOpen(&err)) {
            Message m;
            m.kind = Message::Kind::Failed;
            m.generation = generation;
            m.error = err;
            post(std::move(m));
            return;
        }
        m_db->beginRead();
        filter.library = m_db->effectiveLibrary(filter.library);
        const qint64 revision = m_db->revision();
        if (revision > 0 && revision == m_lastRead.revision && m_lastRead.snapshot.lock() == base
            && m_lastRead.filter == filter) {
            // Nothing was written since every row of base was read.
            Message m;
            m.kind = Message::Kind::Update;
            m.generation = generation;
            m.hasIndex = indexworker::hasIndex(QFileInfo(m_dbPath).path());
            m.counts = readCounts(filter, base->size(), newCutoffMs, recentSinceMs);
            m.snapshot = base;
            m_db->endRead();
            post(std::move(m));
            return;
        }
        const qint64 maxRowid = m_db->maxAssetRowid();
        SnapshotPtr next;
        QSet<int> touched;
        bool membershipChanged = false;
        bool readAll = false;
        // Photos enter and leave an album or Recently Deleted without a new rowid, and those a
        // search found are a fixed list.
        if (filter.isAlbum() || filter.deletedOnly || filter.hits)
            verify = true;
        if (!verify) {
            // New rows only: the sidecar updates rows in place, and new rows get higher rowids
            // unless a deleted row's rowid is reused; a batch that deletes asks for verify.
            GridPhotos inserted;
            m_db->streamGridAssets(filter, base->maxRowid, [&](const GridAssetRow &row) {
                inserted.add(row);
                return !cancelled(generation);
            });
            membershipChanged = !inserted.isEmpty();
            next = inserted.isEmpty() ? makeSnapshot(*base)
                                      : mergeInserted(*base, std::move(inserted), &touched);
            // Updates, tombstones and hard deletes don't show up as new rowids; a count that
            // disagrees with the merged snapshot means one happened, so read everything.
            const int dbCount = m_db->countAssetsForFilter(filter);
            if (dbCount != next->size()) {
                verify = true;
                touched.clear();
            }
        }
        if (verify && !cancelled(generation)) {
            next = makeSnapshot();
            next->ranked = base->ranked;
            next->items.reserve(base->items.size());
            readAll = readPhotos(*m_db, filter, next.get(), [&] { return cancelled(generation); });
            next->revision = revision;
            touched = changedDays(*base, *next, &membershipChanged);
        }
        if (cancelled(generation) || !next) {
            m_db->endRead();
            return;
        }
        next->loaded = next->size();
        next->maxRowid = maxRowid;
        const CatalogCounts counts = readCounts(filter, next->size(), newCutoffMs, recentSinceMs);
        m_db->endRead();
        if (cancelled(generation))
            return;
        if (readAll && !m_db->readFailed())
            noteRead({next, filter, revision});

        Message m;
        m.kind = Message::Kind::Update;
        m.generation = generation;
        m.hasIndex = indexworker::hasIndex(QFileInfo(m_dbPath).path());
        m.counts = counts;
        m.changed = !touched.isEmpty();
        // A snapshot cut from another in memory doesn't know its photos' edits: any of them may have changed once
        // anything was written since its rows were read.
        m.editedChanged = verify && !membershipChanged
            && (base->editedHashValid ? base->editedHash != next->editedHash : base->revision == 0 || base->revision != revision);
        if (m.changed) {
            if (base->daysMonotonic() && next->daysMonotonic())
                m.runs = dayRuns(base->days, next->days, touched);
            m.reset = m.runs.isEmpty() || m.runs.size() > kMaxRuns;
        }
        m.snapshot = std::move(next);
        post(std::move(m));
    });
}

void CatalogLoader::post(Message &&msg) {
    {
        QMutexLocker locker(&m_queueMutex);
        m_queue.enqueue(std::move(msg));
        m_queueCond.wakeAll();
    }
    QMetaObject::invokeMethod(this, &CatalogLoader::deliver, Qt::QueuedConnection);
}

void CatalogLoader::deliver() {
    QQueue<Message> batch;
    {
        QMutexLocker locker(&m_queueMutex);
        batch.swap(m_queue);
    }
    while (!batch.isEmpty()) {
        Message m = batch.dequeue();
        if (m_handler)
            m_handler(std::move(m));
    }
}

bool CatalogLoader::waitAndDeliver(int timeoutMs) {
    Message first;
    {
        QMutexLocker locker(&m_queueMutex);
        const QDeadlineTimer deadline(timeoutMs);
        while (m_queue.isEmpty()) {
            if (!m_queueCond.wait(&m_queueMutex, deadline))
                return false;
        }
        first = m_queue.dequeue();
    }
    // Each later message has its own queued deliver(): they arrive through the event loop.
    if (m_handler)
        m_handler(std::move(first));
    return true;
}

} // namespace chitra
