#include "townnames.h"

#include <QElapsedTimer>
#include <QVector>

#include <algorithm>
#include <utility>

#include <sys/resource.h>
#include <unistd.h>

#include "basemap.h"
#include "sqlstatement.h"

namespace chitra {

namespace {

// Rows in one transaction: a few milliseconds of writing, so the sync's writes never wait long.
constexpr int kChunk = 2000;

// A photo to name: its row in assets and where it is.
struct Photo {
    qint64 row = 0;
    double lat = 0;
    double lon = 0;
};

// Deletes these rows of asset_towns in one transaction.
bool drop(SqlConnection &db, const QVector<qint64> &rows) {
    if (!db.exec("BEGIN IMMEDIATE"))
        return false;
    SqlStatement del(db.db, "DELETE FROM asset_towns WHERE asset_row = ?1");
    const bool ok = std::all_of(rows.cbegin(), rows.cend(), [&del](qint64 row) {
        del.again();
        return del.bind(row).run();
    });
    del.again();
    return db.exec(ok ? "COMMIT" : "ROLLBACK") && ok;
}

} // namespace

namespace townnames {

Pass fill(const QString &dbPath, Basemap &basemap, const std::function<bool()> &stopped, bool tidy) {
    Pass pass;
    const auto failed = [&pass](const QString &error) {
        pass.error = error;
        return pass;
    };
    const auto stop = [&] { return pass.stopped = stopped(); };
    const QByteArray digest = basemap.labelsDigest();
    if (digest.isEmpty())
        return failed(QStringLiteral("the offline map couldn't be read"));
    SqlConnection db(dbPath, SQLITE_OPEN_READWRITE);
    if (!db.ok)
        return failed(db.error());

    // Names from another map are dropped, a chunk at a time, before the map they come from is noted.
    {
        SqlStatement map(db.db, "SELECT digest FROM asset_towns_map");
        pass.remapped = !map.next() || map.text(0).toUtf8() != digest;
        if (map.failed())
            return failed(db.error());
    }
    if (pass.remapped) {
        for (int deleted = kChunk; deleted == kChunk;) {
            if (stop())
                return pass;
            if (!db.exec("DELETE FROM asset_towns WHERE asset_row IN (SELECT asset_row FROM asset_towns LIMIT 2000)"))
                return failed(db.error());
            deleted = sqlite3_changes(db.db);
            pass.removed += deleted;
        }
        if (!db.exec("BEGIN IMMEDIATE"))
            return failed(db.error());
        const bool ok = db.exec("DELETE FROM asset_towns_map")
            && SqlStatement(db.db, "INSERT INTO asset_towns_map (digest) VALUES (?1)").bind(digest).run();
        const QString error = db.error();
        if (!db.exec(ok ? "COMMIT" : "ROLLBACK") || !ok)
            return failed(error);
    }

    // The names of photos that are gone or deleted in iCloud, or have no location now. No read trusts them: dropped once in a while,
    // as this costs a read of every name.
    QVector<qint64> gone;
    if (tidy) {
        SqlStatement scan(db.db, "SELECT t.asset_row FROM asset_towns t WHERE NOT EXISTS (SELECT 1 FROM assets a "
                                 "WHERE a.rowid = t.asset_row AND a.is_deleted = 0 AND a.latitude IS NOT NULL AND a.longitude IS NOT NULL)");
        while (scan.next())
            gone.append(scan.integer(0));
        if (scan.failed())
            return failed(db.error());
    }
    for (qsizetype at = 0; at < gone.size(); at += kChunk) {
        if (stop())
            return pass;
        if (!drop(db, gone.mid(at, kChunk)))
            return failed(db.error());
        pass.removed += std::min<qsizetype>(kChunk, gone.size() - at);
    }

    // The photos to name, read once: a query for each chunk would go over the library for each one. By the index
    // of locations, which has all but the source, so only a photo that needs a name has its row read.
    QVector<Photo> todo;
    {
        SqlStatement find(db.db, "SELECT a.rowid, a.latitude, a.longitude FROM assets a INDEXED BY idx_assets_geo "
                                 "LEFT JOIN asset_towns t ON t.asset_row = a.rowid CROSS JOIN assets s ON s.rowid = a.rowid "
                                 "WHERE a.is_deleted = 0 AND a.latitude IS NOT NULL AND a.longitude IS NOT NULL "
                                 "AND (t.town IS NULL OR t.latitude != a.latitude OR t.longitude != a.longitude) "
                                 "AND s.source_id IN (SELECT source_id FROM sources WHERE kind = 'icloud')");
        while (find.next()) {
            todo.append({find.integer(0), find.real(1), find.real(2)});
            if (todo.size() % kChunk == 0 && stop())
                return pass;
        }
        if (find.failed())
            return failed(db.error());
    }
    std::sort(todo.begin(), todo.end(), [](const Photo &a, const Photo &b) { return a.row < b.row; });

    // A chunk at a time, in the order of their rows: named outside any transaction, and written while each is
    // still where it was read. One that moved, or came, meanwhile is for the pass the sync asks for.
    SqlStatement write(db.db, "INSERT OR REPLACE INTO asset_towns (asset_row, latitude, longitude, town) SELECT ?1, ?2, ?3, ?4 "
                              "WHERE EXISTS (SELECT 1 FROM assets WHERE rowid = ?1 AND latitude = ?2 AND longitude = ?3)");
    QVector<QString> towns;
    towns.reserve(kChunk);
    for (qsizetype at = 0; at < todo.size(); at += kChunk) {
        if (stop())
            return pass;
        const qsizetype end = std::min<qsizetype>(at + kChunk, todo.size());
        towns.clear();
        for (qsizetype i = at; i < end; ++i)
            towns.append(basemap.nearestTownName(todo[i].lat, todo[i].lon));
        if (stop())
            return pass;
        if (!db.exec("BEGIN IMMEDIATE"))
            return failed(db.error());
        bool ok = true;
        for (qsizetype i = at; ok && i < end; ++i) {
            write.again();
            ok = write.bind(todo[i].row, todo[i].lat, todo[i].lon, towns[i - at]).run();
            pass.named += sqlite3_changes(db.db);
        }
        write.again();
        const QString error = ok ? QString() : db.error();
        if (!db.exec(ok ? "COMMIT" : "ROLLBACK") || !ok)
            return failed(ok ? db.error() : error);
    }
    return pass;
}

} // namespace townnames

TownNames::TownNames(const QString &dbPath, QObject *parent) : QObject(parent), m_dbPath(dbPath) {
    m_pool.setMaxThreadCount(1);
    m_pool.setExpiryTimeout(1000);
    // After the batches of a sync have come, not after each of them.
    m_timer.setSingleShot(true);
    m_timer.setInterval(3000);
    connect(&m_timer, &QTimer::timeout, this, &TownNames::run);
}

TownNames::~TownNames() {
    ++m_generation;
    m_pool.waitForDone();
}

void TownNames::consider() {
    if (m_running)
        m_again = true;
    else
        m_timer.start();
}

void TownNames::forget() {
    ++m_generation;
    m_timer.stop();
    m_again = false;
}

void TownNames::run() {
    m_running = true;
    m_again = false;
    // The first pass of each run drops the names of photos that are gone; the others only name.
    m_pool.start([this, generation = m_generation.load(), dbPath = m_dbPath, tidy = !std::exchange(m_tidied, true)] {
        // The lowest priority, of this thread alone: the window and the sync come first. (Qt's thread priorities
        // change nothing under Linux's default scheduling.)
        setpriority(PRIO_PROCESS, pid_t(gettid()), 19);
        QElapsedTimer took;
        took.start();
        townnames::Pass pass;
        {
            // Loaded for the pass only: none of the map stays in memory between them.
            Basemap basemap;
            pass = townnames::fill(dbPath, basemap, [this, generation] { return generation != m_generation; }, tidy);
        }
        const qint64 ms = took.elapsed();
        QMetaObject::invokeMethod(this, [this, pass, ms] {
            m_running = false;
            if (!pass.error.isEmpty())
                emit logged(QStringLiteral("Naming the towns of photos failed: %1").arg(pass.error));
            else if (pass.named > 0 || pass.removed > 0)
                emit logged(QStringLiteral("Named the towns of %1 photos, dropped %2 names%3 (%4 ms).")
                                .arg(pass.named)
                                .arg(pass.removed)
                                .arg(pass.remapped && pass.removed > 0 ? QStringLiteral(" of another map") : QString())
                                .arg(ms));
            if (pass.named > 0 || pass.removed > 0)
                emit changed();
            if (std::exchange(m_again, false))
                m_timer.start();
        }, Qt::QueuedConnection);
    });
}

} // namespace chitra
