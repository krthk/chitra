// Core tests: what the Info panel says of a photo's people, text, albums and town, and of several photos (#934).
// Run with `chitra_tests InfoTests [testFunction...]`.
#include "chitra_test_support.h"
#include "catalogquery.h"
#include "indexjob.h"
#include "townnames.h"
#include "indexreader.h"
#include "syncbridge.h"
#include "infopanel.h"
#include "inforeader.h"
#include "searchcontroller.h"

#include <QClipboard>
#include <QSignalSpy>

namespace {

// Four photos of 16 March 2025, then four of the day before, newest first, and an index of them.
struct InfoLibrary {
    QTemporaryDir dir;
    chitra::Backend::Options opts = backendOptions(dir);
    QVector<SyncRow> rows = syncRows("p", QDate(2025, 3, 16), 2, 4);
    std::unique_ptr<SearchWorker> index;
    std::unique_ptr<chitra::Backend> backend;

    QString dbPath() const { return QDir(opts.dataDir).filePath("catalog.db"); }
    QString id(int row) const { return rows[row].id; }
    QByteArray where(int row) const { return " WHERE asset_id = '" + id(row).toUtf8() + "';"; }
    // In a town, as the app names it.
    bool put(int row, const char *town, double lat = 38.7139, double lon = -9.1334) {
        const QByteArray at = QByteArray::number(lat, 'f', 4) + ", " + QByteArray::number(lon, 'f', 4);
        return execSql(dbPath(), "UPDATE assets SET (latitude, longitude) = (" + at + ")" + where(row)
                                     + "INSERT OR REPLACE INTO asset_towns SELECT rowid, latitude, longitude, '" + town + "' FROM assets" + where(row));
    }
    bool make() {
        if (!QDir().mkpath(opts.dataDir) || !seedICloudCatalog(dbPath(), rows)
            || !execSql(dbPath(), "INSERT INTO people (source_id, person_id, full_name, merge_target, detection_type) VALUES "
                                  "('icloud', 'anna-1', 'Anna', '', 1), ('icloud', 'anna-2', 'Anna', '', 1), ('icloud', 'ben', 'Ben', '', 1),"
                                  " ('icloud', 'ben-old', '', 'ben', 1), ('icloud', 'rex', 'Rex', '', 3), ('icloud', 'nobody', '', '', 1);"))
            return false;
        index = std::make_unique<SearchWorker>(opts.dataDir);
        index->people({});
        index->names({});
        return true;
    }
    // With the drawer open on a photo.
    chitra::InfoPanel *open(int row) {
        backend = std::make_unique<chitra::Backend>(opts, nullptr);
        chitra::InfoPanel *info = backend->info();
        info->setOpen(true);
        backend->openViewer(row);
        return info;
    }
};

QStringList each(const QVariantMap &details, const char *list, const char *field) {
    QStringList out;
    for (const QVariant &entry : details.value(list).toList())
        out << entry.toMap().value(field).toString();
    return out;
}

QRectF boxOf(const QVariant &person) {
    const QVariantMap box = person.toMap().value("box").toMap();
    return box.isEmpty() ? QRectF() : QRectF(box["x"].toReal(), box["y"].toReal(), box["width"].toReal(), box["height"].toReal());
}

} // namespace

class InfoTests : public ChitraTestBase {
    Q_OBJECT

private slots:
    // Two people of one name stay apart, somebody merged into another is them, and a pet, somebody without a name
    // and a face the index isn't sure of aren't there.
    void peopleAreNamedByIdFromLeftToRight() {
        InfoLibrary lib;
        QVERIFY(lib.make());
        const QSize picture(400, 200);
        lib.index->nameFace("ben-old", lib.id(0), QRect(300, 20, 40, 50), picture, 0.9);
        lib.index->nameFace("ben", lib.id(0), QRect(100, 20, 40, 50), picture, 0.6); // the other is more surely Ben
        lib.index->nameFace("anna-2", lib.id(0), QRect(200, 40, 20, 20), picture);
        lib.index->nameFace("anna-1", lib.id(0), QRect(10, 40, 20, 20), picture);
        lib.index->nameFace("rex", lib.id(0), QRect(50, 40, 20, 20), picture);
        lib.index->nameFace("nobody", lib.id(0), QRect(60, 40, 20, 20), picture);
        lib.index->nameFace("ben", lib.id(1), QRect(60, 40, 20, 20), picture, 0.4);
        chitra::InfoPanel *info = lib.open(0);
        QTRY_VERIFY(info->details().value("ready").toBool());
        QCOMPARE(each(info->details(), "people", "id"), (QStringList{"anna-1", "anna-2", "ben"}));
        QCOMPARE(each(info->details(), "people", "name"), (QStringList{"Anna", "Anna", "Ben"}));
        const QVariantList people = info->details().value("people").toList();
        QCOMPARE(boxOf(people[0]), QRectF(0.025, 0.2, 0.05, 0.1));
        QCOMPARE(boxOf(people[2]), QRectF(0.75, 0.1, 0.1, 0.25));
        QCOMPARE(info->details().value("boxAspect").toDouble(), 2.0);

        lib.backend->stepViewer(1);
        QTRY_VERIFY(info->details().value("ready").toBool());
        QCOMPARE(info->details().value("key").toString(), "icloud|" + lib.id(1));
        QVERIFY(!info->details().contains("people"));
    }

    // `chitra info` names them by the same rules, a name once and the surest first.
    void theCommandNamesTheSamePeople() {
        InfoLibrary lib;
        QVERIFY(lib.make());
        const QSize picture(400, 200);
        const QRect box(10, 20, 40, 50);
        lib.index->nameFace("ben-old", lib.id(0), box, picture, 0.9);
        lib.index->nameFace("ben", lib.id(0), box, picture, 0.6);
        lib.index->nameFace("anna-2", lib.id(0), box, picture, 0.8);
        lib.index->nameFace("anna-1", lib.id(0), box, picture, 0.7);
        lib.index->nameFace("rex", lib.id(0), box, picture);
        lib.index->nameFace("nobody", lib.id(0), box, picture);
        chitra::query::Catalog catalog(lib.opts.dataDir, lib.opts.cacheDir);
        QString error;
        QVERIFY2(catalog.open(&error), qPrintable(error));
        chitra::IndexReader index(lib.opts.dataDir);
        QVERIFY(index.open(false, false));
        QVERIFY(execSql(lib.dbPath(), "DROP TABLE face_crops;")); // the names are enough: it can have a row for every face
        QJsonObject result = catalog.info({lib.id(0), lib.id(1)}, false, &error);
        QVERIFY2(catalog.addInfoPeople(&result, index, &error), qPrintable(error));
        const QJsonArray assets = result.value("assets").toArray();
        QCOMPARE(assets[0].toObject().value("people").toArray(),
                 (QJsonArray{QJsonObject{{"name", "Ben"}, {"score", 0.9}}, QJsonObject{{"name", "Anna"}, {"score", 0.8}}}));
        QCOMPARE(assets[1].toObject().value("people").toArray(), QJsonArray());
    }

    // Who added a photo to a Shared Library (#43): each by name, and nobody whose name isn't known.
    void aSharedPhotoSaysWhoAddedIt() {
        InfoLibrary lib;
        QVERIFY(lib.make());
        const auto by = [&](int row, int member) {
            return "INSERT INTO asset_contributors SELECT rowid, " + QByteArray::number(member) + " FROM assets" + lib.where(row);
        };
        QVERIFY(execSql(lib.dbPath(), "INSERT INTO library_members (member, user_id, given_name, family_name, is_me) VALUES "
                                      "(1, '_ada', 'Ada', 'Example', 0), (2, '_bo', 'Bo', '', 1), (3, '_eve', '', '', 0);"
                                          + by(0, 1) + by(1, 2) + by(2, 1) + by(2, 2) + by(3, 3)));
        chitra::InfoPanel *info = lib.open(0);
        const QList<QPair<QStringList, QStringList>> expected{{{"Ada Example"}, {"false"}}, {{"Bo"}, {"true"}},
                                                              {{"Ada Example", "Bo"}, {"false", "true"}}, {{}, {}}, {{}, {}}};
        for (int row = 0; row < expected.size(); ++row) {
            QTRY_COMPARE(info->details().value("key").toString(), "icloud|" + lib.id(row));
            QTRY_VERIFY(info->details().value("ready").toBool());
            QCOMPARE(each(info->details(), "addedBy", "name"), expected[row].first);
            QCOMPARE(each(info->details(), "addedBy", "me"), expected[row].second);
            lib.backend->stepViewer(1);
        }
    }

    // Stored by a pass that tells of none of its photos, between the two times a sync says it is idle.
    void whoAddedItShowsWhenTheSyncEnds() {
        InfoLibrary lib;
        QVERIFY(lib.make());
        chitra::InfoPanel *info = lib.open(0);
        QTRY_VERIFY(info->details().value("ready").toBool());
        emit lib.backend->icloudSource()->syncProgress("icloud", 0, 0, "changes");
        emit lib.backend->icloudSource()->syncProgress("icloud", 0, 0, "idle");
        QTRY_VERIFY(info->isCached("icloud|" + lib.id(0)));
        QTest::qWait(200); // what the first one has read
        QVERIFY(!info->details().contains("addedBy"));
        QVERIFY(execSql(lib.dbPath(), "INSERT INTO library_members (member, user_id, given_name) VALUES (1, '_ada', 'Ada');"
                                      "INSERT INTO asset_contributors SELECT rowid, 1 FROM assets" + lib.where(0)));
        emit lib.backend->icloudSource()->syncProgress("icloud", 0, 0, "idle");
        QTRY_COMPARE(each(info->details(), "addedBy", "name"), QStringList{"Ada"});
    }

    // A photo edited since the index looked at it still has its people, but not where they are in it.
    void aPhotoEditedSinceHasNoPlacesForItsFaces() {
        InfoLibrary lib;
        QVERIFY(lib.make());
        const QSize picture(400, 200);
        const QRect box(300, 20, 40, 50);
        // Looked at as they are: by the thumbnail alone, and in the original of a photo that wasn't edited.
        lib.index->nameFace("ben", lib.id(0), box, picture);
        lib.index->nameFace("ben", lib.id(1), box, picture, 0.9, "original:icloud|" + lib.id(1).toUtf8());
        // Since then this one got another thumbnail, that one another larger version, and this one was edited.
        lib.index->nameFace("ben", lib.id(2), box, picture);
        lib.index->nameFace("ben", lib.id(3), box, picture, 0.9, "edited-before");
        lib.index->nameFace("ben", lib.id(4), box, picture, 0.9, "original:icloud|" + lib.id(4).toUtf8());
        QVERIFY(execSql(lib.dbPath(), "UPDATE assets SET edited_thumb_checksum = 'other'" + lib.where(2)
                                          + "UPDATE assets SET edited_checksum = 'edited-now'" + lib.where(3)
                                          + "UPDATE assets SET has_adjustments = 1" + lib.where(4)));
        chitra::InfoPanel *info = lib.open(0);
        for (int row = 0; row < 5; ++row) {
            QTRY_COMPARE(info->details().value("key").toString(), "icloud|" + lib.id(row));
            QTRY_VERIFY(info->details().value("ready").toBool());
            QCOMPARE(each(info->details(), "people", "id"), QStringList{"ben"});
            QCOMPARE(boxOf(info->details().value("people").toList().first()).isEmpty(), row >= 2);
            lib.backend->stepViewer(1);
        }
    }

    // Without an index, with one from another version or without names or text, and with one that can't be read
    // now, the panel leaves out what is from there, and says nothing about it.
    void withoutAUsableIndexTheRestIsThere_data() {
        QTest::addColumn<QString>("index");
        for (const char *index : {"fine", "missing", "mismatched", "no names", "no text", "locked"})
            QTest::newRow(index) << QString(index);
    }
    void withoutAUsableIndexTheRestIsThere() {
        QFETCH(QString, index);
        InfoLibrary lib;
        QVERIFY(lib.make());
        lib.index->nameFace("ben", lib.id(0), QRect(1, 1, 2, 2), QSize(10, 10));
        lib.index->writeText(lib.id(0), "EXIT");
        QVERIFY(execSql(lib.dbPath(), "INSERT INTO albums (source_id, album_id, kind, title) VALUES ('icloud', 'al', 'album', 'Trip');"
                                      "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'al', '" + lib.id(0).toUtf8() + "');"));
        if (index == "missing")
            lib.index->removeIndex();
        else if (index == "mismatched")
            lib.index->fail("index_mismatch", 0);
        else if (index == "no names")
            QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("index.db"), "DELETE FROM meta WHERE key = 'names';"));
        else if (index == "no text")
            QVERIFY(execSql(QDir(lib.opts.dataDir).filePath("index.db"), "DELETE FROM meta WHERE key = 'ocr';"));
        else if (index == "locked")
            lib.index->holdIndex(true);
        chitra::InfoPanel *info = lib.open(0);
        QTRY_VERIFY(info->details().value("ready").toBool());
        QCOMPARE(each(info->details(), "albums", "id"), QStringList{"al"});
        QCOMPARE(each(info->details(), "people", "id"), index == "fine" || index == "no text" ? QStringList{"ben"} : QStringList());
        QCOMPARE(info->details().value("text").toString(), index == "fine" || index == "no names" ? QString("EXIT") : QString());
        QCOMPARE(lib.backend->errorMessage(), QString());
        QCOMPARE(lib.backend->noticeMessage(), QString());
    }

    // An index that was locked just then is read again when the photo is next looked at.
    void aLockedIndexIsReadAgain() {
        InfoLibrary lib;
        QVERIFY(lib.make());
        lib.index->writeText(lib.id(0), "EXIT");
        lib.index->holdIndex(true);
        chitra::InfoPanel *info = lib.open(0);
        QTRY_VERIFY(info->details().value("ready").toBool());
        QVERIFY(!info->details().contains("text"));
        lib.index->holdIndex(false);
        lib.backend->stepViewer(1);
        QTRY_COMPARE(info->details().value("key").toString(), "icloud|" + lib.id(1));
        lib.backend->stepViewer(-1);
        QTRY_COMPARE(info->details().value("text").toString(), QString("EXIT"));
    }

    // Photos passed on the way aren't read once nobody looks at them, and one come back to is.
    void photosPassedAreNotRead() {
        InfoLibrary lib;
        QVERIFY(lib.make());
        lib.index->holdIndex(true); // which makes each take its time
        chitra::SettingsStore settings(QDir(lib.opts.dataDir).filePath("settings.ini"), nullptr);
        chitra::InfoPanel info(lib.opts.dataDir, lib.opts.cacheDir, &settings);
        info.setOpen(true);
        const auto show = [&](int row) {
            chitra::LightAsset asset;
            asset.sourceId = "icloud";
            asset.assetId = lib.id(row);
            info.setSubject(asset, {}, true);
        };
        for (const int row : {0, 1, 2, 3, 1})
            show(row);
        QTRY_VERIFY(info.details().value("ready").toBool());
        QCOMPARE(info.details().value("key").toString(), "icloud|" + lib.id(1));
        info.waitForReads();
        QCoreApplication::processEvents();
        // One of them may have been begun, on a busy machine.
        QVERIFY(!info.isCached("icloud|" + lib.id(2)) || !info.isCached("icloud|" + lib.id(3)));

        // Nor are neighbours, once the drawer is closed.
        const auto photo = [&](int row) {
            chitra::LightAsset asset;
            asset.sourceId = "icloud";
            asset.assetId = lib.id(row);
            return asset;
        };
        info.setSubject(photo(4), {photo(5), photo(6), photo(7)}, true);
        info.setOpen(false);
        info.setSubject({}, {}, false);
        info.waitForReads();
        QCoreApplication::processEvents();
        QVERIFY(!info.isCached("icloud|" + lib.id(6)) || !info.isCached("icloud|" + lib.id(7)));
    }

    // Wherever a read is stopped, the next one has everybody's name.
    void aStoppedReadLeavesNobodyOut() {
        InfoLibrary lib;
        QVERIFY(lib.make());
        QVERIFY(execSql(lib.dbPath(), "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 2000) INSERT INTO people "
                                      "(source_id, person_id, full_name, detection_type) SELECT 'icloud', 'more-' || i, 'More ' || i, 1 FROM n;"
                                      "INSERT INTO people (source_id, person_id, full_name, detection_type) VALUES ('icloud', 'zoe', 'Zoe', 1);"));
        lib.index->nameFace("zoe", lib.id(0), QRect(1, 1, 2, 2), QSize(10, 10));
        chitra::LightAsset asset;
        asset.sourceId = "icloud";
        asset.assetId = lib.id(0);
        int asked = 0, cutShort = 0;
        for (int from = 1; from == 1 || asked >= from - 1; ++from) {
            chitra::InfoReader reader(lib.opts.dataDir, lib.opts.cacheDir);
            asked = 0;
            reader.setStop([&] { return ++asked >= from; });
            cutShort += reader.photo(asset, chitra::Library::Both, true).people.isEmpty();
            reader.setStop({});
            const auto people = reader.photo(asset, chitra::Library::Both, true).people;
            QCOMPARE(people.size(), 1);
            QCOMPARE(people[0].id, QString("zoe"));
            QVERIFY(from < 2000);
        }
        QVERIFY(cutShort > 5);
    }

    // What was read is read again once for the photo on screen: when an index build ends, people get another name,
    // and the towns were named. What is shown stays meanwhile.
    void changesAreReadAgain() {
        InfoLibrary lib;
        QVERIFY(lib.make());
        lib.index->nameFace("ben", lib.id(0), QRect(1, 1, 2, 2), QSize(10, 10));
        chitra::InfoPanel *info = lib.open(0);
        QTRY_COMPARE(each(info->details(), "people", "name"), QStringList{"Ben"});
        QVERIFY(info->isCached("icloud|" + lib.id(0)));

        QVERIFY(execSql(lib.dbPath(), "UPDATE people SET full_name = 'Benjamin' WHERE person_id = 'ben';"));
        lib.index->writeText(lib.id(0), "EXIT");
        QSignalSpy changed(info, &chitra::InfoPanel::detailsChanged);
        emit lib.backend->indexJob()->ended({}, false);
        QTRY_COMPARE(each(info->details(), "people", "name"), QStringList{"Benjamin"});
        QCOMPARE(info->details().value("text").toString(), QString("EXIT"));
        QCOMPARE(changed.size(), 1); // straight from the old to the new

        QVERIFY(lib.put(0, "Lisbon") && lib.put(1, "Lisbon"));
        emit lib.backend->townNames()->changed();
        QTRY_COMPARE(info->details().value("thatDay").toInt(), 2);
        QCOMPARE(info->details().value("town").toString(), QString("Lisbon"));
    }

    // The photos of that day and the other years are those that a search for the town and the date finds: of the
    // library shown, not hidden or deleted, and in the town now.
    void thatDayAndOtherYearsAreWhatTheSearchFinds() {
        InfoLibrary lib;
        lib.rows += syncRows("q", QDate(2019, 5, 1), 1, 1);
        lib.rows += syncRows("r", QDate(2021, 5, 1), 1, 1);
        lib.rows += syncRows("s", QDate(2022, 5, 1), 1, 1);
        lib.rows += syncRows("t", QDate(2023, 5, 1), 1, 1);
        QVERIFY(lib.make());
        for (int row = 0; row < lib.rows.size(); ++row)
            QVERIFY(lib.put(row, "Lisbon"));
        QVERIFY(lib.put(3, "Sintra"));
        QVERIFY(execSql(lib.dbPath(), "UPDATE assets SET is_hidden = 1" + lib.where(2)
                                          + "UPDATE assets SET zone_name = 'SharedSync-1'" + lib.where(1)
                                          + "UPDATE assets SET zone_name = 'SharedSync-1'" + lib.where(9)
                                          + "UPDATE assets SET latitude = 10" + lib.where(10)          // moved, not named again yet
                                          + "UPDATE assets SET is_deleted = 1" + lib.where(11)));
        chitra::InfoPanel *info = lib.open(0);
        const auto years = [&] {
            QStringList out;
            for (const QVariant &year : info->details().value("years").toList())
                out << year.toString();
            return out;
        };
        QTRY_COMPARE(years(), (QStringList{"2019", "2021"}));
        QCOMPARE(info->details().value("thatDay").toInt(), 2);
        lib.backend->closeViewer();

        lib.backend->setLibrary("personal");
        QTRY_COMPARE(lib.backend->library(), QString("personal"));
        QTRY_VERIFY(!lib.backend->viewLoading());
        lib.backend->openViewer(lib.backend->rowModel()->indexForKey("icloud|" + lib.id(0)));
        QTRY_COMPARE(years(), QStringList{"2019"});
        QCOMPARE(info->details().value("thatDay").toInt(), 1);

        // The search from there, and back to the photo.
        lib.backend->openTown("Lisbon", 20190101, 20191231);
        QTRY_COMPARE(lib.backend->activeView(), QString("search"));
        QTRY_COMPARE(lib.backend->totalCount(), 1);
        QCOMPARE(lib.backend->rowModel()->compositeKeyAt(0), "icloud|" + lib.id(8));
        lib.backend->goBack();
        QTRY_VERIFY(lib.backend->viewerOpen());
        QCOMPARE(lib.backend->viewerAsset().value("compositeKey").toString(), "icloud|" + lib.id(0));
    }

    // Nothing is read while nobody looks: the grid with the drawer closed. The viewer reads the place for its
    // header, and the rest once the drawer opens.
    void theClosedDrawerReadsOnlyThePlace() {
        InfoLibrary lib;
        QVERIFY(lib.make());
        lib.index->writeText(lib.id(0), "EXIT");
        QVERIFY(lib.put(0, "Lisbon"));
        lib.backend = std::make_unique<chitra::Backend>(lib.opts, nullptr);
        chitra::InfoPanel *info = lib.backend->info();
        lib.backend->setFocusedIndex(0);
        QCoreApplication::processEvents(); // the update of the panel
        info->waitForReads();
        QCoreApplication::processEvents();
        QVERIFY(info->details().isEmpty());
        QVERIFY(!info->isCached("icloud|" + lib.id(0)));

        lib.backend->openViewer(0);
        QTRY_VERIFY(info->details().value("ready").toBool());
        QVERIFY(info->details().contains("latitude"));
        for (const char *key : {"text", "town", "thatDay", "years", "people", "albums"})
            QVERIFY2(!info->details().contains(key), key);
        info->setOpen(true);
        QTRY_COMPARE(info->details().value("text").toString(), QString("EXIT"));
        QVERIFY(info->details().value("ready").toBool());
    }

    void albumsAreRowsWithTheirCounts() {
        InfoLibrary lib;
        QVERIFY(lib.make());
        const QByteArray photo = lib.id(0).toUtf8();
        QVERIFY(execSql(lib.dbPath(),
            "INSERT INTO albums (source_id, album_id, kind, title, item_count, cover_asset_id) VALUES ('icloud', 'b', 'album', 'Trip', 3, '" + lib.id(1).toUtf8() + "'),"
            " ('icloud', 'a', 'album', 'Trip', 7, '" + lib.id(2).toUtf8() + "'), ('icloud', 'f', 'folder', 'Folder', 1, ''), ('icloud', 'z', 'album', 'Art', 1, '');"
            "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'a', '" + photo + "'), ('icloud', 'b', '" + photo + "'),"
            " ('icloud', 'f', '" + photo + "'), ('icloud', 'z', '" + photo + "'), ('icloud', 'b', '" + lib.id(3).toUtf8() + "');"
            "UPDATE assets SET zone_name = 'SharedSync-1'" + lib.where(3)));
        {
            chitra::CatalogDb db(lib.dbPath());
            QVERIFY(db.open());
            chitra::CacheManager cache(&db, lib.opts.cacheDir);
            QVERIFY(!cache.storeBytes("t-" + lib.id(1), chitra::CacheTier::Thumb, "jpg", tinyJpeg()).isEmpty());
        }
        chitra::InfoPanel *info = lib.open(0);
        QTRY_VERIFY(info->details().value("ready").toBool());
        QCOMPARE(each(info->details(), "albums", "id"), (QStringList{"z", "a", "b"}));
        QCOMPARE(each(info->details(), "albums", "count"), (QStringList{"1", "1", "2"})); // as in the sidebar, and not iCloud's
        // A picture only where there is one on this computer: asking for another would download it.
        const QStringList pictures = each(info->details(), "albums", "picture");
        QCOMPARE(pictures.mid(0, 2), (QStringList{"", ""}));
        QCOMPARE(pictures[2], "image://chitra/thumb/icloud%7C" + lib.id(1) + "?r=t-" + lib.id(1));
        // Nor that of a photo that was hidden since.
        QVERIFY(execSql(lib.dbPath(), "UPDATE assets SET is_hidden = 1" + lib.where(1)));
        emit lib.backend->indexJob()->ended({}, false);
        QTRY_COMPARE(each(info->details(), "albums", "picture"), (QStringList{"", "", ""}));
        {
            chitra::CatalogDb db(lib.dbPath());
            QVERIFY(db.open());
            for (const chitra::AlbumInfo &album : db.listAlbums("icloud", chitra::Library::Both))
                QCOMPARE(album.coverAssetId, album.albumId == "a" ? lib.id(2) : QString());
        }

        // By id, with the photo as the way back; also from a photo opened in that album.
        for (int again = 0; again < 2; ++again) {
            lib.backend->openAlbum("icloud", "b");
            QCOMPARE(lib.backend->activeAlbumId(), QString("b"));
            QVERIFY(!lib.backend->viewerOpen());
            QTRY_COMPARE(lib.backend->totalCount(), 2);
            if (again == 0)
                lib.backend->openViewer(0);
        }
        lib.backend->goBack();
        QTRY_VERIFY(lib.backend->viewerOpen());
        QCOMPARE(lib.backend->viewerAsset().value("compositeKey").toString(), "icloud|" + lib.id(0));
    }

    // Both Annas, by id: a search by name would take either.
    void togetherFindsThePhotosWithAllOfThem() {
        InfoLibrary lib;
        QVERIFY(lib.make());
        lib.index->names({{"anna-1", lib.id(0), 0.9}, {"anna-2", lib.id(0), 0.9}, {"anna-1", lib.id(1), 0.9}, {"anna-2", lib.id(2), 0.9}});
        chitra::InfoPanel *info = lib.open(0);
        QTRY_COMPARE(each(info->details(), "people", "id").size(), 2);
        lib.backend->openTogether(info->details().value("people").toList());
        QTRY_COMPARE(lib.backend->activeView(), QString("search"));
        QTRY_COMPARE(lib.backend->totalCount(), 1);
        QCOMPARE(lib.backend->rowModel()->compositeKeyAt(0), "icloud|" + lib.id(0));
        lib.backend->openPerson("anna-2", "Anna");
        QTRY_COMPARE(lib.backend->totalCount(), 2);
        QCOMPARE(lib.backend->rowModel()->compositeKeyAt(1), "icloud|" + lib.id(2));
    }

    void aSelectionIsSummedUp() {
        InfoLibrary lib;
        QVERIFY(lib.make());
        lib.index->names({{"anna-1", lib.id(0), 0.9}, {"anna-2", lib.id(0), 0.9}, {"anna-2", lib.id(1), 0.9}, {"ben", lib.id(1), 0.9},
                          {"ben-old", lib.id(1), 0.9}, {"ben-old", lib.id(2), 0.9}, {"ben", lib.id(0), 0.9}, {"rex", lib.id(0), 0.9}, {"anna-1", lib.id(5), 0.9}});
        QVERIFY(lib.put(0, "Lisbon") && lib.put(1, "Sintra") && lib.put(2, "Sintra"));
        QByteArray albums, cameras;
        for (int i = 0; i < 7; ++i) {
            const QByteArray n = QByteArray::number(i);
            albums += "INSERT INTO albums (source_id, album_id, kind, title, item_count) VALUES ('icloud', 'al" + n + "', 'album', 'Album " + n + "', 50);"
                "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'al" + n + "', '" + lib.id(0).toUtf8() + "');";
        }
        for (int row = 1; row < 3; ++row)
            albums += "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'al6', '" + lib.id(row).toUtf8() + "');";
        for (int row = 0; row < 6; ++row)
            cameras += "INSERT INTO asset_details (source_id, asset_id, camera_make, camera_model) VALUES ('icloud', '" + lib.id(row).toUtf8()
                + "', 'Apple', '" + (row == 0 ? "iPhone 16 Pro" : "iPhone 12") + "');";
        QVERIFY(execSql(lib.dbPath(), albums + cameras));

        lib.backend = std::make_unique<chitra::Backend>(lib.opts, nullptr);
        chitra::InfoPanel *info = lib.backend->info();
        info->setOpen(true);
        for (int row = 0; row < 3; ++row)
            lib.backend->toggleSelected(row);
        QTRY_VERIFY(info->details().value("multi").toBool() && info->details().value("ready").toBool());
        QCOMPARE(info->details().value("count").toInt(), 3);
        QCOMPARE(info->details().value("places").toString(), QString("Sintra, Lisbon"));
        QCOMPARE(each(info->details(), "people", "id"), (QStringList{"ben", "anna-2", "anna-1"}));
        QCOMPARE(each(info->details(), "people", "count"), (QStringList{"3", "2", "1"}));
        QCOMPARE(each(info->details(), "albums", "id"), (QStringList{"al6", "al0", "al1", "al2", "al3"})); // the five most common
        QCOMPARE(each(info->details(), "albums", "count"), (QStringList{"3", "1", "1", "1", "1"}));
        QCOMPARE(each(info->details(), "cameras", "name"), (QStringList{"Apple iPhone 12", "Apple iPhone 16 Pro"}));
        QCOMPARE(each(info->details(), "cameras", "count"), (QStringList{"2", "1"}));

        // Read again when the albums changed, without emptying the panel first.
        QVERIFY(execSql(lib.dbPath(), "UPDATE albums SET title = 'Trip' WHERE album_id = 'al6';"));
        QSignalSpy changed(info, &chitra::InfoPanel::detailsChanged);
        emit lib.backend->townNames()->changed();
        QTRY_COMPARE(each(info->details(), "albums", "name").value(0), QString("Trip"));
        QCOMPARE(changed.size(), 1);
    }

    // The summary of a whole library stops when the selection changes, and past kSummaryMost it has the places only.
    void aLargeSelectionStopsAndKeepsToThePlaces() {
        InfoLibrary lib;
        QVERIFY(lib.make());
        QVERIFY(lib.put(0, "Lisbon"));
        QVERIFY(execSql(lib.dbPath(), "INSERT INTO asset_details (source_id, asset_id, camera_make, camera_model) SELECT source_id, asset_id, 'Apple', 'iPhone' FROM assets;"));
        chitra::InfoReader reader(lib.opts.dataDir, lib.opts.cacheDir);
        chitra::GridPhotos photos;
        for (int i = 0; i < chitra::InfoReader::kSummaryMost; ++i) {
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = i == 0 ? lib.id(0) : QString("none-%1").arg(i);
            photos.add(a);
        }
        const auto noPlace = [](double, double) { return QString(); };
        QCOMPARE(reader.summary(photos, noPlace).cameras.size(), 1);
        chitra::LightAsset more;
        more.sourceId = "icloud";
        more.assetId = "one-more";
        photos.add(more);
        const auto summary = reader.summary(photos, noPlace);
        QCOMPARE(summary.places.size(), 1);
        QVERIFY(summary.cameras.isEmpty());

        int asked = 0;
        reader.setStop([&] { return ++asked >= 3; });
        reader.summary(photos, noPlace);
        QCOMPARE(asked, 3); // and not once more: it ended there
    }

    void linksInTextLeadOnlyWhereTheySay_data() {
        QTest::addColumn<QString>("text");
        QTest::addColumn<QStringList>("urls");
        const auto row = [](const char *name, const QString &text, const QStringList &urls) { QTest::newRow(name) << text << urls; };
        row("web and mail", "See https://museum.example/tickets, or write to tickets@museum.example.",
            {"https://museum.example/tickets", "mailto:tickets@museum.example"});
        row("in brackets", "(http://a.example/x) http://a.example/A_(b)", {"http://a.example/x", "http://a.example/A_(b)"});
        row("brackets in brackets", "(http://a.example/A_(b)) [http://a.example/[c]]", {"http://a.example/A_(b)", "http://a.example/[c]"});
        row("only web and mail", "file:///etc/passwd javascript:alert(1) ftp://a.example smb://a.example/x", {});
        row("a name that looks like a host", "https://bank.example@evil.example/x", {});
        row("not an address", "http:// https://nodot a@b @c.example 5@", {});
        row("each once, three at most", "http://a.example http://a.example http://b.example http://c.example http://d.example",
            {"http://a.example", "http://b.example", "http://c.example"});
        row("letters that look alike", QString::fromUtf8("https://аpple.example/é"), {"https://xn--pple-43d.example/%C3%A9"});
    }
    void linksInTextLeadOnlyWhereTheySay() {
        QFETCH(QString, text);
        QFETCH(QStringList, urls);
        QStringList found;
        for (const QVariant &link : chitra::InfoPanel::linksIn(text)) {
            found << link.toMap().value("url").toString();
            QCOMPARE(QString(found.last()).remove("mailto:"), link.toMap().value("label").toString()); // it says so
        }
        QCOMPARE(found, urls);
    }

    void onlyWebAndMailLinksOpen() {
        InfoLibrary lib;
        QVERIFY(lib.make());
        QStringList opened;
        lib.opts.openUrl = [&](const QUrl &url) {
            opened << url.toString();
            return url.scheme() != "mailto";
        };
        lib.backend = std::make_unique<chitra::Backend>(lib.opts, nullptr);
        for (const char *url : {"file:///etc/passwd", "javascript:alert(1)", "smb://a.example/x", "", "https://a.example/x"})
            lib.backend->openTextLink(url);
        QCOMPARE(opened, QStringList{"https://a.example/x"});
        QCOMPARE(lib.backend->errorMessage(), QString());
        lib.backend->openTextLink("mailto:a@b.example");
        QVERIFY(!lib.backend->errorMessage().isEmpty()); // there is no app for it
    }

    void theFileSectionIsRemembered() {
        QTemporaryDir dir;
        QThreadPool pool;
        {
            chitra::SettingsStore settings(dir.filePath("settings.ini"), &pool);
            chitra::InfoPanel info({}, {}, &settings);
            QVERIFY(!info.isFileOpen());
            info.setFileOpen(true);
        }
        chitra::SettingsStore settings(dir.filePath("settings.ini"), &pool);
        chitra::InfoPanel again({}, {}, &settings);
        QVERIFY(again.isFileOpen());
    }
};

CHITRA_TEST_CLASS(InfoTests)

#include "chitra_tests_info.moc"
