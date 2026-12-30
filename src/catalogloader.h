// Reads the grid index off the GUI thread (F0.8) on a dedicated SQLite connection.
//
// A full load posts the day skeleton, the counts and the newest rows first (FirstPart),
// then the remaining rows in chunks, all from one WAL read snapshot. An update reads only
// rows inserted since the base snapshot (rowid delta) or, when verifying, every row, and
// posts the next snapshot plus the day runs PhotoRowModel turns into insert/remove signals.
// While CatalogDb::revision() stands still it answers from what it read last, and reads nothing.
// Results are delivered on the GUI thread, in order, through the handler.

#pragma once

#include <QMutex>
#include <QObject>
#include <QQueue>
#include <QString>
#include <QThreadPool>
#include <QWaitCondition>

#include <atomic>
#include <functional>
#include <memory>

#include "catalogsnapshot.h"

namespace chitra {

class CatalogDb;

class CatalogLoader : public QObject {
    Q_OBJECT
public:
    struct Message {
        enum class Kind { FirstPart, Chunk, LoadDone, Update, Albums, Failed };
        Kind kind = Kind::Failed;
        int generation = 0;
        // FirstPart (owned by the GUI from here on), Update. Chunk: the photos for items[from, from + size)
        // of the first part, with the text of the whole load so far.
        SnapshotPtr snapshot;
        int from = 0;
        QVector<DayRun> runs;      // Update
        bool reset = false;        // Update: too many runs, or days not comparable
        bool changed = false;      // Update: any photo added, removed or changed
        bool editedChanged = false; // Update: any edited_checksum changed (#537)
        bool consistent = true;    // LoadDone: rows matched the skeleton
        CatalogCounts counts;      // FirstPart, Update
        bool hasIndex = false;     // FirstPart, Update: the library has an image index
        QVector<AlbumInfo> albums; // Albums: every active album with live counts (unsorted)
        QString error;             // Failed, Albums (the list could not be read)
    };
    using Handler = std::function<void(Message &&)>;

    // Rows in FirstPart: enough for the first screens of any window size.
    static constexpr int kFirstPartRows = 2000;
    static constexpr int kChunkRows = 25000;
    // More runs than this and the update is applied as a reset.
    static constexpr int kMaxRuns = 256;

    explicit CatalogLoader(const QString &dbPath, QObject *parent = nullptr);
    // Tests: runs on the loader thread once a full load has posted its first part, before it
    // reads on, so a test can hold the rest of the load back.
    void setAfterFirstPart(std::function<void()> hook) { m_afterFirstPart = std::move(hook); }
    ~CatalogLoader() override;

    void setHandler(Handler handler) { m_handler = std::move(handler); }

    // recentSinceMs: Recently Added's cutoff, for its sidebar count. The filter's library
    // counts only while the catalog has a Shared Library (CatalogDb::effectiveLibrary).
    void startFullLoad(int generation, const CatalogFilter &filter, qint64 newCutoffMs, qint64 recentSinceMs);
    // The photos of a search that isn't ranked (filter.hits) from library, the whole library in memory while it is the
    // catalog's, with the counts the GUI has: no SQL (#862). If anything was written since library was read, or it lacks
    // one of them, they are read as startFullLoad reads them. library is only read.
    void startSearchInMemory(int generation, const CatalogFilter &filter, SnapshotPtr library, CatalogCounts counts,
                             qint64 newCutoffMs, qint64 recentSinceMs);
    // base must be fully loaded; it is only read.
    void startUpdate(int generation, const CatalogFilter &filter, qint64 newCutoffMs, qint64 recentSinceMs,
                     SnapshotPtr base, bool verify);
    // Reads the album list on its own thread and connection, so a full load's first
    // screen never waits for it (~115 ms at 300k photos and 100k album entries) and
    // grid updates during sync don't pay for it. Posts Albums; not tied to a view.
    void startAlbumsRead(Library library);
    // Work for older generations stops at its next row and posts nothing more.
    void cancelBefore(int generation) { m_minGeneration.store(generation); }

    // Blocks the calling (GUI) thread until a message is queued, then delivers that one
    // message; the rest follow through the event loop. Only for startup, before the window
    // exists. Returns false on timeout.
    bool waitAndDeliver(int timeoutMs);

private:
    bool ensureOpen(QString *error);
    bool ensureOpen(int generation); // or posts that load's failure
    Message message(Message::Kind kind, int generation) const;
    void postDone(int generation, bool consistent = true);
    bool cancelled(int generation) const { return generation < m_minGeneration.load(); }
    CatalogCounts readCounts(const CatalogFilter &filter, int total, qint64 newCutoffMs, qint64 recentSinceMs);
    void post(Message &&msg);
    void deliver();

    // The snapshot last read in full, and what it shows. Only a read that got every row is kept here.
    struct LastRead {
        std::weak_ptr<const CatalogSnapshot> snapshot;
        CatalogFilter filter;
        qint64 revision = 0;
    };

    // The sidebar counts at a revision of the catalog: the 10-query count pass takes ~24-50 ms.
    struct CountsCache {
        qint64 revision = 0; // 0: none yet
        Library library = Library::Both;
        QString sideSourceId;
        qint64 newCutoffMs = 0;
        qint64 recentSinceMs = 0;
        bool hasDeletedExpiry = false;
        CatalogCounts counts;
    };

    QString m_dbPath;
    std::unique_ptr<CatalogDb> m_db; // used only on the pool thread
    CountsCache m_countsCache;       // used only on the pool thread
    void noteRead(const LastRead &read); // a complete read: m_lastRead, and m_libraryRead if it is the whole library's
    LastRead m_lastRead;             // used only on the pool thread
    LastRead m_libraryRead;          // the last complete read of the whole library, which searches are taken from; ditto
    QThreadPool m_pool;
    std::unique_ptr<CatalogDb> m_albumDb; // used only on the album pool thread, as the next three
    QVector<AlbumInfo> m_lastAlbums;
    Library m_lastAlbumsLibrary = Library::Both;
    qint64 m_lastAlbumsRevision = 0; // 0: none yet
    QThreadPool m_albumPool;
    std::atomic<bool> m_albumsQueued{false};
    std::atomic<Library> m_albumLibrary{Library::Both}; // the newest request's
    std::atomic<int> m_minGeneration{0};
    Handler m_handler;
    std::function<void()> m_afterFirstPart;

    QMutex m_queueMutex;
    QWaitCondition m_queueCond;
    QQueue<Message> m_queue;
};

} // namespace chitra
