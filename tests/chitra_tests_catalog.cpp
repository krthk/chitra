// Core tests: catalog. Run with `chitra_tests CatalogTests [testFunction...]`.
#include "chitra_test_support.h"
#include "source_dir.h"
#include "indexjob.h"
#include "mapcontroller.h"
#include "previewpreparation.h"
#include "searchcontroller.h"
#include "syncbridge.h"

#include <random>

QStringList burstLines(const chitra::BurstCounts &counts) {
    QStringList lines;
    for (const auto &[what, of] : {std::pair("folded", &counts.folded), std::pair("whole", &counts.whole)}) {
        for (auto it = of->cbegin(); it != of->cend(); ++it)
            lines << QStringLiteral("burst %1 %2 %3").arg(it.key(), what).arg(it.value());
    }
    return lines;
}

// What a CatalogLoader shows of a library, kept up to date as the app does.
struct LoadedLibrary {
    struct Shown {
        QStringList photos;
        QStringList albums;
        QList<qint64> counts;
        bool operator==(const Shown &o) const { return photos == o.photos && albums == o.albums && counts == o.counts; }
    };

    explicit LoadedLibrary(const QString &dbPath) : loader(dbPath) {
        loader.setHandler([this](chitra::CatalogLoader::Message &&m) {
            using Kind = chitra::CatalogLoader::Message::Kind;
            if (m.kind == Kind::Albums) {
                albums = m.albums;
                ++albumReads;
                return;
            }
            if (m.kind == Kind::FirstPart)
                model.resetSnapshot(m.snapshot);
            else if (m.kind == Kind::Chunk)
                model.fillLoaded(m.from, *m.snapshot);
            else if (m.kind == Kind::Update && m.changed)
                model.applyUpdate(m.snapshot, m.runs, m.reset);
            else if (m.kind == Kind::Update)
                model.adoptEquivalentSnapshot(m.snapshot);
            if (m.kind == Kind::FirstPart || m.kind == Kind::Update)
                counts = m.counts;
            if (m.kind == Kind::LoadDone || m.kind == Kind::Update)
                ++done;
        });
    }
    void open(const chitra::CatalogFilter &filter = {}) {
        loader.startFullLoad(1, filter, 1, 1);
        loader.startAlbumsRead(filter.library);
        QVERIFY(waitFor(1, 1));
    }
    void show(const chitra::CatalogFilter &filter) { // another view, as when the user picks one
        const int before = done, albumsBefore = albumReads;
        loader.startFullLoad(1, filter, 1, 1);
        loader.startAlbumsRead(filter.library);
        QVERIFY(waitFor(before + 1, albumsBefore + 1));
    }
    void idle(const chitra::CatalogFilter &filter = {}) { // as when a sync ends
        const int before = done, albumsBefore = albumReads;
        loader.startAlbumsRead(filter.library);
        loader.startUpdate(1, filter, 1, 1, model.snapshot(), true);
        QVERIFY(waitFor(before + 1, albumsBefore + 1));
    }
    bool waitFor(int reads, int albumLists) { // at once, where a QTRY_ macro looks every 50 ms
        while (done < reads || albumReads < albumLists) {
            if (!loader.waitAndDeliver(10000))
                return false;
        }
        return done == reads && albumReads == albumLists;
    }
    Shown shown() const {
        Shown out;
        for (int i = 0; i < model.totalAssets(); ++i) {
            const chitra::LightAsset a = model.assetDetail(i);
            out.photos << QStringList{a.compositeKey(), a.zoneName, a.filename, a.thumbChecksum, a.editedChecksum,
                                      a.originalChecksum, QString::number(a.captureEpochMs), QString::number(a.addedEpochMs),
                                      QString::number(a.tzOffsetSec), QString::number(a.localDay), QString::number(a.flags),
                                      QString::number(a.durationSec), QString::number(a.width), QString::number(a.height)}.join('|');
        }
        for (const chitra::AlbumInfo &a : albums)
            out.albums << QStringLiteral("%1|%2|%3|%4|%5|%6|%7|%8|%9|%10|%11|%12|%13").arg(a.sourceId, a.albumId, a.zoneName,
                              a.kind, a.title, a.parentId).arg(a.position).arg(a.sortAscending).arg(a.coverAssetId)
                              .arg(a.itemCount).arg(a.lastUpdatedEpochMs).arg(a.remoteUpdatedEpochMs).arg(a.canPost);
        const chitra::CatalogCounts &c = counts;
        out.counts = {c.hasSharedLibrary, c.wholeLibrary, c.all, c.favorites, c.newSince, c.newestAddedMs, c.geo, c.recent,
                      c.edited, c.deleted, c.deletedExpiry.size(), c.sources.size(), c.people.size()};
        for (int n : c.mediaKinds)
            out.counts << n;
        for (const chitra::SourceInfo &source : c.sources) {
            out.counts << source.itemCount << source.lastOpenedEpochMs;
            out.albums << QStringList{source.sourceId, source.kind, source.label, source.configJson}.join('|');
        }
        for (const chitra::NamedPerson &person : c.people)
            out.albums << QStringList{person.id, person.name, person.crop, person.cropVersion, QString::number(person.pet)}.join('|');
        QStringList expiry;
        for (auto it = c.deletedExpiry.cbegin(); it != c.deletedExpiry.cend(); ++it)
            expiry << it.key() + ' ' + QString::number(it.value());
        expiry << burstLines(c.burstCounts);
        expiry.sort(); // a hash's order
        out.albums << expiry;
        return out;
    }
    // What a library opened afresh shows.
    static Shown freshlyShown(const QString &dbPath, const chitra::CatalogFilter &filter = {}) {
        LoadedLibrary again(dbPath);
        again.open(filter);
        return again.shown();
    }

    chitra::PhotoRowModel model;
    chitra::CatalogCounts counts;
    QVector<chitra::AlbumInfo> albums;
    int done = 0;
    int albumReads = 0;
    chitra::CatalogLoader loader; // last: gone before what its handler fills
};

// The catalog through a connection of its own, as another process has it.
class RawCatalog {
public:
    explicit RawCatalog(const QString &path) {
        if (sqlite3_open(QFile::encodeName(path).constData(), &m_db) != SQLITE_OK)
            m_db = nullptr;
        else
            sqlite3_busy_timeout(m_db, 5000);
    }
    ~RawCatalog() { sqlite3_close(m_db); }
    RawCatalog(const RawCatalog &) = delete;
    RawCatalog &operator=(const RawCatalog &) = delete;

    bool ok() const { return m_db != nullptr; }
    bool exec(const QByteArray &sql) { return m_db && sqlite3_exec(m_db, sql.constData(), nullptr, nullptr, nullptr) == SQLITE_OK; }
    // The first column of each row, as text.
    QStringList column(const QByteArray &sql) const {
        QStringList out;
        sqlite3_stmt *stmt = nullptr;
        if (m_db && sqlite3_prepare_v2(m_db, sql.constData(), -1, &stmt, nullptr) == SQLITE_OK) {
            while (sqlite3_step(stmt) == SQLITE_ROW)
                out << QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)));
        }
        sqlite3_finalize(stmt);
        return out;
    }
    qint64 number(const QByteArray &sql) const { return column(sql).value(0, "-1").toLongLong(); }
    // Every column of the first row, as text.
    QStringList row(const QByteArray &sql) const {
        QStringList out;
        sqlite3_stmt *stmt = nullptr;
        if (m_db && sqlite3_prepare_v2(m_db, sql.constData(), -1, &stmt, nullptr) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW) {
            for (int i = 0; i < sqlite3_column_count(stmt); ++i)
                out << QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, i)));
        }
        sqlite3_finalize(stmt);
        return out;
    }
    QStringList columns(const QString &table) const {
        return column("SELECT name FROM pragma_table_info('" + table.toUtf8() + "') ORDER BY cid");
    }
    // Every row of these tables, every column, as SQL literals.
    QString dump(const QStringList &tables) const {
        QString out;
        for (const QString &table : tables)
            out += table + ":\n" + column("SELECT " + literals(table) + " FROM " + table.toUtf8() + " ORDER BY 1").join('\n') + '\n';
        return out;
    }
    QByteArray literals(const QString &table) const {
        QByteArrayList quoted;
        for (const QString &c : columns(table))
            quoted << "quote(\"" + c.toUtf8() + "\")";
        return quoted.join(" || ',' || ");
    }

private:
    sqlite3 *m_db = nullptr;
};

const chitra::Library kLibraries[] = {chitra::Library::Both, chitra::Library::Personal, chitra::Library::Shared};

// A catalog with rows in every table and something for every view, count, album, place and preview to show:
// Shared Library and Shared Album photos, favorites, edits, videos, places, Recently Deleted, held deletions,
// a photo iCloud lists no picture for, a burst, named people with faces, and what was downloaded.
bool seedEveryTable(const QString &dbPath) {
    const QVector<SyncRow> rows = syncRows("a", QDate(2026, 11, 30), 4, 6);
    if (!seedICloudCatalog(dbPath, rows))
        return false;
    const auto id = [&](int i) { return "'" + rows[i].id.toUtf8() + "'"; };
    QByteArray sql =
        "UPDATE assets SET latitude = 10 + rowid, longitude = 20, added_epoch_ms = 1000 * rowid, media_kinds = rowid % 4;"
        "UPDATE assets SET is_favorite = 1 WHERE rowid % 3 = 0;"
        "UPDATE assets SET zone_name = 'SharedSync-1' WHERE rowid % 4 = 1;"
        "UPDATE assets SET has_adjustments = 1, edited_checksum = 'e' WHERE asset_id IN (" + id(2) + ", " + id(9) + ");"
        "UPDATE assets SET is_deleted = 1, in_recently_deleted = 1, expunge_epoch_ms = 99 WHERE asset_id IN (" + id(3) + ", " + id(10) + ");"
        "UPDATE assets SET is_hidden = 1 WHERE asset_id = " + id(11) + ";"
        "UPDATE assets SET burst_id = 'b', media_kinds = 64, burst_top = asset_id = " + id(18) + ", is_hidden = 2 * (asset_id = " + id(19) + ") WHERE asset_id IN ("
            + id(18) + ", " + id(19) + ", " + id(20) + ");"
        "UPDATE assets SET duration_ms = 61000 WHERE asset_id = " + id(4) + ";"
        "UPDATE masters SET item_type = 'video' WHERE master_id = 'm-' || " + id(4) + ";"
        "UPDATE masters SET thumb_checksum = '', medium_checksum = '' WHERE master_id = 'm-' || " + id(5) + ";"
        "UPDATE masters SET filename = 'Screenshot 1.png' WHERE master_id = 'm-' || " + id(6) + ";"
        "INSERT INTO sources (source_id, kind, label) VALUES ('icloud_shared', 'icloud_shared', 'Shared');"
        "INSERT INTO masters (source_id, master_id, filename, thumb_checksum) VALUES ('icloud_shared', 's', 's.JPG', 't-s');"
        "INSERT INTO assets (source_id, asset_id, master_id, zone_name, local_day, latitude, longitude, added_epoch_ms)"
        " VALUES ('icloud_shared', 's', 's', 'S1', 20261129, 1, 2, 5);"
        "INSERT INTO albums (source_id, album_id, title, item_count, cover_asset_id) VALUES ('icloud', 'A', 'Trip', 2, " + id(7) + ");"
        "INSERT INTO albums (source_id, album_id, title, kind) VALUES ('icloud_shared', 'S1', 'Friends', 'shared');"
        "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'A', " + id(7) + "), ('icloud', 'A', "
            + id(13) + "), ('icloud_shared', 'S1', 's');"
        "INSERT INTO people (source_id, person_id, full_name, display_name) VALUES ('icloud', 'p', 'Ada', ''), ('icloud', 'q', '', 'Bo');"
        "INSERT INTO people (source_id, person_id, merge_target) VALUES ('icloud', 'r', 'p');"
        "INSERT INTO face_crops (source_id, crop_id, person_id, checksum, cached) VALUES ('icloud', 'c1', 'p', 'x', 1),"
            " ('icloud', 'c2', 'r', 'y', 1), ('icloud', 'c3', 'q', 'z', 0);"
        "INSERT INTO pending_deletions (source_id, asset_id, held) VALUES ('icloud', " + id(14) + ", 1), ('icloud', " + id(15) + ", 0);"
        "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('t-' || " + id(0) + ", 'thumb', 'a'),"
            " ('t-' || " + id(0) + ", 'preview', 'b'), ('t-' || " + id(1) + ", 'preview', 'c'), ('icloud|' || " + id(5) + ", 'thumb', 'd'),"
            " ('o-' || " + id(1) + ", 'original', 'e');"
        "INSERT INTO sync_zones (source_id, zone_name, sync_token) VALUES ('icloud', 'PrimarySync', 't');"
        "INSERT INTO asset_details (source_id, asset_id, camera_make) VALUES ('icloud', " + id(0) + ", 'Make');"
        "INSERT INTO asset_faces (source_id, asset_id, n, person_id, center_x, center_y, size) VALUES ('icloud', " + id(0) + ", 0, 'p', 0.5, 0.5, 0.1);"
        "INSERT INTO asset_towns (asset_row, latitude, longitude, town) VALUES (1, 11, 20, 'Town');"
        "INSERT INTO asset_towns_map (digest) VALUES ('d');"
        "INSERT INTO library_members (member, user_id, given_name, family_name, is_me) VALUES (1, '_ada', 'Ada', 'Example', 0),"
            " (2, '_bo', 'Bo', '', 1), (3, '_eve', '', '', 0);"
        "INSERT INTO asset_contributors (asset_row, member) SELECT rowid, 1 FROM assets WHERE asset_id IN (" + id(0) + ", " + id(2) + ")"
            " UNION ALL SELECT rowid, 2 FROM assets WHERE asset_id IN (" + id(1) + ", " + id(2) + ")"
            " UNION ALL SELECT rowid, 3 FROM assets WHERE asset_id IN (" + id(2) + ", " + id(3) + ");"
        "INSERT INTO upload_queue (path, album_id, created_ms) VALUES ('/f.jpg', 'A', 1);"
        "INSERT INTO album_adds_waiting (album_id, asset_id, queued_epoch_ms) VALUES ('A', " + id(16) + ", 1);"
        "INSERT INTO album_removals (source_id, album_id, asset_id) VALUES ('icloud', 'A', " + id(17) + ");"
        "INSERT INTO shared_posts_waiting (album_id, asset_id, queued_epoch_ms) VALUES ('S1', 'upload-1', 1);";
    if (!execSql(dbPath, sql))
        return false;
    // Every table has a row: one that is added later gets one here too, or a check below says so.
    RawCatalog raw(dbPath);
    for (const QString &table : raw.column("SELECT name FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite_%'")) {
        if (raw.number("SELECT COUNT(*) FROM " + table.toUtf8()) == 0) {
            qWarning("seedEveryTable: no row in %s", qPrintable(table));
            return false;
        }
    }
    return true;
}

// Every kind of view the grid shows, in each library.
QVector<chitra::CatalogFilter> everyKindOfView() {
    QVector<chitra::CatalogFilter> views(14);
    views[1].sourceId = "icloud";
    views[2].favoritesOnly = true;
    views[3].mediaKinds = 1;
    views[4].addedSinceMs = 5000;
    views[5].editedOnly = true;
    views[6].heldDeletionsOnly = true;
    views[7].deletedOnly = true;
    views[8].albumSourceId = "icloud";
    views[8].albumId = "A";
    views[9].albumSourceId = "icloud_shared";
    views[9].albumId = "S1";
    auto hits = std::make_shared<chitra::SearchHits>();
    hits->keys.add("icloud", "a-0000-000");
    hits->keys.add("icloud", "a-0001-002");
    hits->keys.add("icloud_shared", "s");
    hits->ranked = true;
    views[10].hits = hits;
    views[11].firstDay = 20261129;
    views[12].sourceId = "icloud_shared";
    views[13].mediaKinds = chitra::MediaBurst;
    QVector<chitra::CatalogFilter> out;
    for (const chitra::Library library : kLibraries) {
        for (chitra::CatalogFilter view : views) {
            view.library = library;
            out << view;
        }
    }
    return out;
}

// What each read that the app keeps while the revision stands still gives, every field of it, read afresh.
QString everythingKeptByRevision(const QString &dbPath) {
    chitra::CatalogDb db(dbPath);
    if (!db.open())
        return QStringLiteral("not open");
    QStringList out;
    const auto geo = [](const chitra::GeoAsset &g) {
        return QStringLiteral("%1|%2|%3|%4|%5|%6|%7|%8").arg(g.sourceId, g.assetId, g.filename)
            .arg(g.captureEpochMs).arg(g.latitude).arg(g.longitude).arg(g.flags).arg(g.localDay);
    };
    db.beginRead();
    out << QString::number(db.hasSharedLibrary()) << QString::number(db.countAssets());
    for (const chitra::SourceInfo &s : db.listSources(true))
        out << QStringLiteral("source %1|%2|%3|%4|%5|%6").arg(s.sourceId, s.kind, s.label, s.configJson)
                   .arg(s.lastOpenedEpochMs).arg(s.itemCount);
    for (const chitra::NamedPerson &p : db.loadNamedPeople())
        out << QStringLiteral("person %1|%2|%3|%4|%5").arg(p.id, p.name, p.crop, p.cropVersion).arg(p.pet);
    const QHash<QString, qint64> expiry = db.loadDeletedExpiry();
    QStringList expiring;
    for (auto it = expiry.cbegin(); it != expiry.cend(); ++it)
        expiring << QStringLiteral("expiry %1 %2").arg(it.key()).arg(it.value());
    expiring << burstLines(db.loadBurstCounts());
    expiring.sort(); // a hash's order
    out << expiring;
    for (const chitra::Library chosen : kLibraries) {
        const chitra::Library library = db.effectiveLibrary(chosen);
        qint64 newest = 0;
        out << QStringLiteral("library %1: %2 new %3 %4 geo %5").arg(int(chosen)).arg(int(library))
                   .arg(db.countNewSince(QString(), 3000, &newest, library)).arg(newest).arg(db.countGeoAssets(library));
        for (int n : db.countMediaKinds(library))
            out << QString::number(n);
        for (const chitra::AlbumInfo &a : db.listAlbums(QString(), library))
            out << QStringLiteral("album %1|%2|%3|%4|%5|%6|%7|%8|%9|%10|%11|%12|%13").arg(a.sourceId, a.albumId, a.zoneName,
                       a.kind, a.title, a.parentId).arg(a.position).arg(a.sortAscending).arg(a.coverAssetId).arg(a.itemCount)
                       .arg(a.lastUpdatedEpochMs).arg(a.remoteUpdatedEpochMs).arg(a.canPost);
        for (const chitra::GeoAsset &g : db.loadGeoAssets(library))
            out << "place " + geo(g);
    }
    for (chitra::CatalogFilter filter : everyKindOfView()) {
        filter.library = db.effectiveLibrary(filter.library);
        out << QStringLiteral("view count %1").arg(db.countAssetsForFilter(filter));
        for (const auto &[day, n] : db.loadDayCounts(filter))
            out << QStringLiteral("day %1 %2").arg(day).arg(n);
        db.streamGridAssets(filter, -1, [&](const chitra::GridAssetRow &r) {
            const chitra::GridAsset &g = r.asset;
            out << QStringLiteral("photo %1|%2|%3|%4|%5|%6|%7|%8|%9|%10|%11|%12|%13|%14")
                       .arg(QString::fromUtf8(r.sourceId.data(), qsizetype(r.sourceId.size())),
                            QString::fromUtf8(r.assetId.data(), qsizetype(r.assetId.size())),
                            QString::fromUtf8(r.filename.data(), qsizetype(r.filename.size())),
                            QString::fromUtf8(r.thumbChecksum.data(), qsizetype(r.thumbChecksum.size())),
                            QString::fromUtf8(r.editedChecksum.data(), qsizetype(r.editedChecksum.size())))
                       .arg(g.captureEpochMs).arg(qint64(g.addedEpochMs)).arg(g.localDay).arg(g.width).arg(g.height)
                       .arg(g.durationSec).arg(g.flags).arg(g.tzQuarterHours);
            return true;
        });
    }
    db.endRead();
    return out.join('\n');
}

// One write as some writer could make it: to a random column of a random row of a random table, a row gone, or
// a row more. Of the cache only what is written to it: a download, a removal, a use.
QByteArray randomWrite(const RawCatalog &raw, const QStringList &tables, std::mt19937 &rng) {
    const QString table = tables.at(int(rng() % tables.size()));
    const QByteArray t = table.toUtf8();
    if (table == "cache_entries") {
        const QStringList keys = raw.column("SELECT 't-' || asset_id FROM assets UNION SELECT 'icloud|' || asset_id FROM assets "
                                            "UNION SELECT 'o-' || asset_id FROM assets ORDER BY 1");
        const char *tiers[] = {"thumb", "preview", "preview_source", "display", "original", "video"};
        const QByteArray key = "'" + keys.at(int(rng() % keys.size())).toUtf8() + "'", tier = QByteArray("'") + tiers[rng() % 6] + "'";
        switch (rng() % 3) {
        case 0:
            return "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms) VALUES (" + key + ", " + tier
                + ", 'p" + QByteArray::number(rng() % 9) + "', 5, 7) ON CONFLICT(cache_key, tier) DO UPDATE SET rel_path = "
                  "excluded.rel_path, size_bytes = excluded.size_bytes, last_access_epoch_ms = excluded.last_access_epoch_ms;";
        case 1:
            return "DELETE FROM cache_entries WHERE cache_key = " + key + " AND tier = " + tier + ";";
        default:
            return "UPDATE cache_entries SET last_access_epoch_ms = MAX(last_access_epoch_ms, 9) WHERE cache_key = " + key + ";";
        }
    }
    const qint64 count = raw.number("SELECT COUNT(*) FROM " + t);
    if (count <= 0)
        return {};
    const QStringList columns = raw.columns(table);
    const QStringList keyColumns = raw.column("SELECT name FROM pragma_table_info('" + t + "') WHERE pk > 0 ORDER BY pk");
    const auto rowAt = [&](qint64 n) { // its literals, column by column, and the rowid if it has no key
        QByteArrayList selected;
        for (const QString &c : columns)
            selected << "quote(\"" + c.toUtf8() + "\")";
        if (keyColumns.isEmpty())
            selected << "rowid";
        return raw.row("SELECT " + selected.join(", ") + " FROM " + t + " LIMIT 1 OFFSET " + QByteArray::number(n));
    };
    const QStringList row = rowAt(qint64(rng() % quint64(count)));
    QByteArray where;
    if (keyColumns.isEmpty()) {
        where = "rowid = " + row.last().toUtf8();
    } else {
        QByteArrayList parts;
        for (const QString &k : keyColumns)
            parts << "\"" + k.toUtf8() + "\" = " + row.at(columns.indexOf(k)).toUtf8();
        where = parts.join(" AND ");
    }
    const auto changed = [&](int column) -> QByteArray {
        switch (rng() % 5) {
        case 0: // what another row has there
            return rowAt(qint64(rng() % quint64(count))).at(column).toUtf8();
        case 1:
            return "NULL";
        case 2:
            return QByteArray::number(int(rng() % 3) - 1);
        case 3:
            return "'" + QByteArray::number(int(rng() % 3)) + "'";
        default:
            return "(" + row.at(column).toUtf8() + " || 'x')";
        }
    };
    switch (rng() % 6) {
    case 0:
        return "DELETE FROM " + t + " WHERE " + where + ";";
    case 1: { // the same row under another key
        QByteArrayList values;
        for (int i = 0; i < columns.size(); ++i) {
            const QByteArray v = row.at(i).toUtf8();
            values << (keyColumns.contains(columns.at(i)) ? (v.startsWith('\'') ? "(" + v + " || '~" + QByteArray::number(rng() % 50) + "')"
                                                                                : QByteArray("NULL"))
                                                          : v);
        }
        QByteArrayList names;
        for (const QString &c : columns)
            names << "\"" + c.toUtf8() + "\"";
        return "INSERT INTO " + t + " (" + names.join(", ") + ") VALUES (" + values.join(", ") + ");";
    }
    default: {
        const int i = int(rng() % columns.size());
        const QByteArray value = changed(i);
        return "UPDATE " + t + " SET \"" + columns.at(i).toUtf8() + "\" = " + value + " WHERE " + where + ";";
    }
    }
}

class CatalogTests : public ChitraTestBase {
    Q_OBJECT

private slots:
    void catalogDbWalAndQueries() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QString err;
        QVERIFY2(db.open(&err), qPrintable(err));

        QVERIFY(db.upsertSource({"icloud", "icloud", "Photos", {}}));

        QVector<chitra::LightAsset> items;
        for (int i = 0; i < 3; ++i) {
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = QString("a%1").arg(i);
            a.filename = QString("IMG_%1.JPG").arg(i);
            a.captureEpochMs = 1700000000000LL + i * 86400000LL;
            a.addedEpochMs = 1700000000000LL + i * 1000LL;
            a.localDay = 20261201 + i;
            a.flags = i == 1 ? chitra::FlagFavorite : chitra::FlagNone;
            items.push_back(a);
        }
        QVERIFY(fixtures::seedAssets(db, "icloud", items));

        const auto loaded = db.loadLightAssets("icloud", false);
        QCOMPARE(loaded.size(), 3);
        // Ordered newest-first.
        QCOMPARE(loaded[0].assetId, QString("a2"));
        QCOMPARE(loaded[2].assetId, QString("a0"));

        const auto favs = db.loadLightAssets("icloud", true);
        QCOMPARE(favs.size(), 1);
        QCOMPARE(favs[0].assetId, QString("a1"));
        QCOMPARE(db.countNewSince("icloud", 1700000000500LL), 2);
        qint64 newestAdded = 0;
        QCOMPARE(db.countNewSince("icloud", 1700000000500LL, &newestAdded), 2);
        QCOMPARE(newestAdded, 1700000002000LL);
        QCOMPARE(db.countNewSince("icloud", newestAdded, &newestAdded), 0);
        QCOMPARE(newestAdded, 0);
    }

    void photoRowModelScalesToFiftyThousandAssets() {
        QVector<chitra::LightAsset> items;
        items.reserve(50000);
        for (int i = 0; i < 50000; ++i) {
            auto a = fixtures::asset(QString::number(i));
            const int dayOffset = i / 50; // 1,000 distinct days
            const QDate d = QDate(2026, 12, 9).addDays(-dayOffset);
            a.localDay = d.year() * 10000 + d.month() * 100 + d.day();
            a.captureEpochMs = QDateTime(d, QTime(12, 0)).toMSecsSinceEpoch() - (i % 50) * 1000;
            items.push_back(std::move(a));
        }

        chitra::PhotoRowModel model;
        model.setColumns(5);
        QElapsedTimer timer;
        timer.start();
        model.setAssets(std::move(items));
        const qint64 buildMs = timer.elapsed();

        QCOMPARE(model.totalAssets(), 50000);
        // 1,000 days * (1 header + 10 rows of 5) = 11,000 flattened rows.
        QCOMPARE(model.rowCount(), 11000);
        QVERIFY(model.dateBuckets().size() >= 30);
        QCOMPARE(model.rowForAssetIndex(0), 1);
        QCOMPARE(model.rowForAssetIndex(50), 12);
        QVERIFY2(buildMs < 1500, qPrintable(QString("50k row build took %1ms").arg(buildMs)));

        // Recomputing layout on window resize must stay fast.
        timer.restart();
        model.setColumns(8);
        QVERIFY2(timer.elapsed() < 500, qPrintable(QString("50k resize rebuild took %1ms").arg(timer.elapsed())));
        QCOMPARE(model.rowForAssetIndex(0), 1);
    }

    void photoRowModelPreservesColumnAcrossDateHeaders() {
        QVector<chitra::LightAsset> items;
        auto pushDay = [&](int localDay, int count) {
            for (int i = 0; i < count; ++i) {
                auto a = fixtures::asset(QStringLiteral("%1_%2").arg(localDay).arg(i), {}, localDay,
                                         static_cast<qint64>(localDay) * 10000LL - i);
                items.push_back(std::move(a));
            }
        };
        // 4 columns:
        // Day 1 (7 items): row 0 header, row 1 [0..3], row 2 [4..6] (partial row, cols 0..2)
        // Day 2 (4 items): row 3 header, row 4 [7..10] (cols 0..3)
        // Day 3 (2 items): row 5 header, row 6 [11..12] (cols 0..1)
        pushDay(20261209, 7);
        pushDay(20261208, 4);
        pushDay(20261207, 2);

        chitra::PhotoRowModel model;
        model.setColumns(4);
        model.setAssets(std::move(items));

        // Start in col 2 of row 1 (index 2) -> step down into partial row 2, col 2 (index 6).
        QCOMPARE(model.moveRowPreservingColumn(2, 1), 6);
        // Step down across Day 2 date header -> must land in row 4, col 2 (index 9).
        QCOMPARE(model.moveRowPreservingColumn(6, 1), 9);
        // Step back up across Day 2 date header -> returns to partial row 2, col 2 (index 6).
        QCOMPARE(model.moveRowPreservingColumn(9, -1), 6);
        // Step down into shorter Day 3 row (only 2 items) -> clamps to last column (index 12).
        QCOMPARE(model.moveRowPreservingColumn(9, 1), 12);
    }


    // F0.8: a column change at 300k recomputes the layout in under the 10 ms budget without a
    // model reset, and the rows it produces match the layout's definition.
    void photoRowModelColumnChangeIsIncrementalAt300k() {
        constexpr int kAssets = 300000;
        QVector<chitra::LightAsset> items;
        items.reserve(kAssets);
        // Uneven days (1..120 photos) over ~13 years, like the bench library.
        QDate day(2026, 12, 9);
        int dayIndex = 0;
        while (items.size() < kAssets) {
            const int perDay = qMin(1 + (dayIndex * 37) % 120, kAssets - int(items.size()));
            for (int k = 0; k < perDay; ++k) {
                auto a = fixtures::asset(QString::number(items.size()), {}, dayNumber(day),
                                         qint64(dayIndex) * -86400000LL - k);
                items.push_back(std::move(a));
            }
            day = day.addDays(-1 - (dayIndex % 3));
            ++dayIndex;
        }
        // Day sizes, for the reference layout below.
        QVector<int> dayCounts;
        for (int i = 0; i < items.size(); ++i) {
            if (i == 0 || items[i].localDay != items[i - 1].localDay)
                dayCounts.push_back(0);
            ++dayCounts.last();
        }

        chitra::PhotoRowModel model;
        model.setColumns(5);
        model.setAssets(items);
        QCOMPARE(model.totalAssets(), kAssets);

        QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
        QVector<double> timings;
        for (int cols : {8, 3, 7, 6, 4, 9, 5}) {
            QElapsedTimer timer;
            timer.start();
            model.setColumns(cols);
            timings.push_back(timer.nsecsElapsed() / 1e6);

            int expectedRows = 0;
            for (int n : dayCounts)
                expectedRows += 1 + (n + cols - 1) / cols;
            QCOMPARE(model.rowCount(), expectedRows);
            // Spot-check asset -> row -> asset round trips across the library.
            for (int i : {0, 1, 4, 5, 1234, 150000, 299998, kAssets - 1}) {
                const int row = model.rowForAssetIndex(i);
                QVERIFY(row > 0);
                const int start = model.data(model.index(row), chitra::PhotoRowModel::RowStartIndexRole).toInt();
                QCOMPARE(model.assetIndexAt(row, i - start), i);
                QVERIFY(!model.data(model.index(row), chitra::PhotoRowModel::IsHeaderRole).toBool());
            }
        }
        QCOMPARE(resets.count(), 0);
        std::sort(timings.begin(), timings.end());
#ifdef NDEBUG
        QVERIFY2(timings.last() < kLayoutBlowupGuardMs,
                 qPrintable(QStringLiteral("300k column change took %1 ms (max), blowup guard %2 ms")
                                .arg(timings.last()).arg(kLayoutBlowupGuardMs)));
#else
        qInfo("300k column change took %.1f ms (max); not asserted in Debug builds", timings.last());
#endif
    }

    // All (dense) has no day rows to line up, but a reset would still send the grid to the top:
    // rows come and go at the first photo that differs, and none above it changes.
    void photoRowModelDenseUpdatesNeverReset() {
        constexpr int kColumns = 4;
        QVector<chitra::LightAsset> current;
        for (int d = 0; d < 5; ++d) {
            for (int k = 0; k < 9; ++k)
                current.push_back(lightAsset(QStringLiteral("p%1-%2").arg(d).arg(k), 20261130 - d, 1000000 - d * 100 - k));
        }
        auto denseRows = [](const QVector<chitra::LightAsset> &assets) {
            chitra::PhotoRowModel ref;
            ref.setColumns(kColumns);
            ref.setDenseMode(true);
            ref.setAssets(assets);
            return modelRows(ref);
        };
        chitra::PhotoRowModel model;
        model.setColumns(kColumns);
        model.setDenseMode(true);
        model.setAssets(current); // 45 photos: 12 rows, the last with one photo
        QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
        QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);
        QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
        QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);

        auto step = [&](const char *what, int firstRow, int rowsAdded, const std::function<void(QVector<chitra::LightAsset> &)> &change) {
            const int before = model.rowCount();
            change(current);
            sortGridOrder(current);
            inserted.clear();
            removed.clear();
            changed.clear();
            QVERIFY2(model.setAssets(current), what);
            QCOMPARE(modelRows(model), denseRows(current));
            QCOMPARE(model.rowCount(), before + rowsAdded);
            QCOMPARE(inserted.count(), rowsAdded > 0 ? 1 : 0);
            QCOMPARE(removed.count(), rowsAdded < 0 ? 1 : 0);
            for (const QSignalSpy *spy : {&inserted, &removed})
                if (!spy->isEmpty())
                    QCOMPARE(spy->first().at(1).toInt(), firstRow);
            if (firstRow < model.rowCount())
                QCOMPARE(changed.first().at(0).toModelIndex().row(), firstRow);
        };

        step("a delete that empties the last row", 5, -1, [](auto &v) { v.removeAt(22); });
        step("a delete inside a day", 5, 0, [](auto &v) { v.removeAt(22); });
        step("a whole day gone", 2, -2, [](auto &v) { v.remove(9, 9); });
        step("newer photos", 0, 2, [](auto &v) {
            for (int k = 0; k < 10; ++k)
                v.push_back(lightAsset(QStringLiteral("new-%1").arg(k), 20261205, 9000000 - k));
        });
        const int end = int(current.size()) / kColumns;
        step("older photos", end, 2, [](auto &v) {
            for (int k = 0; k < 8; ++k)
                v.push_back(lightAsset(QStringLiteral("old-%1").arg(k), 20261001, 500 - k));
        });
        step("the last photos go", int(current.size() - 8) / kColumns, -2, [](auto &v) { v.remove(v.size() - 8, 8); });
        QCOMPARE(resets.count(), 0);
    }

    // F0.8: catalog changes become inserts/removes at the right rows, never a reset; every
    // intermediate state is consistent; the result equals a model built from scratch.
    void photoRowModelIncrementalUpdatesMatchFullRebuild() {
        constexpr int kColumns = 4;
        QVector<chitra::LightAsset> current;
        for (int d = 0; d < 12; ++d) {
            for (int k = 0; k < 1 + (d * 5) % 9; ++k)
                current.push_back(lightAsset(QStringLiteral("p%1-%2").arg(d).arg(k), 20261130 - d, 1000000 - d * 100 - k));
        }
        chitra::PhotoRowModel model;
        model.setColumns(kColumns);
        model.setAssets(current);
        QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);

        // Between any two signals, every row must resolve to real data.
        int inconsistent = 0;
        auto checkAll = [&] {
            for (int r = 0; r < model.rowCount(); ++r) {
                if (!model.data(model.index(r), chitra::PhotoRowModel::LocalDayRole).isValid())
                    ++inconsistent;
            }
        };
        connect(&model, &QAbstractItemModel::rowsInserted, this, checkAll);
        connect(&model, &QAbstractItemModel::rowsRemoved, this, checkAll);
        connect(&model, &QAbstractItemModel::rowsAboutToBeInserted, this, checkAll);
        connect(&model, &QAbstractItemModel::rowsAboutToBeRemoved, this, checkAll);
        QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
        QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);
        QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);

        auto step = [&](const char *what, const std::function<void(QVector<chitra::LightAsset> &)> &change) {
            change(current);
            sortGridOrder(current);
            inserted.clear();
            removed.clear();
            QVERIFY2(model.setAssets(current), what);
            QCOMPARE(modelRows(model), referenceRows(current, kColumns));
            QVERIFY2(inconsistent == 0, what);
        };

        // A crawl page: two older days at the end -> one insert at the old row count.
        const int rowsBefore = model.rowCount();
        step("older days appended", [](auto &v) {
            for (int k = 0; k < 6; ++k)
                v.push_back(lightAsset(QStringLiteral("old-%1").arg(k), 20261001 - k / 3, 500 - k));
        });
        QCOMPARE(inserted.count(), 1);
        QCOMPARE(inserted.first().at(1).toInt(), rowsBefore);

        // New photos on a new newest day -> rows inserted at the very top.
        step("new day at the top", [](auto &v) {
            for (int k = 0; k < 5; ++k)
                v.push_back(lightAsset(QStringLiteral("new-%1").arg(k), 20261205, 9000000 - k));
        });
        QCOMPARE(inserted.count(), 1);
        QCOMPARE(inserted.first().at(1).toInt(), 0); // header + 2 tile rows at row 0
        QCOMPARE(inserted.first().at(2).toInt(), 2);
        QCOMPARE(removed.count(), 0);

        // One more photo on that day -> it grows by one tile row inside the day.
        step("photo added to a day", [](auto &v) { v.push_back(lightAsset("new-5", 20261205, 8999000)); });
        QCOMPARE(inserted.count(), 0); // 6 photos still fit 2 rows of 4
        step("two more", [](auto &v) {
            v.push_back(lightAsset("new-6", 20261205, 8998000));
            v.push_back(lightAsset("new-7", 20261205, 8997000));
            v.push_back(lightAsset("new-8", 20261205, 8996000));
        });
        QCOMPARE(inserted.count(), 1);
        QCOMPARE(inserted.first().at(1).toInt(), 3);

        // A favorite flag changes in the middle: data only, no structure.
        step("favorite flag", [](auto &v) {
            for (auto &a : v)
                if (a.assetId == "p5-0")
                    a.flags = chitra::FlagFavorite;
        });
        QCOMPARE(inserted.count() + removed.count(), 0);

        // A whole day deleted in the middle, and a photo removed from another day.
        step("day removed and photo removed", [](auto &v) {
            v.erase(std::remove_if(v.begin(), v.end(), [](const chitra::LightAsset &a) {
                        return a.assetId.startsWith("p3-") || a.assetId == "p7-0";
                    }), v.end());
        });
        QVERIFY(removed.count() >= 1);

        // Several separate changes at once.
        step("mixed", [](auto &v) {
            v.push_back(lightAsset("mix-a", 20261128, 999000));
            v.push_back(lightAsset("mix-b", 20261120, 999000));
            v.erase(std::remove_if(v.begin(), v.end(), [](const chitra::LightAsset &a) {
                        return a.assetId.startsWith("p9-");
                    }), v.end());
        });
        QCOMPARE(resets.count(), 0);
    }

    // F0.8: the loader posts the full day skeleton, counts and newest rows first, fills the
    // rest without moving any row, and finds inserts (rowid delta), updates (verify) and
    // deletes (count check) against the database.
    void catalogLoaderSkeletonFirstThenDeltaAndVerify() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> seed = syncRows("a", QDate(2026, 11, 30), 100, 50); // 5,000 photos
        QVERIFY(seedICloudCatalog(dbPath, seed));
        // Seed nonempty edited_checksum in the first-part window (< 2,000 rows) before full load
        // so an unchanged verify and a first-part checksum clear both exercise editedHash.
        QVERIFY(execSql(dbPath, "UPDATE assets SET edited_checksum = 'first-part-e1' WHERE asset_id = '"
                                    + seed.at(5).id.toUtf8() + "';"));

        chitra::CatalogLoader loader(dbPath);
        QVector<chitra::CatalogLoader::Message> messages;
        loader.setHandler([&](chitra::CatalogLoader::Message &&m) { messages.push_back(std::move(m)); });
        chitra::PhotoRowModel model;
        model.setColumns(6);
        const chitra::CatalogFilter all;

        loader.startFullLoad(1, all, 0, 0);
        QVERIFY(loader.waitAndDeliver(10000));
        QCOMPARE(messages.first().kind, chitra::CatalogLoader::Message::Kind::FirstPart);
        chitra::SnapshotPtr snap = messages.first().snapshot;
        QCOMPARE(snap->size(), 5000);
        QCOMPARE(snap->days.size(), 100);
        QCOMPARE(snap->loaded, chitra::CatalogLoader::kFirstPartRows);
        QCOMPARE(messages.first().counts.all, 5000);
        model.resetSnapshot(snap);
        const int rows = model.rowCount();
        const QVariantList buckets = model.dateBuckets();
        // Keys and navigation work across rows that haven't loaded yet.
        QVERIFY(model.moveRowPreservingColumn(0, 600) > chitra::CatalogLoader::kFirstPartRows);
        QVERIFY(!model.isLoaded(4999));

        QSignalSpy structure(&model, &QAbstractItemModel::rowsInserted);
        QSignalSpy removedRows(&model, &QAbstractItemModel::rowsRemoved);
        QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
        QTRY_VERIFY(std::any_of(messages.cbegin(), messages.cend(), [](const auto &m) {
            return m.kind == chitra::CatalogLoader::Message::Kind::LoadDone;
        }));
        for (auto &m : messages) {
            if (m.kind == chitra::CatalogLoader::Message::Kind::Chunk)
                model.fillLoaded(m.from, *m.snapshot);
            if (m.kind == chitra::CatalogLoader::Message::Kind::LoadDone)
                QVERIFY(m.consistent);
        }
        QCOMPARE(model.loadedCount(), 5000);
        QCOMPARE(model.rowCount(), rows);
        QCOMPARE(model.dateBuckets(), buckets);
        QCOMPARE(structure.count() + removedRows.count() + resets.count(), 0);

        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        QCOMPARE(modelRows(model), referenceRows(db.loadLightAssets(), 6));
        const auto record = [](const chitra::LightAsset &a) {
            return QStringList{a.sourceId, a.assetId, a.filename, a.thumbChecksum,
                               QString::number(a.captureEpochMs), QString::number(a.addedEpochMs), QString::number(a.localDay),
                               QString::number(a.width), QString::number(a.height), QString::number(a.flags)};
        };
        // The first photo whose text or numbers aren't the catalog's; empty when all are.
        const auto wrongRecord = [&] {
            const QVector<chitra::LightAsset> stored = db.loadLightAssets();
            if (stored.size() != model.totalAssets())
                return QString("%1 photos, not %2").arg(model.totalAssets()).arg(stored.size());
            for (int i = 0; i < stored.size(); ++i) {
                if (record(model.assetDetail(i)) != record(stored[i]))
                    return QString("%1: %2").arg(i).arg(record(model.assetDetail(i)).join(' '));
            }
            return QString();
        };
        QCOMPARE(wrongRecord(), QString());
        const auto arenas = [&] { return model.snapshot()->text.arenas(); };
        const QVector<QByteArray> loadedArenas = arenas();
        QCOMPARE(loadedArenas.size(), 2); // the first part's and the chunk's

        auto update = [&](bool verify) {
            messages.clear();
            loader.startUpdate(1, all, 0, 0, model.snapshot(), verify);
            if (!loader.waitAndDeliver(10000) || messages.isEmpty())
                return chitra::CatalogLoader::Message();
            chitra::CatalogLoader::Message m = std::move(messages.first());
            if (m.changed)
                model.applyUpdate(m.snapshot, m.runs, m.reset);
            else
                model.adoptEquivalentSnapshot(m.snapshot);
            return m;
        };

        // Unchanged verify right after chunked full load must match the first-part editedHash too
        // (without adopting its single-arena snapshot so the delta test below still checks arena sharing).
        {
            messages.clear();
            loader.startUpdate(1, all, 0, 0, model.snapshot(), true);
            QVERIFY(loader.waitAndDeliver(10000));
            QVERIFY(!messages.isEmpty());
            QVERIFY(!messages.first().changed);
            QVERIFY(!messages.first().editedChanged);
        }

        // Inserts (a crawl page and photos from today) come through the rowid delta; adding
        // photos with nonempty edited_checksum must not claim existing renditions changed.
        QVector<SyncRow> fresh = syncRows("b", QDate(2026, 12, 8), 2, 3);
        fresh += syncRows("c", QDate(2026, 6, 1), 1, 4);
        QVERIFY(execSql(dbPath, syncUpsertSql(fresh)));
        QVERIFY(execSql(dbPath, "UPDATE assets SET edited_checksum = 'fresh-e1' WHERE asset_id = '"
                                    + fresh.first().id.toUtf8() + "';"));
        auto m = update(false);
        QVERIFY(m.changed);
        QVERIFY(!m.editedChanged);
        QVERIFY(!m.reset);
        QCOMPARE(m.counts.all, 5010);
        QCOMPARE(modelRows(model), referenceRows(db.loadLightAssets(), 6));
        QCOMPARE(wrongRecord(), QString());
        // The new photos' text is in an arena of its own; the others are the very same.
        QCOMPARE(arenas().size(), 3);
        QVERIFY(arenas().at(0).constData() == loadedArenas.at(0).constData()); // QCOMPARE would compare the text
        QVERIFY(arenas().at(1).constData() == loadedArenas.at(1).constData());

        // An in-place update keeps its rowid and the count: the delta doesn't see it...
        SyncRow fav = seed.at(10);
        fav.favorite = true;
        QVERIFY(execSql(dbPath, syncUpsertSql({fav})));
        m = update(false);
        QVERIFY(!m.changed);
        QCOMPARE(m.counts.favorites, 1);
        // ...and the verify pass (sync idle, local rescans) does.
        m = update(true);
        QVERIFY(m.changed);
        QVERIFY(!m.reset);
        QCOMPARE(modelRows(model), referenceRows(db.loadLightAssets(), 6));
        QCOMPARE(wrongRecord(), QString());
        // Read again without a change, into arenas of its own: the same photos.
        m = update(true);
        QVERIFY(!m.changed);
        // A thumbnail or filename update changes only a photo's text; edited/original checksums
        // stay out of grid RAM (#537), while editedHash still detects checksum-only re-edits.
        QVERIFY(execSql(dbPath, "UPDATE assets SET has_adjustments = 1, edited_checksum = 'e-1' WHERE asset_id = '"
                                    + seed.at(4000).id.toUtf8() + "';"));
        m = update(true);
        QVERIFY(m.changed);
        QVERIFY(m.editedChanged);
        QCOMPARE(model.assetDetail(model.indexForKey("icloud|" + seed.at(4000).id)).editedChecksum, QString());
        QCOMPARE(model.assetDetail(model.indexForKey("icloud|" + seed.at(4000).id)).originalChecksum, QString());
        QVERIFY(execSql(dbPath, "UPDATE assets SET edited_checksum = 'e-2' WHERE asset_id = '"
                                    + seed.at(4000).id.toUtf8() + "';"));
        m = update(true);
        QVERIFY(!m.changed);
        QVERIFY(m.editedChanged);
        QVERIFY(execSql(dbPath, "UPDATE masters SET thumb_checksum = 'th-2' WHERE master_id = "
                                    "(SELECT master_id FROM assets WHERE asset_id = '" + seed.at(4000).id.toUtf8() + "');"));
        m = update(true);
        QVERIFY(m.changed);
        QVERIFY(!m.editedChanged);
        QCOMPARE(model.assetDetail(model.indexForKey("icloud|" + seed.at(4000).id)).thumbChecksum, QString("th-2"));
        QCOMPARE(wrongRecord(), QString());
        // An edit's own thumbnail comes before the master's (#678).
        QVERIFY(execSql(dbPath, "UPDATE assets SET edited_thumb_checksum = 'eth' WHERE asset_id = '"
                                    + seed.at(4000).id.toUtf8() + "';"));
        m = update(true);
        QVERIFY(m.changed);
        QCOMPARE(model.assetDetail(model.indexForKey("icloud|" + seed.at(4000).id)).thumbChecksum, QString("eth"));
        QCOMPARE(wrongRecord(), QString());

        // Clearing the first-part photo's edited_checksum is also detected without a flag change.
        QVERIFY(execSql(dbPath, "UPDATE assets SET edited_checksum = '' WHERE asset_id = '"
                                    + seed.at(5).id.toUtf8() + "';"));
        m = update(true);
        QVERIFY(!m.changed);
        QVERIFY(m.editedChanged);

        // A RAM-only day slice has no per-row edited_checksums: an unchanged verify must not
        // spuriously report editedChanged, and adopts a valid hash for subsequent verifies. Once
        // anything was written since its photos were read, one of them may have a new edit (#864).
        {
            chitra::CatalogFilter novFilter;
            novFilter.firstDay = 20261101;
            novFilter.lastDay = 20261130;
            const chitra::SnapshotPtr sliced = chitra::sliceDays(*model.snapshot(), novFilter.firstDay, novFilter.lastDay);
            QVERIFY(!sliced->isEmpty());
            QVERIFY(!sliced->editedHashValid);
            messages.clear();
            loader.startUpdate(1, novFilter, 0, 0, sliced, true);
            QVERIFY(loader.waitAndDeliver(10000));
            QVERIFY(!messages.isEmpty());
            QVERIFY(!messages.first().changed);
            QVERIFY(!messages.first().editedChanged);
            QVERIFY(messages.first().snapshot->editedHashValid);
            const std::string_view id = sliced->photo(0).field(chitra::GridText::AssetId);
            const QByteArray inNovember(id.data(), qsizetype(id.size()));
            QVERIFY(execSql(dbPath, "UPDATE assets SET edited_checksum = 'slice-e1' WHERE asset_id = '" + inNovember + "';"));
            messages.clear();
            loader.startUpdate(1, novFilter, 0, 0, sliced, true);
            QVERIFY(loader.waitAndDeliver(10000));
            QVERIFY(!messages.isEmpty());
            QVERIFY(!messages.first().changed);
            QVERIFY(messages.first().editedChanged);
        }

        // A tombstone changes the count, so even a delta falls back to reading everything;
        // removing a photo with a nonempty edited_checksum is a membership change, not an edit.
        SyncRow gone = seed.at(20);
        QVERIFY(execSql(dbPath, "UPDATE assets SET edited_checksum = 'gone-e1' WHERE asset_id = '"
                                    + gone.id.toUtf8() + "';"));
        m = update(true);
        QVERIFY(m.editedChanged);
        gone.deleted = true;
        QVERIFY(execSql(dbPath, syncUpsertSql({gone})));
        m = update(false);
        QVERIFY(m.changed);
        QVERIFY(!m.editedChanged);
        QCOMPARE(model.totalAssets(), 5009);
        QCOMPARE(modelRows(model), referenceRows(db.loadLightAssets(), 6));
        QCOMPARE(wrongRecord(), QString());
        QCOMPARE(resets.count(), 0);
    }

    // #523: each chunk of a full load replaces the text of the snapshot on screen with that of the
    // whole load so far, so the photos already there must read the same after every one of them.
    void chunksKeepTheTextOfPhotosAlreadyLoaded() {
        constexpr int kSecondChunk = chitra::CatalogLoader::kFirstPartRows + chitra::CatalogLoader::kChunkRows;
        constexpr int kPhotos = kSecondChunk + 100;
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, {}));
        // Photo i of the grid, in SQL. Uploads, a source of their own, start in the second chunk.
        const QByteArray photos = "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i + 1 < "
            + QByteArray::number(kPhotos) + "), p AS (SELECT i, printf('%05d', i) AS id, "
            "CASE WHEN i > " + QByteArray::number(kSecondChunk) + " AND i % 2 THEN 'upload' ELSE 'icloud' END AS source FROM n) ";
        QVERIFY(execSql(dbPath, "BEGIN;"
            "INSERT INTO sources (source_id, kind, label) VALUES ('upload', 'upload', 'Uploads');"
            + photos + "INSERT INTO masters (source_id, master_id, filename, item_type, width, height, original_checksum, thumb_checksum) "
            "SELECT source, 'm' || id, 'IMG_' || id || '.HEIC', 'image', 4032, 3024, 'o' || id, 't' || id FROM p;"
            + photos + "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, added_epoch_ms, "
            "has_adjustments, edited_checksum) SELECT source, 'a' || id, 'PrimarySync', 'm' || id, 1765000000000 - i, "
            "20261130 - i / 10000, 1, i % 3 = 0, CASE WHEN i % 3 = 0 THEN 'e' || id ELSE '' END FROM p;"
            "COMMIT;"));

        chitra::CatalogLoader loader(dbPath);
        chitra::PhotoRowModel model;
        QVector<int> starts; // of each delivery
        bool done = false;
        loader.setHandler([&](chitra::CatalogLoader::Message &&m) {
            if (m.kind == chitra::CatalogLoader::Message::Kind::FirstPart)
                model.resetSnapshot(m.snapshot);
            else if (m.kind == chitra::CatalogLoader::Message::Kind::Chunk)
                model.fillLoaded(m.from, *m.snapshot);
            done = m.kind == chitra::CatalogLoader::Message::Kind::LoadDone;
            if (!done)
                starts << m.from;
        });
        loader.startFullLoad(1, {}, 0, 0);
        while (!done) {
            QVERIFY(loader.waitAndDeliver(10000)); // one message at a time
            // Every photo loaded so far, so the first part and both sides of each boundary too.
            for (int i = 0; i < model.loadedCount(); ++i) {
                const QString id = QString("%1").arg(i, 5, 10, QLatin1Char('0'));
                const QString source = i > kSecondChunk && i % 2 ? "upload" : "icloud";
                const chitra::LightAsset a = model.assetDetail(i);
                if (a.sourceId != source || a.assetId != "a" + id || a.filename != "IMG_" + id + ".HEIC"
                    || a.thumbChecksum != "t" + id || !a.originalChecksum.isEmpty()
                    || !a.editedChecksum.isEmpty())
                    QFAIL(qPrintable(QString("after delivery %1, photo %2 reads %3 %4 %5 %6 %7 %8").arg(starts.size()).arg(i)
                                         .arg(a.sourceId, a.assetId, a.filename, a.thumbChecksum, a.editedChecksum, a.originalChecksum)));
            }
        }
        QCOMPARE(starts, QVector<int>({0, chitra::CatalogLoader::kFirstPartRows, kSecondChunk}));
        QCOMPARE(model.loadedCount(), kPhotos);
        QCOMPARE(model.snapshot()->text.arenas().size(), 3);
    }

    // #523: snapshots share their photos' text; many small syncs must neither copy it all, nor
    // change what an older snapshot shows, nor pile up arenas.
    void mergedSnapshotsShareTheirText() {
        const auto photo = [](const char *source, int n) {
            auto a = fixtures::asset(QString("p%1").arg(n, 6, 10, QLatin1Char('0')), QString("IMG_%1.HEIC").arg(n),
                                     0, 0, chitra::FlagNone, source);
            a.thumbChecksum = QString(500, QLatin1Char('t')) + a.assetId;
            a.originalChecksum = "o-" + a.assetId;
            if (n % 7 == 0)
                a.editedChecksum = "e-" + a.assetId;
            a.captureEpochMs = 1000LL * n;
            a.localDay = 20200101 + n / 10000;
            return a;
        };
        const char *sources[] = {"icloud", "icloud_shared", "upload"};
        chitra::SnapshotPtr snap = chitra::makeSnapshot();
        constexpr int kFirst = 12000; // over one arena of text
        for (int n = kFirst; n-- > 0;)
            snap->add(photo("icloud", n));
        snap->loaded = snap->size();
        snap->rebuildDays();
        const chitra::SnapshotPtr first = snap;
        const QVector<QByteArray> firstArenas = first->text.arenas();
        QCOMPARE(firstArenas.size(), 2);

        constexpr int kMerges = 600, kEach = 20;
        for (int m = 0; m < kMerges; ++m) {
            chitra::GridPhotos inserted;
            for (int k = 0; k < kEach; ++k)
                inserted.add(photo(sources[k % 3], kFirst + m * kEach + k));
            QSet<int> touched;
            const chitra::SnapshotPtr next = chitra::mergeInserted(*snap, inserted, &touched);
            // All but the last, partly filled arena are the same memory.
            const auto &before = snap->text.arenas(), &after = next->text.arenas();
            QVERIFY(after.size() == before.size() || after.size() == before.size() + 1);
            for (int i = 0; i + 1 < before.size(); ++i)
                QVERIFY(after[i].constData() == before[i].constData()); // QCOMPARE would compare the text
            QCOMPARE(chitra::changedDays(*snap, *next), touched);
            snap = next;
        }
        QCOMPARE(snap->size(), kFirst + kMerges * kEach);
        qsizetype text = 0;
        for (const QByteArray &arena : snap->text.arenas())
            text += arena.size();
        QCOMPARE(snap->text.arenas().size(), text / chitra::GridText::kArenaBytes + 1); // none left half empty

        // Newest first, each with its own text and source; the first snapshot is as it was.
        for (int i = 0; i < snap->size(); ++i) {
            const int n = snap->size() - 1 - i;
            const chitra::LightAsset want = photo(n < kFirst ? "icloud" : sources[(n - kFirst) % kEach % 3], n);
            const chitra::LightAsset got = snap->photo(i).toLightAsset();
            if (got.compositeKey() != want.compositeKey() || got.filename != want.filename
                || got.thumbChecksum != want.thumbChecksum || !got.editedChecksum.isEmpty()
                || !got.originalChecksum.isEmpty())
                QFAIL(qPrintable(QString("photo %1 is %2").arg(n).arg(got.compositeKey())));
            if (n < kFirst && first->photo(kFirst - 1 - n) != snap->photo(i))
                QFAIL(qPrintable(QString("photo %1 differs from the first snapshot's").arg(n)));
        }
        QCOMPARE(first->text.arenas(), firstArenas);
    }

    // #523: what GridAsset packs must read back exactly, or stay within its field.
    void gridAssetsKeepTheirNumbers() {
        const auto sized = [](int w, int h) {
            chitra::GridAsset a;
            a.setSize(w, h);
            return QSize(a.width, a.height);
        };
        QCOMPARE(sized(4032, 3024), QSize(4032, 3024));
        QCOMPARE(sized(65535, 65535), QSize(65535, 65535));
        QCOMPARE(sized(65536, 32768), QSize(65535, 32767)); // the same shape, never wrapped to 0
        QCOMPARE(sized(20000, 200000), QSize(6553, 65535));
        QCOMPARE(sized(1000000, 1), QSize(65535, 1));
        QCOMPARE(sized(0, 0), QSize(0, 0));
        QCOMPARE(sized(-5, 10), QSize(0, 10));

        chitra::GridAsset a;
        QVERIFY(!a.isLoaded());
        for (const qint64 ms : {qint64(0), qint64(1), qint64(1765000000999LL), (qint64(1) << 42) - 1}) {
            a.setAddedEpochMs(ms);
            QCOMPARE(qint64(a.addedEpochMs), ms);
        }
        a.setAddedEpochMs(-1);
        QCOMPARE(qint64(a.addedEpochMs), 0);
        a.setAddedEpochMs(std::numeric_limits<qint64>::max());
        QCOMPARE(qint64(a.addedEpochMs), (qint64(1) << 42) - 1);

        // "New" and Recently Added compare milliseconds: photos of one second can fall on both sides.
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> rows = syncRows("a", QDate(2026, 11, 30), 1, 5);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        constexpr qint64 kSecond = 1765000000000LL;
        const qint64 added[] = {kSecond - 1, kSecond, kSecond + 1, kSecond + 999, kSecond + 1000};
        for (int i = 0; i < rows.size(); ++i)
            QVERIFY(execSql(dbPath, "UPDATE assets SET added_epoch_ms = " + QByteArray::number(added[i]) + " WHERE asset_id = '"
                                        + rows[i].id.toUtf8() + "';"));
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::PhotoRowModel model;
        chitra::SnapshotPtr snap = chitra::makeSnapshot();
        QVERIFY(db.streamGridAssets({}, -1, [&](const chitra::GridAssetRow &row) { snap->add(row); return true; }));
        snap->loaded = snap->size();
        snap->rebuildDays();
        model.resetSnapshot(snap);
        for (const qint64 cutoff : {kSecond - 1, kSecond, kSecond + 1, kSecond + 500, kSecond + 999, kSecond + 1000}) {
            model.setNewCutoffEpochMs(cutoff);
            int isNew = 0;
            for (int i = 0; i < rows.size(); ++i) {
                QCOMPARE(model.assetAt(i).value("isNew").toBool(), added[i] > cutoff);
                isNew += model.assetAt(i).value("isNew").toBool();
            }
            QCOMPARE(isNew, db.countNewSince(QString(), cutoff)); // the badges and the count agree
            chitra::CatalogFilter recent;
            recent.addedSinceMs = cutoff;
            QCOMPARE(db.countAssetsForFilter(recent), int(std::count_if(std::begin(added), std::end(added),
                                                                       [&](qint64 ms) { return ms >= cutoff; })));
        }
    }

    // #523: freeing a large library takes milliseconds, so whichever way the GUI thread lets go
    // of a snapshot, another thread frees it.
    void snapshotsAreNotFreedOnTheGuiThread() {
        static std::atomic<int> freed{0}, onGui{0};
        // The hook is read when a snapshot is freed: those of earlier tests must be gone first.
        QThreadPool::globalInstance()->waitForDone();
        freed = onGui = 0;
        chitra::setSnapshotFreedHook([] {
            onGui += QThread::currentThread() == qApp->thread();
            ++freed;
        });
        const auto unhook = qScopeGuard([] { chitra::setSnapshotFreedHook(nullptr); });
        const auto snapshot = [](int photos) {
            chitra::SnapshotPtr snap = chitra::makeSnapshot();
            for (int i = 0; i < photos; ++i) {
                chitra::LightAsset a = lightAsset(QString("p%1").arg(i), 20261209 - i, 1765000000000LL - i * 86400000LL);
                snap->add(a);
            }
            snap->loaded = snap->size();
            snap->rebuildDays();
            return snap;
        };
        {
            chitra::PhotoRowModel model;
            model.resetSnapshot(snapshot(5));
            model.resetSnapshot(snapshot(4)); // another view
            QTRY_COMPARE(freed.load(), 1);
            const auto update = [&](int photos) {
                chitra::SnapshotPtr next = snapshot(photos);
                const auto runs = chitra::dayRuns(model.snapshot()->days, next->days,
                                                  chitra::changedDays(*model.snapshot(), *next));
                model.applyUpdate(std::move(next), runs);
            };
            update(6); // a sync, in days
            QTRY_COMPARE(freed.load(), 2);
            model.setDenseMode(true);
            update(7); // and in All Photos
            QTRY_COMPARE(freed.load(), 3);
            model.adoptEquivalentSnapshot(snapshot(7));
            QTRY_COMPARE(freed.load(), 4);
        }
        QTRY_COMPARE(freed.load(), 5); // the model itself is gone

        // A loader's snapshot nobody wants any more.
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, syncRows("a", QDate(2026, 11, 30), 50, 60))); // a first part and a chunk
        chitra::CatalogLoader loader(dbPath);
        int parts = 0;
        loader.setHandler([&](chitra::CatalogLoader::Message &&m) { parts += m.snapshot != nullptr; });
        loader.startFullLoad(1, {}, 0, 0);
        QTRY_COMPARE(parts, 2);
        // Those two, and the chunk the loader had begun.
        QTRY_COMPARE(freed.load(), 8);
        QCOMPARE(onGui.load(), 0);
    }

    // What an update reads follows CatalogDb::revision(): any write to what it shows, whoever makes it and
    // whether or not an event tells of it, and never the bookkeeping of a sync that found nothing new.
    void updatesReadTheLibraryOnlyAfterAWrite() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> seed = syncRows("a", QDate(2026, 11, 30), 60, 50); // a first part and a chunk
        QVERIFY(seedICloudCatalog(dbPath, seed));
        QVERIFY(execSql(dbPath, "INSERT INTO albums (source_id, album_id, title) VALUES ('icloud', 'A', 'Trip');"
                                "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'A', '" + seed[7].id.toUtf8() + "');"
                                "INSERT INTO sync_zones (source_id, zone_name) VALUES ('icloud', 'PrimarySync');"
                                "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('t-old', 'thumb', 'old');"));

        const auto fresh = [&] { // opened and read from scratch, for what each update must show
            LoadedLibrary again(dbPath);
            again.open();
            return again.shown();
        };

        LibraryReads reads;
        LoadedLibrary app(dbPath);
        app.open();
        const chitra::SnapshotPtr first = app.model.snapshot();
        const int grid = reads.count(LibraryReads::Grid), albums = reads.count(LibraryReads::Albums);
        QCOMPARE(grid, 1);
        QCOMPARE(albums, 1);
        app.idle();
        QVERIFY(execSql(dbPath, "UPDATE sync_zones SET sync_token = 'next', last_sync_epoch_ms = 5;"
                                "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('t-new', 'thumb', 'new'), ('t-new', 'preview', 'p');"
                                "UPDATE cache_entries SET last_access_epoch_ms = 9;"
                                "DELETE FROM cache_entries WHERE tier = 'thumb';"));
        app.idle();
        QCOMPARE(reads.count(LibraryReads::Grid), grid);
        QCOMPARE(reads.count(LibraryReads::Albums), albums);
        QCOMPARE(app.model.snapshot(), first);
        QCOMPARE(app.albums.size(), 1);
        QCOMPARE(app.shown(), fresh());

        const QByteArray id = seed[7].id.toUtf8(), other = seed[2900].id.toUtf8();
        const QVector<QPair<const char *, QByteArray>> writes{
            {"favorite", "UPDATE assets SET is_favorite = 1 WHERE asset_id = '" + id + "';"},
            {"hide", "UPDATE assets SET is_hidden = 1 WHERE asset_id = '" + other + "';"},
            {"unhide", "UPDATE assets SET is_hidden = 0 WHERE asset_id = '" + other + "';"},
            {"delete", "UPDATE assets SET is_deleted = 1, in_recently_deleted = 1 WHERE asset_id = '" + other + "';"},
            {"edit", "UPDATE assets SET has_adjustments = 1, edited_checksum = 'e' WHERE asset_id = '" + id + "';"},
            {"new picture", "UPDATE masters SET thumb_checksum = 'other' WHERE master_id = 'm-" + id + "';"},
            {"runtime", "UPDATE masters SET item_type = 'video' WHERE master_id = 'm-" + id + "'; UPDATE assets SET duration_ms = 9000 WHERE asset_id = '" + id + "';"},
            {"media type", "UPDATE assets SET media_kinds = 128 WHERE asset_id = '" + id + "';"},
            {"place", "UPDATE assets SET latitude = 1, longitude = 2 WHERE asset_id = '" + id + "';"},
            {"new photos", syncUpsertSql(syncRows("b", QDate(2026, 12, 1), 1, 3))},
            {"new photo in place of an old one", "INSERT OR REPLACE INTO assets (source_id, asset_id, master_id, capture_epoch_ms, local_day) VALUES ('icloud', '" + id + "', 'm-" + id + "', 5, 20200101);"},
            {"row gone", "DELETE FROM assets WHERE asset_id = '" + seed[8].id.toUtf8() + "';"},
            {"album renamed", "UPDATE albums SET title = 'Journey';"},
            {"photo in the album", "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'A', '" + seed[9].id.toUtf8() + "');"},
            {"photo out of the album", "DELETE FROM album_assets WHERE asset_id = '" + seed[9].id.toUtf8() + "';"},
            {"new album", "INSERT INTO albums (source_id, album_id, title) VALUES ('icloud', 'B', 'Home');"},
            {"album gone", "UPDATE albums SET is_deleted = 1 WHERE album_id = 'A';"},
            {"person named", "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p', 'Ada');"},
        };
        LoadedLibrary::Shown before = app.shown();
        for (const auto &[what, sql] : writes) {
            QVERIFY2(execSql(dbPath, sql), what);
            const int gridReads = reads.count(LibraryReads::Grid), albumReads = reads.count(LibraryReads::Albums);
            app.idle();
            QVERIFY2(reads.count(LibraryReads::Grid) == gridReads + 1 && reads.count(LibraryReads::Albums) == albumReads + 1, what);
            const LoadedLibrary::Shown now = app.shown();
            QVERIFY2(now == fresh(), what);
            QVERIFY2(!(now == before) || QByteArray(what) == "edit", what); // an edit's checksum isn't in memory
            before = now;
            const int settled = reads.count(LibraryReads::Grid);
            app.idle();
            QVERIFY2(reads.count(LibraryReads::Grid) == settled, what);
        }

        // A read of new photos only can't have seen what changed besides.
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_favorite = 1 WHERE asset_id = '" + seed[20].id.toUtf8() + "';"
                                + syncUpsertSql(syncRows("c", QDate(2026, 12, 2), 1, 1))));
        app.loader.startUpdate(1, {}, 1, 1, app.model.snapshot(), false);
        const int done = app.done;
        QTRY_COMPARE(app.done, done + 1);
        app.idle();
        QCOMPARE(app.shown(), fresh());

        // Another view of the same photos is another read.
        chitra::CatalogFilter favorites;
        favorites.favoritesOnly = true;
        const int filtered = reads.count(LibraryReads::Grid), updates = app.done;
        app.loader.startUpdate(1, favorites, 1, 1, app.model.snapshot(), true);
        QTRY_COMPARE(app.done, updates + 1);
        QCOMPARE(reads.count(LibraryReads::Grid), filtered + 1);
        QCOMPARE(app.model.totalAssets(), app.counts.favorites);
    }

    // A write that lands while the library is read isn't in that read, and one that was given up on
    // isn't taken for a read.
    void aWriteDuringAReadIsReadNext() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> seed = syncRows("a", QDate(2026, 11, 30), 60, 50);
        QVERIFY(seedICloudCatalog(dbPath, seed));
        LibraryReads reads;
        chitra::CatalogLoader loader(dbPath);
        chitra::PhotoRowModel model;
        int done = 0, favorites = -1;
        loader.setHandler([&](chitra::CatalogLoader::Message &&m) {
            using Kind = chitra::CatalogLoader::Message::Kind;
            if (m.kind == Kind::FirstPart)
                model.resetSnapshot(m.snapshot);
            else if (m.kind == Kind::Chunk)
                model.fillLoaded(m.from, *m.snapshot);
            else if (m.kind == Kind::Update && m.changed)
                model.applyUpdate(m.snapshot, m.runs, m.reset);
            else if (m.kind == Kind::Update)
                model.adoptEquivalentSnapshot(m.snapshot);
            if (m.kind == Kind::FirstPart || m.kind == Kind::Update)
                favorites = m.counts.favorites;
            done += m.kind == Kind::LoadDone || m.kind == Kind::Update;
        });
        bool wrote = false;
        loader.setAfterFirstPart([&] { // the last photo, which the load has yet to read
            wrote = wrote || execSql(dbPath, "UPDATE assets SET is_favorite = 1 WHERE asset_id = '" + seed.last().id.toUtf8() + "';");
        });
        loader.startFullLoad(1, {}, 0, 0);
        QTRY_COMPARE(done, 1);
        QVERIFY(wrote);
        QVERIFY(!model.assetAt(int(seed.size()) - 1).value("isFavorite").toBool());
        loader.startUpdate(1, {}, 0, 0, model.snapshot(), true);
        QTRY_COMPARE(done, 2);
        QCOMPARE(favorites, 1);
        QVERIFY(model.assetAt(int(seed.size()) - 1).value("isFavorite").toBool());

        // Given up on halfway: the load that follows it, of the same photos, still reads them.
        loader.setAfterFirstPart([&] { loader.cancelBefore(3); }); // stays set: the worker may be in it for a while
        loader.startFullLoad(2, {}, 0, 0);
        QTRY_COMPARE(reads.count(LibraryReads::Grid), 3);
        QTRY_COMPARE(model.loadedCount(), chitra::CatalogLoader::kFirstPartRows);
        loader.startUpdate(3, {}, 0, 0, model.snapshot(), true);
        QTRY_COMPARE(done, 3);
        QCOMPARE(reads.count(LibraryReads::Grid), 4);
        QCOMPARE(model.loadedCount(), int(seed.size()));
    }

    void whoAddedAPhotoIsWhomICloudNamed() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> rows = syncRows("a", QDate(2026, 11, 30), 4, 6);
        QVERIFY(seedEveryTable(dbPath));
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        const auto added = [&](const QString &id, const QString &source = "icloud") {
            QStringList out;
            for (const chitra::CatalogDb::Contributor &c : db.loadContributors(source, id))
                out << c.name + (c.isMe ? " (me)" : "");
            return out;
        };
        QCOMPARE(added(rows[0].id), QStringList{"Ada Example"});
        QCOMPARE(added(rows[1].id), QStringList{"Bo (me)"});
        QCOMPARE(added(rows[2].id), (QStringList{"Ada Example", "Bo (me)"})); // and somebody no share record named
        QCOMPARE(added(rows[3].id), QStringList()); // only them
        QCOMPARE(added(rows[4].id), QStringList());
        QCOMPARE(added(rows[0].id, "icloud_shared"), QStringList());
        QCOMPARE(added("none"), QStringList());
    }

    // A read that failed isn't taken for one that was complete: the next update reads again, although nothing
    // was written in between. Each statement in turn fails, alone or with all that follow it.
    void aFailedReadIsReadAgain() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> seed = syncRows("a", QDate(2026, 11, 30), 6, 5);
        QVERIFY(seedICloudCatalog(dbPath, seed));
        const auto photo = [&](int i) { return "'" + seed[i].id.toUtf8() + "'"; };
        // Something for every number to count, and a Shared Album's photo that none may.
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 10, longitude = 20, added_epoch_ms = 5, media_kinds = 1;"
                                "UPDATE assets SET has_adjustments = 1 WHERE asset_id = " + photo(1) + ";"
                                "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id IN (" + photo(2) + ", " + photo(3) + ");"
                                "UPDATE assets SET is_deleted = 1, in_recently_deleted = 1, expunge_epoch_ms = 9 WHERE asset_id IN ("
                                    + photo(3) + ", " + photo(4) + ");"
                                "INSERT INTO sources (source_id, kind, label) VALUES ('icloud_shared', 'icloud_shared', 'Shared');"
                                "INSERT INTO assets (source_id, asset_id, master_id, local_day, latitude, longitude, added_epoch_ms, media_kinds)"
                                    " VALUES ('icloud_shared', 's', 's', 20261130, 1, 2, 5, 1);"
                                "INSERT INTO albums (source_id, album_id, title) VALUES ('icloud', 'A', 'Trip');"
                                "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'A', " + photo(7) + ");"
                                "INSERT INTO people (source_id, person_id, full_name) VALUES ('icloud', 'p', 'Ada');"
                                "INSERT INTO face_crops (source_id, person_id, crop_id, checksum, cached) VALUES ('icloud', 'p', 'c', 'x', 1);"));
        LibraryReads reads;
        QThreadPool pool;
        chitra::CatalogFilter sharedDeleted;
        sharedDeleted.library = chitra::Library::Shared;
        sharedDeleted.deletedOnly = true;
        for (const chitra::CatalogFilter &filter : {chitra::CatalogFilter(), sharedDeleted}) {
            LoadedLibrary app(dbPath);
            app.open(filter);
            chitra::MapController map(dbPath, &pool);
            const auto readMap = [&] {
                map.loadFromCatalog(false, filter.library);
                QVERIFY(pool.waitForDone(10000));
                QCoreApplication::sendPostedEvents(&map);
            };
            readMap();
            const int places = map.totalGeoCount();
            QCOMPARE(places, filter.deletedOnly ? 1 : 28);
            const QVector<QPair<const char *, std::function<void()>>> readers{
                {"load", [&] {
                    app.loader.startFullLoad(1, filter, 1, 1);
                    QVERIFY(app.waitFor(app.done + 1, app.albumReads));
                }},
                {"update", [&] {
                    app.loader.startUpdate(1, filter, 1, 1, app.model.snapshot(), true);
                    QVERIFY(app.waitFor(app.done + 1, app.albumReads));
                }},
                {"albums", [&] {
                    app.loader.startAlbumsRead(filter.library);
                    QVERIFY(app.waitFor(app.done, app.albumReads + 1));
                }},
                {"map", readMap},
            };
            // Each round starts with a write, which has everything read again: a favorite set or taken back.
            const auto write = [&] {
                return execSql(dbPath, "UPDATE assets SET is_favorite = 1 - is_favorite WHERE asset_id = " + photo(2) + ";");
            };
            std::array<LoadedLibrary::Shown, 2> expected;
            for (int favorites : {1, 0}) {
                QVERIFY(write());
                LoadedLibrary fresh(dbPath);
                fresh.open(filter);
                expected[favorites] = fresh.shown();
            }
            QVERIFY(!(expected[0] == expected[1]));
            int favorites = 0;
            for (const auto &[what, read] : readers) {
                for (const LibraryReads::Fail how : {LibraryReads::Fail::Step, LibraryReads::Fail::StepAndRest,
                                                     LibraryReads::Fail::Prepare, LibraryReads::Fail::PrepareAndRest}) {
                    int nth = 1;
                    for (bool failed = true; failed; ++nth) {
                        QVERIFY(write());
                        favorites = 1 - favorites;
                        reads.fail(how, nth);
                        read();
                        failed = reads.stopFailing();
                        app.idle(filter);
                        readMap();
                        const QByteArray at = QByteArray(what) + ", way " + QByteArray::number(int(how)) + ", statement " + QByteArray::number(nth);
                        QVERIFY2(app.shown() == expected[favorites], at.constData());
                        QVERIFY2(map.totalGeoCount() == places, at.constData());
                    }
                    QVERIFY2(nth > 3, what); // statements did fail
                }
            }
        }
    }

    // Every table that the reads kept by revision use moves it with each row inserted, changed or deleted,
    // so that none can show something old. Every other table the app names is on a list of those these reads
    // never touch. A new table that the app starts to read, or a migration that rebuilds a table and drops its
    // triggers with it, fails here until it gets its triggers (as in migration 026) or a place on that list.
    void everyTableTheAppShowsMovesTheRevision() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        QVERIFY(seedEveryTable(dbPath));
        LibraryReads reads;
        {
            chitra::CatalogLoader loader(dbPath);
            int done = 0;
            loader.setHandler([&](chitra::CatalogLoader::Message &&m) {
                done += m.kind == chitra::CatalogLoader::Message::Kind::LoadDone || m.kind == chitra::CatalogLoader::Message::Kind::Albums;
            });
            const QVector<chitra::CatalogFilter> filters = everyKindOfView();
            for (const chitra::CatalogFilter &filter : filters)
                loader.startFullLoad(1, filter, 1, 1);
            QTRY_COMPARE(done, int(filters.size()));
            for (int i = 0; i < 3; ++i) { // one at a time: requests that wait together are read once
                loader.startAlbumsRead(kLibraries[i]);
                QTRY_COMPARE(done, int(filters.size()) + 1 + i);
            }
        }
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        for (const chitra::Library library : kLibraries)
            QVERIFY(!db.loadGeoAssets(db.effectiveLibrary(library)).isEmpty());
        chitra::PreviewPreparation prep(dbPath, dir.path());
        QSignalSpy finished(&prep, &chitra::PreviewPreparation::finished);
        int asked = 0;
        connect(&prep, &chitra::PreviewPreparation::thumbnailsNeeded, &prep, [&](const QString &source, const QStringList &ids) {
            asked += int(ids.size());
            for (const QString &id : ids)
                QMetaObject::invokeMethod(&prep, [&prep, source, id] { prep.assetFailed(source, id, chitra::CacheTier::PreviewSource); }, Qt::QueuedConnection);
        });
        prep.setEnabled(true);
        QTRY_COMPARE(finished.size(), 1);
        QVERIFY(asked > 0);
        const QSet<QString> read = reads.tables();

        RawCatalog raw(dbPath);
        QVERIFY(raw.ok());
        const QStringList tables = raw.column("SELECT name FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite_%' "
                                              "AND name != 'catalog_revision' ORDER BY name");
        QVERIFY(tables.contains("assets"));
        QStringList kept; // three triggers that move the revision
        for (const QString &table : tables) {
            if (!raw.column("SELECT name FROM sqlite_master WHERE type = 'trigger' AND tbl_name = '" + table.toUtf8() + "'").isEmpty()
                && table != "cache_entries")
                kept << table;
        }
        // Read only by what isn't kept by revision: the info panel, search, town names, indexing, uploads, the
        // sync's own bookkeeping. cache_entries is what is downloaded: the grid finds its thumbnails itself, and
        // of the reads kept by revision only the preview pass looks at it, which two triggers of 026 cover.
        const QStringList notShown{"asset_contributors", "asset_details", "asset_faces", "asset_towns", "asset_towns_map", "cache_entries",
                                   "library_members", "sync_zones", "upload_queue"};
        for (const QString &table : notShown) {
            QVERIFY2(tables.contains(table), qPrintable(table + ": no such table any more"));
            QVERIFY2(!kept.contains(table), qPrintable(table + ": has triggers, so it isn't one of these"));
        }
        // What these reads touched.
        for (const QString &table : read) {
            if (tables.contains(table) && table != "cache_entries")
                QVERIFY2(kept.contains(table), qPrintable(table + ": read by a read kept by revision, without its triggers"));
        }
        for (const char *shown : {"assets", "masters", "albums", "album_assets", "sources", "people", "face_crops",
                                  "pending_deletions", "cache_entries"})
            QVERIFY2(read.contains(shown), shown); // the reads above did reach every part
        // What the app reads anywhere: every table named in its source.
        QString source;
        QDirIterator files(sourcePath("src"), {"*.cpp", "*.h"}, QDir::Files);
        while (files.hasNext()) {
            QFile file(files.next());
            QVERIFY(file.open(QIODevice::ReadOnly));
            source += QString::fromUtf8(file.readAll());
        }
        for (const QString &table : tables) {
            const bool named = source.contains(QRegularExpression("\\b" + table + "\\b"));
            QVERIFY2(!named || kept.contains(table) || notShown.contains(table),
                     qPrintable(table + ": the app reads it; give it the triggers of 026 or a place among those not shown"));
            if (notShown.contains(table))
                QVERIFY2(named, qPrintable(table + ": the app doesn't read it any more; take it off the list"));
        }

        // Each of those triggers as 026 has it: after every row, whatever the statement changed.
        const QString cacheTriggers = raw.column("SELECT group_concat(name, ' ') FROM (SELECT name FROM sqlite_master "
                                                 "WHERE type = 'trigger' AND tbl_name = 'cache_entries' ORDER BY name)").value(0);
        QCOMPARE(cacheTriggers, QString("preview_delete_moves_revision unlisted_thumb_insert_moves_revision"));
        for (const QString &table : std::as_const(kept)) {
            const QStringList triggers = raw.column("SELECT sql FROM sqlite_master WHERE type = 'trigger' AND tbl_name = '"
                                                    + table.toUtf8() + "' ORDER BY name");
            QStringList want;
            for (const char *op : {"delete", "insert", "update"})
                want << QStringLiteral("CREATE TRIGGER %1_%2_moves_revision AFTER %3 ON %1 BEGIN UPDATE catalog_revision "
                                       "SET revision = revision + 1; END").arg(table, op, QString(op).toUpper());
            QStringList have;
            for (const QString &sql : triggers)
                have << sql.simplified();
            QCOMPARE(have, want);
            // And so they act: on every column, on a delete and on an insert, by any connection.
            QVERIFY(raw.exec("BEGIN; CREATE TEMP TABLE keep AS SELECT * FROM main." + table.toUtf8() + ";"));
            QVERIFY2(raw.number("SELECT COUNT(*) FROM temp.keep") > 0, qPrintable(table + ": seed a row in it"));
            const auto moves = [&](const QByteArray &sql) {
                const qint64 before = raw.number("SELECT revision FROM catalog_revision");
                return raw.exec(sql) && raw.number("SELECT revision FROM catalog_revision") > before;
            };
            for (const QString &column : raw.column("SELECT name FROM pragma_table_info('" + table.toUtf8() + "')"))
                QVERIFY2(moves("UPDATE main." + table.toUtf8() + " SET \"" + column.toUtf8() + "\" = \"" + column.toUtf8() + "\";"),
                         qPrintable(table + "." + column));
            QVERIFY2(moves("DELETE FROM main." + table.toUtf8() + ";"), qPrintable(table));
            QVERIFY2(moves("INSERT INTO main." + table.toUtf8() + " SELECT * FROM temp.keep;"), qPrintable(table));
            QVERIFY(raw.exec("ROLLBACK;")); // temp.keep with it
        }
        // A write through another name for the catalog moves it too.
        QTemporaryDir other;
        RawCatalog elsewhere(other.filePath("other.db"));
        const qint64 before = raw.number("SELECT revision FROM catalog_revision");
        QVERIFY(elsewhere.exec("ATTACH '" + QFile::encodeName(dbPath) + "' AS library;"
                               "UPDATE library.assets SET is_favorite = 1 - is_favorite;"));
        QVERIFY(raw.number("SELECT revision FROM catalog_revision") > before);
    }

    // Whatever any writer does to the catalog, and however it does it, what the app keeps while the revision
    // stands still is what it would read: random writes to every column of every table, some of them rolled
    // back, each followed by every read kept by revision and by a fresh one. Fixed seeds.
    void whatAnUnmovedRevisionKeepsIsWhatAFreshReadShows() {
        for (const quint32 seed : {1u, 2u, 3u}) {
            QTemporaryDir dir;
            const QString dbPath = dir.filePath("catalog.db");
            QVERIFY(seedEveryTable(dbPath));
            RawCatalog raw(dbPath);
            QVERIFY(raw.ok());
            QVERIFY(raw.exec("PRAGMA foreign_keys = ON;")); // as the app's and the sidecar's connections
            const QStringList tables = raw.column("SELECT name FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite_%' "
                                                  "AND name != 'catalog_revision' ORDER BY name");
            std::mt19937 rng(seed);
            LibraryReads reads;
            LoadedLibrary app(dbPath);
            app.open();
            const QVector<chitra::CatalogFilter> views = everyKindOfView();
            chitra::CatalogFilter view;
            QString shown = everythingKeptByRevision(dbPath);
            qint64 revision = raw.number("SELECT revision FROM catalog_revision");
            QString everything = raw.dump(tables);
            int unmovedWrites = 0, movedWrites = 0, aimedWrites = 0, changedRows = 0;
            for (int step = 0; step < 250; ++step) {
                const QByteArray write = randomWrite(raw, tables, rng);
                const bool rollBack = rng() % 8 == 0;
                raw.exec(rollBack ? "BEGIN; " + write + " ROLLBACK;" : write); // a write a constraint refuses is none
                if (rollBack)
                    raw.exec("ROLLBACK;"); // one that failed left its transaction open
                const QByteArray at = "seed " + QByteArray::number(seed) + ", step " + QByteArray::number(step) + ": " + write;
                const qint64 now = raw.number("SELECT revision FROM catalog_revision");
                const QString nowShown = everythingKeptByRevision(dbPath);
                const QString nowEverything = raw.dump(tables);
                // An update or removal aimed at a row by its key, and kept: did it find the row?
                const bool aimed = !rollBack && (write.startsWith("UPDATE ") || write.startsWith("DELETE ")) && !write.contains(" cache_entries ");
                aimedWrites += aimed;
                changedRows += aimed && nowEverything != everything;
                if (now == revision) {
                    QVERIFY2(nowShown == shown, at.constData());
                    unmovedWrites += nowEverything != everything;
                } else {
                    QVERIFY2(now > revision, at.constData());
                    movedWrites += nowShown != shown;
                }
                const int gridReads = reads.count(LibraryReads::Grid), albumReads = reads.count(LibraryReads::Albums);
                app.idle(view);
                if (now == revision) {
                    QVERIFY2(reads.count(LibraryReads::Grid) == gridReads, at.constData());
                    QVERIFY2(reads.count(LibraryReads::Albums) == albumReads, at.constData());
                }
                QVERIFY2(app.shown() == LoadedLibrary::freshlyShown(dbPath, view), at.constData());
                if (step % 10 == 9) { // now and then another view, whose counts may come from memory
                    view = views.at(int(rng() % views.size()));
                    app.show(view);
                    QVERIFY2(app.shown() == LoadedLibrary::freshlyShown(dbPath, view), at.constData());
                }
                revision = now;
                shown = nowShown;
                everything = nowEverything;
            }
            // Both kinds were there: writes that left the revision and changed something besides, and
            // writes that changed what is shown.
            QVERIFY2(unmovedWrites > 20, QByteArray::number(unmovedWrites).constData());
            QVERIFY2(movedWrites > 15, QByteArray::number(movedWrites).constData());
            // And the writes aimed at a row found it: about two in three change it (the rest a constraint refuses,
            // or they write what was there), none if their keys named no row.
            QVERIFY2(aimedWrites > 80 && changedRows * 5 > aimedWrites * 2,
                     (QByteArray::number(changedRows) + " of " + QByteArray::number(aimedWrites)).constData());
        }
    }

    // A sync folds and unfolds the frames of a burst (#29) in place. Between two updates the grid gets each of
    // these, with the count of the stack, as a library opened afresh shows it.
    void framesFoldAndUnfoldBetweenUpdates() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> rows = syncRows("a", QDate(2026, 11, 30), 2, 5);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        const auto id = [&](int i) { return "'" + rows[i].id.toUtf8() + "'"; };
        QVERIFY(execSql(dbPath, "UPDATE assets SET burst_id = 'b', media_kinds = 64 WHERE asset_id IN (" + id(1) + ", " + id(2) + ", " + id(3) + ");"
                                "UPDATE assets SET burst_top = 1 WHERE asset_id = " + id(2) + ";"));
        LoadedLibrary app(dbPath);
        app.open();
        QCOMPARE(app.model.totalAssets(), 10);
        QVERIFY(app.counts.burstCounts.folded.isEmpty());
        const auto update = [&](bool verify, const chitra::CatalogFilter &filter = {}) { // during a sync, or at its end
            const int before = app.done;
            app.loader.startUpdate(1, filter, 1, 1, app.model.snapshot(), verify);
            return app.waitFor(before + 1, app.albumReads);
        };
        const QString top = "icloud|" + rows[2].id;
        struct Step { QByteArray sql; int shown; int stack; };
        const QByteArray insertFrame = "INSERT INTO assets (source_id, asset_id, zone_name, local_day, capture_epoch_ms, burst_id, media_kinds, is_hidden) ";
        const QVector<Step> steps{
            {"UPDATE assets SET is_hidden = 2 WHERE asset_id IN (" + id(1) + ", " + id(3) + ");", 8, 3},
            {"UPDATE assets SET is_hidden = 0 WHERE asset_id = " + id(3) + ";", 9, 2}, // picked: a tile of its own, and no more in the stack
            // New frames: one folded, one picked, as the sidecar inserts them.
            {insertFrame + "VALUES ('icloud', 'new-folded', 'PrimarySync', 20261130, 5, 'b', 64, 2),"
                           " ('icloud', 'new-picked', 'PrimarySync', 20261130, 6, 'b', 64, 0);", 10, 3},
            // As many leave as come: only reading every row tells, which the end of a sync does.
            {"UPDATE assets SET is_hidden = 2 - is_hidden WHERE asset_id IN (" + id(1) + ", " + id(3) + ");", 10, 3},
            {"UPDATE assets SET is_hidden = 0 WHERE burst_id = 'b';", 12, 0},
        };
        for (const Step &step : steps) {
            QVERIFY(execSql(dbPath, step.sql));
            QVERIFY(update(false));
            QCOMPARE(app.model.totalAssets(), step.shown);
            QCOMPARE(app.counts.all, step.shown);
            QCOMPARE(app.counts.burstCounts.folded.value(top), step.stack);
            app.idle();
            QVERIFY2(app.shown() == LoadedLibrary::freshlyShown(dbPath), step.sql.constData());
            QCOMPARE(app.model.totalAssets(), step.shown);
        }

        // Bursts has their top photo whatever is folded: of a new frame only the count tells, without reading all rows.
        chitra::CatalogFilter bursts;
        bursts.mediaKinds = chitra::MediaBurst;
        app.show(bursts);
        QCOMPARE(app.model.totalAssets(), 1);
        QCOMPARE(app.counts.burstCounts.whole.value(top), 5);
        LibraryReads reads;
        LoadedLibrary watched(dbPath);
        watched.open(bursts);
        const int full = reads.count(LibraryReads::Grid);
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_hidden = 2 WHERE burst_id = 'b' AND asset_id != " + id(2) + ";"
                                + insertFrame + "VALUES ('icloud', 'later', 'PrimarySync', 20261130, 7, 'b', 64, 2);"));
        watched.loader.startUpdate(1, bursts, 1, 1, watched.model.snapshot(), false);
        QVERIFY(watched.waitFor(2, 1));
        QCOMPARE(reads.count(LibraryReads::Grid), full);
        QCOMPARE(watched.model.totalAssets(), 1);
        QCOMPARE(watched.counts.mediaKinds.value(6), 1);
        QCOMPARE(watched.counts.burstCounts.whole.value(top), 6);
        QVERIFY(watched.shown().photos == LoadedLibrary::freshlyShown(dbPath, bursts).photos);
        // A new frame that is the top photo takes the old one's place.
        QVERIFY(execSql(dbPath, "UPDATE assets SET burst_top = 0, is_hidden = 2 WHERE asset_id = " + id(2) + ";"
                                + insertFrame + "VALUES ('icloud', 'best', 'PrimarySync', 20261130, 8, 'b', 64, 0);"
                                "UPDATE assets SET burst_top = 1 WHERE asset_id = 'best';"));
        watched.loader.startUpdate(1, bursts, 1, 1, watched.model.snapshot(), false);
        QVERIFY(watched.waitFor(3, 1));
        QCOMPARE(watched.model.totalAssets(), 1);
        QCOMPARE(watched.model.compositeKeyAt(0), QString("icloud|best"));
    }

    // The top photo of a burst moves between two frames that both have a tile (#29): the grid's photos stay as they are.
    void theStackCountFollowsTheTopPhoto() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        const QVector<SyncRow> rows = syncRows("a", QDate(2026, 11, 30), 1, 4);
        QVERIFY(seedICloudCatalog(dbPath, rows));
        const auto id = [&](int i) { return "'" + rows[i].id.toUtf8() + "'"; };
        QVERIFY(execSql(dbPath, "UPDATE assets SET burst_id = 'b', media_kinds = 64, burst_top = asset_id = " + id(0) + ","
                                " is_hidden = 2 * (asset_id = " + id(3) + ");"));
        LoadedLibrary app(dbPath);
        app.open();
        QCOMPARE(app.counts.burstCounts.folded, (QHash<QString, int>{{"icloud|" + rows[0].id, 2}}));
        QVERIFY(execSql(dbPath, "UPDATE assets SET burst_top = asset_id = " + id(1) + ";"));
        app.idle();
        QCOMPARE(app.counts.burstCounts.folded, (QHash<QString, int>{{"icloud|" + rows[1].id, 2}}));
    }

    // End to end: a sync that brought nothing reads neither the grid, the albums nor the open map again, and
    // what was written without an event shows after the sync all the same.
    void aSyncThatBroughtNothingReadsNothingAgain() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        const QString dbPath = dir.filePath("data/catalog.db");
        const QVector<SyncRow> seed = syncRows("a", QDate(2026, 11, 30), 20, 25);
        QVERIFY(seedICloudCatalog(dbPath, seed));
        QVERIFY(execSql(dbPath, "UPDATE assets SET latitude = 10, longitude = 20;"
                                "INSERT INTO albums (source_id, album_id, title) VALUES ('icloud', 'A', 'Trip');"
                                "INSERT INTO album_assets (source_id, album_id, asset_id) SELECT 'icloud', 'A', asset_id FROM assets LIMIT 9;"));
        chitra::Backend::Options opts = backendOptions(dir);
        opts.syncExecutable = writeBatchSidecar(dir, dbPath);
        QVERIFY(!opts.syncExecutable.isEmpty());
        opts.autoStartICloud = true;
        QThreadPool *pool = nullptr; // where the map is read
        opts.onIoPool = [&](QThreadPool *p) { pool = p; };
        LibraryReads reads;
        chitra::Backend backend(opts);
        int syncs = 0;
        QString phase = backend.syncPhase();
        connect(&backend, &chitra::Backend::syncChanged, this, [&] {
            const QString before = std::exchange(phase, backend.syncPhase());
            syncs += phase == QLatin1String("idle") && before == QLatin1String("changes");
        });
        const auto sync = [&] {
            const int before = syncs;
            backend.refreshNow();
            QTRY_COMPARE(syncs, before + 1);
            QTRY_VERIFY(!backend.isReadingCatalog());
            QVERIFY(pool->waitForDone(10000));
            QCoreApplication::sendPostedEvents(backend.mapController());
        };
        QTRY_COMPARE(syncs, 1);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 500);
        backend.openMap();
        chitra::MapController *map = backend.mapController();
        QTRY_COMPARE(map->totalGeoCount(), 500);
        QTRY_VERIFY(!map->loading());
        QTRY_COMPARE(backend.userAlbums().size(), 1);
        sync();

        const int grid = reads.count(LibraryReads::Grid), albums = reads.count(LibraryReads::Albums), places = reads.count(LibraryReads::Map);
        QSignalSpy mapChanged(map, &chitra::MapController::dataChanged);
        sync();
        sync();
        // The sync after them brings something: by the time it shows, the two before have had their reads.
        QVERIFY(execSql(dbPath, "UPDATE assets SET is_deleted = 1 WHERE asset_id = '" + seed[0].id.toUtf8() + "';"));
        QCOMPARE(mapChanged.size(), 0);
        sync();
        QTRY_COMPARE(map->totalGeoCount(), 499);
        QTRY_COMPARE(backend.userAlbums().first().toMap().value("itemCount").toInt(), 8);
        QTRY_COMPARE(backend.allCount(), 499);
        QCOMPARE(reads.count(LibraryReads::Grid), grid + 1);
        QCOMPARE(reads.count(LibraryReads::Albums), albums + 1);
        QCOMPARE(reads.count(LibraryReads::Map), places + 1);
    }

    // F0.8 end to end: catalog_batch from a (mock) sidecar updates the grid in place while
    // the selection, focus and viewer stay on their photos.
    void backendAppliesCatalogBatchesIncrementally() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        const QString dbPath = dir.filePath("data/catalog.db");
        const QVector<SyncRow> seed = syncRows("a", QDate(2026, 11, 30), 100, 25); // 2,500 photos
        QVERIFY(seedICloudCatalog(dbPath, seed));

        const QString launcher = writeBatchSidecar(dir, dbPath);
        QVERIFY(!launcher.isEmpty());

        chitra::Backend::Options opts = backendOptions(dir);
        opts.syncExecutable = launcher;
        opts.autoStartICloud = true;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        // Counts and rows are final before the window could exist; photos fill in behind.
        QCOMPARE(backend.totalCount(), 2500);
        QCOMPARE(backend.allCount(), 2500);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 2500);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        QTRY_COMPARE(backend.syncPhase(), QString("idle"));

        chitra::PhotoRowModel *model = backend.rowModel();
        model->setColumns(5);
        QAbstractItemModelTester tester(model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        QSignalSpy resets(model, &QAbstractItemModel::modelReset);
        QSignalSpy inserted(model, &QAbstractItemModel::rowsInserted);

        backend.openViewer(40); // also focuses 40
        backend.toggleSelected(30);
        backend.toggleSelected(31);
        backend.setFocusedIndex(31);
        const QString selectedA = model->compositeKeyAt(30);
        const QString selectedB = model->compositeKeyAt(31);
        const QString viewerKey = model->compositeKeyAt(40);

        // Batch 1: three photos from today (a new top day) and a crawl page of older days.
        QVector<SyncRow> batch = syncRows("today", QDate(2026, 12, 8), 1, 3);
        batch += syncRows("old", QDate(2026, 6, 1), 4, 10);
        QVERIFY(write(dir.filePath("batch-1.sql"), syncUpsertSql(batch)));
        backend.refreshNow();
        QTRY_COMPARE(backend.totalCount(), 2543);
        QTRY_COMPARE(backend.syncPhase(), QString("idle"));
        QCOMPARE(resets.count(), 0);
        QVERIFY(!inserted.isEmpty());
        QCOMPARE(inserted.first().at(1).toInt(), 0); // the new day went in at the top
        QVERIFY(backend.isSelected(33) && backend.isSelected(34));
        QCOMPARE(model->compositeKeyAt(33), selectedA);
        QCOMPARE(backend.focusedIndex(), 34);
        QVERIFY(backend.viewerOpen());
        QCOMPARE(backend.viewerIndex(), 43);
        QCOMPARE(model->compositeKeyAt(43), viewerKey);

        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        QCOMPARE(modelRows(*model), referenceRows(db.loadLightAssets(), 5));

        // Batch 2: a favorite set on the phone. An update keeps its rowid and the count, so
        // only the verify pass when the sync goes idle can show it.
        SyncRow fav = seed.at(0);
        fav.favorite = true;
        QVERIFY(write(dir.filePath("batch-2.sql"), syncUpsertSql({fav})));
        backend.refreshNow();
        QTRY_COMPARE(backend.favoritesCount(), 1);
        const int favIndex = model->indexForKey("icloud|" + fav.id);
        QTRY_VERIFY(model->assetAt(favIndex).value("isFavorite").toBool());
        QCOMPARE(modelRows(*model), referenceRows(db.loadLightAssets(), 5));

        // Batch 3: a selected photo deleted on the phone (a tombstone): it leaves the grid
        // and the selection.
        SyncRow gone = seed.at(30);
        gone.deleted = true;
        QVERIFY(write(dir.filePath("batch-3.sql"), syncUpsertSql({gone})));
        backend.refreshNow();
        QTRY_COMPARE(backend.totalCount(), 2542);
        QCOMPARE(resets.count(), 0);
        QCOMPARE(backend.selectedCount(), 1);
        QVERIFY(backend.isSelected(model->indexForKey(selectedB)));
        QCOMPARE(model->compositeKeyAt(backend.viewerIndex()), viewerKey);
        QCOMPARE(modelRows(*model), referenceRows(db.loadLightAssets(), 5));

        // Batch 4: a video's runtime changes in place (trimmed in Photos). Like a
        // favorite it keeps the rowid, so the idle verify pass must pick it up.
        const QByteArray vid = ("icloud|" + seed.at(60).id).toUtf8();
        QVERIFY(execSql(dbPath, "UPDATE masters SET item_type = 'video' WHERE master_id = 'm-" + seed.at(60).id.toUtf8() + "';"));
        backend.refreshNow();
        QTRY_VERIFY(model->assetAt(model->indexForKey(QString::fromUtf8(vid))).value("isVideo").toBool());
        QCOMPARE(model->assetAt(model->indexForKey(QString::fromUtf8(vid))).value("durationText").toString(), QString());
        QVERIFY(write(dir.filePath("batch-4.sql"),
                      "UPDATE assets SET duration_ms = 83400 WHERE asset_id = '" + seed.at(60).id.toUtf8() + "';"));
        QSignalSpy tilesChanged(model, &QAbstractItemModel::dataChanged);
        backend.refreshNow();
        QTRY_COMPARE(model->assetAt(model->indexForKey(QString::fromUtf8(vid))).value("durationText").toString(),
                     QString("1:23"));
        // The visible delegates only re-read their tiles on dataChanged for the video's row.
        const int vidRow = model->rowForAssetIndex(model->indexForKey(QString::fromUtf8(vid)));
        QTRY_VERIFY(std::any_of(tilesChanged.cbegin(), tilesChanged.cend(), [vidRow](const QList<QVariant> &args) {
            return args.at(0).toModelIndex().row() <= vidRow && args.at(1).toModelIndex().row() >= vidRow;
        }));
        QCOMPARE(resets.count(), 0);
        QCOMPARE(model->compositeKeyAt(backend.viewerIndex()), viewerKey);
    }

    // The media types backfill reports its changes after the sync went idle: the sidebar count
    // and an open media type view follow them, though the rows keep their rowids.
    void mediaTypesStoredAfterTheSyncWentIdleShowUp() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        const QString dbPath = dir.filePath("data/catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, syncRows("a", QDate(2026, 11, 30), 10, 25))); // past the unthrottled 200
        QVERIFY(execSql(dbPath, "UPDATE assets SET media_kinds = 128 WHERE rowid <= 220;"));

        chitra::Backend::Options opts = backendOptions(dir);
        opts.syncExecutable = writeBatchSidecar(dir, dbPath, true);
        QVERIFY(!opts.syncExecutable.isEmpty());
        opts.autoStartICloud = true;
        chitra::Backend backend(opts);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        backend.setView("screenshots");
        QTRY_COMPARE(backend.totalCount(), 220);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 220);
        const auto screenshots = [&] { return backend.mediaKindCounts().at(7).toInt(); };
        QCOMPARE(screenshots(), 220);

        QVERIFY(write(dir.filePath("batch-1.sql"), "UPDATE assets SET media_kinds = 128 WHERE rowid <= 225;"));
        backend.refreshNow();
        QTRY_COMPARE(screenshots(), 225);
        QTRY_COMPARE(backend.totalCount(), 225);
        QCOMPARE(backend.syncPhase(), QString("idle"));
        QVERIFY(!backend.syncBusy());

        // One photo leaves the view and another joins it: the count stays, so only the idle that
        // ends the backfill (here the next request's) can show it. The panorama tells when the
        // batch itself has been read.
        const auto shown = [&] {
            QSet<QString> ids;
            for (int i = 0; i < backend.totalCount(); ++i)
                ids.insert(backend.rowModel()->assetAt(i).value("assetId").toString());
            return ids;
        };
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        const auto stored = [&] {
            chitra::CatalogFilter filter;
            filter.mediaKinds = 128;
            QSet<QString> ids;
            db.streamGridAssets(filter, -1, [&](const chitra::GridAssetRow &row) {
                ids.insert(QString::fromUtf8(row.assetId));
                return true;
            });
            return ids;
        };
        const QSet<QString> before = stored();
        QCOMPARE(shown(), before);
        QVERIFY(write(dir.filePath("batch-2.sql"), "UPDATE assets SET media_kinds = 0 WHERE rowid = 3;"
                                                   "UPDATE assets SET media_kinds = 128 WHERE rowid = 230;"
                                                   "UPDATE assets SET media_kinds = 8 WHERE rowid = 240;"));
        backend.refreshNow();
        QTRY_COMPARE(backend.mediaKindCounts().at(3).toInt(), 1);
        QCOMPARE(screenshots(), 225);
        const QSet<QString> after = stored();
        QVERIFY(after != before);
        backend.refreshNow();
        QTRY_COMPARE(shown() - after, QSet<QString>());
        QCOMPARE(shown(), after);
    }

    // #483: the passes after a sync are told apart from it: how far they are, that the library isn't
    // syncing, and nothing of the catalog is read again for them until they report changes.
    void passesAfterASyncAreNoSync() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        const QString dbPath = dir.filePath("data/catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, syncRows("a", QDate(2026, 11, 30), 3, 2)));
        chitra::Backend::Options opts = backendOptions(dir);
        opts.autoStartICloud = true;
        // Runs steps-N.json at the Nth sync_start: events, and SQL that no event reports.
        opts.syncExecutable = fakeSidecar(dir.path(), R"PY(
import sqlite3
n = 0
def sync_start(msg):
    global n
    n += 1
    steps = here / ('steps-%d.json' % n)
    for step in json.loads(steps.read_text()) if steps.exists() else []:
        if 'sql' in step:
            db = sqlite3.connect(here / 'data/catalog.db', timeout=30)
            db.executescript(step['sql'])
            db.close()
        elif 'exit' in step: sys.exit(1)
        else: emit(**step)
def fetch(msg):
    for asset in msg['asset_ids'] if msg['tier'] == 'preview_source' else []:
        note('previews', asset)
        emit('asset_failed', source_id='icloud', asset_id=asset, tier='preview_source')
serve(auth_resume=lambda msg: auth(apple_id='qa@example.com'), sync_start=sync_start, fetch_assets=fetch)
)PY");
        QVERIFY(!opts.syncExecutable.isEmpty());
        const auto phase = [](const char *name) { return QJsonObject{{"event", "sync_progress"}, {"phase", name}, {"synced", 0}, {"total", 0}}; };
        const auto pass = [](const char *name, int done, int total) {
            return QJsonObject{{"event", "background_progress"}, {"phase", name}, {"done", done}, {"total", total}};
        };
        const auto newPhoto = [](const char *id, int day) {
            return QJsonObject{{"sql", QString::fromUtf8(syncUpsertSql(syncRows(id, QDate(2026, 12, day), 1, 1)))}};
        };
        const auto steps = [&](int n, const QJsonArray &list) {
            return write(dir.filePath(QStringLiteral("steps-%1.json").arg(n)), QJsonDocument(list).toJson());
        };
        QVERIFY(steps(1, {newPhoto("b", 1), phase("changes"), phase("idle")}));
        QVERIFY(steps(2, {newPhoto("c", 2), pass("media_types", 0, 60'000), phase("idle"), pass("media_types", 25, 60'000),
                          pass("details", 3'000, 60'000), pass("people", 0, 0), phase("idle"), pass("", 0, 0)}));
        QVERIFY(steps(3, {newPhoto("d", 3), phase("changes"), phase("idle")}));
        QVERIFY(steps(5, {pass("details", 3'025, 60'000), QJsonObject{{"exit", 1}}}));
        // The passes after the one for edits can take hours: the grid shows the edited pictures before them (#678).
        QVERIFY(steps(4, {pass("edits", 0, 1),
                          QJsonObject{{"sql", "UPDATE assets SET edited_thumb_checksum = 'edited-thumb';"}},
                          QJsonObject{{"event", "catalog_batch"}, {"inserted", 0}, {"updated", 9}, {"deleted", 0}},
                          pass("edits", 1, 1), pass("details", 0, 60'000)}));

        // All have a preview as they were taken, so the only ones asked for are those of the edited pictures.
        QStringList ids{"b-0000-000", "c-0000-000", "d-0000-000"};
        for (const SyncRow &row : syncRows("a", QDate(2026, 11, 30), 3, 2))
            ids << row.id;
        for (const QString &id : std::as_const(ids))
            QVERIFY(execSql(dbPath, "INSERT INTO cache_entries (cache_key, tier, rel_path) VALUES ('t-" + id.toUtf8() + "', 'preview', 'x');"));
        const auto previewsAsked = [&] {
            QStringList asked = QString::fromUtf8(readFile(dir.filePath("previews"))).split('\n', Qt::SkipEmptyParts);
            asked.removeDuplicates(); // each fails here, and a pass that is told to go again asks once more
            asked.sort();
            return asked;
        };
        ids.sort();

        chitra::Backend backend(opts);
        QStringList told;
        bool busy = false;
        connect(&backend, &chitra::Backend::backgroundChanged, this, [&] {
            told << QStringLiteral("%1 %2 %3").arg(backend.backgroundPhase()).arg(backend.backgroundDone()).arg(backend.backgroundTotal());
            busy |= backend.syncBusy();
        });
        QTRY_COMPARE(backend.totalCount(), 7); // signing in starts the first sync
        QCOMPARE(told, QStringList());
        QVector<int> counts; // each one the user got to see
        connect(&backend, &chitra::Backend::catalogUpdated, this, [&] {
            if (counts.isEmpty() || counts.last() != backend.totalCount())
                counts << backend.totalCount();
        });

        backend.refreshNow();
        QTRY_COMPARE(told, (QStringList{"media_types 0 60000", "media_types 25 60000", "details 3000 60000", "people 0 0", " 0 0"}));
        QVERIFY(!busy);
        QCOMPARE(backend.syncPhase(), QString("idle"));
        // Had any of that read the catalog, it would have found the eighth photo before the ninth was there.
        backend.refreshNow();
        QTRY_COMPARE(backend.totalCount(), 9);
        counts.removeAll(7);
        QCOMPARE(counts, QVector<int>{9});

        QCOMPARE(previewsAsked(), QStringList());
        backend.refreshNow();
        QTRY_COMPARE(backend.backgroundPhase(), QString("details"));
        QTRY_VERIFY(backend.rowModel()->assetAt(8).value("thumbUrl").toString().contains("edited-thumb"));
        QTRY_COMPARE(previewsAsked(), ids);
        QCOMPARE(backend.backgroundPhase(), QString("details"));

        told.clear();
        backend.refreshNow();
        QTRY_COMPARE(told, (QStringList{"details 3025 60000", " 0 0"})); // gone with the sidecar
        QVERIFY(!busy);

        // A download found another edit, and no sync follows.
        QVERIFY(execSql(dbPath, "UPDATE assets SET edited_thumb_checksum = 'edited-again';"));
        emit backend.icloudSource()->catalogChanged(false, true);
        QTRY_VERIFY(backend.rowModel()->assetAt(8).value("thumbUrl").toString().contains("edited-again"));
    }

    // Video runtimes go from assets.duration_ms to the tile badge text, for videos only.
    void videoRuntimeReachesGridTiles() {
        QCOMPARE(chitra::durationSecFromMs(0), quint16(0));
        QCOMPARE(chitra::durationSecFromMs(-5), quint16(0));
        QCOMPARE(chitra::durationSecFromMs(300), quint16(1)); // a real clip never shows "0:00"
        QCOMPARE(chitra::durationSecFromMs(7499), quint16(7));
        QCOMPARE(chitra::durationSecFromMs(7500), quint16(8));
        QCOMPARE(chitra::durationSecFromMs(48LL * 3600 * 1000), quint16(0xFFFF));
        QCOMPARE(chitra::videoDurationText(0), QString());
        QCOMPARE(chitra::videoDurationText(8), QString("0:08"));
        QCOMPARE(chitra::videoDurationText(754), QString("12:34"));
        QCOMPARE(chitra::videoDurationText(3600), QString("1:00:00"));
        QCOMPARE(chitra::videoDurationText(3725), QString("1:02:05"));

        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        const QString dbPath = dir.filePath("data/catalog.db");
        const QVector<SyncRow> seed = syncRows("v", QDate(2026, 11, 30), 1, 6);
        QVERIFY(seedICloudCatalog(dbPath, seed));
        const QHash<QString, QPair<QByteArray, qint64>> setup{
            {seed.at(0).id, {"video", 7600}},    // -> 0:08
            {seed.at(1).id, {"video", 3725000}}, // -> 1:02:05
            {seed.at(2).id, {"video", 0}},       // unknown: the badge says VIDEO
            {seed.at(3).id, {"image", 5000}},    // a stray runtime on a photo is ignored
        };
        QByteArray sql;
        for (auto it = setup.cbegin(); it != setup.cend(); ++it) {
            const QByteArray id = it.key().toUtf8();
            sql += "UPDATE masters SET item_type = '" + it.value().first + "' WHERE master_id = 'm-" + id + "';\n";
            sql += "UPDATE assets SET duration_ms = " + QByteArray::number(it.value().second) + " WHERE asset_id = '" + id + "';\n";
        }
        QVERIFY(execSql(dbPath, sql));

        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        const auto got = db.getAsset("icloud", seed.at(1).id);
        QVERIFY(got.has_value());
        QCOMPARE(got->durationSec, quint16(3725));
        db.close();

        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 6);
        chitra::PhotoRowModel *model = backend.rowModel();
        auto tile = [model](const QString &id) { return model->assetAt(model->indexForKey("icloud|" + id)); };
        QCOMPARE(tile(seed.at(0).id).value("durationText").toString(), QString("0:08"));
        QCOMPARE(tile(seed.at(1).id).value("durationText").toString(), QString("1:02:05"));
        QVERIFY(tile(seed.at(2).id).value("isVideo").toBool());
        QCOMPARE(tile(seed.at(2).id).value("durationText").toString(), QString());
        QVERIFY(!tile(seed.at(3).id).value("isVideo").toBool());
        QCOMPARE(tile(seed.at(3).id).value("durationText").toString(), QString());
        QCOMPARE(tile(seed.at(4).id).value("durationText").toString(), QString());
    }

    // #22: switching library keeps the view and the date, clears the selection, closes the
    // viewer, and takes every count and My Albums with it; the choice survives a restart.
    void librarySwitcherKeepsDateAndFollowsEveryView() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        // Three photos a day for 400 days: -000 and -002 personal, -001 shared. Favorites every
        // tenth day. The newest day is personal only, so the libraries' newest photos differ.
        QVector<SyncRow> seed = syncRows("p", QDate(2026, 11, 30), 400, 3);
        for (SyncRow &r : seed)
            r.favorite = r.id.mid(2, 4).toInt() % 10 == 0;
        seed << syncRows("p-new", QDate(2026, 12, 1), 1, 1);
        QVERIFY(seedICloudCatalog(dbPath, seed));
        QVERIFY(execSql(dbPath,
            "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id LIKE 'p-%-001';"
            "UPDATE assets SET latitude = 10, longitude = 20 WHERE asset_id LIKE 'p-0000-%';"
            "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES "
            "  ('icloud', 'A', 'PrimarySync', 'album', 'Trip'), ('icloud', 'P', 'PrimarySync', 'album', 'Mine');"
            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'A', 'p-0000-000'), "
            "  ('icloud', 'A', 'p-0000-001'), ('icloud', 'A', 'p-0000-002'), ('icloud', 'P', 'p-0000-000');"));
        const auto loaded = [](chitra::Backend &b) {
            return !b.viewLoading() && b.rowModel()->loadedCount() == b.totalCount();
        };
        const auto albumCount = [](chitra::Backend &b, const QString &id) {
            for (const QVariant &a : b.userAlbums()) {
                if (a.toMap().value("albumId").toString() == id)
                    return a.toMap().value("itemCount").toInt();
            }
            return -1;
        };
        {
            chitra::Backend backend(opts);
            QTRY_VERIFY(loaded(backend));
            chitra::PhotoRowModel *model = backend.rowModel();
            QVERIFY(backend.hasSharedLibrary());
            QCOMPARE(backend.library(), QString("both"));
            QCOMPARE(backend.totalCount(), 1201);
            QTRY_COMPARE(albumCount(backend, "A"), 3);

            // At the newest photos it stays at the newest.
            QSignalSpy toRow(&backend, &chitra::Backend::scrollToRowRequested);
            QSignalSpy toPlace(&backend, &chitra::Backend::navigationPositionRequested);
            backend.setLibrary("shared");
            QTRY_VERIFY(loaded(backend) && backend.totalCount() == 400);
            QCOMPARE(toPlace.count(), 0);
            QCOMPARE(toRow.last().at(0).toInt(), 0);
            for (int i = 0; i < backend.totalCount(); ++i)
                QVERIFY(model->assetAt(i).value("isShared").toBool());
            QCOMPARE(backend.allCount(), 400);
            QCOMPARE(backend.favoritesCount(), 40);
            QCOMPARE(backend.geoCount(), 1);
            QCOMPARE(backend.wholeLibraryCount(), 1201); // the disk projection covers everything
            QCOMPARE(backend.sources().first().toMap().value("itemCount").toInt(), 400);
            QTRY_COMPARE(albumCount(backend, "A"), 1);
            QCOMPARE(albumCount(backend, "P"), 0);

            // Scrolled to a day, with its photo focused: the other library opens at that day.
            const int at = model->indexForKey("icloud|p-0200-001");
            QVERIFY(at > 0);
            const int day = model->localDayAt(at);
            backend.setFocusedIndex(at);
            backend.noteViewportTop(model->rowForAssetIndex(at), day / 10000, day / 100 % 100);
            backend.toggleSelected(at);
            QCOMPARE(backend.selectedCount(), 1);
            const int steps = backend.navHistory().size();
            backend.setLibrary("personal");
            QCOMPARE(backend.selectedCount(), 0);
            QTRY_VERIFY(loaded(backend) && backend.totalCount() == 801);
            QTRY_COMPARE(toPlace.count(), 1);
            QCOMPARE(model->rowAt(toPlace.last().at(0).toInt()).localDay, day);
            QTRY_COMPARE(model->localDayAt(backend.focusedIndex()), day);
            QCOMPARE(backend.navHistory().size(), steps); // not a place to go Back to

            // An open photo both libraries show: the viewer closes, the grid lands on it.
            const int open = model->indexForKey("icloud|p-0300-002");
            backend.openViewer(open);
            QVERIFY(backend.viewerOpen());
            backend.cycleLibrary(false); // personal, then shared
            QVERIFY(!backend.viewerOpen());
            QTRY_VERIFY(loaded(backend) && backend.totalCount() == 400);
            QTRY_COMPARE(model->compositeKeyAt(backend.focusedIndex()), QString("icloud|p-0300-001")); // the same day

            // Views and albums follow it, and a switch inside one stays in it.
            backend.setView("favorites");
            QTRY_VERIFY(loaded(backend) && backend.totalCount() == 40);
            backend.openAlbum("icloud", "A");
            QTRY_VERIFY(loaded(backend) && backend.totalCount() == 1);
            QCOMPARE(model->compositeKeyAt(0), QString("icloud|p-0000-001"));
            backend.cycleLibrary(true);
            QCOMPARE(backend.library(), QString("both"));
            QCOMPARE(backend.noticeMessage(), QString("Both Libraries"));
            QTRY_VERIFY(loaded(backend) && backend.totalCount() == 3);
            QCOMPARE(backend.activeAlbumId(), QString("A"));

            // An empty album in one library has a way back.
            backend.setLibrary("shared");
            backend.openAlbum("icloud", "P");
            QTRY_VERIFY(loaded(backend) && backend.totalCount() == 0);
            backend.setLibrary("both");
            QTRY_VERIFY(loaded(backend) && backend.totalCount() == 1);

            // Places.
            backend.openMap();
            QTRY_COMPARE(backend.mapController()->totalGeoCount(), 3);
            backend.setLibrary("personal");
            QTRY_COMPARE(backend.mapController()->totalGeoCount(), 2);
            QCOMPARE(backend.activeView(), QString("map"));
            QTRY_COMPARE(backend.geoCount(), 2);
        }
        {
            chitra::Backend backend(opts); // remembered, from the first frame
            QCOMPARE(backend.library(), QString("personal"));
            QCOMPARE(backend.totalCount(), 801);
            QTRY_COMPARE(albumCount(backend, "A"), 2);
        }
    }

    // #22: without a Shared Library nothing is filtered, whatever was chosen before; the
    // choice applies again when one arrives at a sync. New photos keep to their library.
    void librarySwitcherFollowsTheSharedLibraryComingAndGoing() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QVERIFY(QDir().mkpath(opts.dataDir));
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, syncRows("p", QDate(2026, 11, 30), 5, 2)));
        {
            QSettings settings(QDir(opts.dataDir).filePath("settings.ini"), QSettings::IniFormat);
            settings.setValue("ui/library", "shared");
        }
        const QByteArray join = syncUpsertSql(syncRows("s", QDate(2026, 11, 29), 2, 1))
            + "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id LIKE 's-%';";
        QVERIFY(write(dir.filePath("batch-1.sql"), join));
        opts.autoStartICloud = true;
        opts.syncExecutable = writeBatchSidecar(dir, dbPath);
        QVERIFY(!opts.syncExecutable.isEmpty());

        chitra::Backend backend(opts);
        const auto ids = [&] {
            QStringList out;
            for (int i = 0; i < backend.totalCount(); ++i)
                out << backend.rowModel()->assetAt(i).value("assetId").toString();
            return out;
        };
        QCOMPARE(backend.totalCount(), 10);
        QVERIFY(!backend.hasSharedLibrary());
        QCOMPARE(backend.library(), QString("both"));
        backend.setLibrary("personal"); // nothing to choose between
        backend.cycleLibrary(true);
        QCOMPARE(backend.library(), QString("both"));
        QVERIFY(backend.noticeMessage().isEmpty());

        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        QTRY_VERIFY(backend.hasSharedLibrary());
        QCOMPARE(backend.library(), QString("shared"));
        QTRY_COMPARE(ids(), QStringList({"s-0000-000", "s-0001-000"}));
        QTRY_VERIFY(!backend.syncBusy());
        // Write batches atomically (tmp + rename) so the mock sidecar never reads a half-written file.
        const auto writeBatch = [&](const QString &name, const QByteArray &sql) {
            const QString tmp = dir.filePath(name + ".tmp");
            return write(tmp, sql) && QFile::rename(tmp, dir.filePath(name));
        };
        QVERIFY(writeBatch("batch-2.sql",
                           syncUpsertSql(syncRows("p-late", QDate(2026, 12, 2), 1, 1))
                           + syncUpsertSql(syncRows("s-late", QDate(2026, 12, 1), 1, 1))
                           + "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id LIKE 's-late-%';"));
        backend.refreshNow();
        QTRY_COMPARE(ids(), QStringList({"s-late-0000-000", "s-0000-000", "s-0001-000"}));
        QTRY_VERIFY(!backend.syncBusy());
        QVERIFY(writeBatch("batch-3.sql", "UPDATE assets SET is_deleted = 1 WHERE zone_name = 'SharedSync-1';"));
        backend.refreshNow();
        QTRY_VERIFY(!backend.hasSharedLibrary());
        QCOMPARE(backend.library(), QString("both"));
        QTRY_COMPARE(backend.totalCount(), 11);
        QVERIFY(ids().contains("p-late-0000-000"));
    }

    // Album queries must walk an album's memberships and look each photo up by key,
    // never the whole library per album. Without ANALYZE statistics SQLite picked the
    // library index instead, taking hundreds of ms per album list on large libraries.
    // With 120k photos and 40 tiny albums the right plan takes about a millisecond and
    // the wrong one about a second on any machine, so the limits here hold under sanitizers too.
    void albumQueriesScaleWithAlbumSizeNotLibrarySize() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        {
            chitra::CatalogDb schema(dbPath);
            QVERIFY(schema.open());
        }
        constexpr int kPhotos = 120000;
        constexpr int kAlbums = 40;
        sqlite3 *raw = nullptr;
        QCOMPARE(sqlite3_open(dbPath.toUtf8().constData(), &raw), SQLITE_OK);
        auto closeRaw = qScopeGuard([&raw] { sqlite3_close(raw); });
        // Plain concatenation: QString::arg would also eat printf's %06d.
        const QByteArray photos = QByteArray::number(kPhotos);
        const QByteArray albumCount = QByteArray::number(kAlbums);
        const QByteArray fill = QByteArray(
            "BEGIN;"
            "INSERT INTO sources (source_id, kind, label, config_json, last_opened_epoch_ms) "
            "  VALUES ('icloud', 'icloud', 'iCloud Photos', '{}', 0);"
            "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i + 1 < " + photos + ") "
            "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, "
            "                    is_hidden, is_deleted) "
            "SELECT 'icloud', printf('p%06d', i), 'PrimarySync', '', 1700000000000 + i * 60000, "
            "       20230101 + (i / 1000), i % 97 = 0, i % 89 = 0 FROM n;"
            "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i + 1 < " + albumCount + ") "
            "INSERT INTO albums (source_id, album_id, zone_name, kind, title, position, cover_asset_id, item_count) "
            "SELECT 'icloud', printf('a%02d', i), 'PrimarySync', 'album', printf('Album %02d', i), i, '', 5 FROM n;"
            // Album i holds photos i*1000 .. i*1000+4: (i*1000) % 97 or % 89 hides a few.
            "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i + 1 < " + albumCount + " * 5) "
            "INSERT INTO album_assets (source_id, album_id, asset_id, position, added_epoch_ms) "
            "SELECT 'icloud', printf('a%02d', i / 5), printf('p%06d', (i / 5) * 1000 + i % 5), i % 5, 0 FROM n;"
            "COMMIT;");
        char *err = nullptr;
        QVERIFY2(sqlite3_exec(raw, fill.constData(), nullptr, nullptr, &err) == SQLITE_OK, err);

        // Expected live members per album, straight from the fill rule.
        auto liveMembers = [](int album) {
            int live = 0;
            for (int k = 0; k < 5; ++k) {
                const int i = album * 1000 + k;
                live += (i % 97 != 0 && i % 89 != 0);
            }
            return live;
        };

        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        auto bestOf3 = [](const std::function<void()> &fn) {
            qint64 best = std::numeric_limits<qint64>::max();
            for (int r = 0; r < 3; ++r) {
                QElapsedTimer t;
                t.start();
                fn();
                best = qMin(best, t.nsecsElapsed());
            }
            return double(best) / 1e6;
        };

        QVector<chitra::AlbumInfo> albums;
        const double listMs = bestOf3([&] { albums = db.listAlbums(); });
        QCOMPARE(albums.size(), kAlbums);
        for (const chitra::AlbumInfo &a : albums)
            QCOMPARE(a.itemCount, liveMembers(a.albumId.mid(1).toInt()));
        QVERIFY2(listMs < 250.0, qPrintable(QStringLiteral("listAlbums took %1 ms").arg(listMs)));

        chitra::CatalogFilter filter;
        filter.albumSourceId = QStringLiteral("icloud");
        filter.albumId = QStringLiteral("a00"); // photo 0 is hidden and deleted: 4 live
        int streamed = 0;
        const double streamMs = bestOf3([&] {
            streamed = 0;
            QVERIFY(db.streamGridAssets(filter, -1, [&streamed](const chitra::GridAssetRow &) { ++streamed; return true; }));
        });
        QCOMPARE(streamed, liveMembers(0));
        int dayTotal = 0;
        const double daysMs = bestOf3([&] {
            dayTotal = 0;
            for (const auto &d : db.loadDayCounts(filter))
                dayTotal += d.second;
        });
        QCOMPARE(dayTotal, liveMembers(0));
        int counted = 0;
        const double countMs = bestOf3([&] { counted = db.countAssetsForFilter(filter); });
        QCOMPARE(counted, liveMembers(0));
        // One album against the whole library index costs ~30 ms here and far more at 300k.
        QVERIFY2(streamMs < 15.0 && daysMs < 15.0 && countMs < 15.0,
                 qPrintable(QStringLiteral("album stream %1 ms, day counts %2 ms, count %3 ms")
                                .arg(streamMs).arg(daysMs).arg(countMs)));
    }

    // #51: library views leave out Shared Albums. Testing each row's source_id made the
    // startup counts look up every library row in the table, since their covering indexes
    // have no source_id (at 300k, the geo count went from ~5 ms to ~200 ms). The counts must
    // read about as many pages as a library without Shared Albums, and give the same numbers.
    void libraryCountsSkipSharedAlbumsWithoutReadingEveryRow() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        {
            chitra::CatalogDb schema(dbPath);
            QVERIFY(schema.open());
        }
        // Library rows go in out of day and latitude order, as a synced library's do, so
        // following an index visits the table's pages in no particular order. The Shared
        // Albums share some of the library's days and have a day of their own.
        QVERIFY(execSql(dbPath,
            "BEGIN;"
            "INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud Photos'),"
            "  ('icloud_shared', 'icloud_shared', 'Shared Albums');"
            "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i + 1 < 20000) "
            "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, "
            "  added_epoch_ms, is_favorite, is_hidden, is_deleted, has_adjustments, latitude, longitude, media_kinds) "
            "SELECT 'icloud', printf('p%05d', i), 'PrimarySync', '', 1600000000000 + ((i * 7919) % 3000) * 86400000 + i, "
            "  20200000 + (i * 7919) % 3000, 1700000000000 + i * 1000, i % 13 = 0, i % 97 = 0, i % 89 = 0, i % 17 = 0, "
            "  CASE WHEN i % 3 != 0 THEN (i * 31) % 170 - 85.0 END, CASE WHEN i % 3 != 0 THEN (i * 17) % 350 - 175.0 END, "
            "  (CASE WHEN i % 11 = 0 THEN 1 ELSE 0 END) | (CASE WHEN i % 7 = 0 THEN 2 ELSE 0 END) FROM n;"
            "WITH RECURSIVE n(j) AS (SELECT 0 UNION ALL SELECT j + 1 FROM n WHERE j + 1 < 40) "
            "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, "
            "  added_epoch_ms, is_favorite, is_hidden, is_deleted, has_adjustments, latitude, longitude, media_kinds) "
            "SELECT 'icloud_shared', printf('s%02d', j), 'SharedStream:s', '', 1600000000000 + j, "
            "  CASE WHEN j < 30 THEN 20200000 + j * 5 ELSE 20209999 END, 1720000000000 + j, j % 4 = 0, 0, j = 39, "
            "  j % 5 = 0, CASE WHEN j % 2 = 0 THEN 10.0 END, CASE WHEN j % 2 = 0 THEN 20.0 END, j % 3 FROM n;"
            // Half of the library's deleted photos are still in iCloud's Recently Deleted.
            "UPDATE assets SET in_recently_deleted = 1 WHERE source_id = 'icloud' AND is_deleted = 1 "
            "  AND CAST(substr(asset_id, 2) AS INTEGER) % 178 = 0;"
            "COMMIT;"));

        PageReadCounter pages;
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        struct Counts {
            QVector<QPair<int, int>> days, favoriteDays, videoDays, deletedDays;
            int all = 0, favorites = 0, videos = 0, recent = 0, edited = 0, deleted = 0, geo = 0;
            QVector<int> kinds;
            qint64 pagesRead = 0;
        };
        auto read = [&] {
            chitra::CatalogFilter favorites;
            favorites.favoritesOnly = true;
            chitra::CatalogFilter videos;
            videos.mediaKinds = chitra::MediaVideo;
            chitra::CatalogFilter recent;
            recent.addedSinceMs = 1700000000000LL + 15000 * 1000;
            chitra::CatalogFilter edited;
            edited.editedOnly = true;
            chitra::CatalogFilter deleted;
            deleted.deletedOnly = true;
            Counts c;
            pages.take();
            c.days = db.loadDayCounts({});
            c.favoriteDays = db.loadDayCounts(favorites);
            c.videoDays = db.loadDayCounts(videos);
            c.all = db.countAssetsForFilter({});
            c.favorites = db.countAssetsForFilter(favorites);
            c.videos = db.countAssetsForFilter(videos);
            c.recent = db.countAssetsForFilter(recent);
            c.edited = db.countAssetsForFilter(edited);
            c.deletedDays = db.loadDayCounts(deleted);
            c.deleted = db.countAssetsForFilter(deleted);
            c.geo = db.countGeoAssets();
            c.kinds = db.countMediaKinds();
            c.pagesRead = pages.take();
            return c;
        };
        auto compare = [](const Counts &got, const Counts &want) {
            QCOMPARE(got.days, want.days);
            QCOMPARE(got.favoriteDays, want.favoriteDays);
            QCOMPARE(got.videoDays, want.videoDays);
            QCOMPARE(got.all, want.all);
            QCOMPARE(got.favorites, want.favorites);
            QCOMPARE(got.videos, want.videos);
            QCOMPARE(got.recent, want.recent);
            QCOMPARE(got.edited, want.edited);
            QCOMPARE(got.deletedDays, want.deletedDays);
            QCOMPARE(got.deleted, want.deleted);
            QCOMPARE(got.geo, want.geo);
            QCOMPARE(got.kinds, want.kinds);
        };

        const Counts withShared = read();
        QVERIFY(execSql(dbPath, "DELETE FROM assets WHERE source_id = 'icloud_shared';"));
        const Counts sharedEmpty = read();
        QVERIFY(execSql(dbPath, "DELETE FROM sources WHERE source_id = 'icloud_shared';"));
        const Counts library = read();

        // The fixture exercises every count, and none of them includes a Shared Album photo.
        QVERIFY(library.days.size() > 1000);
        QVERIFY(library.favorites > 0 && library.videos > 0 && library.recent > 0 && library.edited > 0);
        QVERIFY(library.geo > 0 && library.kinds.value(0) > 0 && library.kinds.value(1) > 0);
        // Every 178th of 20,000, less the two of them that are hidden; the other deleted photos
        // are gone for good.
        QCOMPARE(library.deleted, 111);
        QCOMPARE(library.deletedDays.size(), 111);
        compare(withShared, library);
        compare(sharedEmpty, library);

        // Reading every library row costs tens of thousands of pages here; leaving out 40
        // Shared Album photos costs a few pages per photo per count.
        QVERIFY2(withShared.pagesRead < library.pagesRead + 4000,
                 qPrintable(QStringLiteral("library counts read %1 pages with Shared Albums, %2 without")
                                .arg(withShared.pagesRead).arg(library.pagesRead)));
    }

    // #22: every row and count follows the library switcher. Personal and Shared together are
    // exactly Both, Shared Albums belong to neither, and a file waiting to upload is personal.
    // Both's queries stay what they were; the others must not look up every photo's row to
    // learn its zone (~250 ms at 300k), so they may only read a little more than Both.
    void libraryFilterSplitsRowsAndCountsWithoutReadingEveryRow() {
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        {
            chitra::CatalogDb schema(dbPath);
            QVERIFY(schema.open());
            QVERIFY(!schema.hasSharedLibrary());
            QCOMPARE(schema.effectiveLibrary(chitra::Library::Shared), chitra::Library::Both);
        }
        QVERIFY(execSql(dbPath,
            "BEGIN;"
            "INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud Photos'),"
            "  ('icloud_shared', 'icloud_shared', 'Shared Albums'), ('upload', 'upload', 'Uploads');"
            "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i + 1 < 20000) "
            "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, "
            "  added_epoch_ms, is_favorite, is_hidden, is_deleted, has_adjustments, latitude, longitude, media_kinds) "
            "SELECT 'icloud', printf('%s%05d', CASE WHEN i % 5 < 2 THEN 's' ELSE 'p' END, i), "
            "  CASE WHEN i % 5 < 2 THEN 'SharedSync-1' ELSE 'PrimarySync' END, '', "
            "  1600000000000 + ((i * 7919) % 3000) * 86400000 + i, 20200000 + (i * 7919) % 3000, "
            "  1700000000000 + i * 1000, i % 13 = 0, i % 97 = 0, i % 89 = 0, i % 17 = 0, "
            "  CASE WHEN i % 3 != 0 THEN (i * 31) % 170 - 85.0 END, CASE WHEN i % 3 != 0 THEN (i * 17) % 350 - 175.0 END, "
            "  (CASE WHEN i % 11 = 0 THEN 1 ELSE 0 END) | (CASE WHEN i % 7 = 0 THEN 2 ELSE 0 END) FROM n;"
            "INSERT INTO assets (source_id, asset_id, zone_name, local_day, capture_epoch_ms, added_epoch_ms, latitude, longitude) VALUES "
            "  ('upload', 'p-u1', '', 20290101, 1800000000000, 1800000000000, 1.0, 1.0), "
            "  ('icloud_shared', 'x1', 'SharedStream:x', 20290102, 1800000001000, 1800000001000, 2.0, 2.0);"
            "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES "
            "  ('icloud', 'A', 'PrimarySync', 'album', 'Trip'), ('icloud_shared', 'X', 'SharedStream:x', 'shared', 'Family');"
            "INSERT INTO album_assets (source_id, album_id, asset_id) "
            "  SELECT source_id, 'A', asset_id FROM assets WHERE source_id = 'icloud' AND rowid % 51 = 0;"
            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud_shared', 'X', 'x1');"
            "COMMIT;"));

        PageReadCounter pages;
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        QVERIFY(db.hasSharedLibrary());
        QCOMPARE(db.effectiveLibrary(chitra::Library::Shared), chitra::Library::Shared);

        using chitra::Library;
        const auto rows = [&](chitra::CatalogFilter f, Library library, qint64 afterRowid = -1) {
            f.library = library;
            QStringList ids;
            db.streamGridAssets(f, afterRowid, [&](const chitra::GridAssetRow &row) {
                ids << QString::fromUtf8(row.assetId);
                return true;
            });
            return ids;
        };
        const auto dayTotal = [&](chitra::CatalogFilter f, Library library) {
            f.library = library;
            int n = 0;
            for (const auto &d : db.loadDayCounts(f)) {
                if (d.second <= 0)
                    return -1;
                n += d.second;
            }
            return n;
        };
        const auto count = [&](chitra::CatalogFilter f, Library library) {
            f.library = library;
            return db.countAssetsForFilter(f);
        };
        chitra::CatalogFilter all, favorites, videos, recent, edited, album, source;
        favorites.favoritesOnly = true;
        videos.mediaKinds = chitra::MediaVideo;
        recent.addedSinceMs = 1700000000000LL + 15000 * 1000;
        edited.editedOnly = true;
        album.albumSourceId = "icloud";
        album.albumId = "A";
        source.sourceId = "icloud";
        for (const chitra::CatalogFilter &f : {all, favorites, videos, recent, edited, album, source}) {
            for (const qint64 after : {qint64(-1), qint64(18000)}) {
                const QStringList both = rows(f, Library::Both, after);
                QStringList personal, shared; // Both's rows in their order, parted by id
                for (const QString &id : both)
                    (id.startsWith('s') ? shared : personal) << id;
                QVERIFY(!personal.isEmpty() && !shared.isEmpty());
                QVERIFY(!both.contains("x1"));
                QCOMPARE(rows(f, Library::Personal, after), personal);
                QCOMPARE(rows(f, Library::Shared, after), shared);
                if (after >= 0)
                    continue;
                QCOMPARE(count(f, Library::Both), int(both.size()));
                QCOMPARE(count(f, Library::Personal), int(personal.size()));
                QCOMPARE(count(f, Library::Shared), int(shared.size()));
                QCOMPARE(dayTotal(f, Library::Personal), int(personal.size()));
                QCOMPARE(dayTotal(f, Library::Shared), int(shared.size()));
            }
        }
        // A Shared Album shows all its photos whichever library is chosen.
        chitra::CatalogFilter sharedAlbum;
        sharedAlbum.albumSourceId = "icloud_shared";
        sharedAlbum.albumId = "X";
        for (const Library library : {Library::Both, Library::Personal, Library::Shared}) {
            QCOMPARE(rows(sharedAlbum, library), QStringList("x1"));
            QCOMPARE(count(sharedAlbum, library), 1);
            QCOMPARE(dayTotal(sharedAlbum, library), 1);
            int trip = -1, family = -1;
            for (const chitra::AlbumInfo &a : db.listAlbums(QString(), library))
                (a.albumId == "A" ? trip : family) = a.itemCount;
            QCOMPARE(trip, count(album, library));
            QCOMPARE(family, 1);
            QStringList geo;
            chitra::GeoBounds box{90, -90, 180, -180};
            for (const chitra::GeoAsset &g : db.loadGeoAssets(library)) {
                geo << g.assetId;
                box = {std::min(box.minLat, g.latitude), std::max(box.maxLat, g.latitude),
                       std::min(box.minLon, g.longitude), std::max(box.maxLon, g.longitude)};
            }
            const auto bounds = db.geoBounds(library);
            QVERIFY(bounds);
            QCOMPARE(QRectF(QPointF(bounds->minLon, bounds->minLat), QPointF(bounds->maxLon, bounds->maxLat)),
                     QRectF(QPointF(box.minLon, box.minLat), QPointF(box.maxLon, box.maxLat)));
            QCOMPARE(db.countGeoAssets(library), int(geo.size()));
            QVERIFY(!geo.contains("x1"));
            const auto inGeo = [&](const char *prefix) { return !geo.filter(QRegularExpression(QStringLiteral("^") + prefix)).isEmpty(); };
            QCOMPARE(inGeo("p"), library != Library::Shared);
            QCOMPARE(inGeo("s"), library != Library::Personal);
            QCOMPARE(db.countMediaKinds(library).value(0), count(videos, library));
        }
        qint64 newest = 0;
        const int newBoth = db.countNewSince(QString(), recent.addedSinceMs - 1);
        const int newPersonal = db.countNewSince(QString(), recent.addedSinceMs - 1, &newest, Library::Personal);
        QCOMPARE(newest, 1800000000000LL); // the upload's placeholder
        const int newShared = db.countNewSince(QString(), recent.addedSinceMs - 1, &newest, Library::Shared);
        QVERIFY(newest < 1800000000000LL && newShared > 0);
        QCOMPARE(newPersonal + newShared, newBoth);

        // What one catalog update reads.
        const auto pagesRead = [&](Library library) {
            pages.take();
            for (const chitra::CatalogFilter &f : {all, favorites, recent, edited})
                count(f, library);
            dayTotal(all, library);
            db.countGeoAssets(library);
            db.countMediaKinds(library);
            return pages.take();
        };
        const qint64 both = pagesRead(Library::Both);
        // Personal reads Both's pages plus Shared's (2.3 times Both here); without the index
        // it is 6 times, and grows with the library.
        for (const Library library : {Library::Personal, Library::Shared}) {
            const qint64 read = pagesRead(library);
            QVERIFY2(read < both * 4, qPrintable(QStringLiteral("library %1 read %2 pages, both %3")
                                                        .arg(int(library)).arg(read).arg(both)));
        }
    }

    void albumsTreeFilteringAndSharedIsolation() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            chitra::SourceInfo icloud{"icloud", "icloud", "iCloud Photos", "{}", 0, 0};
            chitra::SourceInfo shared{"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0};
            QVERIFY(db.upsertSource(icloud));
            QVERIFY(db.upsertSource(shared));

            auto makeAsset = [](const QString &sid, const QString &aid, int day, qint64 ts, bool fav) {
                auto a = fixtures::asset(aid, aid + ".jpg", day, ts, fav ? chitra::FlagFavorite : chitra::FlagNone,
                                         sid);
                a.width = 400;
                a.height = 300;
                return a;
            };
            QVERIFY(fixtures::seedAssets(db, "icloud", {
                makeAsset("icloud", "lib-1", 20260601, 1780272000000LL, true),
                makeAsset("icloud", "lib-2", 20260602, 1780358400000LL, false),
                makeAsset("icloud", "lib-3", 20260603, 1780444800000LL, false),
            }));
            QVERIFY(fixtures::seedAssets(db, "icloud_shared", {
                makeAsset("icloud_shared", "sh-1", 20260604, 1780531200000LL, true),
                makeAsset("icloud_shared", "sh-2", 20260605, 1780617600000LL, false),
            }));

            QVERIFY(db.upsertAlbum({"icloud", "f-trips", "PrimarySync", "folder", "Trips", "", 0, true, "", 0}));
            QVERIFY(db.upsertAlbum({"icloud", "alb-kyoto", "PrimarySync", "album", "Kyoto", "f-trips", 1, true, "lib-2", 2}));
            QVERIFY(db.replaceAlbumAssets("icloud", "alb-kyoto", {"lib-2", "lib-3"}));

            QVERIFY(db.upsertAlbum({"icloud_shared", "sh-hike", "SharedStream:sh-hike", "shared", "Weekend Hike", "", 0, true, "sh-1", 2}));
            QVERIFY(db.replaceAlbumAssets("icloud_shared", "sh-hike", {"sh-1", "sh-2"}));
            // An ID is one album's only within its source.
            QVERIFY(db.upsertAlbum({"icloud_shared", "alb-kyoto", "SharedStream:alb-kyoto", "shared", "Kyoto Friends", "", 1, true, "sh-1", 1}));
            QVERIFY(db.replaceAlbumAssets("icloud_shared", "alb-kyoto", {"sh-1"}));
        }

        chitra::Backend backend(opts, new FakeFilePicker);
        QAbstractItemModelTester tester(backend.rowModel(), QAbstractItemModelTester::FailureReportingMode::QtTest);
        QTRY_COMPARE(backend.allCount(), 3);
        QCOMPARE(backend.favoritesCount(), 1);
        QCOMPARE(backend.totalCount(), 3);

        // The album list is read beside the grid, not before the first frame.
        QTRY_COMPARE(backend.userAlbums().size(), 2);
        QCOMPARE(backend.userAlbums().at(0).toMap().value("albumId").toString(), QString("f-trips"));
        QCOMPARE(backend.userAlbums().at(0).toMap().value("depth").toInt(), 0);
        QCOMPARE(backend.userAlbums().at(1).toMap().value("albumId").toString(), QString("alb-kyoto"));
        QCOMPARE(backend.userAlbums().at(1).toMap().value("depth").toInt(), 1);
        QCOMPARE(backend.userAlbums().at(1).toMap().value("itemCount").toInt(), 2);

        QCOMPARE(backend.sharedAlbums().size(), 2);
        QCOMPARE(backend.sharedAlbums().at(0).toMap().value("albumId").toString(), QString("sh-hike"));
        QCOMPARE(backend.sharedAlbums().at(0).toMap().value("itemCount").toInt(), 2);

        backend.toggleAlbumFolder("f-trips");
        QCOMPARE(backend.userAlbums().size(), 1);
        backend.toggleAlbumFolder("f-trips");
        QCOMPARE(backend.userAlbums().size(), 2);

        backend.openAlbum("icloud", "alb-kyoto");
        QCOMPARE(backend.activeView(), QString("album"));
        QCOMPARE(backend.activeAlbumTitle(), QString("Kyoto"));
        QTRY_COMPARE(backend.totalCount(), 2);
        QCOMPARE(backend.allCount(), 3);
        QCOMPARE(backend.rowModel()->assetAt(0).value("assetId").toString(), QString("lib-3"));
        QCOMPARE(backend.rowModel()->assetAt(1).value("assetId").toString(), QString("lib-2"));

        backend.openAlbum("icloud_shared", "sh-hike");
        QCOMPARE(backend.activeAlbumTitle(), QString("Weekend Hike"));
        QTRY_COMPARE(backend.rowModel()->assetAt(0).value("sourceId").toString(), QString("icloud_shared"));
        QCOMPARE(backend.totalCount(), 2);
        QCOMPARE(backend.allCount(), 3);

        backend.openAlbum("icloud_shared", "alb-kyoto");
        QCOMPARE(backend.activeAlbumTitle(), QString("Kyoto Friends"));
        backend.goBack();
        QCOMPARE(backend.activeAlbumTitle(), QString("Weekend Hike"));
        backend.goBack();
        QCOMPARE(backend.activeAlbumTitle(), QString("Kyoto"));
        backend.goForward();
        backend.goForward();
        QCOMPARE(backend.activeAlbumTitle(), QString("Kyoto Friends"));
    }

    // Q28: a media-type row shows exactly the library photos with that media_kinds bit,
    // newest first; hidden, deleted and Shared Album photos stay out of views and counts.
    void mediaTypeViewsFilterByKindAndCount() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVERIFY(db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));
            auto makeAsset = [](const QString &sid, const QString &aid, int n) {
                auto a = fixtures::asset(aid, aid + ".jpg", 20260600 + n, 1780272000000LL + n * 86400000LL,
                                         chitra::FlagNone, sid);
                a.width = 400;
                a.height = 300;
                return a;
            };
            QVERIFY(fixtures::seedAssets(db, "icloud", {
                makeAsset("icloud", "plain", 1), makeAsset("icloud", "pano", 2), makeAsset("icloud", "live-burst", 3),
                makeAsset("icloud", "slomo", 4), makeAsset("icloud", "pano-hidden", 5),
                makeAsset("icloud", "pano-deleted", 6), makeAsset("icloud", "gif", 7),
            }));
            QVERIFY(fixtures::seedAssets(db, "icloud_shared", {makeAsset("icloud_shared", "shared-pano", 8)}));
        }
        using namespace chitra;
        QVERIFY(execSql(dbPath, QByteArray(
            "UPDATE assets SET media_kinds = CASE asset_id"
            " WHEN 'pano' THEN ") + QByteArray::number(MediaPanorama)
            + " WHEN 'live-burst' THEN " + QByteArray::number(MediaLive | MediaBurst)
            + " WHEN 'slomo' THEN " + QByteArray::number(MediaVideo | MediaSlomo)
            + " WHEN 'pano-hidden' THEN " + QByteArray::number(MediaPanorama)
            + " WHEN 'pano-deleted' THEN " + QByteArray::number(MediaPanorama)
            + " WHEN 'gif' THEN " + QByteArray::number(MediaAnimated)
            + " WHEN 'shared-pano' THEN " + QByteArray::number(MediaPanorama) + " ELSE 0 END;"
            "UPDATE assets SET is_hidden = 1 WHERE asset_id = 'pano-hidden';"
            "UPDATE assets SET is_deleted = 1 WHERE asset_id = 'pano-deleted';"));

        Backend backend(opts, new FakeFilePicker);
        QAbstractItemModelTester tester(backend.rowModel(), QAbstractItemModelTester::FailureReportingMode::QtTest);
        QTRY_COMPARE(backend.allCount(), 5);
        // Counts per kind, in bit order: video, live, portrait, panorama, time-lapse, slo-mo,
        // burst, screenshot, animated.
        QTRY_COMPARE(backend.mediaKindCounts(), QVariantList({1, 1, 0, 1, 0, 1, 1, 0, 1}));

        const auto shownIds = [&] {
            QStringList ids;
            for (int i = 0; i < backend.totalCount(); ++i)
                ids << backend.rowModel()->assetAt(i).value("assetId").toString();
            return ids;
        };
        backend.setView("panoramas");
        QCOMPARE(backend.activeView(), QString("panoramas"));
        QTRY_COMPARE(backend.totalCount(), 1);
        QCOMPARE(shownIds(), QStringList({"pano"}));
        QCOMPARE(backend.allCount(), 5);
        QCOMPARE(backend.backTarget().value("kind").toString(), QString("all"));

        backend.setView("bursts");
        QTRY_COMPARE(shownIds(), QStringList({"live-burst"}));
        QCOMPARE(backend.backTarget().value("kind").toString(), QString("view"));
        QCOMPARE(backend.backTarget().value("view").toString(), QString("panoramas"));
        backend.setView("live");
        QTRY_COMPARE(shownIds(), QStringList({"live-burst"}));
        backend.setView("slomo");
        QTRY_COMPARE(shownIds(), QStringList({"slomo"}));
        backend.setView("videos");
        QTRY_COMPARE(shownIds(), QStringList({"slomo"}));
        backend.setView("animated");
        QTRY_COMPARE(shownIds(), QStringList({"gif"}));
        backend.setView("portrait");
        QTRY_COMPARE(backend.totalCount(), 0);

        backend.goBack();
        QCOMPARE(backend.activeView(), QString("animated"));
        QTRY_COMPARE(shownIds(), QStringList({"gif"}));

        // Media types are library-wide like their counts: opened from a source, they drop
        // it rather than show that source's panoramas (here a Shared Album one) under a
        // count that excludes them. Picking a source from a media type shows its photos.
        backend.showSource("icloud_shared");
        QTRY_COMPARE(shownIds(), QStringList({"shared-pano"}));
        backend.setView("panoramas");
        QCOMPARE(backend.activeSourceId(), QString());
        QTRY_COMPARE(shownIds(), QStringList({"pano"}));
        backend.showSource("icloud_shared");
        QCOMPARE(backend.activeView(), QString("all"));
        QTRY_COMPARE(shownIds(), QStringList({"shared-pano"}));
        backend.setView("panoramas");
        QTRY_COMPARE(shownIds(), QStringList({"pano"}));

        // An unknown view still falls back to All Photos.
        backend.setView("selfies");
        QCOMPARE(backend.activeView(), QString("all"));
        QTRY_COMPARE(backend.totalCount(), 5);
    }

    // Recently Deleted (#24): the deleted photos iCloud still holds, and no others; days
    // remaining only from a date that makes sense; nothing in it can be changed.
    // Recently Deleted follows Both / Personal / Shared like the other views, count included (#22).
    void recentlyDeletedFollowsTheLibraryChoice() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVector<chitra::LightAsset> assets;
            for (const char *id : {"mine", "mine-deleted-1", "mine-deleted-2", "ours", "ours-deleted"}) {
                auto a = fixtures::asset(id, {}, 20200101 + int(assets.size()),
                                         1577836800000LL + assets.size() * 86400000LL);
                a.filename = a.assetId + ".jpg";
                a.width = 400;
                a.height = 300;
                assets << a;
            }
            QVERIFY(fixtures::seedAssets(db, "icloud", assets));
        }
        QVERIFY(execSql(dbPath,
            "UPDATE assets SET zone_name = 'SharedSync-0000' WHERE asset_id LIKE 'ours%';"
            "UPDATE assets SET is_deleted = 1, in_recently_deleted = 1 WHERE asset_id LIKE '%deleted%';"));

        chitra::Backend backend(opts, new FakeFilePicker);
        const auto shownIds = [&] {
            QStringList ids;
            for (int i = 0; i < backend.totalCount(); ++i)
                ids << backend.rowModel()->assetAt(i).value("assetId").toString();
            return ids;
        };
        QTRY_COMPARE(backend.allCount(), 2);
        QCOMPARE(backend.deletedCount(), 3);
        backend.setView("deleted");
        QTRY_COMPARE(shownIds(), QStringList({"ours-deleted", "mine-deleted-2", "mine-deleted-1"}));

        backend.setLibrary("shared");
        QTRY_COMPARE(shownIds(), QStringList({"ours-deleted"}));
        QCOMPARE(backend.deletedCount(), 1);
        backend.setLibrary("personal");
        QTRY_COMPARE(shownIds(), QStringList({"mine-deleted-2", "mine-deleted-1"}));
        QCOMPARE(backend.deletedCount(), 2);
        backend.setLibrary("both");
        QTRY_COMPARE(backend.deletedCount(), 3);
        QCOMPARE(shownIds().size(), 3);
    }

    void recentlyDeletedView() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVERIFY(db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));
            auto makeAsset = [](const QString &sid, const QString &aid, int n) {
                auto a = fixtures::asset(aid, aid + ".jpg", 20200100 + n, 0, chitra::FlagNone, sid);
                a.captureEpochMs = 1577836800000LL + n * 86400000LL; // January 2020
                a.width = 400;
                a.height = 300;
                return a;
            };
            QVERIFY(fixtures::seedAssets(db, "icloud", {
                makeAsset("icloud", "live", 1), makeAsset("icloud", "gone-for-good", 2),
                makeAsset("icloud", "deleted-12-days", 3), makeAsset("icloud", "deleted-no-date", 4),
                makeAsset("icloud", "deleted-date-past", 5), makeAsset("icloud", "deleted-date-far", 6),
                makeAsset("icloud", "deleted-hidden", 7), makeAsset("icloud", "deleted-tomorrow", 8),
                makeAsset("icloud", "deleted-40-days", 9),
            }));
            QVERIFY(fixtures::seedAssets(db, "icloud_shared", {makeAsset("icloud_shared", "shared", 10)}));
        }
        QDate today(2026, 6, 15);
        opts.today = [&today] { return today; };
        const auto at = [&](int days) {
            return QByteArray::number(QDateTime(today.addDays(days), QTime(9, 30)).toMSecsSinceEpoch());
        };
        QVERIFY(execSql(dbPath,
            "UPDATE assets SET is_deleted = 1 WHERE asset_id LIKE 'deleted-%' OR asset_id = 'gone-for-good';"
            "UPDATE assets SET in_recently_deleted = 1 WHERE asset_id LIKE 'deleted-%';"
            // Hidden photos are in no view yet, deleted or not.
            "UPDATE assets SET is_hidden = 1 WHERE asset_id = 'deleted-hidden';"
            // A date on a photo iCloud no longer lists must not bring it back.
            "UPDATE assets SET expunge_epoch_ms = " + at(12) + " WHERE asset_id IN ('deleted-12-days', 'gone-for-good');"
            "UPDATE assets SET expunge_epoch_ms = " + at(-18) + " WHERE asset_id = 'deleted-date-past';"
            "UPDATE assets SET expunge_epoch_ms = " + at(41) + " WHERE asset_id = 'deleted-date-far';"
            "UPDATE assets SET expunge_epoch_ms = " + at(1) + " WHERE asset_id = 'deleted-tomorrow';"
            "UPDATE assets SET expunge_epoch_ms = " + at(40) + " WHERE asset_id = 'deleted-40-days';"));

        const QStringList before = {"deleted-40-days", "deleted-tomorrow", "deleted-date-far",
                                    "deleted-date-past", "deleted-no-date", "deleted-12-days"};
        {
            chitra::Backend backend(opts, new FakeFilePicker);
            QAbstractItemModelTester tester(backend.rowModel(), QAbstractItemModelTester::FailureReportingMode::QtTest);
            QTRY_COMPARE(backend.allCount(), 1);
            QCOMPARE(backend.deletedCount(), 6);
            // The date is read with the view only: nothing is held for it elsewhere.
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-12-days"), -1);

            const auto shownIds = [&] {
                QStringList ids;
                for (int i = 0; i < backend.totalCount(); ++i)
                    ids << backend.rowModel()->assetAt(i).value("assetId").toString();
                return ids;
            };
            backend.showSource("icloud_shared");
            backend.setView("deleted");
            QCOMPARE(backend.activeView(), QString("deleted"));
            QCOMPARE(backend.activeSourceId(), QString()); // spans the library, like its count
            // Capture order, newest first; a hidden photo that was deleted is listed too.
            QTRY_COMPARE(shownIds(), before);
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-12-days"), 12);
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-tomorrow"), 1);
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-40-days"), 40);
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-no-date"), -1);
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-date-past"), -1); // not a removal time, whatever it is
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-date-far"), -1);  // longer than iCloud keeps anything
            QCOMPARE(backend.deletedDaysLeft("icloud|gone-for-good"), -1);
            QCOMPARE(backend.deletedDaysLeft("icloud|live"), -1);
            // The number follows the calendar, and the badges hear of a new day when the
            // owner comes back, though nothing in the catalog changed.
            QSignalSpy updated(&backend, &chitra::Backend::catalogUpdated);
            backend.onWindowActivated();
            QCOMPARE(updated.count(), 0);
            today = today.addDays(11);
            backend.onWindowActivated();
            QCOMPARE(updated.count(), 1);
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-12-days"), 1);
            today = today.addDays(1);
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-12-days"), -1);
            today = QDate(2026, 6, 15);
            backend.setView("all");
            QTRY_COMPARE(shownIds(), QStringList({"live"}));
            QCOMPARE(backend.deletedDaysLeft("icloud|deleted-12-days"), -1);
        }

        // A sync moves photos in and out of the view without a new rowid, and here without
        // changing the count: one restored, one removed for good, one deleted, one listed
        // again. The cheap update after a sync batch (no verify asked) must still show it.
        chitra::CatalogLoader loader(dbPath);
        QVector<chitra::CatalogLoader::Message> messages;
        loader.setHandler([&](chitra::CatalogLoader::Message &&m) { messages.push_back(std::move(m)); });
        chitra::CatalogFilter deleted;
        deleted.deletedOnly = true;
        const auto ids = [](const chitra::SnapshotPtr &snap) {
            QStringList out;
            for (int i = 0; i < snap->size(); ++i)
                out << snap->photo(i).assetId();
            return out;
        };
        loader.startFullLoad(1, deleted, 0, 0);
        QVERIFY(loader.waitAndDeliver(10000));
        const chitra::SnapshotPtr base = messages.first().snapshot;
        QTRY_VERIFY(std::any_of(messages.cbegin(), messages.cend(), [](const auto &m) {
            return m.kind == chitra::CatalogLoader::Message::Kind::LoadDone;
        }));
        QCOMPARE(ids(base), before);
        QCOMPARE(messages.first().counts.deletedExpiry.size(), 5);
        QVERIFY(execSql(dbPath,
            "UPDATE assets SET is_deleted = 0, in_recently_deleted = 0, expunge_epoch_ms = 0 WHERE asset_id = 'deleted-12-days';"
            "UPDATE assets SET in_recently_deleted = 0 WHERE asset_id = 'deleted-no-date';"
            "UPDATE assets SET is_deleted = 1, in_recently_deleted = 1, expunge_epoch_ms = " + at(30) + " WHERE asset_id = 'live';"
            "UPDATE assets SET in_recently_deleted = 1 WHERE asset_id = 'gone-for-good';"));
        messages.clear();
        loader.startUpdate(1, deleted, 0, 0, base, false);
        QVERIFY(loader.waitAndDeliver(10000));
        QVERIFY(messages.first().changed);
        QCOMPARE(ids(messages.first().snapshot), QStringList({"deleted-40-days", "deleted-tomorrow",
                                                             "deleted-date-far", "deleted-date-past", "gone-for-good", "live"}));
        QCOMPARE(messages.first().counts.deleted, 6);
        QCOMPARE(messages.first().counts.all, 1);
        QCOMPARE(messages.first().counts.deletedExpiry.value("icloud|live"), at(30).toLongLong());
        QVERIFY(!messages.first().counts.deletedExpiry.contains("icloud|deleted-12-days"));
        // Other views read no dates at all.
        messages.clear();
        loader.startFullLoad(2, chitra::CatalogFilter(), 0, 0);
        QVERIFY(loader.waitAndDeliver(10000));
        QCOMPARE(messages.first().counts.deleted, 6);
        QVERIFY(messages.first().counts.deletedExpiry.isEmpty());
    }

    void recentlyAddedAndEditedViews() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVERIFY(db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));
            auto makeAsset = [](const QString &sid, const QString &aid, int n) {
                auto a = fixtures::asset(aid, aid + ".jpg", 20200100 + n, 0, chitra::FlagNone, sid);
                a.captureEpochMs = 1577836800000LL + n * 86400000LL; // January 2020
                a.width = 400;
                a.height = 300;
                return a;
            };
            QVERIFY(fixtures::seedAssets(db, "icloud", {
                makeAsset("icloud", "old-scan-added-today", 1), makeAsset("icloud", "added-at-cutoff", 2),
                makeAsset("icloud", "added-before-cutoff", 3), makeAsset("icloud", "edited-long-ago", 4),
                makeAsset("icloud", "recent-hidden", 5), makeAsset("icloud", "edited-deleted", 6),
            }));
            QVERIFY(fixtures::seedAssets(db, "icloud_shared", {makeAsset("icloud_shared", "shared-recent-edited", 7)}));
        }
        // A fixed "today", and the 30-day cutoff worked out by hand rather than by the
        // helper the filter uses, so a change to the window fails here.
        QDate today(2026, 6, 15);
        opts.today = [&today] { return today; };
        const qint64 cutoff = QDateTime(QDate(2026, 5, 16), QTime(0, 0)).toMSecsSinceEpoch();
        const qint64 now = QDateTime(today, QTime(12, 0)).toMSecsSinceEpoch();
        const auto ms = [](qint64 v) { return QByteArray::number(v); };
        QVERIFY(execSql(dbPath, "UPDATE assets SET added_epoch_ms = " + ms(cutoff - 86400000LL) + ";"
                                "UPDATE assets SET added_epoch_ms = " + ms(now) + " WHERE asset_id IN "
                                "('old-scan-added-today', 'recent-hidden', 'shared-recent-edited');"
                                "UPDATE assets SET added_epoch_ms = " + ms(cutoff) + " WHERE asset_id = 'added-at-cutoff';"
                                "UPDATE assets SET added_epoch_ms = " + ms(cutoff - 1) + " WHERE asset_id = 'added-before-cutoff';"
                                "UPDATE assets SET has_adjustments = 1 WHERE asset_id IN "
                                "('edited-long-ago', 'edited-deleted', 'shared-recent-edited');"
                                "UPDATE assets SET is_hidden = 1 WHERE asset_id = 'recent-hidden';"
                                "UPDATE assets SET is_deleted = 1 WHERE asset_id = 'edited-deleted';"));

        chitra::Backend backend(opts, new FakeFilePicker);
        QAbstractItemModelTester tester(backend.rowModel(), QAbstractItemModelTester::FailureReportingMode::QtTest);
        QTRY_COMPARE(backend.allCount(), 4);
        QCOMPARE(backend.recentCount(), 2);
        QCOMPARE(backend.editedCount(), 1);

        const auto shownIds = [&] {
            QStringList ids;
            for (int i = 0; i < backend.totalCount(); ++i)
                ids << backend.rowModel()->assetAt(i).value("assetId").toString();
            return ids;
        };
        backend.setView("recent");
        QCOMPARE(backend.activeView(), QString("recent"));
        // Capture order, newest first: an old photo added today sits under its old date.
        QTRY_COMPARE(shownIds(), QStringList({"added-at-cutoff", "old-scan-added-today"}));
        backend.setView("edited");
        QTRY_COMPARE(shownIds(), QStringList({"edited-long-ago"}));
        QCOMPARE(backend.backTarget().value("kind").toString(), QString("view"));
        QCOMPARE(backend.backTarget().value("view").toString(), QString("recent"));
        backend.goBack();
        QCOMPARE(backend.activeView(), QString("recent"));
        QTRY_COMPARE(backend.totalCount(), 2);

        // Both views span the library, like their counts: opened from Shared Albums they
        // drop the source instead of showing its photos.
        backend.showSource("icloud_shared");
        QTRY_COMPARE(shownIds(), QStringList({"shared-recent-edited"}));
        backend.setView("recent");
        QCOMPARE(backend.activeSourceId(), QString());
        QTRY_COMPARE(shownIds(), QStringList({"added-at-cutoff", "old-scan-added-today"}));
        backend.showSource("icloud_shared");
        backend.setView("edited");
        QCOMPARE(backend.activeSourceId(), QString());
        QTRY_COMPARE(shownIds(), QStringList({"edited-long-ago"}));

        // Left open past midnight: coming back to the window moves the window on a day.
        backend.setView("recent");
        QTRY_COMPARE(backend.totalCount(), 2);
        today = today.addDays(1);
        backend.onWindowActivated();
        QTRY_COMPARE(shownIds(), QStringList({"old-scan-added-today"}));
        QTRY_COMPARE(backend.recentCount(), 1);
        // Elsewhere only the count moves, on R as well. One photo falls out of the moved
        // window and one stays in it: 2 only if R recounted with the new cutoff (no
        // recount leaves 1, a recount with the old cutoff gives 3).
        backend.setView("all");
        QTRY_COMPARE(backend.totalCount(), 4);
        const auto at = [&](int day) { return ms(QDateTime(QDate(2026, 5, day), QTime(1, 0)).toMSecsSinceEpoch()); };
        QVERIFY(execSql(dbPath, "UPDATE assets SET added_epoch_ms = " + at(17) + " WHERE asset_id = 'added-before-cutoff';"
                                "UPDATE assets SET added_epoch_ms = " + at(18) + " WHERE asset_id = 'edited-long-ago';"));
        today = today.addDays(1);
        backend.refreshNow();
        QTRY_COMPARE(backend.recentCount(), 2);
    }

    void heroPickerRanksQualityAndSpreadsAcrossTime() {
        // The flags about names come from the catalog query, whatever the name's case.
        QTemporaryDir dir;
        const QString dbPath = dir.filePath("catalog.db");
        QVector<SyncRow> named;
        const QVector<QPair<QString, int>> names{
            {"Screenshot 2015.png", chitra::FlagScreenshotName | chitra::FlagPngName},
            {"SCREEN SHOT 1.jpg", chitra::FlagScreenshotName},
            {"RPReplay_Final1.MP4", chitra::FlagScreenshotName},
            {"IMG_0001.PNG", chitra::FlagPngName},
            {"my screenshot.jpg", chitra::FlagNone},
            {"IMG_png", chitra::FlagNone},
        };
        QByteArray rename = "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES ('icloud', 'A', 'PrimarySync', 'album', 'A');";
        for (int i = 0; i < names.size(); ++i) {
            named.push_back({QString("n%1").arg(i), 20150614, 1434240000000LL - i});
            rename += "UPDATE masters SET filename = '" + names[i].first.toUtf8() + "' WHERE master_id = 'm-n" + QByteArray::number(i) + "';"
                "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'A', 'n" + QByteArray::number(i) + "');";
        }
        QVERIFY(seedICloudCatalog(dbPath, named));
        QVERIFY(execSql(dbPath, rename));
        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::CatalogFilter album;
        album.albumSourceId = "icloud";
        album.albumId = "A";
        for (const chitra::CatalogFilter &filter : {chitra::CatalogFilter(), album}) {
            chitra::GridPhotos read;
            QVERIFY(db.streamGridAssets(filter, -1, [&](const chitra::GridAssetRow &row) { read.add(row); return true; }));
            QCOMPARE(read.size(), names.size());
            for (int i = 0; i < read.size(); ++i) {
                QCOMPARE(read.photo(i).string(chitra::GridText::Filename), names[i].first);
                QCOMPARE(int(read.items[i].flags), names[i].second);
                QCOMPARE(int(read.photo(i).toLightAsset().flags), int(chitra::FlagNone)); // the grid's own
            }
        }

        auto makeRow = [](const std::string &id, int localDay, qint64 epochMs, int w, int h, int flags) {
            chitra::GridAsset a;
            a.localDay = localDay;
            a.captureEpochMs = epochMs;
            a.setSize(w, h);
            a.flags = quint8(flags);
            return std::pair(a, id);
        };
        chitra::GridText text;
        const auto store = [](chitra::GridText &to, const std::pair<chitra::GridAsset, std::string> &p) {
            return to.add({p.first, "icloud", p.second, "IMG.HEIC", "tc"});
        };
        auto makeAsset = [&](const std::string &id, int localDay, qint64 epochMs, int w, int h, int flags) {
            return store(text, makeRow(id, localDay, epochMs, w, h, flags));
        };
        constexpr int kShot = chitra::FlagScreenshotName | chitra::FlagPngName;

        const auto fav = makeAsset("fav", 20150614, 1434240000000LL, 4032, 3024, chitra::FlagFavorite);
        const auto edited = makeAsset("ed", 20150614, 1434240001000LL, 4032, 3024, chitra::FlagEdited);
        const auto live = makeAsset("lv", 20150614, 1434240002000LL, 4032, 3024, chitra::FlagLivePhoto);
        const auto plain = makeAsset("pl", 20150614, 1434240003000LL, 4032, 3024, chitra::FlagNone);
        const auto video = makeAsset("vd", 20150614, 1434240004000LL, 1920, 1080, chitra::FlagVideo);
        const auto tiny = makeAsset("tn", 20150614, 1434240005000LL, 400, 300, chitra::FlagNone);
        const auto shot = makeAsset("ss", 20150614, 1434240006000LL, 1170, 2532, kShot);

        QVERIFY(chitra::scoreHeroAsset(fav, 5, true) > chitra::scoreHeroAsset(edited, 5, true));
        QVERIFY(chitra::scoreHeroAsset(edited, 5, true) > chitra::scoreHeroAsset(live, 5, true));
        QVERIFY(chitra::scoreHeroAsset(live, 5, true) > chitra::scoreHeroAsset(plain, 5, true));
        QVERIFY(chitra::scoreHeroAsset(plain, 20, true) > chitra::scoreHeroAsset(plain, 1, true));
        QVERIFY(chitra::scoreHeroAsset(plain, 1, true) > chitra::scoreHeroAsset(video, 1, true));
        QVERIFY(chitra::scoreHeroAsset(plain, 1, true) > chitra::scoreHeroAsset(tiny, 1, true));
        QVERIFY(chitra::scoreHeroAsset(video, 1, true) > chitra::scoreHeroAsset(shot, 1, true));

        // Build a 2015 snapshot with a burst of 6 favorites in June + 1 good photo in 5 other months + screenshots.
        chitra::CatalogSnapshot snap;
        const auto shot2015 = [&](const std::string &id, int localDay, qint64 epochMs, int w, int h, int flags) {
            return store(snap.text, makeRow(id, localDay, epochMs, w, h, flags));
        };
        // Newest-first order (localDay DESC, captureEpochMs DESC)
        snap.items.push_back(shot2015("oct-shot", 20151010, 1444435201000LL, 1170, 2532, kShot));
        snap.items.push_back(shot2015("oct-good", 20151010, 1444435200000LL, 4032, 3024, chitra::FlagLivePhoto));
        snap.items.push_back(shot2015("aug-good", 20150805, 1438732800000LL, 4032, 3024, chitra::FlagEdited));
        // Burst in June 2015 across 3 days
        for (int b = 5; b >= 0; --b) {
            snap.items.push_back(shot2015("jun-d20-" + std::to_string(b),
                                           20150620, 1434758400000LL + b * 1000, 3024, 4032, chitra::FlagFavorite));
        }
        snap.items.push_back(shot2015("jun-d14-hero", 20150614, 1434240000000LL, 4032, 3024,
                                       chitra::FlagFavorite | chitra::FlagEdited));
        snap.items.push_back(shot2015("jun-d02-still", 20150602, 1433203200000LL, 4032, 3024, chitra::FlagLivePhoto));
        snap.items.push_back(shot2015("apr-good", 20150412, 1428796800000LL, 4032, 3024, chitra::FlagNone));
        snap.items.push_back(shot2015("feb-good", 20150208, 1423353600000LL, 4032, 3024, chitra::FlagNone));
        snap.loaded = snap.size();
        snap.rebuildDays();

        // Year heroes (5 slots): must spread across 5 distinct months and promote the landscape hero to slot 0!
        const QVector<int> yearPicks = chitra::pickYearHeroes(snap, 2015, 5);
        QCOMPARE(yearPicks.size(), 5);
        QCOMPARE(snap.photo(yearPicks[0]).assetId(), QString("jun-d14-hero"));
        QSet<int> pickedMonths;
        for (int idx : yearPicks) {
            QVERIFY(snap.photo(idx).assetId() != QString("oct-shot"));
            pickedMonths.insert((snap.items[idx].localDay / 100) % 100);
        }
        QCOMPARE(pickedMonths.size(), 5);

        // Month heroes for June 2015 (3 slots): must spread across 3 distinct days (not 3 from the d20 burst)!
        const QVector<int> monthPicks = chitra::pickMonthHeroes(snap, 2015, 6, 3);
        QCOMPARE(monthPicks.size(), 3);
        QCOMPARE(snap.photo(monthPicks[0]).assetId(), QString("jun-d14-hero"));
        QSet<int> pickedDays;
        for (int idx : monthPicks)
            pickedDays.insert(snap.items[idx].localDay);
        QCOMPARE(pickedDays.size(), 3);
    }

    // One score for every cover (#843): the catalog's facts as they counted before, and how the photo looks.
    void coverScoresAddLooksToTheFacts() {
        using chitra::coverScore;
        const auto score = [](int flags, int look = 0, int place = 0, bool forPlace = false) {
            chitra::CoverFacts facts;
            facts.flags = quint8(flags);
            facts.dayCount = 1;
            facts.forPlace = forPlace;
            facts.look.look = qint16(look);
            facts.look.place = qint16(place);
            return coverScore(facts);
        };
        const int plain = score(0);
        QVERIFY(score(chitra::FlagEdited, -600) < plain);    // a receipt, cropped
        QVERIFY(score(chitra::FlagFavorite) > plain);
        QVERIFY(score(chitra::FlagFavorite, -1000) < plain);
        QVERIFY(score(chitra::FlagFavorite) > score(0, 300)); // the user knows best
        QCOMPARE(score(0, 0, 500), plain);
        QCOMPARE(score(0, 0, 500, true), plain + 500);

        // A kind counts as the filename or the size would.
        QCOMPARE(int(chitra::coverFlags(0)), 0);
        QCOMPARE(int(chitra::coverFlags(chitra::MediaPortrait)), 0);
        QCOMPARE(int(chitra::coverFlags(chitra::MediaLive)), int(chitra::FlagLivePhoto));
        QCOMPARE(score(chitra::coverFlags(chitra::MediaVideo)), plain - 220);
        QCOMPARE(score(chitra::coverFlags(chitra::MediaScreenshot)), plain - 300);
        QCOMPARE(score(chitra::coverFlags(chitra::MediaPanorama)), plain - 160);
        QCOMPARE(coverScore({chitra::FlagNone, 9000, 3000}), -160);
        QCOMPARE(coverScore({chitra::FlagPanorama, 9000, 3000}), -160); // once

        // The grid's photos score as they did.
        chitra::GridText text;
        const auto stored = [&](int w, int h, int flags) {
            chitra::GridAsset a;
            a.setSize(w, h);
            a.flags = quint8(flags);
            return text.add({a, "icloud", "id", "IMG.HEIC", "tc"});
        };
        QCOMPARE(chitra::scoreHeroAsset(stored(4032, 3024, chitra::FlagFavorite | chitra::FlagEdited), 5, true), 500 + 260 + 70 + 20);
        QCOMPARE(chitra::scoreHeroAsset(stored(3024, 4032, chitra::FlagLivePhoto | chitra::FlagShared), 100, true), 180 + 35 + 25 + 120);
        QCOMPARE(chitra::scoreHeroAsset(stored(1170, 2532, chitra::FlagScreenshotName | chitra::FlagPngName), 1, false), -300 - 260 - 160 + 4);
        QCOMPARE(chitra::scoreHeroAsset(stored(400, 300, chitra::FlagVideo), 1, false), -220 - 180 + 25 + 4);
        QCOMPARE(chitra::scoreHeroAsset(chitra::GridAsset(), 5, true), -100000);
        QCOMPARE(chitra::scoreHeroAsset(stored(4032, 3024, 0), 1, true, {-600, 500, -1, -1}), 70 + 4 - 600);
    }

    // The cards spread their pictures over months or days, but not to a poor photo while there is another (#843).
    void heroesSpreadToPoorPhotosLast() {
        chitra::CatalogSnapshot snap;
        const auto add = [&](const char *id, int localDay, int flags = 0) {
            chitra::GridAsset a;
            a.localDay = localDay;
            a.captureEpochMs = qint64(localDay) * 1000000 - snap.size();
            a.setSize(4032, 3024);
            a.flags = quint8(flags);
            snap.items.push_back(snap.text.add({a, "icloud", id, "IMG.HEIC", "tc"}));
        };
        add("oct", 20151010, chitra::FlagEdited); // 0: the only one of October, a receipt
        add("jun-a", 20150620);                   // 1
        add("jun-b", 20150620);                   // 2
        add("jun-c", 20150614);                   // 3
        add("may", 20150501, chitra::FlagVideo);  // 4: not a good cover, but not a poor one
        snap.loaded = snap.size();
        snap.rebuildDays();
        const auto ids = [&](const QVector<int> &picked) {
            QStringList out;
            for (const int at : picked)
                out << snap.photo(at).assetId();
            out.sort();
            return out.join(' ');
        };
        // By the facts alone every month has its picture.
        QCOMPARE(ids(chitra::pickYearHeroes(snap, 2015, 3)), QString("jun-a may oct"));
        std::vector<chitra::PhotoLook> looks(size_t(snap.size()));
        QCOMPARE(ids(chitra::pickYearHeroes(snap, 2015, 3, &looks)), QString("jun-a may oct"));
        looks[0].look = -600;
        QCOMPARE(ids(chitra::pickYearHeroes(snap, 2015, 3, &looks)), QString("jun-a jun-c may"));
        QCOMPARE(ids(chitra::pickYearHeroes(snap, 2015, 5, &looks)), QString("jun-a jun-b jun-c may oct")); // nothing else is left
        QCOMPARE(ids(chitra::pickMonthHeroes(snap, 2015, 10, 3, &looks)), QString("oct"));
        // Within a month its days likewise.
        QCOMPARE(ids(chitra::pickMonthHeroes(snap, 2015, 6, 2, &looks)), QString("jun-a jun-c"));
        looks[3].look = -900;
        QCOMPARE(ids(chitra::pickMonthHeroes(snap, 2015, 6, 2, &looks)), QString("jun-a jun-b"));
        looks[2].look = 50; // the older of two of a day
        QCOMPARE(ids(chitra::pickMonthHeroes(snap, 2015, 6, 1, &looks)), QString("jun-b"));
        // What shows the place says nothing about a time.
        looks[1].place = 600;
        QCOMPARE(ids(chitra::pickMonthHeroes(snap, 2015, 6, 1, &looks)), QString("jun-b"));

        // All of a card's photos may be from one day.
        for (const char *id : {"jul-a", "jul-b", "jul-c", "jul-d", "jul-e"})
            add(id, 20140704);
        add("jan", 20140101); // a receipt
        snap.loaded = snap.size();
        snap.rebuildDays();
        looks.resize(size_t(snap.size()));
        looks.back().look = -600;
        QCOMPARE(ids(chitra::pickYearHeroes(snap, 2014, 5, &looks)), QString("jul-a jul-b jul-c jul-d jul-e"));
    }

    // Years and Months show no picture until it is known how the photos look, and then never swap it: their cards wait
    // for the index, off the GUI thread, and what is read of photos that changed since is dropped (#843).
    void yearsAndMonthsWaitForTheLooks() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        opts.syncExecutable = writeBatchSidecar(dir, dbPath);
        opts.autoStartICloud = true;
        const QVector<SyncRow> rows = syncRows("s", QDate(2025, 6, 10), 3, 2); // two a day
        QVERIFY(seedICloudCatalog(dbPath, rows));
        const auto favorite = [&](int row, bool on) {
            return QByteArray("UPDATE assets SET is_favorite = ") + (on ? "1" : "0") + " WHERE asset_id = '" + rows[row].id.toUtf8() + "';";
        };
        QVERIFY(execSql(dbPath, "UPDATE assets SET has_adjustments = 1 WHERE asset_id = '" + rows[0].id.toUtf8() + "';"));
        SearchWorker worker(opts.dataDir);
        worker.look(rows[0].id, -600);
        worker.look(rows[1].id, 0, 0, 25, 75);
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE(backend.rowModel()->loadedCount(), 6);
        QTRY_COMPARE_WITH_TIMEOUT(backend.syncPhase(), QString("idle"), kWorkerMs);

        // The rows of the first card's pictures; "-" for none, "none" without a card.
        const auto pictures = [&](const QVariantList &cards) -> QString {
            if (cards.isEmpty())
                return "none";
            QStringList out;
            for (const QVariant &hero : cards.first().toMap().value("heroes").toList()) {
                const QString id = hero.toMap().value("assetId").toString();
                out << QString::number(std::find_if(rows.cbegin(), rows.cend(), [&](const SyncRow &r) { return r.id == id; }) - rows.cbegin());
            }
            out.sort();
            return out.isEmpty() ? "-" : out.join(' ');
        };
        QStringList shown; // each look of Months, once
        connect(&backend, &chitra::Backend::summariesChanged, this, [&] {
            const QString now = pictures(backend.monthSummaries());
            if (shown.isEmpty() || shown.last() != now)
                shown << now;
        });
        worker.holdIndex(true);
        backend.setGridGranularity("months");
        QCOMPARE(backend.monthSummaries().size(), 1); // the card is there, with its count
        QCOMPARE(backend.monthSummaries().first().toMap().value("count").toInt(), 6);
        QTest::qWait(50);
        QCOMPARE(shown, QStringList("-"));
        worker.holdIndex(false);
        QTRY_COMPARE_WITH_TIMEOUT(shown, QStringList({"-", "1 2 4"}), kWorkerMs); // not the receipt, though edited
        for (const QVariant &value : backend.monthSummaries().first().toMap().value("heroes").toList()) {
            const QVariantMap hero = value.toMap();
            const bool faces = hero.value("assetId").toString() == rows[1].id;
            QCOMPARE(hero.value("focusX").toDouble(), faces ? 0.25 : 0.5);
            QCOMPARE(hero.value("focusY").toDouble(), faces ? 0.75 : 0.5);
        }
        // Years, with what is known already.
        worker.holdIndex(true);
        backend.setGridGranularity("years");
        QCOMPARE(pictures(backend.yearSummaries()), QString("1 2 3 4 5"));
        backend.setGridGranularity("days");
        QVERIFY(backend.yearSummaries().isEmpty() && backend.monthSummaries().isEmpty());

        // An index build that ends: the cards on screen stay, the next ones have its scores. One that ends while cards
        // wait for their pictures has them read again.
        worker.holdIndex(false);
        backend.setGridGranularity("months");
        QTRY_COMPARE_WITH_TIMEOUT(pictures(backend.monthSummaries()), QString("1 2 4"), kWorkerMs);
        worker.look(rows[4].id, -600);
        emit backend.indexJob()->ended({}, false);
        QTest::qWait(50);
        QCOMPARE(pictures(backend.monthSummaries()), QString("1 2 4"));
        worker.holdIndex(true);
        backend.setGridGranularity("years");
        QCOMPARE(pictures(backend.yearSummaries()), QString("-"));
        emit backend.indexJob()->ended({}, false);
        worker.holdIndex(false);
        QTRY_COMPARE_WITH_TIMEOUT(pictures(backend.yearSummaries()), QString("0 1 2 3 5"), kWorkerMs);
        worker.look(rows[4].id, 0);
        worker.holdIndex(true);
        backend.setGridGranularity("days");

        // Closed before the read is through: what it finds is for nothing.
        shown.clear();
        backend.setGridGranularity("months");
        backend.setGridGranularity("days");
        QCOMPARE(shown, QStringList({"-", "none"}));
        worker.holdIndex(false);
        QTest::qWait(100);
        QCOMPARE(shown, QStringList({"-", "none"}));

        // Two syncs while Months is open: its pictures stay until the photos of the last are read.
        backend.setGridGranularity("months");
        QTRY_COMPARE_WITH_TIMEOUT(pictures(backend.monthSummaries()), QString("1 2 4"), kWorkerMs);
        shown.clear();
        worker.holdIndex(true);
        QVERIFY(write(dir.filePath("batch-1.sql"), favorite(3, true)));
        backend.refreshNow();
        QTRY_VERIFY_WITH_TIMEOUT(backend.rowModel()->assetRef(3).isFavorite(), kWorkerMs);
        QVERIFY(write(dir.filePath("batch-2.sql"), favorite(3, false) + favorite(5, true)));
        backend.refreshNow();
        QTRY_VERIFY_WITH_TIMEOUT(backend.rowModel()->assetRef(5).isFavorite(), kWorkerMs);
        QTest::qWait(50);
        QCOMPARE(pictures(backend.monthSummaries()), QString("1 2 4"));
        QCOMPARE(shown, QStringList());
        worker.holdIndex(false);
        QTRY_COMPARE_WITH_TIMEOUT(shown, QStringList("1 2 5"), kWorkerMs); // and never row 3
        QTest::qWait(50);
        QCOMPARE(shown, QStringList("1 2 5"));

        // An index from before photos were scored, and none: the catalog's facts.
        backend.setGridGranularity("days");
        worker.dropLooks();
        backend.setGridGranularity("months");
        QTRY_COMPARE_WITH_TIMEOUT(pictures(backend.monthSummaries()), QString("0 2 5"), kWorkerMs);
        backend.setGridGranularity("days");
        worker.removeIndex();
        backend.setGridGranularity("months");
        QTRY_COMPARE_WITH_TIMEOUT(pictures(backend.monthSummaries()), QString("0 2 5"), kWorkerMs);
        backend.setGridGranularity("days");
        backend.setView("favorites"); // what reads its photos sees that there is no index: nothing to wait for
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), 1, kWorkerMs);
        backend.setGridGranularity("months");
        QCOMPARE(pictures(backend.monthSummaries()), QString("5")); // at once
        QCOMPARE(backend.monthSummaries().first().toMap().value("heroes").toList().first().toMap().value("focusX").toDouble(), 0.5);
    }

    // Another view while Months is open shows its own months at once, and their pictures when all of its photos are in
    // and it is known how they look: not those of the first photos, nor the old view's (#843).
    void monthsOfAnotherViewWaitForTheirLooks() {
        QTemporaryDir dir;
        const auto opts = backendOptions(dir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        QVERIFY(QDir().mkpath(opts.dataDir));
        // Two months, of which the older comes after the first part of a load.
        QVector<SyncRow> rows = syncRows("s", QDate(2025, 6, 10), 1, chitra::CatalogLoader::kFirstPartRows);
        rows += syncRows("t", QDate(2025, 5, 10), 1, 100);
        const QString best = rows.last().id;
        rows += syncRows("u", QDate(2025, 4, 10), 1, 1);
        rows.last().favorite = true;
        QVERIFY(seedICloudCatalog(dbPath, rows));
        SearchWorker worker(opts.dataDir);
        worker.look(best, 200);
        chitra::Backend backend(opts, nullptr);
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->loadedCount(), int(rows.size()), kWorkerMs);
        const auto cards = [&] { // the months, and the first picture of each
            QStringList out;
            for (const QVariant &card : backend.monthSummaries()) {
                const QVariantList heroes = card.toMap().value("heroes").toList();
                out << card.toMap().value("month").toString() + ' ' + (heroes.isEmpty() ? "-" : heroes.first().toMap().value("assetId").toString());
            }
            return out.join(", ");
        };
        const QString whole = "6 " + rows.first().id + ", 5 " + best + ", 4 " + rows.last().id;
        backend.setGridGranularity("months");
        QTRY_COMPARE_WITH_TIMEOUT(cards(), whole, kWorkerMs);

        QStringList shown;
        connect(&backend, &chitra::Backend::summariesChanged, this, [&] {
            if (const QString now = cards(); shown.isEmpty() || shown.last() != now)
                shown << now;
        });
        backend.setView("favorites");
        QTRY_COMPARE_WITH_TIMEOUT(cards(), "4 " + rows.last().id, kWorkerMs);
        QCOMPARE(shown, QStringList({"4 -", "4 " + rows.last().id}));
        shown.clear();
        backend.setLibrary("personal"); // the whole library again, read from the start
        backend.setView("all");
        QTRY_COMPARE_WITH_TIMEOUT(cards(), whole, kWorkerMs);
        QCOMPARE(shown.count("6 -, 5 -, 4 -"), 1);
        QCOMPARE(shown.last(), whole);
        for (const QString &now : std::as_const(shown)) // never some pictures and not others, nor others first
            QVERIFY2(now == whole || now.count(" -") == now.count(',') + 1, qPrintable(now));

        // A search for a date takes its photos from those in memory, without the loader, and its months have the
        // index's scores all the same. So has the library after it.
        shown.clear();
        backend.setGridGranularity("days");
        backend.search()->run("may 2025");
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->totalAssets(), 100, kWorkerMs);
        backend.setGridGranularity("months");
        QTRY_COMPARE_WITH_TIMEOUT(cards(), "5 " + best, kWorkerMs);
        QCOMPARE(shown.last(), "5 " + best);
        QVERIFY2(!shown.contains("5 " + rows[chitra::CatalogLoader::kFirstPartRows].id), qPrintable(shown.join(" | ")));
        backend.leaveSearch();
        QTRY_COMPARE_WITH_TIMEOUT(backend.rowModel()->totalAssets(), int(rows.size()), kWorkerMs);
        QCOMPARE(backend.gridGranularity(), QString("days")); // as before the search
        backend.setGridGranularity("months");
        QTRY_COMPARE_WITH_TIMEOUT(cards(), whole, kWorkerMs);
    }

    void photoRowModelYearBucketsDenseModeAndSummaries() {
        chitra::PhotoRowModel model;
        QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        model.setColumns(4);

        QVector<chitra::LightAsset> assets;
        auto addDay = [&](int year, int month, int day, int count, bool fav) {
            const qint64 baseMs = QDateTime(QDate(year, month, day), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch();
            for (int i = 0; i < count; ++i) {
                auto a = fixtures::asset(QStringLiteral("%1-%2-%3-%4").arg(year).arg(month).arg(day).arg(i),
                                         QStringLiteral("IMG_%1.HEIC").arg(i), year * 10000 + month * 100 + day,
                                         baseMs - i * 1000,
                                         (fav && i == 0) ? chitra::FlagFavorite : chitra::FlagNone);
                a.width = 4032;
                a.height = 3024;
                assets.push_back(a);
            }
        };

        // Uneven multi-year catalog with empty months between 2026-12, 2024-05, and 2015-06.
        addDay(2026, 12, 5, 6, true);
        addDay(2024, 5, 18, 5, false);
        addDay(2015, 6, 14, 7, true);
        addDay(2015, 6, 10, 2, false);
        QVERIFY(model.setAssets(assets));

        const QVariantList yb = model.yearBuckets();
        QCOMPARE(yb.size(), 3);
        QCOMPARE(yb[0].toMap().value("year").toInt(), 2026);
        QCOMPARE(yb[1].toMap().value("year").toInt(), 2024);
        QCOMPARE(yb[2].toMap().value("year").toInt(), 2015);
        QCOMPARE(yb[2].toMap().value("count").toInt(), 9);
        const QVariantList months2015 = yb[2].toMap().value("months").toList();
        QCOMPARE(months2015.size(), 12);
        QCOMPARE(months2015[5].toMap().value("count").toInt(), 9);   // June
        QCOMPARE(months2015[0].toMap().value("count").toInt(), 0);   // January (empty)
        QVERIFY(months2015[5].toMap().value("hasPhotos").toBool());
        QVERIFY(!months2015[0].toMap().value("hasPhotos").toBool());

        // Jumping to an empty month in 2015 (e.g. Jan 2015) lands on nearest non-empty month in 2015 (Jun 2015), not row 0!
        const int jun2015Row = model.firstRowForYearMonth(2015, 6);
        QVERIFY(jun2015Row > 0);
        QCOMPARE(model.firstRowForYearMonth(2015, 1), jun2015Row);
        QCOMPARE(model.firstRowForYear(2015), jun2015Row);
        QCOMPARE(model.yearForRow(jun2015Row), 2015);
        QCOMPARE(model.monthForRow(jun2015Row), 6);

        // Dense All Photos mode: headerless rows (20 assets / 4 cols = 5 rows), incremental resize works!
        model.setDenseMode(true);
        QVERIFY(model.denseMode());
        QCOMPARE(model.rowCount(), 5);
        for (int r = 0; r < model.rowCount(); ++r)
            QVERIFY(!model.rowAt(r).isHeader);
        const int denseJunRow = model.firstRowForYearMonth(2015, 6);
        QCOMPARE(denseJunRow, model.rowForAssetIndex(11)); // first 2015-06 asset sits in this dense row
        QCOMPARE(model.yearForRow(denseJunRow + 1), 2015);
        model.setColumns(5);
        QCOMPARE(model.rowCount(), 4);
        model.setColumns(3);
        QCOMPARE(model.rowCount(), 7);
        model.setDenseMode(false);
        QVERIFY(!model.denseMode());

        // Summaries build cleanly on demand with smart heroes.
        const QVariantList yearSums = model.buildYearSummaries();
        QCOMPARE(yearSums.size(), 3);
        QCOMPARE(yearSums[2].toMap().value("year").toInt(), 2015);
        QVERIFY(!yearSums[2].toMap().value("heroes").toList().isEmpty());
        const QVariantList monthSums = model.buildMonthSummaries();
        QCOMPARE(monthSums.size(), 3);
        QCOMPARE(monthSums[2].toMap().value("month").toInt(), 6);
    }

    // The timeline rail rebuilds every year/month delegate when yearBuckets notifies, so a
    // resize (column change) or dense toggle must not notify; new photos must.
    void photoRowModelYearBucketsNotifyOnlyOnContentChange() {
        chitra::PhotoRowModel model;
        model.setColumns(4);
        auto asset = [](int year, int month, int day, int i) {
            auto a = fixtures::asset(QStringLiteral("%1-%2-%3-%4").arg(year).arg(month).arg(day).arg(i),
                                     QStringLiteral("IMG_%1.HEIC").arg(i), year * 10000 + month * 100 + day,
                                     QDateTime(QDate(year, month, day), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000);
            a.width = 4032;
            a.height = 3024;
            return a;
        };
        QVector<chitra::LightAsset> assets;
        for (int i = 0; i < 9; ++i)
            assets.push_back(asset(2024, 5, 18, i));
        for (int i = 0; i < 7; ++i)
            assets.push_back(asset(2019, 3, 2, i));

        QSignalSpy spy(&model, &chitra::PhotoRowModel::yearBucketsChanged);
        QVERIFY(model.setAssets(assets));
        QCOMPARE(spy.count(), 1);
        const QVariantList before = model.yearBuckets();
        QCOMPARE(before.size(), 2);

        model.setColumns(3);
        model.setColumns(7);
        model.setDenseMode(true);
        model.setDenseMode(false);
        QCOMPARE(spy.count(), 1);
        QCOMPARE(model.yearBuckets(), before);

        assets.push_back(asset(2021, 8, 1, 0));
        QVERIFY(model.setAssets(assets));
        QCOMPARE(spy.count(), 2);
        QCOMPARE(model.yearBuckets().size(), 3);
    }

    // A column change moves only the rows the months start at. Labels, counts and the year
    // buckets keep their values and their silence; readers still get every notification.
    void photoRowModelColumnChangesMoveOnlyTheMonthRows() {
        const auto day = [](QVector<chitra::LightAsset> &to, int localDay, int count) {
            for (int i = 0; i < count; ++i)
                to.push_back(lightAsset(QStringLiteral("%1-%2").arg(localDay).arg(i), localDay, 1000000 - i));
        };
        QVector<chitra::LightAsset> empty, oneMonth, years;
        day(oneMonth, 20240518, 9);
        day(oneMonth, 20240502, 4);
        for (const auto &[localDay, count] : {std::pair{20261205, 6}, {20261130, 13}, {20261101, 2}, {20240518, 25},
                                              {20190302, 1}, {20190301, 7}, {20180302, 3}, {0, 5}})
            day(years, localDay, count);

        struct Case { const char *name; const QVector<chitra::LightAsset> *assets; int months; int yearCount; };
        for (const Case &c : {Case{"empty", &empty, 0, 0}, Case{"one month", &oneMonth, 1, 1},
                              Case{"years and undated", &years, 6, 4}}) {
            for (const bool dense : {false, true}) {
                chitra::PhotoRowModel model;
                QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
                model.setDenseMode(dense);
                model.setAssets(*c.assets);
                QCOMPARE(model.monthBucketCount(), c.months);
                QCOMPARE(model.yearBucketCount(), c.yearCount);
                const QVariantList yearsBefore = model.yearBuckets();

                QSignalSpy yearBuckets(&model, &chitra::PhotoRowModel::yearBucketsChanged);
                QSignalSpy bucketCounts(&model, &chitra::PhotoRowModel::bucketCountsChanged);
                QSignalSpy columns(&model, &chitra::PhotoRowModel::columnsChanged);
                QSignalSpy assets(&model, &chitra::PhotoRowModel::assetsChanged);
                QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
                QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
                for (const int cols : {1, 24, 3, 4, 17, 5}) {
                    const QByteArray where = QByteArray(c.name) + (dense ? ", dense, " : ", days, ") + QByteArray::number(cols);
                    const int rowsBefore = model.rowCount();
                    if (cols == model.columns())
                        continue;
                    for (QSignalSpy *spy : {&columns, &assets, &changed})
                        spy->clear();
                    model.setColumns(cols);
                    QVERIFY2(columns.count() == 1, where);
                    QVERIFY2(assets.count() == (c.assets->isEmpty() ? 0 : 1), where);

                    // Every row that stayed is refreshed, dense ones only in the roles they have.
                    const int kept = qMin(rowsBefore, model.rowCount());
                    QVERIFY2(changed.count() == (kept > 0 ? 1 : 0), where);
                    if (kept > 0) {
                        QCOMPARE(changed.first().at(0).toModelIndex().row(), 0);
                        QCOMPARE(changed.first().at(1).toModelIndex().row(), kept - 1);
                        const auto roles = changed.first().at(2).value<QList<int>>();
                        QCOMPARE(roles.isEmpty(), !dense);
                        QCOMPARE(roles.contains(chitra::PhotoRowModel::HeaderLabelRole), false);
                        QCOMPARE(roles.contains(chitra::PhotoRowModel::RowTilesRole), dense);
                    }

                    // The expected buckets, worked out from the photos and the rows on show.
                    QVariantList expected;
                    for (int i = 0; i < c.assets->size(); ++i) {
                        const int ym = c.assets->at(i).localDay / 100;
                        if (i == 0 || ym != c.assets->at(i - 1).localDay / 100) {
                            const int row = model.rowForAssetIndex(i);
                            expected.push_back(QVariantMap{
                                {"year", ym / 100},
                                {"month", ym % 100},
                                {"label", ym ? Translator::formatYearMonth(QLocale(), QDate(ym / 100, ym % 100, 1), false)
                                             : QStringLiteral("?")},
                                {"yearLabel", ym ? QString::number(ym / 100) : QStringLiteral("?")},
                                {"count", 0},
                                {"firstRow", dense ? row : row - 1}, // the day's header
                            });
                        }
                        QVariantMap month = expected.last().toMap();
                        month["count"] = month["count"].toInt() + 1;
                        expected.last() = month;
                    }
                    QCOMPARE(model.dateBuckets(), expected);
                    if (!expected.isEmpty() && !dense)
                        QCOMPARE(model.rowAt(expected.last().toMap()["firstRow"].toInt()).isHeader, true);
                    QCOMPARE(model.monthBucketCount(), c.months);
                    QCOMPARE(model.yearBuckets(), yearsBefore);
                }
                QCOMPARE(yearBuckets.count() + bucketCounts.count() + resets.count(), 0);
            }
        }
    }

    // Any change of the album list becomes moves, inserts, removes and updates of the rows that
    // differ, and ends at exactly the wanted rows.
    void albumsModelTurnsChangesIntoRowSignals() {
        const auto row = [](const QString &id, int count = 1) {
            chitra::AlbumRow out;
            out.sourceId = QStringLiteral("icloud");
            out.albumId = id;
            out.itemCount = count;
            return out;
        };
        const auto rowsOf = [&](const QString &ids) {
            QVector<chitra::AlbumRow> out;
            for (const QChar id : ids)
                out.push_back(row(id));
            return out;
        };
        const auto idsOf = [](const chitra::AlbumsModel &m) {
            QString out;
            for (int i = 0; i < m.count(); ++i)
                out += m.data(m.index(i), chitra::AlbumsModel::ModelDataRole).toMap().value("albumId").toString();
            return out;
        };
        chitra::AlbumsModel model;
        QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        QSignalSpy inserted(&model, &QAbstractItemModel::rowsInserted);
        QSignalSpy removed(&model, &QAbstractItemModel::rowsRemoved);
        QSignalSpy moved(&model, &QAbstractItemModel::rowsMoved);
        QSignalSpy changed(&model, &QAbstractItemModel::dataChanged);
        QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
        QSignalSpy counts(&model, &chitra::AlbumsModel::countChanged);
        const auto signalled = [&] {
            const QList<qsizetype> out{inserted.count(), removed.count(), moved.count(), changed.count(), counts.count()};
            for (QSignalSpy *spy : {&inserted, &removed, &moved, &changed, &counts})
                spy->clear();
            return out;
        };
        using Counts = QList<qsizetype>; // inserts, removes, moves, updates, count changes

        model.setRows(rowsOf("abcdef"));
        QCOMPARE(signalled(), Counts({1, 0, 0, 0, 1}));
        model.setRows(rowsOf("abcdef"));
        QCOMPARE(signalled(), Counts({0, 0, 0, 0, 0}));
        model.setRows(rowsOf("eabcdf")); // one album moves to the top
        QCOMPARE(signalled(), Counts({0, 0, 1, 0, 0}));
        auto recounted = rowsOf("eabcdf");
        recounted[2] = row("b", 7);
        model.setRows(recounted);
        QCOMPARE(changed.first().at(0).toModelIndex().row(), 2);
        QCOMPARE(signalled(), Counts({0, 0, 0, 1, 0}));
        model.setRows(rowsOf("eadf")); // a folder of two closes, and opens again
        QCOMPARE(signalled(), Counts({0, 1, 0, 0, 1}));
        model.setRows(rowsOf("eabcdf"));
        QCOMPARE(signalled(), Counts({1, 0, 0, 0, 1}));
        QVERIFY(model.contains("c") && !model.contains("z"));

        const QStringList lists{"fdcbae", "", "xyz", "zaxby", "a", "bacdefghij", "jihgfedcab", "kjxhgy", "ghk", "hgka"};
        for (const QString &ids : lists) {
            model.setRows(rowsOf(ids));
            QCOMPARE(idsOf(model), ids);
            QCOMPARE(model.rows().size(), ids.size());
        }
        QCOMPARE(resets.count(), 0);

        // One album of many still moves alone. Reordering hundreds is one reset: a view would
        // take longer to follow that many moves.
        QVector<chitra::AlbumRow> many;
        for (int i = 0; i < 600; ++i)
            many.push_back(row(QString::number(i)));
        model.setRows(many);
        signalled();
        many.move(599, 0);
        model.setRows(many);
        QCOMPARE(signalled(), Counts({0, 0, 1, 0, 0}));
        QCOMPARE(resets.count(), 0);
        many.move(0, 599);
        model.setRows(many);
        QCOMPARE(resets.count(), 0);
        QCOMPARE(moved.count(), 1);
        QCOMPARE(moved.last().at(1).toInt(), 0);
        QCOMPARE(moved.last().at(4).toInt(), 600);
        QCOMPARE(signalled(), Counts({0, 0, 1, 0, 0}));
        std::reverse(many.begin(), many.end());
        model.setRows(many);
        QCOMPARE(resets.count(), 1);
        QCOMPARE(signalled(), Counts({0, 0, 0, 0, 0}));
        QCOMPARE(model.rows().first().toMap(), many.first().toMap());
        QCOMPARE(model.rows().last().toMap(), many.last().toMap());
    }

    // The counts, the favorite and delete targets and the Info subject are about photos, not
    // rows: another column count must not have them all read again.
    void columnChangeLeavesCatalogBindingsAlone() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVERIFY(QDir(dir.path()).mkpath("photos"));
        QVERIFY(writeTestImage(dir.filePath("photos/p1.png"), Qt::blue, 96, 72));
        QVERIFY(seedPhotoFiles(dir.filePath("data"), {dir.filePath("photos/p1.png")}));
        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir), &picker);
        QTRY_COMPARE(backend.totalCount(), 1);
        QTRY_VERIFY(backend.rowModel()->isLoaded(0));

        QSignalSpy columns(backend.rowModel(), &chitra::PhotoRowModel::columnsChanged);
        QSignalSpy catalog(&backend, &chitra::Backend::catalogUpdated);
        QSignalSpy favorite(&backend, &chitra::Backend::favoriteChanged);
        QSignalSpy deletion(&backend, &chitra::Backend::deleteChanged);
        backend.rowModel()->setColumns(backend.rowModel()->columns() + 1);
        backend.rowModel()->setColumns(backend.rowModel()->columns() + 1);
        QCOMPARE(columns.count(), 2);
        QCOMPARE(catalog.count(), 0);
        QCOMPARE(favorite.count(), 0);
        QCOMPARE(deletion.count(), 0);
    }

    // Moves, new rows, rows that go and changed rows in one update: the model ends at the wanted
    // rows, and every row that stays is still the same row to a view.
    void albumsModelKeepsSurvivingRowsThroughMixedChanges() {
        const auto row = [](int id, int count) {
            chitra::AlbumRow out;
            out.sourceId = QStringLiteral("icloud");
            out.albumId = QString::number(id);
            out.itemCount = count;
            return out;
        };
        chitra::AlbumsModel model;
        QAbstractItemModelTester tester(&model, QAbstractItemModelTester::FailureReportingMode::QtTest);
        QSignalSpy resets(&model, &QAbstractItemModel::modelReset);
        const auto update = [&](const QVector<chitra::AlbumRow> &rows) {
            QHash<QString, QPersistentModelIndex> kept;
            for (int i = 0; i < model.count(); ++i)
                kept.insert(model.rows().at(i).toMap().value("albumId").toString(), model.index(i));
            model.setRows(rows);
            QCOMPARE(model.count(), int(rows.size()));
            for (int i = 0; i < rows.size(); ++i) {
                QCOMPARE(model.data(model.index(i), chitra::AlbumsModel::ModelDataRole).toMap(), rows.at(i).toMap());
                if (kept.contains(rows.at(i).albumId))
                    QCOMPARE(kept.take(rows.at(i).albumId).row(), i);
            }
            for (const QPersistentModelIndex &gone : std::as_const(kept))
                QVERIFY(!gone.isValid());
        };

        update({row(1, 1), row(2, 1), row(3, 1), row(4, 1), row(5, 1), row(6, 1)});
        update({row(6, 1), row(9, 1), row(2, 1), row(4, 8), row(5, 1), row(1, 1)});

        QRandomGenerator random(524); // a fixed seed: the same lists on every run
        for (int round = 0; round < 200; ++round) {
            QVector<chitra::AlbumRow> rows;
            for (int id = 0; id < 24; ++id)
                if (random.bounded(4) > 0)
                    rows.push_back(row(id, random.bounded(3)));
            std::shuffle(rows.begin(), rows.end(), random);
            update(rows);
            if (QTest::currentTestFailed())
                return;
        }
        QCOMPARE(resets.count(), 0);
    }

    void backendPersistsTimelineStyleAndLazySummaries() {
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVERIFY(QDir(dir.path()).mkpath("photos"));
        QVERIFY(writeTestImage(dir.filePath("photos/p1.png"), Qt::blue, 96, 72));
        QVERIFY(seedPhotoFiles(dir.filePath("data"), {dir.filePath("photos/p1.png")}));

        {
            FakeFilePicker picker;
            chitra::Backend backend(backendOptions(dir), &picker);
            QTRY_COMPARE(backend.totalCount(), 1);

            // Default Days mode: summaries are empty (zero startup/RAM overhead).
            QCOMPARE(backend.gridGranularity(), QString("days"));
            QVERIFY(backend.yearSummaries().isEmpty());
            QVERIFY(backend.monthSummaries().isEmpty());

            // Switching to Years / Months populates lazily; returning to Days clears them.
            backend.setGridGranularity("years");
            QCOMPARE(backend.yearSummaries().size(), 1);
            QVERIFY(backend.monthSummaries().isEmpty());
            backend.setGridGranularity("months");
            QCOMPARE(backend.monthSummaries().size(), 1);
            QVERIFY(backend.yearSummaries().isEmpty());
            backend.setGridGranularity("days");
            QVERIFY(backend.yearSummaries().isEmpty());
            QVERIFY(backend.monthSummaries().isEmpty());

            // Toggle timeline style & pin preference and confirm persistence.
            QCOMPARE(backend.timelineStyle(), QString("fisheye"));
            QVERIFY(backend.heatmapPinned());
            backend.toggleTimelineStyle();
            QCOMPARE(backend.timelineStyle(), QString("heatmap"));
            backend.setHeatmapPinned(false);
            QVERIFY(!backend.heatmapPinned());

            // The sidebar's sections start folded (Q46).
            QVERIFY(!backend.mediaTypesOpen() && !backend.utilitiesOpen());
            backend.setMediaTypesOpen(true);
        }

        // Fresh Backend instance reloads persisted timeline style and pin state.
        FakeFilePicker picker2;
        chitra::Backend reloaded(backendOptions(dir), &picker2);
        QCOMPARE(reloaded.timelineStyle(), QString("heatmap"));
        QVERIFY(!reloaded.heatmapPinned());
        QVERIFY(reloaded.mediaTypesOpen());
        QVERIFY(!reloaded.utilitiesOpen()); // each section on its own
    }

    void authenticatedSessionQueuesMissingAlbumCovers() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        {
            chitra::CatalogDb db(QDir(opts.dataDir).filePath("catalog.db"));
            QVERIFY(db.open());
            for (const QString &sid : {QString("icloud"), QString("icloud_shared")}) {
                QVERIFY(db.upsertSource({sid, sid, sid, "{}", 0, 0}));
                auto asset = fixtures::asset(sid + "-cover", "cover.jpg", 20231114, 1700000000000LL,
                                             chitra::FlagNone, sid);
                chitra::LightAsset cached = asset;
                cached.assetId = sid + "-cached";
                QVERIFY(fixtures::seedAssets(db, sid, {asset, cached}));
                const QString kind = sid == "icloud" ? "album" : "shared";
                QVERIFY(db.upsertAlbum({sid, "album-1", "", kind, "Trip", "", 0, true, asset.assetId, 1}));
                // Same cover in two albums should be requested only once.
                QVERIFY(db.upsertAlbum({sid, "album-2", "", kind, "Other Trip", "", 1, true, asset.assetId, 1}));
                // A cover that is cached, and one the catalog doesn't have, aren't requested.
                chitra::CacheManager cache(&db, opts.cacheDir);
                QVERIFY(!cache.storeBytes(cached.compositeKey(), chitra::CacheTier::Thumb, "jpg", "thumb").isEmpty());
                QVERIFY(db.upsertAlbum({sid, "album-3", "", kind, "Cached", "", 2, true, cached.assetId, 1}));
                QVERIFY(db.upsertAlbum({sid, "album-4", "", kind, "Unknown", "", 3, true, "gone", 1}));
            }
        }
        const QString logPath = dir.filePath("requests.jsonl");
        opts.syncExecutable = fakeSidecar(dir.path(), R"PY(
def fetch(msg): note('requests.jsonl', json.dumps(msg))
serve(auth_resume=lambda msg: auth(apple_id=''), fetch_assets=fetch)
)PY");
        QVERIFY(!opts.syncExecutable.isEmpty());
        opts.autoStartICloud = true;
        chitra::Backend backend(opts, new FakeFilePicker);
        // Which threads look photos up in the catalog.
        struct Lookups {
            QThread *gui = QThread::currentThread();
            std::atomic<int> onGui{0}, onPool{0};
        } lookups;
        sqlite3 *shared = backend.database()->handle();
        sqlite3_trace_v2(shared, SQLITE_TRACE_STMT, [](unsigned, void *ctx, void *stmt, void *) {
            auto *l = static_cast<Lookups *>(ctx);
            const char *sql = sqlite3_sql(static_cast<sqlite3_stmt *>(stmt));
            if (strstr(sql, "a.asset_id = ?2") || strstr(sql, "SELECT rel_path FROM cache_entries"))
                ++(QThread::currentThread() == l->gui ? l->onGui : l->onPool);
            return 0;
        }, &lookups);
        const auto untrace = qScopeGuard([&] { sqlite3_trace_v2(shared, 0, nullptr, nullptr); });
        QTRY_COMPARE(backend.authState(), QString("authenticated"));
        auto requested = [&] {
            QStringList ids;
            QFile file(logPath);
            if (file.open(QIODevice::ReadOnly)) {
                while (!file.atEnd()) {
                    const auto msg = QJsonDocument::fromJson(file.readLine()).object();
                    if (msg.value("tier").toString() == "thumb") {
                        for (const auto &id : msg.value("asset_ids").toArray())
                            ids.push_back(id.toString());
                    }
                }
            }
            ids.sort();
            return ids;
        };
        QTRY_COMPARE(requested(), QStringList({"icloud-cover", "icloud_shared-cover"}));
        QCOMPARE(lookups.onGui.load(), 0);
        QCOMPARE(lookups.onPool.load(), 10); // per source: three photos, and files for the two it has
    }

    void albumsSortingPersistenceAndFolderAggregation() {
        QTemporaryDir dir;
        auto opts = backendOptions(dir);
        QDir().mkpath(opts.dataDir);
        const QString dbPath = QDir(opts.dataDir).filePath("catalog.db");
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}));
            QVERIFY(db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0}));

            auto mk = [](const QString &sid, const QString &aid, int day, qint64 ts) {
                auto a = fixtures::asset(aid, aid + ".jpg", day, ts, chitra::FlagNone, sid);
                a.width = 400;
                a.height = 300;
                return a;
            };
            QVERIFY(fixtures::seedAssets(db, "icloud", {
                mk("icloud", "a-old1", 20240101, 1704067200000LL),
                mk("icloud", "a-old2", 20240102, 1704153600000LL),
                mk("icloud", "a-old3", 20240103, 1704240000000LL),
                mk("icloud", "a-mid1", 20250601, 1748736000000LL),
                mk("icloud", "a-new1", 20261101, 1793491200000LL),
            }));
            QVERIFY(fixtures::seedAssets(db, "icloud_shared", {
                mk("icloud_shared", "s-old1", 20230501, 1682899200000LL),
                mk("icloud_shared", "s-old2", 20230502, 1682985600000LL),
                mk("icloud_shared", "s-new1", 20261201, 1796083200000LL),
            }));

            // User albums with distinct positions, counts, names, and capture timestamps:
            //   "Zebra Old":   pos=0, 3 photos, max ts=2024-01-03
            //   "Alpha Empty": pos=1, 0 photos, empty
            //   "Trips" folder (pos=2) containing "Mid Trip" (1 photo, 2025-06-01)
            //   "Beta New":    pos=3, 1 photo, max ts=2026-11-01
            QVERIFY(db.upsertAlbum({"icloud", "u-zebra", "PrimarySync", "album", "Zebra Old", "", 0, true, "a-old3", 3}));
            QVERIFY(db.replaceAlbumAssets("icloud", "u-zebra", {"a-old1", "a-old2", "a-old3"}));
            QVERIFY(db.upsertAlbum({"icloud", "u-empty", "PrimarySync", "album", "Alpha Empty", "", 1, true, "", 0}));
            QVERIFY(db.upsertAlbum({"icloud", "f-trips", "PrimarySync", "folder", "Trips", "", 2, true, "", 0}));
            QVERIFY(db.upsertAlbum({"icloud", "u-mid", "PrimarySync", "album", "Mid Trip", "f-trips", 0, true, "a-mid1", 1}));
            QVERIFY(db.replaceAlbumAssets("icloud", "u-mid", {"a-mid1"}));
            QVERIFY(db.upsertAlbum({"icloud", "u-beta", "PrimarySync", "album", "Beta New", "", 3, true, "a-new1", 1}));
            QVERIFY(db.replaceAlbumAssets("icloud", "u-beta", {"a-new1"}));

            // Shared albums:
            //   "Old Big": pos=0, 2 photos, 2023-05-02
            //   "Zero Shared": pos=1, 0 photos
            //   "Recent Small": pos=2, 1 photo, 2026-12-01
            QVERIFY(db.upsertAlbum({"icloud_shared", "sh-old", "SharedStream:sh-old", "shared", "Old Big", "", 0, true, "s-old2", 2}));
            QVERIFY(db.replaceAlbumAssets("icloud_shared", "sh-old", {"s-old1", "s-old2"}));
            QVERIFY(db.upsertAlbum({"icloud_shared", "sh-zero", "SharedStream:sh-zero", "shared", "Zero Shared", "", 1, true, "", 0}));
            QVERIFY(db.upsertAlbum({"icloud_shared", "sh-new", "SharedStream:sh-new", "shared", "Recent Small", "", 2, true, "s-new1", 1}));
            QVERIFY(db.replaceAlbumAssets("icloud_shared", "sh-new", {"s-new1"}));
        }

        auto ids = [](const QVariantList &list) {
            QStringList out;
            for (const QVariant &v : list)
                out.push_back(v.toMap().value("albumId").toString());
            return out;
        };

        {
            chitra::Backend backend(opts, new FakeFilePicker);
            // Default: chronologically last updated ("recent"), populated before empty,
            // folder aggregated from its child's 2025 timestamp.
            QCOMPARE(backend.albumSortOrder(), QString("recent"));
            QTRY_COMPARE(ids(backend.userAlbums()), QStringList({"u-beta", "f-trips", "u-mid", "u-zebra", "u-empty"}));
            QCOMPARE(ids(backend.sharedAlbums()), QStringList({"sh-new", "sh-old", "sh-zero"}));

            // Sort by count (most photos first, tie-broken by recency)
            backend.setAlbumSortOrder("count");
            QCOMPARE(ids(backend.userAlbums()), QStringList({"u-zebra", "u-beta", "f-trips", "u-mid", "u-empty"}));
            QCOMPARE(ids(backend.sharedAlbums()), QStringList({"sh-old", "sh-new", "sh-zero"}));

            // Sort alphabetical A-Z
            backend.setAlbumSortOrder("name_asc");
            QCOMPARE(ids(backend.userAlbums()), QStringList({"u-empty", "u-beta", "f-trips", "u-mid", "u-zebra"}));
            QCOMPARE(ids(backend.sharedAlbums()), QStringList({"sh-old", "sh-new", "sh-zero"}));

            // Sort alphabetical Z-A
            backend.setAlbumSortOrder("name_desc");
            QCOMPARE(ids(backend.userAlbums()), QStringList({"u-zebra", "f-trips", "u-mid", "u-beta", "u-empty"}));
            QCOMPARE(ids(backend.sharedAlbums()), QStringList({"sh-zero", "sh-new", "sh-old"}));

            // Apple Order (CloudKit position)
            backend.setAlbumSortOrder("custom");
            QCOMPARE(ids(backend.userAlbums()), QStringList({"u-zebra", "u-empty", "f-trips", "u-mid", "u-beta"}));
            QCOMPARE(ids(backend.sharedAlbums()), QStringList({"sh-old", "sh-zero", "sh-new"}));

            // Leave set to name_asc to verify persistence across restart
            backend.setAlbumSortOrder("name_asc");
        }

        // The album lists come from the background catalog read: the GUI never queries
        // SQLite for them. A fake sidecar announces album changes the way chitra-sync does.
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSidecar(dir.path(), R"PY(
serve(sync_start=lambda msg: emit('albums_updated'))
)PY");
        chitra::Backend reloaded(opts, new FakeFilePicker);
        QCOMPARE(reloaded.albumSortOrder(), QString("name_asc"));
        QTRY_COMPARE(ids(reloaded.userAlbums()), QStringList({"u-empty", "u-beta", "f-trips", "u-mid", "u-zebra"}));
        QTRY_COMPARE(reloaded.authState(), QString("authenticated"));

        // Adding old photos / modifying an album today must outrank newer captures
        // in an untouched album. Keep that remote date when a later sync omits it.
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            chitra::AlbumInfo album{"icloud", "u-zebra", "PrimarySync", "album", "Zebra Old", "", 0, true, "a-old3", 3};
            album.remoteUpdatedEpochMs = 1800000000000LL;
            QVERIFY(db.upsertAlbum(album));
            album.remoteUpdatedEpochMs = 0;
            QVERIFY(db.upsertAlbum(album));
            chitra::AlbumInfo shared{"icloud_shared", "sh-old", "SharedStream:sh-old", "shared", "Old Big", "", 0, true, "s-old2", 2};
            shared.remoteUpdatedEpochMs = 1800000000000LL;
            QVERIFY(db.upsertAlbum(shared));
        }
        // Re-sorting uses the albums already read; the change shows once sync reports it.
        reloaded.setAlbumSortOrder("recent");
        reloaded.refreshNow();
        QTRY_COMPARE(ids(reloaded.userAlbums()), QStringList({"u-zebra", "u-beta", "f-trips", "u-mid", "u-empty"}));
        QCOMPARE(ids(reloaded.sharedAlbums()), QStringList({"sh-old", "sh-new", "sh-zero"}));
    }

    // #537: GridText omits originalChecksum and editedChecksum so the grid keeps only the text
    // it actually reads in RAM, while GridAsset stays <= 32 trivially copyable bytes.
    void gridTextOmitsEditedAndOriginalChecksums() {
        static_assert(std::is_trivially_copyable_v<chitra::GridAsset>);
        static_assert(sizeof(chitra::GridAsset) <= 32);

        constexpr int kPhotos = 1000;
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        const QString dbPath = dir.filePath("catalog.db");
        QVERIFY(seedICloudCatalog(dbPath, {}));
        const QByteArray longOrig(64, 'O');
        const QByteArray longEdit(64, 'E');
        const QByteArray seq = "WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i + 1 < "
            + QByteArray::number(kPhotos) + "), p AS (SELECT i, printf('%04d', i) AS id FROM n) ";
        QVERIFY(execSql(dbPath, "BEGIN;"
            + seq + "INSERT INTO masters (source_id, master_id, filename, item_type, width, height, original_checksum, thumb_checksum) "
            "SELECT 'icloud', 'm' || id, 'IMG_' || id || '.HEIC', 'image', 4032, 3024, '" + longOrig + "' || id, 't' || id FROM p;"
            + seq + "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, local_day, added_epoch_ms, "
            "has_adjustments, edited_checksum) SELECT 'icloud', 'a' || id, 'PrimarySync', 'm' || id, 1765000000000 - i, "
            "20261130, 1, 1, '" + longEdit + "' || id FROM p;"
            "COMMIT;"));

        chitra::CatalogDb db(dbPath);
        QVERIFY(db.open());
        chitra::CatalogSnapshot snap;
        QVERIFY(db.streamGridAssets({}, -1, [&](const chitra::GridAssetRow &row) { snap.add(row); return true; }));
        snap.text.squeeze();
        snap.loaded = snap.size();
        QCOMPARE(snap.size(), kPhotos);

        qsizetype arenaBytes = 0;
        for (const QByteArray &arena : snap.text.arenas())
            arenaBytes += arena.size();
        // Each photo carries only assetId (5) + filename (13) + thumbChecksum (5) + 3 NULs = 26 bytes,
        // nowhere near the 136 bytes of original + edited checksums omitted per photo.
        QCOMPARE(arenaBytes, qsizetype(kPhotos * (5 + 13 + 5 + 3)));

        const chitra::LightAsset gridDetail = snap.photo(0).toLightAsset();
        QCOMPARE(gridDetail.assetId, QString("a0000"));
        QCOMPARE(gridDetail.filename, QString("IMG_0000.HEIC"));
        QCOMPARE(gridDetail.thumbChecksum, QString("t0000"));
        QCOMPARE(gridDetail.originalChecksum, QString());
        QCOMPARE(gridDetail.editedChecksum, QString());

        // CatalogDb::getAsset still returns the full checksums on demand.
        const auto stored = db.getAsset("icloud", "a0000");
        QVERIFY(stored.has_value());
        QCOMPARE(stored->originalChecksum, QString::fromLatin1(longOrig) + "0000");
        QCOMPARE(stored->editedChecksum, QString::fromLatin1(longEdit) + "0000");
    }
};

CHITRA_TEST_CLASS(CatalogTests)

#include "chitra_tests_catalog.moc"
