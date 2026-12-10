#include <QColorSpace>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QImage>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLocalServer>
#include <QLocalSocket>
#include <QProcess>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QSettings>
#include <QTemporaryDir>
#include <QThread>
#include <QTimer>
#include <QtTest>
#include <sqlite3.h>

#include "backend.h"
#include "cachemanager.h"
#include "catalogdb.h"
#include "cli.h"
#include "filepicker.h"
#include "guiwatchdog.h"
#include "localfoldersource.h"
#include "photorowmodel.h"
#include "theme.h"
#include "translator.h"

// External non-inlined symbol so -rdynamic + dladdr reliably resolve it in Debug backtraces.
extern "C" __attribute__((noinline)) void chitraTestBlockingGuiOperation(unsigned long ms) {
    QThread::msleep(ms);
}

namespace {

bool write(const QString &path, const QByteArray &contents) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(contents) == contents.size();
}

bool writeTestImage(const QString &path, const QColor &color, int w = 32, int h = 24,
                    QColorSpace::NamedColorSpace cs = QColorSpace::SRgb) {
    QImage img(w, h, QImage::Format_RGBA8888);
    img.setColorSpace(QColorSpace(cs));
    img.fill(color);
    return img.save(path);
}

int lines(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll().count('\n') : 0;
}

class FakeFilePicker : public chitra::FilePicker {
    Q_OBJECT
public:
    explicit FakeFilePicker(QObject *parent = nullptr) : chitra::FilePicker(parent) {}
    QString nextDirectory;
    QString nextSavePath;
    int directoryRequests = 0;
    int saveRequests = 0;

    void pickDirectory(const QString &) override {
        ++directoryRequests;
        if (!nextDirectory.isEmpty())
            emit directoryPicked(nextDirectory);
        else
            emit cancelled();
    }
    void saveFile(const QString &, const QString &) override {
        ++saveRequests;
        if (!nextSavePath.isEmpty())
            emit savePathPicked(nextSavePath);
        else
            emit cancelled();
    }
};

chitra::Backend::Options backendOptions(const QTemporaryDir &dir, bool localFolders) {
    chitra::Backend::Options opts;
    opts.dataDir = dir.filePath("data");
    opts.cacheDir = dir.filePath("cache");
    opts.sessionDir = dir.filePath("sess");
    opts.autoStartICloud = false;
    opts.localFolders = localFolders;
    return opts;
}

// Every file under root with its size, sorted, to prove nothing was removed or rewritten.
QStringList filesUnder(const QString &root) {
    QStringList found;
    QDirIterator it(root, QDir::Files | QDir::Hidden, QDirIterator::Subdirectories);
    while (it.hasNext()) {
        const QString path = it.next();
        found << path + ' ' + QString::number(QFileInfo(path).size());
    }
    found.sort();
    return found;
}

bool hasLocalSource(const QVariantList &sources) {
    for (const QVariant &source : sources)
        if (source.toMap().value("kind").toString() == "local")
            return true;
    return false;
}

// The window's item with this objectName. What a Repeater, ListView or Loader
// makes isn't a QObject child of the window, so findChild never finds it; walk
// the items instead. Popups aren't items: find those with findChild.
QQuickItem *item(QQuickItem *from, const QString &name) {
    for (auto *child : from->childItems()) {
        if (child->objectName() == name)
            return child;
        if (auto *found = item(child, name))
            return found;
    }
    return nullptr;
}

// A hyprctl that answers with response.json beside it and counts its calls.
QString fakeHyprctl(const QString &directory) {
    const QString command = directory + "/hyprctl";
    write(command, "#!/bin/bash\necho >> '" + directory.toUtf8() + "/calls'\ncat '" + directory.toUtf8()
                       + "/response.json'\n");
    QFile::setPermissions(command, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
    return command;
}

QJsonObject readCatalog(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? QJsonDocument::fromJson(file.readAll()).object() : QJsonObject();
}

// The placeholders in a text, sorted: %1 to %99, and the count (%n, %Ln).
QStringList placeholders(const QString &text) {
    static const QRegularExpression placeholder("%L?(?:[1-9][0-9]?|n)");
    QStringList found;
    for (auto it = placeholder.globalMatch(text); it.hasNext();)
        found << it.next().captured();
    found.sort();
    return found;
}

// Every text the sources hand to qsTr() or tr(), and whether a call passes it
// a count.
QMap<QString, bool> translatables(const QString &folder, QStringList *problems) {
    QMap<QString, bool> found;
    for (const QFileInfo &info : QDir(folder).entryInfoList({"*.qml", "*.js", "*.cpp", "*.h"}, QDir::Files)) {
        QFile file(info.filePath());
        if (!file.open(QIODevice::ReadOnly))
            continue;
        const QString code = QString::fromUtf8(file.readAll());
        qsizetype i = 0;
        auto literal = [&](QString *text) {
            const QChar quote = code[i++];
            for (; i < code.size() && code[i] != quote; ++i) {
                if (code[i] == '\\' && i + 1 < code.size()) {
                    const QChar escaped = code[++i];
                    const int digits = escaped == 'u' ? 4 : escaped == 'x' ? 2 : 0;
                    bool hex = false;
                    const ushort unit = code.mid(i + 1, digits).toUShort(&hex, 16);
                    if (digits && hex) {
                        *text += QChar(unit);
                        i += digits;
                    } else {
                        *text += escaped == 'n' ? QChar('\n') : escaped == 't' ? QChar('\t') : escaped;
                    }
                } else {
                    *text += code[i];
                }
            }
            ++i;
        };
        auto skipSpace = [&] {
            while (i < code.size() && code[i].isSpace())
                ++i;
        };
        while (i < code.size()) {
            const QChar c = code[i];
            if (code.mid(i, 2) == "//") {
                i = code.indexOf('\n', i);
                if (i < 0)
                    break;
            } else if (code.mid(i, 2) == "/*") {
                i = code.indexOf("*/", i + 2);
                if (i < 0)
                    break;
                i += 2;
            } else if (c == '"' || c == '\'') {
                QString skipped;
                literal(&skipped);
            } else if (c.isLetter() || c == '_') {
                const qsizetype start = i;
                while (i < code.size() && (code[i].isLetterOrNumber() || code[i] == '_'))
                    ++i;
                const QString word = code.mid(start, i - start);
                skipSpace();
                if ((word != "qsTr" && word != "tr") || i >= code.size() || code[i] != '(')
                    continue;
                ++i;
                skipSpace();
                if (i >= code.size() || (code[i] != '"' && code[i] != '\'')) {
                    *problems << info.fileName() + ": not a literal: " + code.mid(start, 40);
                    continue;
                }
                QString text;
                do {
                    literal(&text);
                    skipSpace();
                } while (i < code.size() && code[i] == '"');
                int depth = 0, commas = 0;
                while (i < code.size()) {
                    const QChar d = code[i];
                    if (d == '"' || d == '\'') {
                        QString skipped;
                        literal(&skipped);
                        continue;
                    }
                    if (d == '(' || d == '[' || d == '{')
                        ++depth;
                    else if ((d == ')' || d == ']' || d == '}') && depth-- == 0)
                        break;
                    else if (d == ',' && depth == 0)
                        ++commas;
                    ++i;
                }
                found[text] = found.value(text) || commas >= 2;
            } else {
                ++i;
            }
        }
    }
    return found;
}

} // namespace

class ChitraTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void cliRecognizesHeadlessCommands() {
        char prog[] = "chitra";
        char probe[] = "probe";
        char help[] = "--help";
        char ver[] = "--version";
        char other[] = "open";

        char *guiArgs[] = {prog};
        QVERIFY(!cli::isCliInvocation(1, guiArgs));

        char *openArgs[] = {prog, other};
        QVERIFY(!cli::isCliInvocation(2, openArgs));

        char *probeArgs[] = {prog, probe};
        QVERIFY(cli::isCliInvocation(2, probeArgs));

        char *helpArgs[] = {prog, help};
        QVERIFY(cli::isCliInvocation(2, helpArgs));

        char *verArgs[] = {prog, ver};
        QVERIFY(cli::isCliInvocation(2, verArgs));
    }

    void cliFindsSyncExecutable() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("build"));
        QVERIFY(QDir(dir.path()).mkpath("sync/.venv/bin"));
        const QString fakeSync = dir.path() + "/sync/.venv/bin/chitra-sync";
        QVERIFY(write(fakeSync, "#!/bin/sh\nexit 0\n"));
        QVERIFY(QFile::setPermissions(fakeSync, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));

        qunsetenv("CHITRA_SYNC_BIN");
        QCOMPARE(cli::findSyncExecutable(dir.path() + "/build"), fakeSync);

        const QString overrideBin = dir.path() + "/custom-sync";
        QVERIFY(write(overrideBin, "#!/bin/sh\nexit 0\n"));
        QVERIFY(QFile::setPermissions(overrideBin, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner));
        qputenv("CHITRA_SYNC_BIN", overrideBin.toUtf8());
        QCOMPARE(cli::findSyncExecutable(dir.path() + "/build"), overrideBin);
        qunsetenv("CHITRA_SYNC_BIN");
    }

    void catalogDbWalAndQueries() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QString err;
        QVERIFY2(db.open(&err), qPrintable(err));

        chitra::SourceInfo src;
        src.sourceId = "local:test";
        src.kind = "local";
        src.label = "Photos";
        QVERIFY(db.upsertSource(src));

        QVector<chitra::LightAsset> items;
        for (int i = 0; i < 3; ++i) {
            chitra::LightAsset a;
            a.sourceId = "local:test";
            a.assetId = QString("a%1").arg(i);
            a.filename = QString("IMG_%1.JPG").arg(i);
            a.captureEpochMs = 1700000000000LL + i * 86400000LL;
            a.addedEpochMs = 1700000000000LL + i * 1000LL;
            a.localDay = 20261201 + i;
            a.localPath = QString("/tmp/IMG_%1.JPG").arg(i);
            a.flags = chitra::FlagLocal | (i == 1 ? chitra::FlagFavorite : chitra::FlagNone);
            items.push_back(a);
        }
        QVERIFY(db.syncLocalAssets("local:test", items));

        const auto loaded = db.loadLightAssets("local:test", false);
        QCOMPARE(loaded.size(), 3);
        // Ordered newest-first.
        QCOMPARE(loaded[0].assetId, QString("a2"));
        QCOMPARE(loaded[2].assetId, QString("a0"));

        const auto favs = db.loadLightAssets("local:test", true);
        QCOMPARE(favs.size(), 1);
        QCOMPARE(favs[0].assetId, QString("a1"));
        QCOMPARE(db.countNewSince("local:test", 1700000000500LL), 2);
    }

    void cacheManagerTwoTierLruPinsThumbnails() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        // Budget 250 bytes for Tier 2 (display + originals); Tier 1 thumbs must stay pinned.
        chitra::CacheManager cache(&db, dir.filePath("cache"), 250);

        const QString thumbPath = cache.storeBytes("k_thumb", chitra::CacheTier::Thumb, "jpg", QByteArray(500, 'T'));
        QVERIFY(!thumbPath.isEmpty());
        QVERIFY(QFileInfo::exists(thumbPath));

        const QString orig1 = cache.storeBytes("k_orig1", chitra::CacheTier::Original, "heic", QByteArray(150, 'A'));
        QTest::qWait(15);
        const QString orig2 = cache.storeBytes("k_orig2", chitra::CacheTier::Display, "jpg", QByteArray(150, 'B'));

        QVERIFY(!orig1.isEmpty());
        QVERIFY(!orig2.isEmpty());
        // orig1 was oldest in Tier 2 and exceeded 250 bytes -> evicted from disk & DB.
        QVERIFY(!QFileInfo::exists(orig1));
        QVERIFY(QFileInfo::exists(orig2));
        // Tier 1 thumbnail is untouched despite being 500 bytes (> Tier 2 budget).
        QVERIFY(QFileInfo::exists(thumbPath));
        QCOMPARE(cache.thumbnailsBytes(), 500);
        QCOMPARE(cache.originalsTierBytes(), 150);
    }

    void cacheManagerNeverEvictsJustInsertedLargeOriginal() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"), 200);

        // Older smaller entry should be evicted, while a just-stored 500-byte original
        // (> 200-byte budget) must never evict itself.
        const QString oldOrig = cache.storeBytes("k_old", chitra::CacheTier::Original, "jpg", QByteArray(100, 'O'));
        QVERIFY(QFileInfo::exists(oldOrig));
        QTest::qWait(15);

        const QString largeOrig = cache.storeBytes("k_large", chitra::CacheTier::Original, "heic", QByteArray(500, 'L'));
        QVERIFY(!largeOrig.isEmpty());
        QVERIFY(!QFileInfo::exists(oldOrig));
        QVERIFY(QFileInfo::exists(largeOrig));
        QCOMPARE(cache.lookupPath("k_large", chitra::CacheTier::Original, false), largeOrig);

        // Registering an existing 500-byte original with enforceBudget=true must also protect itself.
        QTest::qWait(15);
        const QString rel = chitra::CacheManager::shardedRelPath(chitra::CacheTier::Original, "k_reg_large", "heic");
        const QString abs = QDir(dir.filePath("cache")).filePath(rel);
        QVERIFY(QDir().mkpath(QFileInfo(abs).absolutePath()));
        QVERIFY(write(abs, QByteArray(500, 'R')));

        const QString regPath = cache.registerExistingFile("k_reg_large", chitra::CacheTier::Original, rel, true);
        QCOMPARE(regPath, abs);
        QVERIFY(!QFileInfo::exists(largeOrig));
        QVERIFY(QFileInfo::exists(abs));
        QCOMPARE(cache.originalsTierBytes(), 500);
    }

    void cacheManagerConvertsDisplayP3ToSrgb() {
        QTemporaryDir dir;
        const QString p3File = dir.filePath("p3.png");
        QVERIFY(writeTestImage(p3File, QColor(220, 40, 20), 64, 48, QColorSpace::DisplayP3));

        const QImage decoded = chitra::CacheManager::decodeImage(p3File, QSize(32, 32));
        QVERIFY(!decoded.isNull());
        QCOMPARE(decoded.colorSpace(), QColorSpace(QColorSpace::SRgb));
    }

    void photoRowModelScalesToFiftyThousandAssets() {
        QVector<chitra::LightAsset> items;
        items.reserve(50000);
        for (int i = 0; i < 50000; ++i) {
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = QString::number(i);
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

    void photoRowModelAppendsWithoutReset() {
        QVector<chitra::LightAsset> initial;
        for (int i = 0; i < 4; ++i) {
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = QString("new_%1").arg(i);
            a.localDay = 20261209;
            a.captureEpochMs = 1700001000000LL - i * 1000;
            initial.push_back(a);
        }

        chitra::PhotoRowModel model;
        model.setColumns(4);
        model.setAssets(initial);
        QCOMPARE(model.rowCount(), 2); // 1 header + 1 row of 4

        QSignalSpy resetSpy(&model, &QAbstractItemModel::modelReset);
        QSignalSpy insertSpy(&model, &QAbstractItemModel::rowsInserted);

        // Append an older day (as newest-first crawl does): must use rowsInserted, NEVER modelReset!
        QVector<chitra::LightAsset> expanded = initial;
        for (int i = 0; i < 3; ++i) {
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = QString("old_%1").arg(i);
            a.localDay = 20261208;
            a.captureEpochMs = 1700000000000LL - i * 1000;
            expanded.push_back(a);
        }
        model.setAssets(expanded);

        QCOMPARE(resetSpy.count(), 0);
        QCOMPARE(insertSpy.count(), 1);
        QCOMPARE(model.rowCount(), 4);
    }

    void photoRowModelPreservesColumnAcrossDateHeaders() {
        QVector<chitra::LightAsset> items;
        auto pushDay = [&](int localDay, int count) {
            for (int i = 0; i < count; ++i) {
                chitra::LightAsset a;
                a.sourceId = QStringLiteral("icloud");
                a.assetId = QStringLiteral("%1_%2").arg(localDay).arg(i);
                a.localDay = localDay;
                a.captureEpochMs = static_cast<qint64>(localDay) * 10000LL - i;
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

    void backendRemapsSelectionAndViewerByKeyOnReload() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("photos"));
        QVERIFY(writeTestImage(dir.filePath("photos/older.png"), Qt::blue, 32, 24));

        FakeFilePicker picker;
        chitra::Backend::Options opts;
        opts.dataDir = dir.filePath("data");
        opts.cacheDir = dir.filePath("cache");
        opts.sessionDir = dir.filePath("sess");
        opts.autoStartICloud = false;
        opts.localFolders = true;

        chitra::Backend backend(opts, &picker);
        backend.addLocalFolderPath(dir.filePath("photos"));
        QTRY_COMPARE(backend.totalCount(), 1);

        backend.toggleSelected(0);
        backend.openViewer(0);
        QCOMPARE(backend.viewerAsset().value("filename").toString(), QString("older.png"));

        // Add a brand-new photo at the top (newer mtime) -> older.png shifts from index 0 to index 1.
        QTest::qWait(1100);
        QVERIFY(writeTestImage(dir.filePath("photos/newest.png"), Qt::green, 32, 24));
        backend.refreshNow();
        QTRY_COMPARE(backend.totalCount(), 2);

        // Viewer and selection must still point to older.png (now index 1), NOT newest.png!
        QCOMPARE(backend.viewerIndex(), 1);
        QCOMPARE(backend.viewerAsset().value("filename").toString(), QString("older.png"));
        QVERIFY(backend.isSelected(1));
        QVERIFY(!backend.isSelected(0));
    }

    void backendBatchExportHandlesDuplicateFilenamesAndRemoveLeavesNoOrphans() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("photos/sub1"));
        QVERIFY(QDir(dir.path()).mkpath("photos/sub2"));
        QVERIFY(QDir(dir.path()).mkpath("exports"));
        QVERIFY(writeTestImage(dir.filePath("photos/sub1/IMG_0001.png"), Qt::red, 32, 24));
        QVERIFY(writeTestImage(dir.filePath("photos/sub2/IMG_0001.png"), Qt::blue, 32, 24));

        FakeFilePicker picker;
        chitra::Backend::Options opts;
        opts.dataDir = dir.filePath("data");
        opts.cacheDir = dir.filePath("cache");
        opts.sessionDir = dir.filePath("sess");
        opts.autoStartICloud = false;
        opts.localFolders = true;

        chitra::Backend backend(opts, &picker);
        const QString sid = backend.addLocalFolderPath(dir.filePath("photos"));
        QTRY_COMPARE(backend.totalCount(), 2);

        backend.toggleSelected(0);
        backend.toggleSelected(1);
        picker.nextDirectory = dir.filePath("exports");
        backend.exportCurrentOrSelected();

        QTRY_VERIFY(QFileInfo::exists(dir.filePath("exports/IMG_0001.png"))
                    && QFileInfo::exists(dir.filePath("exports/IMG_0001_1.png")));
        QTRY_COMPARE(QDir(dir.filePath("exports")).entryList(QDir::Files).size(), 2);
        const QStringList exported = QDir(dir.filePath("exports")).entryList(QDir::Files);
        QVERIFY(exported.contains("IMG_0001.png"));
        QVERIFY(exported.contains("IMG_0001_1.png"));

        // Removing local folder must cleanly remove all its assets with zero orphans.
        backend.removeLocalFolder(sid);
        QCOMPARE(backend.totalCount(), 0);
    }

    void backendSanitizesPathTraversalExportFilenames() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        QVERIFY(QDir(dir.path()).mkpath("cache"));
        const QString destDir = dir.filePath("exports/nested/dest");
        QVERIFY(QDir().mkpath(destDir));

        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::SourceInfo src;
            src.sourceId = QStringLiteral("icloud");
            src.kind = QStringLiteral("icloud");
            src.label = QStringLiteral("iCloud Photos");
            QVERIFY(db.upsertSource(src));

            chitra::CacheManager cache(&db, dir.filePath("cache"));
            QVERIFY(!cache.storeBytes("chk_evil", chitra::CacheTier::Original, "jpg", QByteArray("evil-bytes")).isEmpty());
            QVERIFY(!cache.storeBytes("chk_dotdot", chitra::CacheTier::Original, "jpg", QByteArray("dotdot-bytes")).isEmpty());

            chitra::LightAsset a1;
            a1.sourceId = QStringLiteral("icloud");
            a1.assetId = QStringLiteral("asset-evil");
            a1.filename = QStringLiteral("../../evil.jpg");
            a1.originalChecksum = QStringLiteral("chk_evil");
            a1.captureEpochMs = 1700000002000LL;
            a1.localDay = 20261209;

            chitra::LightAsset a2;
            a2.sourceId = QStringLiteral("icloud");
            a2.assetId = QStringLiteral("asset-dotdot");
            a2.filename = QStringLiteral("..");
            a2.originalChecksum = QStringLiteral("chk_dotdot");
            a2.captureEpochMs = 1700000001000LL;
            a2.localDay = 20261209;

            QVERIFY(db.syncLocalAssets(QStringLiteral("icloud"), {a1, a2}));
        }

        FakeFilePicker picker;
        chitra::Backend::Options opts;
        opts.dataDir = dir.filePath("data");
        opts.cacheDir = dir.filePath("cache");
        opts.sessionDir = dir.filePath("sess");
        opts.autoStartICloud = false;

        chitra::Backend backend(opts, &picker);
        QCOMPARE(backend.totalCount(), 2);

        backend.toggleSelected(0);
        backend.toggleSelected(1);
        picker.nextDirectory = destDir;
        backend.exportCurrentOrSelected();

        QTRY_VERIFY(QFileInfo::exists(QDir(destDir).filePath("evil.jpg"))
                    && QFileInfo::exists(QDir(destDir).filePath("asset-dotdot.jpg")));
        QTRY_COMPARE(QDir(destDir).entryList(QDir::Files).size(), 2);
        QVERIFY(!QFileInfo::exists(dir.filePath("exports/evil.jpg")));
        QVERIFY(!QFileInfo::exists(dir.filePath("exports/nested/evil.jpg")));
    }

    void backendLocalFolderScanAndAtomicExport() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("photos"));
        QVERIFY(QDir(dir.path()).mkpath("exports"));
        QVERIFY(writeTestImage(dir.filePath("photos/one.png"), Qt::red, 64, 48));
        QVERIFY(writeTestImage(dir.filePath("photos/two.jpg"), Qt::blue, 64, 48));
        QVERIFY(write(dir.filePath("photos/clip.mov"), "fake-video-bytes"));

        FakeFilePicker picker;
        chitra::Backend::Options opts;
        opts.dataDir = dir.filePath("data");
        opts.cacheDir = dir.filePath("cache");
        opts.sessionDir = dir.filePath("sess");
        opts.autoStartICloud = false;
        opts.localFolders = true;

        chitra::Backend backend(opts, &picker);
        const QString sid = backend.addLocalFolderPath(dir.filePath("photos"));
        QVERIFY(!sid.isEmpty());
        QTRY_COMPARE(backend.totalCount(), 3);

        // Single-file export via portal picker -> atomic QSaveFile copy.
        picker.nextSavePath = dir.filePath("exports/exported_one.bin");
        backend.setFocusedIndex(0);
        backend.exportCurrentOrSelected();
        QCOMPARE(picker.saveRequests, 1);
        QTRY_VERIFY(QFileInfo::exists(picker.nextSavePath));

        // Multi-select batch export into directory.
        backend.clearNotice();
        backend.toggleSelected(0);
        backend.toggleSelected(1);
        QCOMPARE(backend.selectedCount(), 2);
        picker.nextDirectory = dir.filePath("exports/batch");
        QVERIFY(QDir().mkpath(picker.nextDirectory));
        backend.exportCurrentOrSelected();
        QCOMPARE(picker.directoryRequests, 1);
        QTRY_VERIFY(!backend.noticeMessage().isEmpty());
        QTRY_COMPARE(QDir(picker.nextDirectory).entryList(QDir::Files).size(), 2);

        // Drag URLs return valid file:// URLs for local items.
        const QVariantList urls = backend.dragUrlsForIndex(0);
        QCOMPARE(urls.size(), 2);
        QVERIFY(urls.first().toUrl().isLocalFile());
    }

    void localFoldersFlagReadsSettingsThenEnvironment() {
        QTemporaryDir dir;
        const QByteArray savedEnv = qgetenv("CHITRA_EXPERIMENTAL_LOCAL_FOLDERS");
        qunsetenv("CHITRA_EXPERIMENTAL_LOCAL_FOLDERS");

        // Off by default, with or without a settings.ini.
        QVERIFY(!chitra::Backend::readLocalFoldersFlag(dir.path()));
        {
            QSettings settings(dir.filePath("settings.ini"), QSettings::IniFormat);
            settings.setValue("originalsBudgetGb", 8);
        }
        QVERIFY(!chitra::Backend::readLocalFoldersFlag(dir.path()));

        // [experimental] local_folders=true in settings.ini turns it on.
        QVERIFY(write(dir.filePath("settings.ini"), "[General]\noriginalsBudgetGb=8\n\n[experimental]\nlocal_folders=true\n"));
        QVERIFY(chitra::Backend::readLocalFoldersFlag(dir.path()));

        // The environment wins over settings.ini, both ways.
        qputenv("CHITRA_EXPERIMENTAL_LOCAL_FOLDERS", "0");
        QVERIFY(!chitra::Backend::readLocalFoldersFlag(dir.path()));
        QVERIFY(QFile::remove(dir.filePath("settings.ini")));
        for (const char *on : {"1", "true", "YES", "on"}) {
            qputenv("CHITRA_EXPERIMENTAL_LOCAL_FOLDERS", on);
            QVERIFY2(chitra::Backend::readLocalFoldersFlag(dir.path()), on);
        }
        qputenv("CHITRA_EXPERIMENTAL_LOCAL_FOLDERS", "off");
        QVERIFY(!chitra::Backend::readLocalFoldersFlag(dir.path()));

        if (savedEnv.isNull())
            qunsetenv("CHITRA_EXPERIMENTAL_LOCAL_FOLDERS");
        else
            qputenv("CHITRA_EXPERIMENTAL_LOCAL_FOLDERS", savedEnv);
    }

    void localFoldersFlagOffHidesLocalSourcesWithoutDeletingThem() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("photos"));
        QVERIFY(QDir(dir.path()).mkpath("data"));
        QVERIFY(writeTestImage(dir.filePath("photos/one.png"), Qt::red, 32, 24));
        QVERIFY(writeTestImage(dir.filePath("photos/two.png"), Qt::blue, 32, 24));

        // One iCloud photo, already in the catalog.
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::SourceInfo src;
            src.sourceId = "icloud";
            src.kind = "icloud";
            src.label = "iCloud Photos";
            QVERIFY(db.upsertSource(src));
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = "cloud-1";
            a.filename = "IMG_0001.HEIC";
            a.captureEpochMs = 1700000000000LL;
            a.localDay = 20231114;
            QVERIFY(db.syncLocalAssets("icloud", {a}));
        }

        // Flag on: a local folder is added and scanned next to it, as before F0.7.
        QString sid;
        {
            FakeFilePicker picker;
            chitra::Backend backend(backendOptions(dir, true), &picker);
            QVERIFY(backend.localFoldersEnabled());
            sid = backend.addLocalFolderPath(dir.filePath("photos"));
            QVERIFY(!sid.isEmpty());
            QTRY_COMPARE(backend.totalCount(), 3);
            QVERIFY(hasLocalSource(backend.sources()));
        }

        // Give the local photos cached thumbnails, so there are files to lose.
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::CacheManager cache(&db, dir.filePath("cache"));
            const auto locals = db.loadLightAssets(sid);
            QCOMPARE(locals.size(), 2);
            for (const auto &a : locals)
                QVERIFY(!cache.storeBytes(a.compositeKey(), chitra::CacheTier::Thumb, "jpg", "thumb-bytes").isEmpty());
        }
        const QStringList cachedFiles = filesUnder(dir.filePath("cache"));
        const QStringList photoFiles = filesUnder(dir.filePath("photos"));
        QVERIFY(cachedFiles.size() >= 2);

        // Flag off: the local source and its photos are gone from every view and count...
        {
            FakeFilePicker picker;
            picker.nextDirectory = dir.filePath("photos");
            chitra::Backend backend(backendOptions(dir, false), &picker);
            QVERIFY(!backend.localFoldersEnabled());
            QCOMPARE(backend.totalCount(), 1);
            QCOMPARE(backend.allCount(), 1);
            QCOMPARE(backend.newSinceLastOpenCount(), 0);
            QCOMPARE(backend.rowModel()->assets().size(), 1);
            QCOMPARE(backend.rowModel()->assets().first().sourceId, QString("icloud"));
            QVERIFY(!hasLocalSource(backend.sources()));
            QCOMPARE(backend.sources().size(), 1);

            // ...and none of the local-folder paths do anything, removing one included.
            backend.setSourceFilter(sid);
            QCOMPARE(backend.activeSourceId(), QString());
            backend.addLocalFolder();
            QCOMPARE(picker.directoryRequests, 0);
            QVERIFY(backend.addLocalFolderPath(dir.filePath("photos")).isEmpty());
            backend.removeLocalFolder(sid);
            backend.refreshNow();
            backend.setView("favorites");
            backend.setView("all");
            QTest::qWait(400);
            QCOMPARE(backend.totalCount(), 1);
        }

        // Nothing was deleted: the catalog rows, cached files and photos are all still there.
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            bool sourceKept = false;
            for (const auto &source : db.listSources())
                sourceKept = sourceKept || (source.sourceId == sid && source.kind == "local" && source.itemCount == 2);
            QVERIFY(sourceKept);
            QCOMPARE(db.countAssets(sid), 2);
            QCOMPARE(db.countAssets(), 3);
            QCOMPARE(db.countAssets(QString(), false, false), 1);
        }
        QCOMPARE(filesUnder(dir.filePath("cache")), cachedFiles);
        QCOMPARE(filesUnder(dir.filePath("photos")), photoFiles);

        // Flag on again: the local source and its photos come back as they were.
        {
            FakeFilePicker picker;
            chitra::Backend backend(backendOptions(dir, true), &picker);
            QTRY_COMPARE(backend.totalCount(), 3);
            QCOMPARE(backend.allCount(), 3);
            QVERIFY(hasLocalSource(backend.sources()));
            backend.setSourceFilter(sid);
            QCOMPARE(backend.activeSourceId(), sid);
            QTRY_COMPARE(backend.totalCount(), 2);
        }
    }

    void themeFallsBack() {
        QTemporaryDir dir;
        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#FFD60A"));
        QCOMPARE(theme.accentForeground(), QColor("black"));
        QVERIFY(!theme.light());
        QCOMPARE(theme.radius(), 0);
    }

    void themeReadsThePalette() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(write(dir.path() + "/theme/colors.toml", "mode = \"light\"\n"
                                                         "theme_type = \"dark\"\n"
                                                         "accent = \"#112233\"\n"
                                                         "bg = #fafafa # paper\n"
                                                         "foreground = '#202020'\n"
                                                         "color1 = \"#aa0000\"\n"));

        Theme theme(dir.path());
        QCOMPARE(theme.accent(), QColor("#112233"));
        QCOMPARE(theme.accentForeground(), QColor("white"));
        QCOMPARE(theme.background(), QColor("#fafafa"));
        QCOMPARE(theme.foreground(), QColor("#202020"));
        QCOMPARE(theme.colors().value("red").value<QColor>(), QColor("#aa0000"));
        QVERIFY(theme.light());
    }

    void themeAsksHyprlandAgainOnlyWhenItReloads() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));

        Theme theme(dir.path(), nullptr, command, events.fullServerName());
        QTRY_VERIFY(events.hasPendingConnections());
        QLocalSocket *hyprland = events.nextPendingConnection();
        QTRY_COMPARE(lines(hypr.filePath("calls")), 2);
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":10}"));
        QTest::qWait(300);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("activewindow>>kitty,~\nconfigrel");
        hyprland->flush();
        QTest::qWait(100);
        QCOMPARE(lines(hypr.filePath("calls")), 2);
        hyprland->write("oaded>>\n");
        QTRY_COMPARE(theme.radius(), 10);
        QCOMPARE(lines(hypr.filePath("calls")), 3);
    }

    void themeReachesHyprlandOnceItListens() {
        QTemporaryDir dir, hypr;
        const QString command = fakeHyprctl(hypr.path());
        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":4}"));
        Theme theme(dir.path(), nullptr, command, hypr.filePath("events.sock"));
        QTRY_COMPARE(theme.radius(), 4);

        QVERIFY(write(hypr.filePath("response.json"), "{\"int\":8}"));
        QLocalServer events;
        QVERIFY(events.listen(hypr.filePath("events.sock")));
        QTRY_VERIFY_WITH_TIMEOUT(events.hasPendingConnections(), 5000);
        QTRY_COMPARE(theme.radius(), 8);
    }

    void translatorFallsBackToEnglish() {
        QTemporaryDir dir;
        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("en"));
        QVERIFY(translator.translate("Main", "Save").isNull());
    }

    void translatorFollowsTheLanguageFile() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "pt-BR\n"));
        QVERIFY(write(dir.path() + "/pt.json", R"({"Save": "Guardar", "Open": "Abrir"})"));
        QVERIFY(write(dir.path() + "/pt-BR.json", R"({"Save": "Salvar"})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.language(), QString("pt-BR"));
        QCOMPARE(translator.translate("Main", "Save"), QString("Salvar"));
        QCOMPARE(translator.translate("Main", "Open"), QString("Abrir"));
        QVERIFY(translator.translate("Main", "Quit").isNull());
    }

    void translatorSeesAFirstPick() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/da.json", R"({"Save": "Gem"})"));
        Translator translator(dir.path() + "/omarchy/language", dir.path());
        QVERIFY(QDir(dir.path()).mkpath("omarchy"));
        QVERIFY(write(dir.path() + "/omarchy/language", "da\n"));
        QTRY_COMPARE(translator.translate("Main", "Save"), QString("Gem"));
    }

    void translatorPicksPluralForms() {
        QTemporaryDir dir;
        QVERIFY(write(dir.path() + "/language", "ru\n"));
        QVERIFY(write(dir.path() + "/en.json", R"({"%n clips": {"one": "%n clip", "other": "%n clips"},
                                                   "%n files": {"one": "%n file", "other": "%n files"}})"));
        QVERIFY(write(dir.path() + "/ru.json", R"({"%n clips": {"one": "%n клип", "few": "%n клипа", "many": "%n клипов", "other": "%n клипа"}})"));

        Translator translator(dir.path() + "/language", dir.path());
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 21), QString("%n клип"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 22), QString("%n клипа"));
        QCOMPARE(translator.translate("Main", "%n clips", nullptr, 25), QString("%n клипов"));
        QCOMPARE(translator.translate("Main", "%n files", nullptr, 21), QString("%n files"));
    }

    void englishCatalogListsEveryString() {
        const QString sources = QFileInfo(QFINDTESTDATA("../src/Main.qml")).absolutePath();
        QStringList problems;
        const QMap<QString, bool> used = translatables(sources, &problems);
        const QJsonObject english = readCatalog(sources + "/i18n/en.json");
        for (auto it = used.begin(); it != used.end(); ++it) {
            const QJsonValue value = english.value(it.key());
            if (value.isUndefined())
                problems << "missing from en.json: " + it.key();
            else if (it.value() && (value.toObject().keys() != QStringList{"one", "other"}
                                    || value.toObject().value("other").toString() != it.key()))
                problems << "counted, so needs its one and other forms: " + it.key();
            else if (!it.value() && value.toString() != it.key())
                problems << "should be itself: " + it.key();
        }
        for (const QString &key : english.keys())
            if (!used.contains(key))
                problems << "in en.json but no source translates it: " + key;
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void catalogsMatchTheEnglishOne() {
        const QString folder = QFileInfo(QFINDTESTDATA("../src/i18n/en.json")).absolutePath();
        const QJsonObject english = readCatalog(folder + "/en.json");
        QStringList problems;
        for (const QFileInfo &file : QDir(folder).entryInfoList({"*.json"}, QDir::Files)) {
            const QString code = file.completeBaseName();
            const QJsonObject catalog = readCatalog(file.filePath());
            if (catalog.isEmpty())
                problems << code + ": not a JSON object, or empty";
            QSet<QString> categories{"other", Translator::pluralCategory(code, 1000000)};
            for (long long n = 0; n <= 1000; ++n)
                categories << Translator::pluralCategory(code, n);
            for (auto it = catalog.begin(); it != catalog.end(); ++it) {
                const QString where = code + ": " + it.key() + ": ";
                const QJsonValue source = english.value(it.key());
                if (source.isUndefined()) {
                    problems << where + "not in en.json";
                } else if (source.isString()) {
                    if (!it.value().isString() || it.value().toString().isEmpty())
                        problems << where + "needs a translation";
                    else if (placeholders(it.value().toString()) != placeholders(it.key()))
                        problems << where + "has other placeholders than the English";
                } else {
                    const QJsonObject forms = it.value().toObject();
                    const QStringList wanted = placeholders(source.toObject().value("other").toString());
                    for (const QString &category : categories)
                        if (forms.value(category).toString().isEmpty())
                            problems << where + "needs its " + category + " form";
                    for (auto form = forms.begin(); form != forms.end(); ++form) {
                        const QStringList has = placeholders(form.value().toString());
                        QStringList needed = wanted;
                        if (form.key() != "other")
                            needed.removeIf([&](const QString &p) { return p.endsWith('n') && !has.contains(p); });
                        if (has != needed)
                            problems << where + form.key() + " has other placeholders than the English";
                    }
                }
            }
        }
        QVERIFY2(problems.isEmpty(), qPrintable(problems.join('\n')));
    }

    void windowLoadsAndAnswersTheKeyboard() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("photos"));
        QVERIFY(writeTestImage(dir.filePath("photos/alpha.png"), Qt::darkGreen, 96, 72));
        QVERIFY(writeTestImage(dir.filePath("photos/beta.png"), Qt::darkBlue, 96, 72));

        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());

        FakeFilePicker picker;
        chitra::Backend::Options opts;
        opts.dataDir = dir.filePath("data");
        opts.cacheDir = dir.filePath("cache");
        opts.sessionDir = dir.filePath("sess");
        opts.autoStartICloud = false;
        opts.localFolders = true;
        chitra::Backend backend(opts, &picker);
        backend.addLocalFolderPath(dir.filePath("photos"));
        QTRY_COMPARE(backend.totalCount(), 2);

        QQmlApplicationEngine engine;
        engine.addImageProvider(QStringLiteral("chitra"), backend.createImageProvider());
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        auto *countLbl = item(window->contentItem(), "photoCountLabel");
        QVERIFY(countLbl);
        QCOMPARE(countLbl->property("text").toString(), QString("2 photos"));

        // Enter opens full-window viewer; Right steps; Escape closes viewer.
        QTest::keyClick(window, Qt::Key_Return);
        QVERIFY(backend.viewerOpen());
        QCOMPARE(backend.viewerIndex(), 0);

        QTest::keyClick(window, Qt::Key_Right);
        QCOMPARE(backend.viewerIndex(), 1);

        QTest::keyClick(window, Qt::Key_Escape);
        QVERIFY(!backend.viewerOpen());

        // X toggles selection, Escape clears it.
        QTest::keyClick(window, 'X');
        QCOMPARE(backend.selectedCount(), 1);
        QTest::keyClick(window, Qt::Key_Escape);
        QCOMPARE(backend.selectedCount(), 0);

        // S toggles the sidebar.
        auto *sidebar = item(window->contentItem(), "sidebar");
        QVERIFY(sidebar);
        QVERIFY(sidebar->isVisible());
        QTest::keyClick(window, 'S');
        QVERIFY(!sidebar->isVisible());
        QTest::keyClick(window, 'S');
        QVERIFY(sidebar->isVisible());

        // With experimental.local_folders on, the local-folder entry points are all there.
        auto *addFolder = item(window->contentItem(), "addFolderButton");
        QVERIFY(addFolder);
        QVERIFY(addFolder->isVisible());
        QTest::keyClick(window, 'O');
        QCOMPARE(picker.directoryRequests, 1);

        // ? opens shortcut help overlay, Escape closes it.
        auto *help = window->findChild<QObject *>("help");
        QVERIFY(help);
        QTest::keyClick(window, '?');
        QTRY_VERIFY(help->property("opened").toBool());
        auto *shortcutRows = item(qvariant_cast<QQuickItem *>(help->property("contentItem")), "shortcutRows");
        QVERIFY(shortcutRows);
        QCOMPARE(shortcutRows->property("count").toInt(), 16);
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }
    void windowHidesLocalFolderEntryPointsWhenOff() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("photos"));
        QVERIFY(writeTestImage(dir.filePath("photos/alpha.png"), Qt::darkGreen, 96, 72));

        // A catalog that only holds a local folder, from before local folders were parked.
        {
            FakeFilePicker picker;
            chitra::Backend backend(backendOptions(dir, true), &picker);
            QVERIFY(!backend.addLocalFolderPath(dir.filePath("photos")).isEmpty());
            QTRY_COMPARE(backend.totalCount(), 1);
        }

        Translator translator(dir.path() + "/language");
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        FakeFilePicker picker;
        chitra::Backend backend(backendOptions(dir, false), &picker);
        QCOMPARE(backend.totalCount(), 0);

        QQmlApplicationEngine engine;
        engine.addImageProvider(QStringLiteral("chitra"), backend.createImageProvider());
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));

        // Sidebar: only iCloud under Sources, and no Add Local Folder button.
        auto *addFolder = item(window->contentItem(), "addFolderButton");
        QVERIFY(addFolder);
        QVERIFY(!addFolder->isVisible());
        auto *sourcesList = item(window->contentItem(), "sourcesList");
        QVERIFY(sourcesList);
        QCOMPARE(sourcesList->property("count").toInt(), 1);

        // Empty state: an iCloud-only hint and no local-folder button.
        auto *emptyState = item(window->contentItem(), "emptyState");
        QVERIFY(emptyState);
        QVERIFY(emptyState->isVisible());
        auto *emptyHint = item(window->contentItem(), "emptyHint");
        QVERIFY(emptyHint);
        QCOMPARE(emptyHint->property("text").toString(), QString("Sign in to iCloud Photos to start browsing."));
        auto *emptyAddFolder = item(window->contentItem(), "emptyAddFolderButton");
        QVERIFY(emptyAddFolder);
        QVERIFY(!emptyAddFolder->isVisible());

        // O does nothing.
        QTest::keyClick(window, 'O');
        QCOMPARE(picker.directoryRequests, 0);

        // The shortcuts overlay leaves O out.
        auto *help = window->findChild<QObject *>("help");
        QVERIFY(help);
        QTest::keyClick(window, '?');
        QTRY_VERIFY(help->property("opened").toBool());
        auto *shortcutRows = item(qvariant_cast<QQuickItem *>(help->property("contentItem")), "shortcutRows");
        QVERIFY(shortcutRows);
        QCOMPARE(shortcutRows->property("count").toInt(), 15);
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
        QCoreApplication::removeTranslator(&translator);
    }

    // `chitra /path/to/folder`, run as the real binary offscreen: with the flag off it says
    // why on stderr, opens the iCloud library as a normal launch and adds no source; with
    // CHITRA_EXPERIMENTAL_LOCAL_FOLDERS=1 it opens the folder as before.
    void cliFolderArgumentFollowsTheFlag() {
        const QString binary = QCoreApplication::applicationDirPath() + "/chitra";
        if (!QFileInfo(binary).isExecutable())
            QSKIP("the chitra binary is not built next to chitra_tests");

        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("photos"));
        QVERIFY(QDir(dir.path()).mkpath("home"));
        QVERIFY(writeTestImage(dir.filePath("photos/alpha.png"), Qt::darkGreen, 96, 72));

        auto launch = [&](bool flagOn, QString *errOut) {
            QProcessEnvironment env = QProcessEnvironment::systemEnvironment();
            env.insert("HOME", dir.filePath("home"));
            env.insert("XDG_DATA_HOME", dir.filePath("xdg-data"));
            env.insert("XDG_CACHE_HOME", dir.filePath("xdg-cache"));
            env.insert("XDG_CONFIG_HOME", dir.filePath("xdg-config"));
            env.insert("CHITRA_OFFLINE", "1");
            env.insert("QT_QPA_PLATFORM", "offscreen");
            env.insert("QT_QUICK_BACKEND", "software");
            env.insert("OMARCHY_LOOK_SCREENSHOT", dir.filePath("shot.png"));
            env.insert("OMARCHY_LOOK_DELAY_MS", "300");
            env.remove("CHITRA_EXPERIMENTAL_LOCAL_FOLDERS");
            if (flagOn)
                env.insert("CHITRA_EXPERIMENTAL_LOCAL_FOLDERS", "1");
            QFile::remove(dir.filePath("shot.png"));
            QProcess proc;
            proc.setProcessEnvironment(env);
            proc.start(binary, {dir.filePath("photos")});
            if (!proc.waitForFinished(30000)) {
                proc.kill();
                return -1;
            }
            *errOut = QString::fromUtf8(proc.readAllStandardError());
            return proc.exitStatus() == QProcess::NormalExit ? proc.exitCode() : -1;
        };
        auto localSources = [&] {
            chitra::CatalogDb db(dir.filePath("xdg-data/chitra/catalog.db"));
            int n = 0;
            if (db.open())
                for (const auto &source : db.listSources())
                    n += source.kind == "local" ? 1 : 0;
            return n;
        };

        QString err;
        QCOMPARE(launch(false, &err), 0);
        QVERIFY2(err.contains("local folders are an experimental feature"), qPrintable(err));
        QVERIFY2(err.contains("CHITRA_EXPERIMENTAL_LOCAL_FOLDERS=1"), qPrintable(err));
        QVERIFY(QFileInfo(dir.filePath("shot.png")).size() > 0);
        QCOMPARE(localSources(), 0);

        QCOMPARE(launch(true, &err), 0);
        QVERIFY2(!err.contains("local folders are an experimental feature"), qPrintable(err));
        QVERIFY(QFileInfo(dir.filePath("shot.png")).size() > 0);
        QCOMPARE(localSources(), 1);

        // Off again: the folder the flag-on run added is kept, not removed.
        QCOMPARE(launch(false, &err), 0);
        QCOMPARE(localSources(), 1);
    }

    void guiWatchdogDetectsStallAndCapturesBacktrace() {
        if (!chitra::GuiWatchdog::isCompiledIn()) {
            // Release build: watchdog compiles to a zero-overhead no-op.
            QVERIFY(!chitra::GuiWatchdog::install(16));
            QVERIFY(!chitra::GuiWatchdog::isActive());
            QCOMPARE(chitra::GuiWatchdog::stallCount(), 0);
            return;
        }

        // Debug build: watchdog catches >16 ms blocks with a symbolized backtrace
        // and stays silent while the event loop is idle.
        QVERIFY(chitra::GuiWatchdog::install(16));
        const auto cleanup = qScopeGuard([] { chitra::GuiWatchdog::uninstall(); });
        QVERIFY(chitra::GuiWatchdog::isActive());
        QCOMPARE(chitra::GuiWatchdog::thresholdMs(), 16);
        chitra::GuiWatchdog::setStage(QStringLiteral("unit-test"));
        chitra::GuiWatchdog::resetStalls();

        // Idle nested event loop waiting in poll() must NOT trigger false stalls.
        QTest::qWait(70);
        QCOMPARE(chitra::GuiWatchdog::stallCount(), 0);

        // Deliberately block the GUI thread for 55 ms inside a named non-inlined function.
        QTimer::singleShot(5, this, [] { chitraTestBlockingGuiOperation(55); });
        QTRY_VERIFY_WITH_TIMEOUT(chitra::GuiWatchdog::stallCount() >= 1, 2000);
        QTest::qWait(30); // let the blocking slot return and update final elapsedMs

        const auto stalls = chitra::GuiWatchdog::stalls();
        QVERIFY(!stalls.isEmpty());
        QCOMPARE(stalls.first().stage, QStringLiteral("unit-test"));
        QVERIFY2(stalls.first().elapsedMs >= 16.0,
                 qPrintable(QStringLiteral("Unexpected elapsedMs: %1").arg(stalls.first().elapsedMs)));
        QVERIFY2(!stalls.first().backtrace.isEmpty(), "Expected non-empty backtrace for GUI stall");
        const QString joinedBt = stalls.first().backtrace.join(QLatin1Char('\n'));
        QVERIFY2(joinedBt.contains(QLatin1String("chitraTestBlockingGuiOperation")),
                 qPrintable(QStringLiteral("Backtrace missing blocking function:\n%1").arg(joinedBt)));

        chitra::GuiWatchdog::resetStalls();
        QCOMPARE(chitra::GuiWatchdog::stallCount(), 0);
        chitra::GuiWatchdog::uninstall();
        QVERIFY(!chitra::GuiWatchdog::isActive());
    }

    void cacheManagerVideoTierSharesOriginalsLruBudget() {
        QTemporaryDir dir;
        chitra::CatalogDb db(dir.filePath("catalog.db"));
        QVERIFY(db.open());
        chitra::CacheManager cache(&db, dir.filePath("cache"), 350);

        const QString thumb = cache.storeBytes("k_thumb", chitra::CacheTier::Thumb, "jpg", QByteArray(500, 'T'));
        QVERIFY(QFileInfo::exists(thumb));
        const QString vid1 = cache.storeBytes("icloud|v1", chitra::CacheTier::Video, "mp4", QByteArray(200, 'V'));
        QVERIFY(vid1.contains("/videos/"));
        QVERIFY(QFileInfo::exists(vid1));
        QCOMPARE(cache.originalsTierBytes(), 200);

        QTest::qWait(5);
        const QString vid2 = cache.storeBytes("icloud|v2", chitra::CacheTier::Video, "mov", QByteArray(200, 'M'));
        QVERIFY(QFileInfo::exists(vid2));
        // vid1 should be evicted to keep Tier 2 (Display + Original + Video) <= 350, while Thumb stays pinned.
        QVERIFY(!QFileInfo::exists(vid1));
        QVERIFY(QFileInfo::exists(thumb));
        QCOMPARE(cache.originalsTierBytes(), 200);

        // clearOriginalsTier removes Video tier entries too, while keeping Thumb pinned.
        QCOMPARE(cache.clearOriginalsTier(), 1);
        QVERIFY(!QFileInfo::exists(vid2));
        QVERIFY(QFileInfo::exists(thumb));
        QCOMPARE(cache.originalsTierBytes(), 0);
    }

    void backendVideoAndLivePhotoViewerLifecycle() {
        QTemporaryDir dir;
        QVERIFY(QDir(dir.path()).mkpath("data"));
        QVERIFY(QDir(dir.path()).mkpath("cache"));
        QVERIFY(QDir(dir.path()).mkpath("local"));

        // Local video + local Live Photo (still + companion .mov).
        const QString localVidPath = dir.filePath("local/clip.mp4");
        const QString localLiveImg = dir.filePath("local/IMG_1001.png");
        const QString localLiveMov = dir.filePath("local/IMG_1001.mov");
        QVERIFY(write(localVidPath, "fake-local-mp4"));
        QVERIFY(writeTestImage(localLiveImg, Qt::darkCyan, 64, 48));
        QVERIFY(write(localLiveMov, "fake-local-live-mov"));

        // Seed iCloud video + iCloud Live Photo + local video + local Live Photo.
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::SourceInfo icloud{"icloud", "icloud", "iCloud Photos", "{}", 0, 0};
            chitra::SourceInfo local{"local:vid", "local", "Local", R"({"rootPath":"/nonexistent"})", 0, 0};
            QVERIFY(db.upsertSource(icloud));
            QVERIFY(db.upsertSource(local));

            chitra::LightAsset cloudVid;
            cloudVid.sourceId = "icloud";
            cloudVid.assetId = "vid-cloud";
            cloudVid.filename = "CLOUD.MOV";
            cloudVid.captureEpochMs = 1760000004000LL;
            cloudVid.localDay = 20251009;
            cloudVid.originalChecksum = "orig_vid_cs";
            cloudVid.flags = chitra::FlagVideo;

            chitra::LightAsset cloudLive;
            cloudLive.sourceId = "icloud";
            cloudLive.assetId = "live-cloud";
            cloudLive.filename = "LIVE.HEIC";
            cloudLive.captureEpochMs = 1760000003000LL;
            cloudLive.localDay = 20251009;
            cloudLive.flags = chitra::FlagLivePhoto;

            chitra::LightAsset localVid;
            localVid.sourceId = "local:vid";
            localVid.assetId = "vid-local";
            localVid.filename = "clip.mp4";
            localVid.localPath = localVidPath;
            localVid.captureEpochMs = 1760000002000LL;
            localVid.localDay = 20251009;
            localVid.flags = chitra::FlagLocal | chitra::FlagVideo;

            chitra::LightAsset localLive;
            localLive.sourceId = "local:vid";
            localLive.assetId = "live-local";
            localLive.filename = "IMG_1001.png";
            localLive.localPath = localLiveImg;
            localLive.captureEpochMs = 1760000001000LL;
            localLive.localDay = 20251009;
            localLive.flags = chitra::FlagLocal | chitra::FlagLivePhoto;

            QVERIFY(db.syncLocalAssets("icloud", {cloudVid, cloudLive}));
            QVERIFY(db.syncLocalAssets("local:vid", {localVid, localLive}));

            // Mark is_live_photo = 1 in SQLite (syncLocalAssets defaults is_live_photo to 0).
            sqlite3 *raw = nullptr;
            QCOMPARE(sqlite3_open(dir.filePath("data/catalog.db").toUtf8().constData(), &raw), SQLITE_OK);
            QCOMPARE(sqlite3_exec(raw, "UPDATE assets SET is_live_photo = 1 WHERE asset_id IN ('live-cloud', 'live-local');",
                                  nullptr, nullptr, nullptr), SQLITE_OK);
            sqlite3_close(raw);
        }

        // Fake sidecar: fails first video fetch for vid-cloud, succeeds on retry; succeeds for live-cloud;
        // logs every command so we can verify cancel_fetches(tier="video") too.
        const QString cmdLogPath = dir.filePath("sidecar_cmds.jsonl");
        const QString fakeSync = dir.filePath("fake-sync");
        const QByteArray script = QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, os, sys\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache_dir = Path(args[args.index('--cache-dir') + 1])\n"
            "log_path = Path(") + QByteArray("\"" + cmdLogPath.toUtf8() + "\"") + QByteArray(")\n"
            "vid_attempts = 0\n"
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    with open(log_path, 'a') as f:\n"
            "        f.write(json.dumps(msg) + '\\n')\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'test@example.com', 'hint': ''})\n"
            "    elif cmd == 'fetch_assets':\n"
            "        tier = msg.get('tier')\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            if tier == 'video' and aid == 'vid-cloud':\n"
            "                vid_attempts += 1\n"
            "                if vid_attempts == 1:\n"
            "                    emit({'event': 'asset_failed', 'asset_id': aid, 'tier': 'video', 'reason': 'Transient CDN error'})\n"
            "                else:\n"
            "                    emit({'event': 'asset_progress', 'asset_id': aid, 'tier': 'video', 'received': 5242880, 'total': 10485760})\n"
            "                    rel = 'videos/aa/bb/vid-cloud.mp4'\n"
            "                    p = cache_dir / rel\n"
            "                    p.parent.mkdir(parents=True, exist_ok=True)\n"
            "                    p.write_bytes(b'fake-mp4-data')\n"
            "                    emit({'event': 'asset_ready', 'asset_id': aid, 'tier': 'video', 'cache_key': 'icloud|vid-cloud', 'rel_path': rel})\n"
            "            elif tier == 'video' and aid == 'live-cloud':\n"
            "                rel = 'videos/cc/dd/live-cloud.mov'\n"
            "                p = cache_dir / rel\n"
            "                p.parent.mkdir(parents=True, exist_ok=True)\n"
            "                p.write_bytes(b'fake-live-mov')\n"
            "                emit({'event': 'asset_ready', 'asset_id': aid, 'tier': 'video', 'cache_key': 'icloud|live-cloud', 'rel_path': rel})\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n");
        QVERIFY(write(fakeSync, script));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        chitra::Backend::Options opts = backendOptions(dir, true);
        opts.autoStartICloud = true;
        opts.syncExecutable = fakeSync;
        FakeFilePicker picker;
        chitra::Backend backend(opts, &picker);
        QCOMPARE(backend.totalCount(), 4);
        QTRY_COMPARE(backend.authState(), QString("authenticated"));

        // Prioritize grid viewport thumbs first, then open viewer -> stale viewport thumbs are cancelled.
        backend.prioritizeViewport(0, backend.rowModel()->rowCount() - 1);

        // 1. Open iCloud video (index 0): fails first attempt -> viewerMediaError set; retry -> succeeds!
        backend.openViewer(0);
        QTRY_COMPARE(backend.viewerMediaError(), QString("Transient CDN error"));
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(backend.viewerMediaUrl().isEmpty());

        QTRY_VERIFY(QFileInfo::exists(cmdLogPath));
        {
            QFile logFile(cmdLogPath);
            QVERIFY(logFile.open(QIODevice::ReadOnly));
            const QByteArray logged = logFile.readAll();
            QVERIFY2(logged.contains("\"cmd\": \"cancel_fetches\"") && logged.contains("\"tier\": \"thumb\""),
                     logged.constData());
        }

        backend.retryViewerMedia();
        QTRY_VERIFY(!backend.viewerMediaUrl().isEmpty());
        QVERIFY(backend.viewerMediaError().isEmpty());
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(backend.viewerMediaUrl().endsWith("vid-cloud.mp4"));

        // 2. Step to iCloud Live Photo (index 1): stays paused until user triggers Live playback.
        backend.stepViewer(1);
        QVERIFY(!backend.viewerLivePlaying());
        QTRY_VERIFY(backend.viewerMediaUrl().endsWith("live-cloud.mov"));
        QVERIFY(!backend.viewerLivePlaying());
        backend.startLivePhotoPlayback();
        QVERIFY(backend.viewerLivePlaying());
        backend.stopLivePhotoPlayback();
        QVERIFY(!backend.viewerLivePlaying());

        // 3. Step to local video (index 2): resolves local file immediately.
        backend.stepViewer(1);
        QCOMPARE(backend.viewerMediaUrl(), QUrl::fromLocalFile(localVidPath).toString());
        QVERIFY(backend.viewerMediaError().isEmpty());

        // 4. Step to local Live Photo (index 3): resolves sibling .mov and plays on toggle.
        backend.stepViewer(1);
        QCOMPARE(backend.viewerMediaUrl(), QUrl::fromLocalFile(localLiveMov).toString());
        QVERIFY(!backend.viewerLivePlaying());
        backend.toggleLivePhotoPlayback();
        QVERIFY(backend.viewerLivePlaying());
        backend.toggleLivePhotoPlayback();
        QVERIFY(!backend.viewerLivePlaying());

        // 5. Close viewer clears media state completely.
        backend.closeViewer();
        QVERIFY(backend.viewerMediaUrl().isEmpty());
        QVERIFY(!backend.viewerLivePlaying());
        QVERIFY(!backend.viewerMediaLoading());
        QVERIFY(backend.viewerMediaError().isEmpty());
    }
};

int main(int argc, char *argv[]) {
    chitra::GuiApplication app(argc, argv);
    app.setAttribute(Qt::AA_Use96Dpi, true);
    ChitraTests tc;
    QTEST_SET_MAIN_SOURCE_PATH
    return QTest::qExec(&tc, argc, argv);
}
#include "chitra_tests.moc"
