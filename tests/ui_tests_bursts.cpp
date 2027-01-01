// Click-through UI tests: burst stacks (#29). Run with `chitra_ui_tests BurstUiTests [testFunction...]`.
#include "ui_test_support.h"

#include "burstcontroller.h"
#include "searchcontroller.h"
#include "infopanel.h"

namespace {

// One day, newest first: before, the burst b (frames b-0 to b-<n-1>, oldest first, top photo b-2), after, the burst c of
// three Live Photos (top photo c-1), last. Each picture has a color of its own.
constexpr int kTop = 2;

QColor colorOf(const QString &id) {
    if (id.startsWith("b-"))
        return QColor::fromHsv(id.mid(2).toInt() * 47 % 360, 255, id.mid(2).toInt() > 7 ? 150 : 230);
    if (id.startsWith("c-"))
        return QColor::fromHsv(0, 0, 60 + id.mid(2).toInt() * 50);
    return id == "before" ? QColor("#604020") : id == "after" ? QColor("#206040") : QColor("#402060");
}

struct Seed {
    int frames = 6;
    QStringList noThumb = {};   // without any picture on disk
    QStringList noDisplay = {}; // with its thumbnail alone
    QByteArray sql = {};

    bool operator()(const QString &dataDir, const QString &rootDir) const {
        chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
        if (!addICloudSource(db))
            return false;
        QStringList ids{"before"};
        for (int i = frames - 1; i >= 0; --i)
            ids << QStringLiteral("b-%1").arg(i);
        ids << "after" << "c-2" << "c-1" << "c-0" << "last";
        QVector<chitra::LightAsset> assets;
        QHash<QString, QString> files;
        for (const QString &id : std::as_const(ids)) {
            chitra::LightAsset a = photo(id, QDate(2026, 12, 10), int(assets.size()));
            a.width = 160;
            a.height = 120;
            a.thumbChecksum = "t-" + id;
            assets << a;
            const QString path = QDir(rootDir).filePath(id + ".png");
            if (!saveSolidPng(path, colorOf(id), 160, 120))
                return false;
            if (!noThumb.contains(id) && !noDisplay.contains(id))
                files.insert(id, path);
        }
        if (!fixtures::seedAssets(db, "icloud", assets, files))
            return false;
        for (const QString &id : noDisplay) {
            if (cacheThumb(dataDir, rootDir, id, QDir(rootDir).filePath(id + ".png")).isEmpty())
                return false;
        }
        return execCatalog(dataDir,
            "UPDATE assets SET burst_id = substr(asset_id, 1, 1), media_kinds = 64, is_hidden = 2 WHERE asset_id LIKE '_-%';"
            "UPDATE assets SET is_live_photo = 1, media_kinds = 66 WHERE asset_id LIKE 'c-%';"
            "UPDATE assets SET burst_top = 1, is_hidden = 0 WHERE asset_id IN ('b-2', 'c-1');" + sql);
    }
};

// Signed in. Logs its commands. Writes favorites and deletions into the catalog and folds the bursts again, as db.py does;
// a sync runs next.sql, if there is one. `control` takes `ready ID TIER` and `fail ID TIER`.
QString burstSidecar(const QString &folder) {
    return fakeSidecar(folder, R"PY(
import sqlite3
db = args[args.index('--db') + 1]
def change(sql, rows=((),)):
    with sqlite3.connect(db, timeout=10) as con:
        for row in rows:
            con.execute(sql, row) if row else con.executescript(sql)
        for burst in 'bc':
            if not con.execute("SELECT 1 FROM assets WHERE burst_id=? AND burst_top=1 AND is_deleted=0", (burst,)).fetchone():
                con.execute("UPDATE assets SET burst_top = asset_id IS (SELECT min(asset_id) FROM assets WHERE burst_id=?1 AND is_deleted=0)"
                            " WHERE burst_id=?1", (burst,))
        con.execute("UPDATE assets SET is_hidden = CASE WHEN burst_top OR is_favorite OR asset_id IN"
                    " (SELECT asset_id FROM asset_details WHERE burst_flags & 8) THEN 0 ELSE 2 END WHERE burst_id != '' AND is_hidden != 1")
def write(event, sql):
    def run(msg):
        change(sql, [(int(msg.get('favorite', 0)), i) for i in msg['asset_ids']])
        emit(event, **{k: msg[k] for k in ('id', 'source_id', 'favorite') if k in msg}, ok=True, done=msg['asset_ids'], failed=[])
    return run
def sync(msg):
    if (here / 'next.sql').exists():
        change((here / 'next.sql').read_text())
        (here / 'next.sql').unlink()
    emit('catalog_batch')
    emit('sync_progress', phase='idle', synced=1, total=1)
def act(cmd, asset, tier):
    if cmd == 'fail':
        emit('asset_failed', source_id='icloud', asset_id=asset, tier=tier, reason='no')
        return
    data = (here / (asset + '.png')).read_bytes()
    path = cache / tier / (asset + '.png')
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_bytes(data)
    key = 't-' + asset if tier == 'thumb' else 'icloud|' + asset
    with sqlite3.connect(db, timeout=10) as con:
        con.execute("INSERT OR REPLACE INTO cache_entries (cache_key, tier, rel_path, size_bytes) VALUES (?,?,?,?)",
                    (key, tier, tier + '/' + asset + '.png', len(data)))
    emit('asset_ready', source_id='icloud', asset_id=asset, tier=tier, cache_key=key, rel_path=tier + '/' + asset + '.png')
def resume(msg):
    auth()
    emit('capabilities', canFavorite=True, canDelete=True, canAlbums=True)
    (here / 'control').touch()
    follow(act)
serve(log='recording-sync.jsonl', auth_resume=resume, sync_start=sync,
      set_favorite=write('favorite_result', "UPDATE assets SET is_favorite=?1 WHERE asset_id=?2"),
      delete_asset=write('delete_result', "UPDATE assets SET is_deleted=1, in_recently_deleted=1+0*?1 WHERE asset_id=?2"))
)PY", "burst-sync");
}

} // namespace

class BurstUiTests : public UiTestBase {
    Q_OBJECT

    static QString key(const QString &id) { return "icloud|" + id; }

    static bool open(UiHarness &ui, const Seed &seed = {}, const QString &language = "en", const QSize &size = {1120, 740}) {
        if (!ui.init("bursts", language, false, seed, burstSidecar(ui.dir.path()), true))
            return false;
        ui.window->resize(size);
        ui.backend->setGridGranularity("days");
        return QTest::qWaitFor([&] {
            return ui.root->width() == size.width() && ui.backend->canDelete() && ui.backend->totalCount() == 5
                && !ui.backend->syncBusy() && ui.visibleTile(key("b-2"));
        }) && atRest(ui);
    }

    static bool atRest(UiHarness &ui) {
        auto *area = named(ui.root, "gridArea");
        return QTest::qWaitFor([&] { return !area->property("zoomBusy").toBool(); }) && QQuickTest::qWaitForPolish(ui.window);
    }

    static chitra::BurstController *burst(UiHarness &ui) { return ui.backend->burst(); }

    // Which of the pictures is at a place of the window, by its color; the color itself if none of them is.
    static QString pictureAt(UiHarness &ui, const QPointF &scene) {
        QPointer<QQuickItem> wash = named(ui.root, "tileHoverWash");
        if (wash)
            wash->setVisible(false);
        ui.window->update();
        const QImage frame = grabScene(ui.window);
        if (wash)
            wash->setVisible(true);
        const QColor pixel = frame.pixelColor((scene * frame.devicePixelRatio()).toPoint());
        QStringList ids{"before", "after", "last", "c-0", "c-1", "c-2"};
        for (int i = 0; i < 12; ++i)
            ids << QStringLiteral("b-%1").arg(i);
        for (const QString &id : std::as_const(ids)) {
            if (sameColor(pixel, colorOf(id), 6))
                return id;
        }
        return pixel.name();
    }
    static QString pictureOf(UiHarness &ui, const QString &id) {
        QQuickItem *tile = ui.visibleTile(key(id));
        return tile ? pictureAt(ui, tile->mapToScene(QPointF(tile->width() / 2, tile->height() / 2))) : QString("no tile");
    }
    static QString pictureInViewer(UiHarness &ui) { return pictureAt(ui, sceneRect(named(ui.root, "viewerCanvas")).center()); }
    static QString shownInViewer(UiHarness &ui) { return ui.backend->viewerAsset().value("assetId").toString(); }

    static QString textOn(UiHarness &ui, const QString &id, const char *name) {
        QQuickItem *tile = ui.visibleTile(key(id));
        QQuickItem *label = tile ? named(tile, name) : nullptr;
        return label ? label->property("text").toString() : QString("no tile");
    }
    static QString badgeOf(UiHarness &ui, const QString &id) { return textOn(ui, id, "tileKindBadge"); }
    static QString glyphOf(UiHarness &ui, const QString &id) { return textOn(ui, id, "tileMediaGlyph"); }

    // Over the part of the tile that stands for a frame, as it is laid out from left to right.
    static void pointAt(UiHarness &ui, const QString &id, int part, int parts) {
        QQuickItem *tile = ui.visibleTile(key(id));
        QVERIFY(tile);
        QTest::mouseMove(ui.window, tile->mapToScene(QPointF(tile->width() * (part + 0.5) / parts, tile->height() / 2)).toPoint());
    }
    static void pointAway(UiHarness &ui) {
        QQuickItem *bar = named(ui.root, "gridBar");
        QTest::mouseMove(ui.window, bar->mapToScene(QPointF(bar->width() / 2, 4)).toPoint());
    }

    static QStringList stripIds(UiHarness &ui) {
        QStringList ids;
        const QAbstractItemModel *frames = burst(ui)->frames();
        for (int i = 0; i < frames->rowCount(); ++i)
            ids << frames->data(frames->index(i, 0), chitra::BurstFrames::KeyRole).toString().section('|', 1);
        return ids;
    }

    static void sync(UiHarness &ui, const QByteArray &sql) {
        QVERIFY(writeFile(ui.dir.filePath("next.sql"), sql));
        ui.backend->refreshNow();
        QTRY_VERIFY(!QFile::exists(ui.dir.filePath("next.sql")));
    }
    static void control(UiHarness &ui, const QByteArray &line) {
        QFile file(ui.dir.filePath("control"));
        QVERIFY(file.open(QIODevice::Append) && file.write(line + '\n') > 0);
    }

    static QList<QJsonObject> commands(UiHarness &ui, const QString &name) {
        QList<QJsonObject> out = loggedCommands(ui.dir.filePath("recording-sync.jsonl"));
        out.removeIf([&](const QJsonObject &cmd) { return cmd.value("cmd").toString() != name; });
        return out;
    }
    static QStringList idsIn(const QJsonObject &cmd) {
        QStringList ids;
        for (const QJsonValue &id : cmd.value("asset_ids").toArray())
            ids << id.toString();
        ids.sort();
        return ids;
    }
    // The photos asked for in a tier so far, in the order of the requests.
    static QStringList fetched(UiHarness &ui, const QString &tier) {
        QStringList ids;
        for (const QJsonObject &cmd : commands(ui, "fetch_assets")) {
            if (cmd.value("tier").toString() == tier)
                ids << idsIn(cmd);
        }
        return ids;
    }
    // Everything sent before this is in the log once this returns.
    static void catchUp(UiHarness &ui) {
        const auto before = commands(ui, "sync_start").size();
        ui.backend->refreshNow();
        QTRY_VERIFY(commands(ui, "sync_start").size() > before);
        QTRY_VERIFY(!ui.backend->syncBusy());
    }

    static QObject *deleteDialog(UiHarness &ui) { return ui.window->findChild<QObject *>("deleteDialog"); }
    static bool visibleNamed(UiHarness &ui, const char *name) {
        QQuickItem *item = named(ui.root, name);
        return item && item->isVisible();
    }

private slots:
    void tileTellsItIsABurst() {
        UiHarness ui;
        QVERIFY(open(ui));
        QCOMPARE(badgeOf(ui, "b-2"), QString("6"));
        QCOMPARE(glyphOf(ui, "b-2"), QString(QChar(0xe007)));
        QCOMPARE(badgeOf(ui, "c-1"), QString("3")); // not LIVE
        QCOMPARE(glyphOf(ui, "c-1"), QString(QChar(0xe007)));
        QVERIFY(!named(ui.visibleTile(key("after")), "tileMediaOverlay")->isVisible());
        QTRY_COMPARE(pictureOf(ui, "b-2"), QString("b-2"));
        QAccessible::setActive(true);
        const auto inactive = qScopeGuard([] { QAccessible::setActive(false); });
        QTRY_VERIFY(QQmlProperty::read(ui.visibleTile(key("b-2")), "Accessible.name", qmlContext(ui.visibleTile(key("b-2"))))
                        .toString().startsWith("Burst of 6 photos"));

        // No room for a number on the smallest tiles.
        ui.backend->setGridGranularity("all");
        auto *area = named(ui.root, "gridArea");
        for (int i = 0; i < 12 && area->property("chromeTier").toInt() > 0; ++i) {
            pressKey(ui.window, Qt::Key_Minus);
            QVERIFY(atRest(ui));
        }
        QCOMPARE(area->property("chromeTier").toInt(), 0);
        QTRY_VERIFY(ui.visibleTile(key("b-2")));
        QCOMPARE(badgeOf(ui, "b-2"), QString());
        QCOMPARE(glyphOf(ui, "b-2"), QString(QChar(0xe007)));
    }

    void pointerFlipsThroughTheFrames_data() {
        QTest::addColumn<QString>("language");
        QTest::newRow("en") << "en";
        QTest::newRow("ar") << "ar"; // the first frame is on the right
    }
    void pointerFlipsThroughTheFrames() {
        QFETCH(QString, language);
        UiHarness ui;
        QVERIFY(open(ui, {}, language));
        QTRY_COMPARE(pictureOf(ui, "b-2"), QString("b-2"));
        for (const int part : {0, 1, 2, 5, 3}) {
            pointAt(ui, "b-2", part, 6);
            const int frame = language == "ar" ? 5 - part : part;
            QTRY_COMPARE(pictureOf(ui, "b-2"), QStringLiteral("b-%1").arg(frame));
            const QLocale locale;
            QCOMPARE(badgeOf(ui, "b-2"), QStringLiteral("%1/%2").arg(locale.toString(frame + 1), locale.toString(6)));
            // The segment for it is the lit one.
            QQuickItem *ticks = named(ui.visibleTile(key("b-2")), "burstPeekTicks");
            QVERIFY(ticks && ticks->isVisible());
            const QRectF bar = sceneRect(ticks);
            const QImage scene = grabScene(ui.window);
            QList<int> lit;
            for (int i = 0; i < 6; ++i) {
                const QPointF at(bar.left() + bar.width() * (i + 0.5) / 6, bar.center().y());
                if (sameColor(scene.pixelColor((at * scene.devicePixelRatio()).toPoint()), Qt::white, 4))
                    lit << i;
            }
            if (language == "ar" ? part > 1 : part < 4) // the tick to select it covers the others
                QCOMPARE(lit, QList<int>{part});
        }
        // Off the tile, its top photo is back with the same event.
        pointAt(ui, "after", 0, 2);
        QCOMPARE(pictureOf(ui, "b-2"), QString("b-2"));
        QCOMPARE(badgeOf(ui, "b-2"), QLocale().toString(6));
        // Straight on to another burst.
        pointAt(ui, "b-2", 0, 6);
        QTRY_VERIFY(pictureOf(ui, "b-2") != QString("b-2"));
        pointAt(ui, "c-1", language == "ar" ? 2 : 0, 3);
        QCOMPARE(pictureOf(ui, "b-2"), QString("b-2"));
        QTRY_COMPARE(pictureOf(ui, "c-1"), QString("c-0"));
        QVERIFY(ui.warnings.isEmpty());
    }

    // A long burst has one segment that moves along a bar.
    void longBurstHasOneMovingSegment() {
        UiHarness ui;
        QVERIFY(open(ui, {.frames = 20}));
        qreal last = -1;
        for (const int part : {0, 10, 19}) {
            pointAt(ui, "b-2", part, 20);
            QTRY_COMPARE(burst(ui)->peekIndex(), part);
            QQuickItem *segment = named(ui.root, "burstPeekSegment");
            QVERIFY(segment && segment->isVisible());
            QVERIFY(segment->x() > last);
            last = segment->x();
        }
        QQuickItem *ticks = named(ui.root, "burstPeekTicks");
        QCOMPARE(last + named(ui.root, "burstPeekSegment")->width(), ticks->width());
    }

    // What the overlay leaves visible: the focus ring and the badges.
    void badgesAndRingStayAboveTheFrame() {
        UiHarness ui;
        QVERIFY(open(ui, {.sql = "UPDATE assets SET is_favorite = 1 WHERE asset_id = 'b-2';"}));
        ui.backend->pickIndex(1);
        pressKey(ui.window, Qt::Key_Period);
        QTRY_COMPARE(pictureOf(ui, "b-2"), QString("b-3"));
        QQuickItem *tile = ui.visibleTile(key("b-2"));
        const auto colorAt = [&](const QPointF &at) {
            const QImage scene = grabScene(ui.window);
            return scene.pixelColor((at * scene.devicePixelRatio()).toPoint());
        };
        const QColor accent = ui.theme->property("accent").value<QColor>();
        QTRY_VERIFY(sameColor(colorAt(tile->mapToScene(QPointF(1, tile->height() / 2))), accent));
        const QRectF badge = sceneRect(named(tile, "tileMediaOverlay"));
        QVERIFY(!sameColor(colorAt(badge.topLeft() + QPointF(badge.width() / 2, 1.5)), colorOf("b-3"), 40));
        QQuickItem *heart = findItem(tile, [](QQuickItem *i) { return i->objectName().contains("Heart", Qt::CaseInsensitive)
                                                                   || i->objectName().contains("tileFavorite"); });
        QVERIFY(heart && heart->isVisible());
        const QRectF heartRect = sceneRect(heart);
        bool drawn = false;
        const QImage scene = cropScene(grabScene(ui.window), heartRect.toRect());
        for (int y = 0; y < scene.height(); ++y)
            for (int x = 0; x < scene.width(); ++x)
                drawn = drawn || !sameColor(scene.pixelColor(x, y), colorOf("b-3"), 40);
        QVERIFY(drawn);
    }

    void missingFramesAreAskedForOnlyAtRest() {
        UiHarness ui;
        QVERIFY(open(ui, {.frames = 10, .noThumb = {"b-3", "b-4", "b-5", "b-6", "b-7", "b-8", "b-9"}}));
        burst(ui)->setRestMs(60000);
        // Across it: nothing is downloaded, and the last picture that is here stays.
        for (int part = 0; part < 10; ++part) {
            pointAt(ui, "b-2", part, 10);
            QTRY_COMPARE(burst(ui)->peekIndex(), part);
            if (part == 1)
                QTRY_COMPARE(pictureOf(ui, "b-2"), QString("b-1"));
            else if (part > 2)
                QCOMPARE(pictureOf(ui, "b-2"), QString("b-2"));
        }
        pointAt(ui, "b-2", 1, 10);
        QTRY_COMPARE(pictureOf(ui, "b-2"), QString("b-1"));
        pointAt(ui, "b-2", 4, 10);
        QTRY_COMPARE(burst(ui)->peekIndex(), 4);
        QCOMPARE(pictureOf(ui, "b-2"), QString("b-1"));
        pointAway(ui);
        QCOMPARE(pictureOf(ui, "b-2"), QString("b-2"));
        catchUp(ui);
        QCOMPARE(fetched(ui, "thumb"), QStringList());

        burst(ui)->setRestMs(1);
        pointAt(ui, "b-2", 1, 10);
        QTRY_COMPARE(pictureOf(ui, "b-2"), QString("b-1"));
        pointAt(ui, "b-2", 6, 10);
        QTRY_COMPARE(fetched(ui, "thumb"), QStringList{"b-6"});
        QCOMPARE(pictureOf(ui, "b-2"), QString("b-1"));
        control(ui, "ready b-6 thumb");
        QTRY_COMPARE(pictureOf(ui, "b-2"), QString("b-6"));
        // One that is still on its way is given up with the tile.
        pointAt(ui, "b-2", 8, 10);
        QTRY_COMPARE(fetched(ui, "thumb"), (QStringList{"b-6", "b-8"}));
        pointAway(ui);
        QTRY_VERIFY(!commands(ui, "cancel_fetches").isEmpty());
        QCOMPARE(idsIn(commands(ui, "cancel_fetches").last()), QStringList{"b-8"});
        QCOMPARE(pictureOf(ui, "b-2"), QString("b-2"));
    }

    // Photos that move under a resting pointer, and a button held down, flip nothing.
    void onlyAMovingPointerFlips() {
        UiHarness ui;
        QVERIFY(open(ui));
        pointAt(ui, "b-2", 4, 6);
        QTRY_COMPARE(burst(ui)->peekIndex(), 4);
        // New photos came: the tile shows its top photo until the pointer moves again.
        sync(ui, "UPDATE assets SET is_deleted = 1 WHERE asset_id = 'last';");
        QTRY_COMPARE(ui.backend->totalCount(), 4);
        QCOMPARE(burst(ui)->peekKey(), QString());
        QCOMPARE(pictureOf(ui, "b-2"), QString("b-2"));
        pointAt(ui, "b-2", 1, 6);
        QTRY_COMPARE(pictureOf(ui, "b-2"), QString("b-1"));
        // Dragged out: the top photo goes.
        QQuickItem *tile = ui.visibleTile(key("b-2"));
        const QPoint at = tile->mapToScene(QPointF(tile->width() * 1.5 / 6, tile->height() / 2)).toPoint();
        QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, at);
        QTest::mouseMove(ui.window, at + QPoint(3, 0));
        QCOMPARE(burst(ui)->peekIndex(), 1);
        for (int i = 1; i <= 6; ++i)
            QTest::mouseMove(ui.window, at + QPoint(8 * i, 0));
        QTRY_VERIFY(named(ui.root, "gridArea") && burst(ui)->peekKey().isEmpty());
        QCOMPARE(pictureOf(ui, "b-2"), QString("b-2"));
        QTest::mouseMove(ui.window, at + QPoint(60, 20));
        QCOMPARE(burst(ui)->peekKey(), QString());
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, at + QPoint(60, 20));
    }

    // It moved while the grid had no use for it, as while it scrolls or zooms, and rests on the burst after that.
    void aPointerThatCameToRestBeforeFlipsNothing() {
        UiHarness ui;
        QVERIFY(open(ui));
        auto *area = named(ui.root, "gridArea");
        pointAt(ui, "before", 0, 1);
        area->setProperty("zoomTransactionActive", true);
        QVERIFY(!area->property("takesHover").toBool());
        pointAt(ui, "b-2", 4, 6);
        area->setProperty("zoomTransactionActive", false);
        QVERIFY(area->property("takesHover").toBool());
        QCOMPARE(burst(ui)->peekKey(), QString());
        pointAt(ui, "b-2", 1, 6);
        QTRY_COMPARE(burst(ui)->peekIndex(), 1);
    }

    void keysStepThroughTheFocusedBurst() {
        UiHarness ui;
        QVERIFY(open(ui));
        pointAway(ui);
        ui.backend->pickIndex(1);
        const auto step = [&](Qt::Key k, const char *id) {
            pressKey(ui.window, k);
            QTRY_COMPARE(pictureOf(ui, "b-2"), QString(id));
        };
        step(Qt::Key_Period, "b-3");
        step(Qt::Key_Period, "b-4");
        step(Qt::Key_Period, "b-5");
        step(Qt::Key_Period, "b-5");
        QCOMPARE(badgeOf(ui, "b-2"), QString("6/6"));
        for (const char *id : {"b-4", "b-3", "b-2", "b-1", "b-0", "b-0"})
            step(Qt::Key_Comma, id);
        pressKey(ui.window, Qt::Key_Right);
        QCOMPARE(pictureOf(ui, "b-2"), QString("b-2"));
        pressKey(ui.window, Qt::Key_Period); // a photo that is none
        QCOMPARE(burst(ui)->peekKey(), QString());
        pressKey(ui.window, Qt::Key_Left);
        step(Qt::Key_Comma, "b-1");
        // The pointer on another one takes over.
        pointAt(ui, "c-1", 2, 3);
        QCOMPARE(pictureOf(ui, "b-2"), QString("b-2"));
        QTRY_COMPARE(pictureOf(ui, "c-1"), QString("c-2"));
        // A step from the frame under the pointer, which still ends it by leaving.
        ui.backend->pickIndex(1);
        pointAt(ui, "b-2", 0, 6);
        QTRY_COMPARE(pictureOf(ui, "b-2"), QString("b-0"));
        step(Qt::Key_Period, "b-1");
        pointAt(ui, "after", 0, 2);
        QCOMPARE(pictureOf(ui, "b-2"), QString("b-2"));
    }

    void otherActionsTakeTheTopPhoto_data() {
        QTest::addColumn<QString>("action");
        for (const char *action : {"favorite", "copy", "export", "select", "menu", "delete", "album", "slideshow"})
            QTest::newRow(action) << action;
    }
    void otherActionsTakeTheTopPhoto() {
        QFETCH(QString, action);
        UiHarness ui;
        QVERIFY(open(ui));
        ui.backend->pickIndex(1);
        pressKey(ui.window, Qt::Key_Period);
        QTRY_COMPARE(pictureOf(ui, "b-2"), QString("b-3"));
        if (action == "favorite") {
            pressKey(ui.window, Qt::Key_F);
            QCOMPARE(burst(ui)->peekKey(), QString());
            QTRY_COMPARE(commands(ui, "set_favorite").size(), 1);
            QCOMPARE(idsIn(commands(ui, "set_favorite").first()), QStringList{"b-2"});
        } else if (action == "copy") {
            pressKey(ui.window, Qt::Key_C, Qt::ControlModifier);
            QCOMPARE(burst(ui)->peekKey(), QString());
            QTRY_VERIFY(!QGuiApplication::clipboard()->image().isNull());
            QVERIFY(sameColor(QGuiApplication::clipboard()->image().pixelColor(9, 9), colorOf("b-2")));
        } else if (action == "export") {
            const QString out = ui.dir.filePath("out.png");
            ui.picker.enqueueSaveFile(out);
            pressKey(ui.window, Qt::Key_S, Qt::ControlModifier | Qt::ShiftModifier);
            QCOMPARE(burst(ui)->peekKey(), QString());
            QTRY_VERIFY(sameColor(QImage(out).pixelColor(9, 9), colorOf("b-2")));
        } else if (action == "select") {
            pressKey(ui.window, Qt::Key_X);
            QCOMPARE(burst(ui)->peekKey(), QString());
            QCOMPARE(ui.backend->selectedCount(), 1);
        } else if (action == "menu") {
            pressKey(ui.window, Qt::Key_Menu);
            auto *menu = ui.window->findChild<QObject *>("contextMenu");
            QTRY_VERIFY(menu->property("opened").toBool());
            QCOMPARE(burst(ui)->peekKey(), QString());
            QCOMPARE(menu->property("targetCompositeKey").toString(), key("b-2"));
        } else if (action == "delete") {
            pressKey(ui.window, Qt::Key_Delete);
            QTRY_VERIFY(deleteDialog(ui)->property("opened").toBool());
            QCOMPARE(burst(ui)->peekKey(), QString());
        } else if (action == "album") {
            pressKey(ui.window, Qt::Key_A);
            QTRY_COMPARE(burst(ui)->peekKey(), QString());
        } else {
            pressKey(ui.window, Qt::Key_S, Qt::ShiftModifier);
            QTRY_VERIFY(ui.backend->slideshowRunning());
            QCOMPARE(burst(ui)->peekKey(), QString());
            QCOMPARE(shownInViewer(ui), QString("b-2"));
            QCOMPARE(burst(ui)->count(), 0);
            return;
        }
        QCOMPARE(badgeOf(ui, "b-2"), QString("6"));
    }

    // The frame that the tile shows is the one that opens, and the tile is back to its top photo afterwards.
    void theFrameOnShowOpens_data() {
        QTest::addColumn<QString>("how");
        for (const char *how : {"double-click", "return", "space"})
            QTest::newRow(how) << how;
    }
    void theFrameOnShowOpens() {
        QFETCH(QString, how);
        UiHarness ui;
        QVERIFY(open(ui));
        if (how == "double-click") {
            pointAt(ui, "b-2", 4, 6);
            QTRY_COMPARE(burst(ui)->peekIndex(), 4);
            QQuickItem *tile = ui.visibleTile(key("b-2"));
            const AtSpeed fast;
            QTest::mouseDClick(ui.window, Qt::LeftButton, Qt::NoModifier,
                               tile->mapToScene(QPointF(tile->width() * 4.5 / 6, tile->height() / 2)).toPoint());
        } else {
            ui.backend->pickIndex(1);
            pressKey(ui.window, Qt::Key_Period);
            QTRY_COMPARE(burst(ui)->peekIndex(), 3);
            pressKey(ui.window, Qt::Key_Period);
            QCOMPARE(burst(ui)->peekIndex(), 4);
            pressKey(ui.window, how == "space" ? Qt::Key_Space : Qt::Key_Return);
        }
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(shownInViewer(ui), QString("b-4"));
        QCOMPARE(ui.backend->viewerIndex(), 1); // the grid's photo stays the top one
        QCOMPARE(burst(ui)->current(), 4);
        QTRY_COMPARE(pictureInViewer(ui), QString("b-4"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QCOMPARE(pictureOf(ui, "b-2"), QString("b-2"));
        // Forward reopens it on the top photo.
        ui.backend->goForward();
        QTRY_VERIFY(ui.backend->viewerOpen());
        QTRY_COMPARE(shownInViewer(ui), QString("b-2"));
        QTRY_COMPARE(burst(ui)->current(), kTop);
    }

    void stripIsUnderThePhoto_data() {
        QTest::addColumn<QSize>("size");
        QTest::addColumn<QString>("language");
        QTest::newRow("small") << QSize(720, 480) << "en";
        QTest::newRow("large") << QSize(1280, 800) << "en";
        QTest::newRow("rtl") << QSize(1280, 800) << "ar";
    }
    void stripIsUnderThePhoto() {
        QFETCH(QSize, size);
        QFETCH(QString, language);
        UiHarness ui;
        QVERIFY(open(ui, {.frames = 10}, language, size));
        ui.backend->openViewer(1);
        // Its room is there before its frames are read.
        QCOMPARE(burst(ui)->current(), -1);
        QCOMPARE(burst(ui)->count(), 10);
        QVERIFY(visibleNamed(ui, "burstStrip"));
        settle(ui.window);
        auto *canvas = named(ui.root, "viewerCanvas");
        const QRectF room = sceneRect(canvas);
        QSignalSpy resized(canvas, &QQuickItem::heightChanged);
        QTRY_COMPARE(burst(ui)->current(), kTop);
        QTRY_COMPARE(pictureInViewer(ui), QString("b-2"));
        settle(ui.window);
        QCOMPARE(resized.size(), 0);

        const QRectF strip = sceneRect(named(ui.root, "burstStrip"));
        QCOMPARE(strip.top(), room.bottom());
        QCOMPARE(strip.bottom(), ui.root->height());
        QCOMPARE(strip.height(), 72.0);
        // The photo's own pixels end above it.
        QQuickItem *image = named(ui.root, "viewerImage");
        QVERIFY(image->mapRectToScene(QRectF(0, 0, image->width(), image->height())).bottom() <= strip.top());
        QCOMPARE(pictureAt(ui, QPointF(room.center().x(), room.bottom() - 40)), QString("b-2"));

        // The frames from the first to the last, centred if they fit, the top photo named, the one on show outlined.
        auto *list = named(ui.root, "burstStripList");
        const bool rtl = language == "ar";
        const bool fits = size.width() > 1000;
        QVERIFY(std::abs(sceneRect(list).center().x() - strip.center().x()) <= 1);
        if (fits) {
            for (int i = 0; i < 10; ++i) {
                const QRectF frame = sceneRect(named(list, QStringLiteral("burstFrame_%1").arg(i)));
                QTRY_COMPARE(pictureAt(ui, frame.center() + QPointF(0, -8)) == QStringLiteral("b-%1").arg(i), i == kTop); // others are dimmed
                const QRectF first = sceneRect(named(list, "burstFrame_0"));
                QVERIFY(i == 0 || (rtl ? frame.right() < first.left() : frame.left() > first.right()));
            }
        }
        QStringList tops, outlined;
        for (int i = 0; i < 10; ++i) {
            QQuickItem *frame = named(list, QStringLiteral("burstFrame_%1").arg(i));
            if (!frame)
                continue;
            if (named(frame, "burstTopLabel")->isVisible())
                tops << QString::number(i);
            if (named(frame, "burstFrameOutline")->isVisible())
                outlined << QString::number(i);
        }
        QCOMPARE(tops, QStringList{"2"});
        QCOMPARE(outlined, QStringList{"2"});
        const QRectF current = sceneRect(named(list, "burstFrame_2"));
        const QImage scene = grabScene(ui.window);
        QVERIFY(sameColor(scene.pixelColor(((current.topLeft() + QPointF(current.width() / 2, 1)) * scene.devicePixelRatio()).toPoint()),
                          ui.theme->property("accent").value<QColor>()));
        if (language == "en")
            QTRY_VERIFY(named(ui.root, "viewerSubtitle")->property("text").toString().endsWith("Frame 3 of 10"));
        QVERIFY(ui.snapshot(QStringLiteral("strip-%1-%2").arg(size.width()).arg(language)));
        QVERIFY(ui.warnings.isEmpty());
    }

    void viewerStepsFrames() {
        UiHarness ui;
        QVERIFY(open(ui, {.noDisplay = {"b-3", "b-4", "b-5", "before", "after"}}));
        ui.backend->openViewer(1);
        QTRY_COMPARE(burst(ui)->current(), kTop);
        QTRY_VERIFY(fetched(ui, "display").contains("after")); // the grid's neighbours are read ahead
        control(ui, "ready after display");
        pressKey(ui.window, Qt::Key_Period);
        QCOMPARE(shownInViewer(ui), QString("b-3"));
        QTRY_COMPARE(pictureInViewer(ui), QString("b-3"));
        QTRY_VERIFY(fetched(ui, "display").contains("b-3"));
        control(ui, "ready b-3 display");
        // Once it has settled, the next frame that way, and nothing else.
        QTRY_VERIFY(fetched(ui, "display").contains("b-4"));
        QTRY_VERIFY(!ui.backend->viewerReadAheadPending());
        catchUp(ui);
        QVERIFY(!fetched(ui, "display").contains("b-5"));
        for (int i = 0; i < 4; ++i)
            pressKey(ui.window, Qt::Key_Period);
        QCOMPARE(shownInViewer(ui), QString("b-5"));
        pressKey(ui.window, Qt::Key_Comma);
        QCOMPARE(shownInViewer(ui), QString("b-4"));
        QCOMPARE(ui.backend->viewerIndex(), 1);

        // A click on a frame.
        clickNamed(ui.window, named(ui.root, "burstStripList"), "burstFrame_0");
        QCOMPARE(shownInViewer(ui), QString("b-0"));
        QTRY_COMPARE(pictureInViewer(ui), QString("b-0"));
        QVERIFY(named(ui.root, "burstFrame_0")->property("current").toBool());

        // The zoom is the photo's, not kept for the next frame.
        auto *zoom = named(ui.root, "viewerZoom");
        pressKey(ui.window, Qt::Key_Plus);
        QTRY_VERIFY(zoom->property("userZoomed").toBool());
        pressKey(ui.window, Qt::Key_Period);
        QCOMPARE(shownInViewer(ui), QString("b-1"));
        QVERIFY(!zoom->property("userZoomed").toBool());

        // The arrows go through the grid's photos; back at the burst, the top photo is on show.
        pressKey(ui.window, Qt::Key_Right);
        QCOMPARE(shownInViewer(ui), QString("after"));
        QCOMPARE(burst(ui)->count(), 0);
        QVERIFY(!visibleNamed(ui, "burstStrip"));
        QTRY_COMPARE(pictureInViewer(ui), QString("after"));
        pressKey(ui.window, Qt::Key_Period);
        QCOMPARE(shownInViewer(ui), QString("after"));
        pressKey(ui.window, Qt::Key_Left);
        QCOMPARE(shownInViewer(ui), QString("b-2"));
        QTRY_COMPARE(burst(ui)->current(), kTop);
        QVERIFY(visibleNamed(ui, "burstStrip"));
        QCOMPARE(ui.backend->viewerIndex(), 1);
        QCOMPARE(ui.backend->focusedIndex(), 1);
    }

    // The strip takes its height from the photo, which is decoded as if it didn't: else each step to or from a burst
    // would decode it again, and the one read ahead would be of another size.
    void stripDoesNotChangeTheSizeThatPhotosAreDecodedAt() {
        UiHarness ui;
        QVERIFY(open(ui));
        ui.backend->openViewer(0);
        QTRY_COMPARE(pictureInViewer(ui), QString("before"));
        auto *image = named(ui.root, "viewerImage");
        const int height = named(ui.root, "viewerZoom")->height();
        // Not its signal: Qt sends that again, for the same size, when a picture is loaded.
        const QSize size = image->property("sourceSize").toSize();
        QVERIFY(size.width() > 1);
        for (const char *id : {"b-2", "after", "c-1", "last"}) {
            pressKey(ui.window, Qt::Key_Right);
            QTRY_COMPARE(pictureInViewer(ui), QString(id));
            QVERIFY(QQuickTest::qWaitForPolish(ui.window));
            QCOMPARE(named(ui.root, "viewerZoom")->height() < height, burst(ui)->count() > 0);
            QCOMPARE(image->property("sourceSize").toSize(), size);
        }
    }

    void wheelScrollsTheStrip() {
        UiHarness ui;
        QVERIFY(open(ui, {.frames = 20}, "en", {720, 480}));
        ui.backend->openViewer(1);
        QTRY_COMPARE(burst(ui)->current(), kTop);
        auto *list = named(ui.root, "burstStripList");
        QTRY_VERIFY(list->property("contentWidth").toReal() > list->width());
        settle(ui.window);
        const qreal from = list->property("contentX").toReal();
        const qreal scale = named(ui.root, "viewerZoom")->property("zoomScale").toReal();
        for (int i = 0; i < 3; ++i)
            wheel(ui.window, list, -120);
        QTRY_VERIFY(list->property("contentX").toReal() > from + 100);
        QCOMPARE(named(ui.root, "viewerZoom")->property("zoomScale").toReal(), scale);
        QCOMPARE(shownInViewer(ui), QString("b-2"));
        // A step brings the frame on show back into view, all of it.
        for (int i = 0; i < 17; ++i) {
            pressKey(ui.window, Qt::Key_Period);
            settle(ui.window);
            auto *frame = named(list, QStringLiteral("burstFrame_%1").arg(burst(ui)->current()));
            QVERIFY(frame);
            const QRectF shown = sceneRect(frame), view = sceneRect(list);
            QVERIFY(shown.left() >= view.left() - 1 && shown.right() <= view.right() + 1);
        }
        QCOMPARE(burst(ui)->current(), 19);
    }

    // What is done in the viewer is done to the frame on show.
    void viewerActsOnTheFrame() {
        UiHarness ui;
        QVERIFY(open(ui));
        ui.backend->openViewer(1);
        QTRY_COMPARE(burst(ui)->current(), kTop);
        pressKey(ui.window, Qt::Key_Period);
        pressKey(ui.window, Qt::Key_Period);
        QCOMPARE(shownInViewer(ui), QString("b-4"));

        QTRY_COMPARE(ui.backend->info()->details().value("key").toString(), key("b-4"));
        pressKey(ui.window, Qt::Key_C, Qt::ControlModifier);
        QTRY_VERIFY(!QGuiApplication::clipboard()->image().isNull()
                    && sameColor(QGuiApplication::clipboard()->image().pixelColor(9, 9), colorOf("b-4")));
        const QString out = ui.dir.filePath("out.png");
        ui.picker.enqueueSaveFile(out);
        pressKey(ui.window, Qt::Key_S, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_VERIFY(sameColor(QImage(out).pixelColor(9, 9), colorOf("b-4")));
        pressKey(ui.window, Qt::Key_Menu);
        auto *menu = ui.window->findChild<QObject *>("contextMenu");
        QTRY_VERIFY(menu->property("opened").toBool());
        QCOMPARE(menu->property("targetCompositeKey").toString(), key("b-4"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!menu->property("visible").toBool());
        QVERIFY(ui.backend->viewerOpen());

        // A favorite gets a tile of its own, and stays in the strip and on screen.
        pressKey(ui.window, Qt::Key_F);
        QTRY_COMPARE(commands(ui, "set_favorite").size(), 1);
        QCOMPARE(idsIn(commands(ui, "set_favorite").first()), QStringList{"b-4"});
        QTRY_COMPARE(ui.backend->totalCount(), 6);
        QTRY_VERIFY(ui.backend->favoriteTarget().value("enabled").toBool());
        QCOMPARE(shownInViewer(ui), QString("b-4"));
        QVERIFY(ui.backend->viewerAsset().value("isFavorite").toBool());
        QCOMPARE(stripIds(ui), (QStringList{"b-0", "b-1", "b-2", "b-3", "b-4", "b-5"}));
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->viewerIndex()), key("b-2"));
        // And back.
        pressKey(ui.window, Qt::Key_F);
        QTRY_COMPARE(commands(ui, "set_favorite").size(), 2);
        QCOMPARE(commands(ui, "set_favorite").last().value("favorite").toBool(), false);
        QCOMPARE(idsIn(commands(ui, "set_favorite").last()), QStringList{"b-4"});
        QTRY_COMPARE(ui.backend->totalCount(), 5);
        QTRY_VERIFY(!ui.backend->viewerAsset().value("isFavorite").toBool());
        QCOMPARE(shownInViewer(ui), QString("b-4"));
    }

    // A frame's download that fails, and arrives after all, is the viewer's.
    void frameDownloadsAreTheViewers() {
        UiHarness ui;
        QVERIFY(open(ui, {.noThumb = {"b-3"}}));
        ui.backend->openViewer(1);
        QTRY_COMPARE(burst(ui)->current(), kTop);
        pressKey(ui.window, Qt::Key_Period);
        QTRY_VERIFY(fetched(ui, "display").contains("b-3"));
        control(ui, "fail b-3 display");
        QTRY_VERIFY(!ui.backend->viewerImageError().isEmpty());
        // The top photo's own state is apart.
        pressKey(ui.window, Qt::Key_Comma);
        QCOMPARE(ui.backend->viewerImageError(), QString());
        QTRY_COMPARE(pictureInViewer(ui), QString("b-2"));
        const auto asked = fetched(ui, "display").count("b-3");
        pressKey(ui.window, Qt::Key_Period);
        QTRY_VERIFY(fetched(ui, "display").count("b-3") > asked);
        control(ui, "fail b-3 display");
        QTRY_VERIFY(!ui.backend->viewerImageError().isEmpty());
        control(ui, "ready b-3 display");
        QTRY_COMPARE(ui.backend->viewerImageError(), QString());
        pressKey(ui.window, Qt::Key_Comma);
        pressKey(ui.window, Qt::Key_Period);
        QTRY_COMPARE(pictureInViewer(ui), QString("b-3"));
        // The original, for a closer look.
        ui.backend->requestViewerOriginal();
        QTRY_VERIFY(fetched(ui, "original").contains("b-3"));
        QVERIFY(ui.backend->viewerOriginalLoading());
        control(ui, "ready b-3 original");
        QTRY_VERIFY(ui.backend->viewerOriginalReady());
    }

    void livePhotoFrameFetchesItsOwnClip() {
        UiHarness ui;
        QVERIFY(open(ui));
        ui.backend->openViewer(3);
        QTRY_COMPARE(burst(ui)->current(), 1);
        pressKey(ui.window, Qt::Key_Period);
        QCOMPARE(shownInViewer(ui), QString("c-2"));
        QTRY_VERIFY(fetched(ui, "video").contains("c-2"));
        pressKey(ui.window, Qt::Key_Space, Qt::ShiftModifier);
        QTRY_VERIFY(ui.backend->viewerMediaLoading());
        control(ui, "fail c-2 video");
        QTRY_VERIFY(!ui.backend->viewerMediaError().isEmpty());
        QVERIFY(!ui.backend->viewerMediaLoading());
    }

    void slideshowShowsTheTopPhoto() {
        UiHarness ui;
        QVERIFY(open(ui));
        ui.backend->openViewer(1);
        QTRY_COMPARE(burst(ui)->current(), kTop);
        pressKey(ui.window, Qt::Key_Period);
        QCOMPARE(shownInViewer(ui), QString("b-3"));
        ui.backend->startSlideshow();
        QVERIFY(ui.backend->slideshowRunning());
        QCOMPARE(shownInViewer(ui), QString("b-2"));
        QCOMPARE(burst(ui)->count(), 0);
        QVERIFY(!visibleNamed(ui, "burstStrip"));
        ui.backend->stopSlideshow();
        QVERIFY(ui.backend->viewerOpen());
        QTRY_COMPARE(burst(ui)->current(), kTop);
        QVERIFY(visibleNamed(ui, "burstStrip"));
    }

    // Photos opened by their keys, as Places and `chitra show` do.
    void stripInAListOfPhotos() {
        UiHarness ui;
        QVERIFY(open(ui));
        ui.backend->openViewerForKeys({key("before"), key("b-2")}, 1);
        QTRY_COMPARE(burst(ui)->current(), kTop);
        pressKey(ui.window, Qt::Key_Comma);
        QCOMPARE(shownInViewer(ui), QString("b-1"));
        QTRY_COMPARE(pictureInViewer(ui), QString("b-1"));
        pressKey(ui.window, Qt::Key_Left);
        QCOMPARE(shownInViewer(ui), QString("before"));
        QVERIFY(!visibleNamed(ui, "burstStrip"));
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(burst(ui)->current(), kTop);
        // All of it deleted: the list goes on with what it has left.
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(deleteDialog(ui)->property("opened").toBool());
        click(ui.window, named(ui.root, "deleteConfirmButton"));
        QTRY_COMPARE(shownInViewer(ui), QString("before"));
        QCOMPARE(burst(ui)->count(), 0);
    }

    // That list keeps a photo that a sync deletes, but it is no stack then.
    void aTopPhotoGoneFromAListOfPhotosTakesTheStripAlong() {
        UiHarness ui;
        QVERIFY(open(ui));
        ui.backend->openViewerForKeys({key("before"), key("b-2")}, 1);
        QTRY_COMPARE(burst(ui)->current(), kTop);
        pressKey(ui.window, Qt::Key_Comma);
        QTRY_COMPARE(pictureInViewer(ui), QString("b-1"));
        sync(ui, "UPDATE assets SET is_deleted = 1 WHERE asset_id IN ('b-2', 'b-1');");
        QTRY_COMPARE(burst(ui)->count(), 0);
        QVERIFY(!visibleNamed(ui, "burstStrip"));
        QCOMPARE(shownInViewer(ui), QString("b-2"));
        QTRY_COMPARE(pictureInViewer(ui), QString("b-2"));
    }

    void deletingABurst_data() {
        QTest::addColumn<QString>("button");
        QTest::addColumn<bool>("selected");
        QTest::addColumn<QStringList>("sent");
        QTest::newRow("all") << "deleteConfirmButton" << false << QStringList{"b-0", "b-1", "b-2", "b-3", "b-4", "b-5"};
        QTest::newRow("all, selected") << "deleteConfirmButton" << true << QStringList{"b-0", "b-1", "b-2", "b-3", "b-4", "b-5"};
        QTest::newRow("keep top") << "deleteKeepTopButton" << false << QStringList{"b-0", "b-1", "b-3", "b-4", "b-5"};
        QTest::newRow("keep top, selected") << "deleteKeepTopButton" << true << QStringList{"b-0", "b-1", "b-3", "b-4", "b-5"};
        QTest::newRow("cancel") << "deleteCancelButton" << false << QStringList();
        QTest::newRow("return") << "" << false << QStringList();
    }
    void deletingABurst() {
        QFETCH(QString, button);
        QFETCH(bool, selected);
        QFETCH(QStringList, sent);
        UiHarness ui;
        QVERIFY(open(ui, {}, "en", {720, 480}));
        ui.backend->pickIndex(1);
        if (selected)
            ui.backend->toggleSelected(1);
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(deleteDialog(ui)->property("opened").toBool());
        QTRY_VERIFY(named(ui.root, "deleteCancelButton")->hasActiveFocus());
        QVERIFY(named(ui.root, "deleteDialogText")->property("text").toString().contains("burst of 6 photos"));
        QCOMPARE(named(ui.root, "deleteConfirmButton")->property("text").toString(), QString("Delete All 6"));
        QVERIFY(!visibleNamed(ui, "deleteDialogBursts"));
        QVERIFY(!visibleNamed(ui, "deleteRemoveButton"));
        settle(ui.window);
        for (const char *name : {"deleteConfirmButton", "deleteKeepTopButton", "deleteCancelButton"}) {
            const QRectF rect = sceneRect(named(ui.root, name));
            QVERIFY2(QRectF(0, 0, 720, 480).contains(rect) && rect.width() > 40, name);
        }
        QVERIFY(ui.snapshot("delete-burst"));
        // A frame that arrives meanwhile isn't among those the user was asked about.
        if (button == "deleteConfirmButton")
            sync(ui, "UPDATE assets SET burst_id = 'b', burst_top = 0 WHERE asset_id = 'last';");
        if (button.isEmpty())
            pressKey(ui.window, Qt::Key_Return);
        else
            click(ui.window, named(ui.root, button));
        QTRY_VERIFY(!deleteDialog(ui)->property("opened").toBool());
        if (sent.isEmpty()) {
            catchUp(ui);
            QCOMPARE(commands(ui, "delete_asset").size(), 0);
            return;
        }
        QTRY_COMPARE(commands(ui, "delete_asset").size(), 1);
        QCOMPARE(idsIn(commands(ui, "delete_asset").first()), sent);
        if (button == "deleteKeepTopButton") {
            QTRY_COMPARE(badgeOf(ui, "b-2"), QString());
            QCOMPARE(ui.backend->totalCount(), 5);
            QTRY_COMPARE(ui.notices, QStringList{"5 photos deleted"});
        } else {
            QTRY_VERIFY(!ui.visibleTile(key("b-2")));
            QTRY_COMPARE(ui.notices, QStringList{"6 photos deleted"});
        }
    }

    // The top photo went while the question was open, and a frame that was to be deleted took its place.
    void keepingATopPhotoThatIsGoneDeletesNothing() {
        UiHarness ui;
        QVERIFY(open(ui));
        ui.backend->pickIndex(1);
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(deleteDialog(ui)->property("opened").toBool());
        settle(ui.window);
        sync(ui, "UPDATE assets SET is_deleted = 1 WHERE asset_id = 'b-2';");
        QTRY_VERIFY(ui.visibleTile(key("b-0")));
        click(ui.window, named(ui.root, "deleteKeepTopButton"));
        QTRY_VERIFY(!deleteDialog(ui)->property("opened").toBool());
        QTRY_VERIFY(!burst(ui)->listing());
        catchUp(ui);
        QCOMPARE(commands(ui, "delete_asset").size(), 0);
    }

    // A frame that got a tile of its own meanwhile isn't deleted with the folded ones.
    void keepingTheTopPhotoKeepsAFrameThatBecameAFavorite() {
        UiHarness ui;
        QVERIFY(open(ui));
        ui.backend->pickIndex(1);
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(deleteDialog(ui)->property("opened").toBool());
        settle(ui.window);
        sync(ui, "UPDATE assets SET is_favorite = 1 WHERE asset_id = 'b-0';");
        QTRY_VERIFY(ui.visibleTile(key("b-0")));
        click(ui.window, named(ui.root, "deleteKeepTopButton"));
        QTRY_COMPARE(commands(ui, "delete_asset").size(), 1);
        QCOMPARE(idsIn(commands(ui, "delete_asset").first()), (QStringList{"b-1", "b-3", "b-4", "b-5"}));
    }

    void deletingASelectionWithBursts() {
        UiHarness ui;
        QVERIFY(open(ui));
        for (const int i : {0, 1, 3})
            ui.backend->toggleSelected(i);
        QCOMPARE(ui.backend->deleteTarget().value("count").toInt(), 10);
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(deleteDialog(ui)->property("opened").toBool());
        QVERIFY(deleteDialog(ui)->property("title").toString().contains("10"));
        QVERIFY(named(ui.root, "deleteDialogText")->property("text").toString().contains("10 photos"));
        QVERIFY(visibleNamed(ui, "deleteDialogBursts"));
        QVERIFY(!visibleNamed(ui, "deleteKeepTopButton"));
        click(ui.window, named(ui.root, "deleteConfirmButton"));
        QTRY_COMPARE(commands(ui, "delete_asset").size(), 1);
        QCOMPARE(idsIn(commands(ui, "delete_asset").first()),
                 (QStringList{"b-0", "b-1", "b-2", "b-3", "b-4", "b-5", "before", "c-0", "c-1", "c-2"}));
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        QCOMPARE(ui.backend->selectedCount(), 0);

        // A plain photo is asked about as ever, in the same call.
        ui.backend->setFocusedIndex(0);
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(deleteDialog(ui)->property("opened").toBool());
        QVERIFY(!visibleNamed(ui, "deleteDialogBursts"));
        QCOMPARE(named(ui.root, "deleteConfirmButton")->property("text").toString(), QString("Delete"));
    }

    void deletingInTheViewer() {
        UiHarness ui;
        QVERIFY(open(ui));
        ui.backend->openViewer(1);
        QTRY_COMPARE(burst(ui)->current(), kTop);
        const auto deleteShown = [&](const char *button) {
            const auto before = commands(ui, "delete_asset").size();
            pressKey(ui.window, Qt::Key_Delete);
            QTRY_VERIFY(deleteDialog(ui)->property("opened").toBool());
            settle(ui.window);
            click(ui.window, named(ui.root, button));
            QTRY_COMPARE(commands(ui, "delete_asset").size(), before + 1);
            QTRY_VERIFY(ui.backend->deleteTarget().value("enabled").toBool());
        };
        pressKey(ui.window, Qt::Key_Period);
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(deleteDialog(ui)->property("opened").toBool());
        QVERIFY(!visibleNamed(ui, "deleteKeepTopButton"));
        QVERIFY(named(ui.root, "deleteDialogText")->property("text").toString().contains("b-3.png"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!deleteDialog(ui)->property("visible").toBool());
        deleteShown("deleteConfirmButton");
        QCOMPARE(idsIn(commands(ui, "delete_asset").last()), QStringList{"b-3"});
        QTRY_COMPARE(shownInViewer(ui), QString("b-4")); // the next one
        QCOMPARE(stripIds(ui), (QStringList{"b-0", "b-1", "b-2", "b-4", "b-5"}));
        QTRY_COMPARE(pictureInViewer(ui), QString("b-4"));
        pressKey(ui.window, Qt::Key_Period);
        QCOMPARE(shownInViewer(ui), QString("b-5"));
        deleteShown("deleteConfirmButton");
        QCOMPARE(idsIn(commands(ui, "delete_asset").last()), QStringList{"b-5"});
        QTRY_COMPARE(shownInViewer(ui), QString("b-4")); // the last one left
        QCOMPARE(ui.backend->viewerIndex(), 1);

        // The top photo: what becomes of the others is asked.
        clickNamed(ui.window, named(ui.root, "burstStripList"), "burstFrame_2");
        QCOMPARE(shownInViewer(ui), QString("b-2"));
        deleteShown("deleteKeepTopButton");
        QCOMPARE(idsIn(commands(ui, "delete_asset").last()), (QStringList{"b-0", "b-1", "b-4"}));
        QTRY_COMPARE(burst(ui)->count(), 0);
        QVERIFY(!visibleNamed(ui, "burstStrip"));
        QCOMPARE(shownInViewer(ui), QString("b-2"));
        // Alone, it is a photo like any other.
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(deleteDialog(ui)->property("opened").toBool());
        QVERIFY(!visibleNamed(ui, "deleteKeepTopButton"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!deleteDialog(ui)->property("visible").toBool());

        // Both choices for the other burst: all of it gone, the viewer moves on.
        pressKey(ui.window, Qt::Key_Right);
        pressKey(ui.window, Qt::Key_Right);
        QCOMPARE(shownInViewer(ui), QString("c-1"));
        QTRY_COMPARE(burst(ui)->current(), 1);
        deleteShown("deleteConfirmButton");
        QCOMPARE(idsIn(commands(ui, "delete_asset").last()), (QStringList{"c-0", "c-1", "c-2"}));
        QTRY_COMPARE(shownInViewer(ui), QString("last"));
        QCOMPARE(burst(ui)->count(), 0);
    }

    // A sync that changes the burst while it is being looked at.
    void syncChangesTheBurst() {
        UiHarness ui;
        QVERIFY(open(ui));
        ui.backend->pickIndex(1);
        pressKey(ui.window, Qt::Key_Period);
        QTRY_COMPARE(pictureOf(ui, "b-2"), QString("b-3"));
        // One frame fewer: the tile is back to its top photo, with the new number.
        sync(ui, "UPDATE assets SET is_deleted = 1 WHERE asset_id = 'b-3';");
        QTRY_COMPARE(badgeOf(ui, "b-2"), QString("5"));
        QCOMPARE(burst(ui)->peekKey(), QString());
        QCOMPARE(pictureOf(ui, "b-2"), QString("b-2"));

        // In the viewer: the frame on show goes, the next one comes; one that gets a tile of its own stays.
        ui.backend->openViewer(1);
        QTRY_COMPARE(burst(ui)->current(), kTop);
        pressKey(ui.window, Qt::Key_Period);
        QCOMPARE(shownInViewer(ui), QString("b-4"));
        sync(ui, "UPDATE assets SET is_favorite = 1 WHERE asset_id = 'b-0'; UPDATE assets SET is_deleted = 1 WHERE asset_id = 'b-4';");
        QTRY_COMPARE(shownInViewer(ui), QString("b-5"));
        QCOMPARE(stripIds(ui), (QStringList{"b-0", "b-1", "b-2", "b-5"}));
        QTRY_COMPARE(pictureInViewer(ui), QString("b-5"));
        QTRY_COMPARE(ui.backend->totalCount(), 6);
        QCOMPARE(shownInViewer(ui), QString("b-5"));

        // One goes and another comes: no count tells.
        sync(ui, "UPDATE assets SET is_deleted = (asset_id = 'b-5') WHERE asset_id IN ('b-5', 'b-3');");
        QTRY_COMPARE(stripIds(ui), (QStringList{"b-0", "b-1", "b-2"}));
        QTRY_COMPARE(shownInViewer(ui), QString("b-2"));

        // The top photo goes: the viewer is on the next photo of the grid, whichever that is, with its own frames.
        sync(ui, "UPDATE assets SET is_deleted = 1 WHERE asset_id = 'b-2';");
        QTRY_VERIFY(ui.backend->rowModel()->indexForKey(key("b-2")) < 0);
        QCOMPARE(key(shownInViewer(ui)), ui.backend->rowModel()->compositeKeyAt(ui.backend->viewerIndex()));
        QTRY_VERIFY(burst(ui)->count() == 0 || burst(ui)->current() >= 0);
        QVERIFY(!stripIds(ui).contains("b-2"));
        QTRY_COMPARE(pictureInViewer(ui), shownInViewer(ui));
    }

    // In an album every frame has its tile.
    void everyFrameHasItsTileInAnAlbum() {
        UiHarness ui;
        QVERIFY(open(ui, {.sql = "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES ('icloud', 'A', 'PrimarySync', 'album', 'Trip');"
                                 "INSERT INTO album_assets (source_id, album_id, asset_id) SELECT 'icloud', 'A', asset_id FROM assets WHERE asset_id LIKE 'b-%';"}));
        ui.backend->openAlbum("icloud", "A");
        QTRY_COMPARE(ui.backend->totalCount(), 6);
        QTRY_VERIFY(ui.visibleTile(key("b-2")));
        QCOMPARE(badgeOf(ui, "b-2"), QString());
        const int top = ui.backend->rowModel()->indexForKey(key("b-2"));
        QSignalSpy peeks(burst(ui), &chitra::BurstController::peekChanged);
        pointAt(ui, "b-2", 0, 6);
        ui.backend->pickIndex(top);
        pressKey(ui.window, Qt::Key_Period);
        QCOMPARE(peeks.size(), 0);
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(deleteDialog(ui)->property("opened").toBool());
        QVERIFY(visibleNamed(ui, "deleteRemoveButton") && !visibleNamed(ui, "deleteKeepTopButton"));
        click(ui.window, named(ui.root, "deleteConfirmButton"));
        QTRY_COMPARE(commands(ui, "delete_asset").size(), 1);
        QCOMPARE(idsIn(commands(ui, "delete_asset").first()), QStringList{"b-2"});
        QTRY_COMPARE(ui.backend->totalCount(), 5);
        ui.backend->openViewer(0);
        QCOMPARE(burst(ui)->count(), 0);
        QVERIFY(!visibleNamed(ui, "burstStrip"));
    }

    // Bursts has one tile for each burst, with all its frames: also favorites, which have their own tile in the grid.
    void burstsHasOneTileForEach() {
        UiHarness ui;
        QVERIFY(open(ui));
        sync(ui, "UPDATE assets SET is_favorite = 1 WHERE asset_id IN ('b-0', 'b-5') OR asset_id LIKE 'c-%';");
        QTRY_COMPARE(ui.backend->totalCount(), 9);
        QTRY_COMPARE(badgeOf(ui, "b-2"), QString("4"));
        QCOMPARE(ui.backend->mediaKindCounts().value(6).toInt(), 2);
        ui.backend->setView("bursts");
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        QTRY_COMPARE(badgeOf(ui, "b-2"), QString("6"));
        QCOMPARE(badgeOf(ui, "c-1"), QString("3"));
        QCOMPARE(named(ui.root, "photoCountLabel")->property("text").toString(), QString("2 items")); // of nine photos
        QVERIFY(atRest(ui));
        pointAt(ui, "b-2", 0, 6);
        QTRY_COMPARE(pictureOf(ui, "b-2"), QString("b-0"));
        QCOMPARE(badgeOf(ui, "b-2"), QString("1/6"));
        pointAt(ui, "c-1", 2, 3);
        QTRY_COMPARE(pictureOf(ui, "c-1"), QString("c-2"));
        pointAway(ui);

        ui.backend->openViewer(0);
        QTRY_COMPARE(stripIds(ui), (QStringList{"b-0", "b-1", "b-2", "b-3", "b-4", "b-5"}));
        QVERIFY(visibleNamed(ui, "burstStrip"));
        pressKey(ui.window, Qt::Key_Period);
        QTRY_COMPARE(pictureInViewer(ui), QString("b-3"));
        QTRY_VERIFY(ui.backend->favoriteTarget().value("enabled").toBool());
        ui.backend->toggleFavorite(); // no tile here comes of it
        QTRY_COMPARE(commands(ui, "set_favorite").size(), 1);
        catchUp(ui);
        QCOMPARE(ui.backend->totalCount(), 2);
        QCOMPARE(burst(ui)->count(), 6);
        QCOMPARE(shownInViewer(ui), QString("b-3"));
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(stripIds(ui), (QStringList{"c-0", "c-1", "c-2"}));
        QCOMPARE(shownInViewer(ui), QString("c-1"));
        ui.backend->closeViewer();

        ui.backend->setView("all");
        QTRY_COMPARE(ui.backend->totalCount(), 10); // b-3 too
        QTRY_COMPARE(badgeOf(ui, "b-2"), QString("3"));
    }

    void deletingInBursts() {
        UiHarness ui;
        QVERIFY(open(ui));
        // The user picked b-5 in Apple Photos.
        const QByteArray pick = "INSERT INTO asset_details (source_id, asset_id, burst_flags) VALUES ('icloud', '%1', 8);";
        sync(ui, "UPDATE assets SET is_favorite = 1 WHERE asset_id = 'b-0' OR asset_id LIKE 'c-%';" + QByteArray(pick).replace("%1", "b-5"));
        QTRY_COMPARE(ui.backend->totalCount(), 9);
        ui.backend->setView("bursts");
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        QTRY_COMPARE(badgeOf(ui, "b-2"), QString("6"));

        // Both: every photo of them.
        ui.backend->toggleSelected(0);
        ui.backend->toggleSelected(1);
        QCOMPARE(ui.backend->deleteTarget().value("count").toInt(), 9);
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(deleteDialog(ui)->property("opened").toBool());
        QVERIFY(named(ui.root, "deleteDialogText")->property("text").toString().contains("9 photos"));
        QVERIFY(visibleNamed(ui, "deleteDialogBursts"));
        QVERIFY(!visibleNamed(ui, "deleteKeepTopButton") && !visibleNamed(ui, "deleteDialogKeepsOthers"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!deleteDialog(ui)->property("visible").toBool());
        ui.backend->clearSelection();

        // Favorites and picked frames stay with the top photo, also those of while the question was open.
        ui.backend->pickIndex(0);
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(deleteDialog(ui)->property("opened").toBool());
        QCOMPARE(named(ui.root, "deleteConfirmButton")->property("text").toString(), QString("Delete All 6"));
        QVERIFY(visibleNamed(ui, "deleteDialogKeepsOthers") && !visibleNamed(ui, "deleteDialogBursts"));
        settle(ui.window);
        QVERIFY(ui.snapshot("delete-in-bursts"));
        sync(ui, "UPDATE assets SET is_favorite = 1 WHERE asset_id = 'b-4';" + QByteArray(pick).replace("%1", "b-3"));
        catchUp(ui);
        settle(ui.window);
        click(ui.window, named(ui.root, "deleteKeepTopButton"));
        QTRY_COMPARE(commands(ui, "delete_asset").size(), 1);
        QCOMPARE(idsIn(commands(ui, "delete_asset").first()), QStringList{"b-1"});
        QTRY_COMPARE(badgeOf(ui, "b-2"), QString("5"));

        // All of it has them too.
        QTRY_VERIFY(!deleteDialog(ui)->property("visible").toBool());
        QTRY_VERIFY(ui.backend->deleteTarget().value("enabled").toBool());
        ui.backend->pickIndex(0);
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(deleteDialog(ui)->property("opened").toBool());
        settle(ui.window);
        click(ui.window, named(ui.root, "deleteConfirmButton"));
        QTRY_COMPARE(commands(ui, "delete_asset").size(), 2);
        QCOMPARE(idsIn(commands(ui, "delete_asset").last()), (QStringList{"b-0", "b-2", "b-3", "b-4", "b-5"}));
        QTRY_COMPARE(ui.backend->totalCount(), 1);

        // Of favorites alone, there is nothing to keep the top photo from.
        QTRY_VERIFY(!deleteDialog(ui)->property("visible").toBool());
        QTRY_VERIFY(ui.backend->deleteTarget().value("enabled").toBool());
        ui.backend->pickIndex(0);
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(deleteDialog(ui)->property("opened").toBool());
        QVERIFY(named(ui.root, "deleteDialogText")->property("text").toString().contains("burst of 3 photos"));
        QVERIFY(!visibleNamed(ui, "deleteKeepTopButton") && !visibleNamed(ui, "deleteDialogKeepsOthers"));
        settle(ui.window);
        click(ui.window, named(ui.root, "deleteConfirmButton"));
        QTRY_COMPARE(commands(ui, "delete_asset").size(), 3);
        QCOMPARE(idsIn(commands(ui, "delete_asset").last()), (QStringList{"c-0", "c-1", "c-2"}));
        QTRY_COMPARE(ui.backend->totalCount(), 0);
    }

    // Asked for in a search for bursts, where all of one goes, and answered back in All Photos, where its favorites have
    // tiles of their own.
    void aDeletionAskedForInAnotherViewIsDropped() {
        UiHarness ui;
        QVERIFY(open(ui));
        sync(ui, "UPDATE assets SET is_favorite = 1 WHERE asset_id = 'b-0';");
        QTRY_COMPARE(ui.backend->totalCount(), 6);
        catchUp(ui);
        ui.backend->search()->run("bursts");
        QTRY_COMPARE(ui.backend->activeView(), QString("search"));
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        QTRY_COMPARE(badgeOf(ui, "b-2"), QString("6"));
        const int top = ui.backend->rowModel()->indexForKey(key("b-2"));
        ui.backend->pickIndex(top);
        QSignalSpy listed(burst(ui), &chitra::BurstController::deletionListed);
        QVERIFY(ui.backend->listBurstsToDelete());
        ui.backend->leaveSearch();
        QCOMPARE(ui.backend->totalCount(), 6); // at once
        ui.backend->pickIndex(ui.backend->rowModel()->indexForKey(key("b-2")));
        QCOMPARE(ui.backend->deletableIds(), QStringList{"b-2"});
        QTRY_VERIFY(!burst(ui)->listing());
        QCOMPARE(listed.size(), 0);
        QVERIFY(ui.backend->listBurstsToDelete());
        QTRY_COMPARE(listed.size(), 1);
        QCOMPARE(listed.first().at(1).toStringList().size(), 5);
    }

    void plainPhotosCostNothing() {
        UiHarness ui;
        QVERIFY(open(ui));
        QSignalSpy peeks(burst(ui), &chitra::BurstController::peekChanged);
        QSignalSpy stacks(burst(ui), &chitra::BurstController::stackChanged);
        QSignalSpy lists(burst(ui), &chitra::BurstController::listingChanged);
        for (const char *id : {"before", "after", "last"}) {
            pointAt(ui, id, 0, 3);
            pointAt(ui, id, 2, 3);
        }
        ui.backend->pickIndex(0);
        pressKey(ui.window, Qt::Key_Period);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QTRY_COMPARE(pictureInViewer(ui), QString("before"));
        pressKey(ui.window, Qt::Key_Period);
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(deleteDialog(ui)->property("opened").toBool());
        QCOMPARE(peeks.size() + stacks.size() + lists.size(), 0);
        for (const char *name : {"burstPeekLoader", "burstStripLoader"}) {
            auto *loader = ui.window->findChild<QObject *>(name); // the first has no place in the window yet
            QVERIFY2(loader && !loader->property("active").toBool(), name);
        }
    }
};

CHITRA_TEST_CLASS(BurstUiTests)

#include "ui_tests_bursts.moc"
