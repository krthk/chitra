// Click-through UI tests: the people, text, albums and places in the Info panel (#934). The drawer itself is in
// ui_tests_viewer.cpp. Run with `chitra_ui_tests InfoUiTests [testFunction...]`.
#include "ui_test_support.h"
#include "infopanel.h"

#include <QClipboard>
#include <QImageWriter>

namespace {

const QColor kWall("#606060"), kAnna("#e02030"), kBen("#20b040");
const QRect kAnnaFace(40, 60, 60, 80), kBenFace(280, 160, 60, 80); // in a picture of 400 x 300

// f0 to f3 of 15 March 2025, f0 the newest: a gray wall with a red face and a green one. f1 is stored on its side, as a
// camera held upright does, and was looked at the right way up. Plus o1 to o3, of other years.
struct Faces {
    UiHarness ui;
    std::unique_ptr<SearchWorker> index;

    static QImage picture() {
        QImage image(400, 300, QImage::Format_RGB32);
        image.fill(kWall);
        QPainter painter(&image);
        painter.fillRect(kAnnaFace, kAnna);
        painter.fillRect(kBenFace, kBen);
        return image;
    }
    bool open(const QString &name, const std::function<bool(const QString &dataDir)> &more = {}, const char *language = "en") {
        return ui.init(name, language, false, [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            const QString upright = QDir(rootDir).filePath("faces.png"), turned = QDir(rootDir).filePath("turned.jpg");
            QImageWriter sideways(turned, "jpg");
            sideways.setQuality(100);
            sideways.setTransformation(QImageIOHandler::TransformationRotate90);
            if (!picture().save(upright) || !sideways.write(picture()))
                return false;
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (const auto &[id, day] : {std::pair("f0", QDate(2025, 3, 15)), {"f1", QDate(2025, 3, 15)}, {"f2", QDate(2025, 3, 15)},
                                          {"f3", QDate(2025, 3, 15)}, {"o1", QDate(2023, 5, 1)}, {"o2", QDate(2021, 5, 1)}, {"o3", QDate(2019, 5, 1)}}) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = id;
                a.filename = a.assetId + ".jpg";
                a.localDay = day.year() * 10000 + day.month() * 100 + day.day();
                a.captureEpochMs = QDateTime(day, QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - assets.size() * 1000;
                a.width = 400;
                a.height = 300;
                files.insert(a.assetId, a.assetId == "f1" ? turned : upright);
                assets.push_back(a);
            }
            if (!fixtures::seedAssets(db, "icloud", assets, files)
                || !execCatalog(dataDir, "INSERT INTO people (source_id, person_id, full_name, detection_type) VALUES ('icloud', 'p1', 'Anna', 1),"
                                         " ('icloud', 'p2', 'Anna', 1), ('icloud', 'ben', 'Ben <b>', 1);"))
                return false;
            index = std::make_unique<SearchWorker>(dataDir);
            index->names({});
            return !more || more(dataDir);
        });
    }
    bool openPhoto(const QString &id) {
        ui.backend->info()->setOpen(true);
        ui.backend->openViewer(ui.backend->rowModel()->indexForKey("icloud|" + id));
        return QTest::qWaitFor([&] {
            auto *image = named(ui.root, "viewerImage");
            return image && image->property("showingCurrent").toBool() && shown().value("key").toString() == "icloud|" + id
                && shown().value("ready").toBool();
        });
    }
    QVariantMap shown() const { return ui.backend->info()->details(); }
    QQuickItem *row(const char *name, int at) const {
        const QList<QQuickItem *> rows = allNamed(named(ui.root, "infoPanel"), name);
        return rows.value(at);
    }
    void hover(QQuickItem *item) {
        waitForPlaced(ui.window, item);
        QTest::mouseMove(ui.window, item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint());
    }
    // Where a color is in the photo on screen.
    QRect find(const QImage &frame, const QColor &color) const {
        auto *zoom = named(ui.root, "viewerZoom");
        const QRect area = zoom->mapRectToScene(zoom->boundingRect()).toRect();
        const QImage pixels = cropScene(frame, area).convertToFormat(QImage::Format_RGB32);
        const auto near = [](int a, int b) { return qAbs(a - b) <= 24; };
        int left = pixels.width(), top = pixels.height(), right = -1, bottom = -1;
        for (int y = 0; y < pixels.height(); ++y) {
            const auto *line = reinterpret_cast<const QRgb *>(pixels.constScanLine(y));
            for (int x = 0; x < pixels.width(); ++x) {
                if (near(qRed(line[x]), color.red()) && near(qGreen(line[x]), color.green()) && near(qBlue(line[x]), color.blue())) {
                    left = std::min(left, x);
                    right = std::max(right, x);
                    top = std::min(top, y);
                    bottom = std::max(bottom, y);
                }
            }
        }
        const qreal dpr = frame.devicePixelRatio();
        return right < 0 ? QRect() : QRectF(QPointF(left, top) / dpr, QPointF(right + 1, bottom + 1) / dpr).toRect().translated(area.topLeft());
    }
    // Whether a frame in the accent color goes around this one's face, right at its edges.
    bool outlines(const QColor &face) const {
        const QImage frame = grabScene(ui.window);
        const QRect at = find(frame, face), line = find(frame, ui.theme->accent());
        if (at.isEmpty() || line.isEmpty())
            return false;
        const QMargins off(at.left() - line.left(), at.top() - line.top(), line.right() - at.right(), line.bottom() - at.bottom());
        const bool fits = std::min({off.left(), off.top(), off.right(), off.bottom()}) >= 0
            && std::max({off.left(), off.top(), off.right(), off.bottom()}) <= 5;
        if (!fits)
            qInfo() << "face" << at << "outline" << line;
        return fits;
    }
    bool outlinesNobody() const {
        settle(ui.window);
        return find(grabScene(ui.window), ui.theme->accent()).isEmpty();
    }
};

} // namespace

class InfoUiTests : public UiTestBase {
    Q_OBJECT

private slots:
    // Pointing at a person shows their face in the photo: fitted, zoomed and moved, in a photo stored on its side,
    // and by a picture of another size than the one shown.
    void pointingAtAPersonOutlinesTheirFace() {
        Faces f;
        QVERIFY(f.open("info-outline"));
        const auto half = [](const QRect &r) { return QRect(r.topLeft() / 2, r.size() / 2); };
        // Turned by 90 degrees clockwise: the left edge is on top.
        const auto turned = [](const QRect &r) { return QRect(300 - r.y() - r.height(), r.x(), r.height(), r.width()); };
        f.index->nameFace("p1", "f0", half(kAnnaFace), {200, 150});
        f.index->nameFace("ben", "f0", half(kBenFace), {200, 150});
        f.index->nameFace("p1", "f1", turned(kAnnaFace), {300, 400});
        f.index->nameFace("ben", "f1", turned(kBenFace), {300, 400});
        QVERIFY(f.openPhoto("f0"));
        QTRY_VERIFY(f.row("infoPerson", 1));
        QVERIFY(f.outlinesNobody());

        f.hover(f.row("infoPerson", 1));
        QTRY_VERIFY(f.outlines(kBen));
        QQuickItem *name = named(f.ui.root, "viewerFaceName");
        QVERIFY(name && findItem(name, [](QQuickItem *i) { return i->property("text").toString() == "Ben <b>"; }));
        QVERIFY(f.ui.snapshot("fitted"));
        f.hover(f.row("infoPerson", 0));
        QTRY_VERIFY(f.outlines(kAnna));

        auto *zoom = named(f.ui.root, "viewerZoom");
        QMetaObject::invokeMethod(zoom, "zoomAt", Q_ARG(QVariant, 200), Q_ARG(QVariant, 200),
                                  Q_ARG(QVariant, zoom->property("fitScale").toReal() * 1.4), Q_ARG(QVariant, false));
        QVERIFY(zoom->property("userZoomed").toBool());
        QTRY_VERIFY(f.outlines(kAnna));
        QMetaObject::invokeMethod(zoom, "panBy", Q_ARG(QVariant, -15), Q_ARG(QVariant, -20));
        QTRY_VERIFY(f.outlines(kAnna));

        // Off the row, and in another photo.
        QTest::mouseMove(f.ui.window, QPoint(300, 20));
        QTRY_VERIFY(f.outlinesNobody());
        QVERIFY(f.openPhoto("f1"));
        QTRY_VERIFY(f.row("infoPerson", 1));
        QTRY_COMPARE(zoom->property("contentW").toInt(), 300); // the right way up
        // Ben's face is on the left now, so he is first.
        QCOMPARE(f.row("infoPerson", 0)->property("text").toString(), QString("Ben <b>"));
        f.hover(f.row("infoPerson", 0));
        QTRY_VERIFY(f.outlines(kBen));
        f.hover(f.row("infoPerson", 1));
        QTRY_VERIFY(f.outlines(kAnna));
        QVERIFY2(f.ui.warnings.isEmpty(), qPrintable(f.ui.warnings.join('\n')));
    }

    // Where the face was is somewhere else in a photo changed since: nothing is outlined.
    void aPhotoChangedSinceHasNoOutline() {
        Faces f;
        QVERIFY(f.open("info-outline-edited"));
        f.index->nameFace("ben", "f0", kBenFace, {400, 300}, 0.9, "edited-before");
        f.index->nameFace("ben", "f2", kBenFace, {300, 300}); // of another shape than what is shown
        for (const char *id : {"f0", "f2"}) {
            QVERIFY(f.openPhoto(id));
            QTRY_VERIFY(f.row("infoPerson", 0));
            f.hover(f.row("infoPerson", 0));
            QTRY_VERIFY(f.row("infoPerson", 0)->property("hovered").toBool());
            QVERIFY(f.outlinesNobody());
        }
    }

    // By the keyboard alone: Tab gets to a person, whose face is outlined, Return opens their photos (this Anna's,
    // not the other's), and Back is the photo again.
    void theKeyboardGetsToAPersonAndTheirPhotos() {
        Faces f;
        QVERIFY(f.open("info-keyboard"));
        f.index->nameFace("p1", "f0", kAnnaFace, {400, 300});
        f.index->nameFace("p2", "f0", kBenFace, {400, 300});
        f.index->nameFace("p1", "f2", kAnnaFace, {400, 300});
        f.index->nameFace("p2", "f3", kAnnaFace, {400, 300});
        QVERIFY(f.openPhoto("f0"));
        QTRY_VERIFY(f.row("infoPerson", 1));
        QTest::mouseMove(f.ui.window, QPoint(300, 20));
        for (int i = 0; i < 40 && !f.row("infoPerson", 1)->hasActiveFocus(); ++i)
            pressKey(f.ui.window, Qt::Key_Tab);
        QVERIFY(f.row("infoPerson", 1)->hasActiveFocus());
        QTRY_VERIFY(f.outlines(kBen));
        // Pointing at somebody else shows them for as long as it lasts.
        f.hover(f.row("infoPerson", 0));
        QTRY_VERIFY(f.outlines(kAnna));
        QTest::mouseMove(f.ui.window, QPoint(300, 20));
        QTRY_VERIFY(f.outlines(kBen));

        pressKey(f.ui.window, Qt::Key_Return);
        const auto photos = [&] {
            QStringList out;
            for (int i = 0; i < f.ui.backend->totalCount(); ++i)
                out << f.ui.backend->rowModel()->compositeKeyAt(i);
            return out;
        };
        QTRY_COMPARE(f.ui.backend->activeView(), QString("search"));
        QTRY_COMPARE(photos(), (QStringList{"icloud|f0", "icloud|f3"}));
        QVERIFY(!f.ui.backend->viewerOpen());
        QTest::keyClick(f.ui.window, Qt::Key_Left, Qt::AltModifier);
        QTRY_VERIFY(f.ui.backend->viewerOpen());
        QCOMPARE(f.ui.backend->viewerAsset().value("assetId").toString(), QString("f0"));

        // Together: only the photo with both.
        QTRY_VERIFY(named(f.ui.root, "infoTogether") && named(f.ui.root, "infoTogether")->isVisible());
        click(f.ui.window, named(f.ui.root, "infoTogether"));
        QTRY_COMPARE(f.ui.backend->activeView(), QString("search"));
        QTRY_COMPARE(photos(), QStringList{"icloud|f0"});
        QVERIFY2(f.ui.warnings.isEmpty(), qPrintable(f.ui.warnings.join('\n')));
    }

    // The focus doesn't stay in a row or on a button that went: the keys are the photo's again.
    void whatGoesLetsTheKeysGo() {
        Faces f;
        QVERIFY(f.open("info-focus"));
        f.index->nameFace("p1", "f0", kAnnaFace, {400, 300});
        f.index->nameFace("p2", "f0", kBenFace, {400, 300});
        for (const char *name : {"infoPerson", "infoTogether"}) {
            QVERIFY(f.openPhoto("f0"));
            QTRY_VERIFY(f.row("infoPerson", 1) && f.row(name, 0)->isVisible());
            f.row(name, 0)->forceActiveFocus(Qt::TabFocusReason);
            QVERIFY(f.ui.window->property("headerControlFocused").toBool());
            QVERIFY(f.openPhoto("f3"));
            QTRY_VERIFY(!f.ui.window->property("headerControlFocused").toBool());
            QVERIFY(!named(f.ui.root, "infoDrawerLoader")->hasActiveFocus());
        }
        QVERIFY2(f.ui.warnings.isEmpty(), qPrintable(f.ui.warnings.join('\n')));
    }

    // The text is shown as it was read, not as the markup it looks like; what is selected in it is copied with
    // Ctrl+C, and all of it by the button.
    void textIsPlainSelectableAndCopied() {
        Faces f;
        QVERIFY(f.open("info-text"));
        const QString text = "<b>Room 12</b> & <img src='http://a.example/x.png'>\n2\n3\n4\n5\n6\nseven\neight, tickets@museum.example";
        f.index->writeText("f0", text);
        f.index->writeText("f2", "Short");
        QVERIFY(f.openPhoto("f0"));
        QQuickItem *edit = named(f.ui.root, "infoText");
        QTRY_VERIFY(edit && edit->isVisible());
        QCOMPARE(edit->property("text").toString(), text);
        QCOMPARE(edit->property("textFormat").toInt(), int(Qt::PlainText));

        // Below everything else, also the file's details.
        for (const bool open : {false, true}) {
            f.ui.backend->info()->setFileOpen(open);
            auto *above = named(f.ui.root, open ? "infoFileDetails" : "infoFile");
            auto *section = named(f.ui.root, "infoTextSection");
            QTRY_VERIFY(above->isVisible() && above->height() > 0
                        && section->mapToScene(QPointF()).y() >= above->mapToScene(QPointF(0, above->height())).y());
        }
        f.ui.backend->info()->setFileOpen(false);

        // The first six lines, and then all.
        QQuickItem *more = named(f.ui.root, "infoTextMore");
        waitForPlaced(f.ui.window, more);
        const qreal line = edit->property("contentHeight").toReal() / edit->property("lineCount").toInt();
        QVERIFY(qAbs(edit->parentItem()->height() - 6 * line) < 2);
        QVERIFY(more->isVisible());
        click(f.ui.window, more);
        QTRY_VERIFY(qAbs(edit->parentItem()->height() - edit->property("contentHeight").toReal()) < 1);
        QVERIFY(f.ui.snapshot("all"));

        // From the first letter to the end of the line that has "2".
        QClipboard *clipboard = QGuiApplication::clipboard();
        const QPoint from = edit->mapToScene(QPointF(1, 2)).toPoint();
        const int second = text.indexOf('\n') + 2;
        QRectF at;
        QMetaObject::invokeMethod(edit, "positionToRectangle", Q_RETURN_ARG(QRectF, at), Q_ARG(int, second));
        const QPoint to = edit->mapToScene(at.center() + QPointF(3, 0)).toPoint();
        QTest::mousePress(f.ui.window, Qt::LeftButton, {}, from);
        QTest::mouseMove(f.ui.window, (from + to) / 2);
        QTest::mouseMove(f.ui.window, to);
        QTest::mouseRelease(f.ui.window, Qt::LeftButton, {}, to);
        QTRY_COMPARE(edit->property("selectedText").toString().replace(QChar(0x2029), '\n'), text.left(second));
        clipboard->clear();
        QTest::keyClick(f.ui.window, Qt::Key_C, Qt::ControlModifier);
        QTRY_COMPARE(clipboard->text(), text.left(second));
        QVERIFY(!clipboard->mimeData()->hasHtml() && !clipboard->mimeData()->hasUrls());

        click(f.ui.window, named(f.ui.root, "infoCopyText"));
        QTRY_COMPARE(clipboard->text(), text);
        QVERIFY(!clipboard->mimeData()->hasHtml());

        // An address in it opens by its button only.
        QVERIFY(f.ui.openedUrls.isEmpty());
        QCOMPARE(allNamed(named(f.ui.root, "infoPanel"), "infoLink").size(), 2);
        click(f.ui.window, f.row("infoLink", 1));
        QTRY_COMPARE(f.ui.openedUrls, QList<QUrl>{QUrl("mailto:tickets@museum.example")});

        // The arrows still step, and short text has nothing to unfold.
        QTest::keyClick(f.ui.window, Qt::Key_Right);
        QTest::keyClick(f.ui.window, Qt::Key_Right);
        QTRY_COMPARE(edit->property("text").toString(), QString("Short"));
        QVERIFY(!more->isVisible());

        // Beside the grid Ctrl+A is all of the text, and not all photos.
        f.ui.backend->closeViewer();
        QTRY_VERIFY(edit->isVisible() && f.ui.backend->totalCount() > 0);
        click(f.ui.window, edit);
        QVERIFY(edit->hasActiveFocus());
        QTest::keyClick(f.ui.window, Qt::Key_A, Qt::ControlModifier);
        QTRY_COMPARE(edit->property("selectedText").toString(), QString("Short"));
        QCOMPARE(f.ui.backend->selectedCount(), 0);
        QVERIFY2(f.ui.warnings.isEmpty(), qPrintable(f.ui.warnings.join('\n')));
    }

    // An address that is cut off is there in full, as it is, for the pointer and for the keyboard.
    void aLongAddressIsShownInFull() {
        Faces f;
        QVERIFY(f.open("info-address"));
        const QString address = "https://museum.example.tickets.and.more.words.to.fill.the.panel.example/x?a=&lt;b&amp;c";
        f.index->writeText("f0", address);
        QVERIFY(f.openPhoto("f0"));
        QTRY_VERIFY(f.row("infoLink", 0));
        QQuickItem *link = f.row("infoLink", 0);
        waitForPlaced(f.ui.window, link);
        QVERIFY(link->width() < link->implicitWidth());
        const auto tip = [&] {
            auto *text = named(f.ui.window->contentItem(), "plainToolTipText");
            return text && text->isVisible() ? text->property("text").toString() : QString();
        };
        f.hover(link);
        QTRY_COMPARE(tip(), address);
        QTest::mouseMove(f.ui.window, QPoint(300, 20));
        QTRY_COMPARE(tip(), QString());
        link->forceActiveFocus(Qt::TabFocusReason);
        QTRY_COMPARE(tip(), address);
        QVERIFY2(f.ui.warnings.isEmpty(), qPrintable(f.ui.warnings.join('\n')));
    }

    // From right to left a name in Latin letters is still by its picture, not at the other end of the row.
    void namesAreByTheirPicturesFromRightToLeft() {
        Faces f;
        QVERIFY(f.open("info-rtl", {}, "ar"));
        f.index->nameFace("p1", "f0", kAnnaFace, {400, 300});
        QVERIFY(f.openPhoto("f0"));
        QTRY_VERIFY(f.row("infoPerson", 0));
        waitForPlaced(f.ui.window, f.row("infoPerson", 0));
        QQuickItem *picture = named(f.row("infoPerson", 0), "picture");
        QVERIFY(picture);
        // Letters are the only thing between the picture and 40 px left of it.
        const QPoint edge = picture->mapToScene(QPointF(0, 0)).toPoint();
        const QImage beside = cropScene(grabScene(f.ui.window), QRect(edge.x() - 40, edge.y() + 5, 36, int(picture->height()) - 10));
        int inked = 0;
        for (int y = 0; y < beside.height(); ++y) {
            for (int x = 0; x < beside.width(); ++x)
                inked += !sameColor(beside.pixelColor(x, y), beside.pixelColor(0, 0), 60);
        }
        QVERIFY2(inked > 20, qPrintable(QString::number(inked)));
        QVERIFY2(f.ui.warnings.isEmpty(), qPrintable(f.ui.warnings.join('\n')));
    }

    void theLineBelowTheDateSaysWhoAddedIt() {
        Faces f;
        QVERIFY(f.open("info-added-by", [](const QString &dataDir) {
            return execCatalog(dataDir, "INSERT INTO library_members (member, user_id, given_name, is_me) VALUES (1, '_a', 'Ada <b>', 0), (2, '_b', 'Bo', 1);"
                                        "INSERT INTO asset_contributors SELECT rowid, 1 FROM assets WHERE asset_id IN ('f0', 'f2');"
                                        "INSERT INTO asset_contributors SELECT rowid, 2 FROM assets WHERE asset_id IN ('f1', 'f2');");
        }));
        for (const auto &[id, line] : {std::pair("f0", "Added by Ada <b>"), {"f1", "Added by you"}, {"f2", "Added by Ada <b>, Bo"}, {"f3", ""}}) {
            QVERIFY(f.openPhoto(id));
            QQuickItem *label = named(f.ui.root, "infoAddedBy");
            QTRY_COMPARE(label->property("text").toString(), QString(line));
            QCOMPARE(label->isVisible(), *line != 0);
            QCOMPARE(label->property("textFormat").toInt(), int(Qt::PlainText));
        }
        QVERIFY2(f.ui.warnings.isEmpty(), qPrintable(f.ui.warnings.join('\n')));
    }

    // A bare number isn't a translated text, but its separator is the language's.
    void anAlbumsCountFollowsTheLanguage() {
        Faces f;
        QVERIFY(f.open("info-album-count", [](const QString &dataDir) {
            return execCatalog(dataDir, "INSERT INTO albums (source_id, album_id, kind, title, item_count, cover_asset_id) VALUES "
                                        "('icloud', 'a', 'album', 'Trip', 1234, 'f0');"
                                        "WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 1233)"
                                        " INSERT INTO assets (source_id, asset_id, master_id, zone_name, capture_epoch_ms, local_day)"
                                        " SELECT 'icloud', 'old' || i, 'old' || i, 'PrimarySync', 946728000000, 20000101 FROM n;"
                                        "INSERT INTO album_assets (source_id, album_id, asset_id) SELECT source_id, 'a', asset_id FROM assets"
                                        " WHERE asset_id = 'f0' OR asset_id LIKE 'old%';");
        }));
        f.ui.backend->info()->setOpen(true);
        f.ui.backend->setFocusedIndex(0);
        QTRY_VERIFY(f.row("infoAlbum", 0));
        const auto count = [&] { return named(f.row("infoAlbum", 0), "count")->property("text").toString(); };
        QTRY_COMPARE(count(), QString("1,234"));
        QVERIFY(writeFile(f.ui.dir.filePath("language"), "de"));
        QTRY_COMPARE(count(), QString("1.234"));
        QVERIFY2(f.ui.warnings.isEmpty(), qPrintable(f.ui.warnings.join('\n')));
    }

    // Two albums of one title: the row clicked opens its own, also from the grid.
    void anAlbumRowOpensThatAlbum() {
        Faces f;
        QVERIFY(f.open("info-albums", [](const QString &dataDir) {
            return execCatalog(dataDir, "INSERT INTO albums (source_id, album_id, kind, title, item_count, cover_asset_id) VALUES "
                                        "('icloud', 'a', 'album', 'Trip', 1, 'f0'), ('icloud', 'b', 'album', 'Trip', 2, 'f0');"
                                        "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'a', 'f0'),"
                                        " ('icloud', 'b', 'f0'), ('icloud', 'b', 'f2');");
        }));
        f.ui.backend->info()->setOpen(true);
        f.ui.backend->setFocusedIndex(0);
        QTRY_VERIFY(f.row("infoAlbum", 1));
        QTRY_COMPARE(named(f.row("infoAlbum", 1), "picture")->property("status").toInt(), 1); // Image.Ready
        QCOMPARE(named(f.row("infoAlbum", 1), "count")->property("text").toString(), QString("2"));
        click(f.ui.window, f.row("infoAlbum", 1));
        QTRY_COMPARE(f.ui.backend->activeAlbumId(), QString("b"));
        QTRY_COMPARE(f.ui.backend->totalCount(), 2);
        QVERIFY2(f.ui.warnings.isEmpty(), qPrintable(f.ui.warnings.join('\n')));
    }

    // The map reaches far enough to tell where a photo is: around one from the middle of Kauai is the island's coast.
    void theMapShowsTheSurroundings() {
        Faces f;
        QVERIFY(f.open("info-map", [](const QString &dataDir) {
            return execCatalog(dataDir, "UPDATE assets SET latitude = 22.05, longitude = -159.5;");
        }));
        QVERIFY(f.openPhoto("f0"));
        const auto seaAround = [&] {
            auto *map = named(f.ui.root, "infoMap");
            const QImage frame = grabScene(f.ui.window);
            const auto at = [&](qreal x, qreal y) {
                return frame.pixelColor((map->mapToScene(QPointF(x, y)) * frame.devicePixelRatio()).toPoint());
            };
            const auto blueness = [](const QColor &c) { return c.blue() - c.red(); };
            const int land = blueness(at(map->width() / 2 + 14, map->height() / 2));
            return blueness(at(12, map->height() / 2)) > land + 8 && blueness(at(map->width() - 12, map->height() / 2)) > land + 8;
        };
        QTRY_VERIFY(seaAround());
        QVERIFY(f.ui.snapshot("kauai"));
        QVERIFY2(f.ui.warnings.isEmpty(), qPrintable(f.ui.warnings.join('\n')));
    }

    // Towns around the photo are named where they are, clear of the pin, the edges and each other.
    void theMapNamesTownsAround() {
        Faces f;
        QVERIFY(f.open("info-map-names", [](const QString &dataDir) {
            return execCatalog(dataDir,
                "UPDATE assets SET latitude = 37.29, longitude = -121.89;"
                "UPDATE assets SET latitude = 37.304, longitude = -121.85 WHERE asset_id = 'f1';"
                "UPDATE assets SET latitude = 40.51218, longitude = -111.47435 WHERE asset_id = 'f2';"
                "UPDATE assets SET latitude = -40, longitude = -120 WHERE asset_id = 'f3';"
                "INSERT INTO asset_details (source_id, asset_id, direction) VALUES ('icloud', 'f1', 0);");
        }));
        const auto map = [&] { return named(f.ui.root, "infoMap"); };
        // The names of the map in front, with the box of each.
        const auto names = [&] {
            QHash<QString, QRectF> boxes;
            auto *front = map()->property("front").value<QQuickItem *>();
            for (QQuickItem *label : allNamed(front, "infoMapName")) {
                for (QQuickItem *part : label->childItems()) {
                    if (part->inherits("QQuickText"))
                        boxes.insert(label->property("labelText").toString(), part->mapRectToItem(map(), part->boundingRect()));
                }
            }
            return boxes;
        };
        // Whether each name is there to be read: pixels of its box have the color of its text, or nearly.
        const auto unreadable = [&] {
            const QImage frame = grabScene(f.ui.window);
            const qreal scale = frame.devicePixelRatio();
            QStringList missing;
            for (QQuickItem *label : allNamed(map()->property("front").value<QQuickItem *>(), "infoMapName")) {
                for (QQuickItem *part : label->childItems()) {
                    if (!part->inherits("QQuickText"))
                        continue;
                    const QColor ink = part->property("color").value<QColor>();
                    const QRectF box = part->mapRectToScene(part->boundingRect());
                    const QRect area = QRectF(box.topLeft() * scale, box.size() * scale).toRect() & frame.rect();
                    int count = 0;
                    for (int y = area.top(); y <= area.bottom(); ++y) {
                        for (int x = area.left(); x <= area.right(); ++x) {
                            const QColor at = frame.pixelColor(x, y);
                            count += qAbs(at.red() - ink.red()) + qAbs(at.green() - ink.green()) + qAbs(at.blue() - ink.blue()) < 60;
                        }
                    }
                    if (count < 20)
                        missing << QString("%1 (%2)").arg(label->property("labelText").toString()).arg(count);
                }
            }
            return missing;
        };
        const auto settled = [&](const char *id) {
            return f.openPhoto(id) && QTest::qWaitFor([&] {
                return map()->property("front").value<QObject *>() == map()->property("next").value<QObject *>();
            });
        };
        // f0 is just west of the point San Jose has on the map, f1 on it, with the cone under the name.
        for (const char *id : {"f0", "f1"}) {
            QVERIFY(settled(id));
            QTRY_VERIFY(names().contains("San Jose") && names().contains("Saratoga"));
            const auto boxes = names();
            QVERIFY(boxes.size() <= 5);
            const QPointF pin(map()->width() / 2, map()->height() / 2);
            // 37.26° N, 122.02° W: west of the photo, and a little south.
            const auto labels = allNamed(map()->property("front").value<QQuickItem *>(), "infoMapName");
            const auto saratoga = std::find_if(labels.begin(), labels.end(), [](auto *l) { return l->property("labelText") == "Saratoga"; });
            const QPointF off = (*saratoga)->mapToItem(map(), QPointF()) - pin;
            QVERIFY2(off.x() < -40 && off.x() > -70 && off.y() > 8 && off.y() < 22, qPrintable(QDebug::toString(off)));
            const QRectF pinBox(pin - QPointF(6, 6), QSizeF(12, 12));
            for (auto a = boxes.cbegin(); a != boxes.cend(); ++a) {
                QVERIFY2(map()->boundingRect().contains(*a), qPrintable(a.key()));
                QVERIFY2(!a->intersects(pinBox), qPrintable(a.key()));
                for (auto b = std::next(a); b != boxes.cend(); ++b)
                    QVERIFY2(!a->intersects(*b), qPrintable(a.key() + " and " + b.key()));
            }
            QVERIFY(f.ui.snapshot(id));
            QVERIFY2(unreadable().isEmpty(), qPrintable(unreadable().join(", ")));
        }
        // Many larger towns are around this small one, all just off the map.
        QVERIFY(settled("f2"));
        QTRY_VERIFY(names().contains("Midway"));
        // In the middle of the ocean there is nothing to name.
        QVERIFY(settled("f3"));
        QTRY_VERIFY(names().isEmpty());
        QVERIFY2(f.ui.warnings.isEmpty(), qPrintable(f.ui.warnings.join('\n')));
    }

    // Where the camera looked, on the map, and the town's other photos: of that day and other years.
    void thePlaceShowsTheDirectionAndLeadsToOtherPhotos() {
        Faces f;
        QVERIFY(f.open("info-place", [](const QString &dataDir) {
            return execCatalog(dataDir,
                "UPDATE assets SET latitude = 38.7139, longitude = -9.1334;"
                "UPDATE assets SET latitude = -40, longitude = -120 WHERE asset_id = 'f3';"
                "INSERT INTO asset_towns SELECT rowid, latitude, longitude, 'Lisbon' FROM assets WHERE asset_id != 'f3';"
                "INSERT INTO asset_details (source_id, asset_id, direction) VALUES ('icloud', 'f0', 90), ('icloud', 'f1', 270);");
        }));
        // The colors of the map beside the pin, east and west, once its tiles are there.
        const auto beside = [&] {
            auto *map = named(f.ui.root, "infoMap");
            const QImage frame = grabScene(f.ui.window);
            const QPointF pin = map->mapToScene(QPointF(map->width() / 2, map->height() / 2));
            const auto at = [&](qreal x) { return frame.pixelColor(((pin + QPointF(x, 0)) * frame.devicePixelRatio()).toPoint()).rgb(); };
            return std::pair(at(24), at(-24));
        };
        const auto settled = [&](const char *id) {
            if (!f.openPhoto(id))
                return beside();
            auto last = beside();
            int same = 0;
            const bool still = QTest::qWaitFor([&] {
                // The last map stays until the tiles of the next one are there.
                auto *map = named(f.ui.root, "infoMap");
                const auto now = beside();
                same = now == last && map->property("front").value<QObject *>() == map->property("next").value<QObject *>() ? same + 1 : 0;
                last = now;
                return same >= 5;
            });
            if (!still)
                qWarning() << "The map never settled for" << id;
            return last;
        };
        const auto none = settled("f2"), west = settled("f1"), east = settled("f0");
        QVERIFY(east.first != none.first && east.second == none.second);
        QVERIFY(west.first == none.first && west.second != none.second);
        QVERIFY(f.ui.snapshot("east"));

        QTRY_COMPARE(allNamed(named(f.ui.root, "infoPanel"), "infoYear").size(), 3);
        QStringList years;
        for (int i = 0; i < 3; ++i)
            years << f.row("infoYear", i)->property("text").toString();
        QCOMPARE(years, (QStringList{"2019", "2021", "2023"}));
        const auto photos = [&] {
            QStringList out;
            for (int i = 0; i < f.ui.backend->totalCount(); ++i)
                out << f.ui.backend->rowModel()->compositeKeyAt(i);
            return out;
        };
        click(f.ui.window, f.row("infoYear", 1));
        QTRY_COMPARE(f.ui.backend->activeView(), QString("search"));
        QTRY_COMPARE(photos(), QStringList{"icloud|o2"});
        f.ui.backend->goBack();
        QTRY_VERIFY(f.ui.backend->viewerOpen());
        QTRY_VERIFY(named(f.ui.root, "infoThatDay")->isVisible());
        click(f.ui.window, named(f.ui.root, "infoThatDay"));
        QTRY_COMPARE(photos(), (QStringList{"icloud|f0", "icloud|f1", "icloud|f2"}));

        // f3 has no town.
        f.ui.backend->goBack();
        QTRY_VERIFY(f.ui.backend->viewerOpen());
        QVERIFY(f.openPhoto("f3"));
        QTRY_VERIFY(!named(f.ui.root, "infoThatDay")->isVisible() && !named(f.ui.root, "infoYears")->isVisible());
        QVERIFY2(f.ui.warnings.isEmpty(), qPrintable(f.ui.warnings.join('\n')));
    }

    // The file's details fold and stay folded; a selection has rows of people, albums and cameras.
    void theFileFoldsAndASelectionHasRows() {
        Faces f;
        QVERIFY(f.open("info-selection", [](const QString &dataDir) {
            return execCatalog(dataDir, "INSERT INTO albums (source_id, album_id, kind, title, item_count) VALUES ('icloud', 'a', 'album', 'Trip', 9);"
                                        "INSERT INTO album_assets (source_id, album_id, asset_id) VALUES ('icloud', 'a', 'f0'), ('icloud', 'a', 'f1');"
                                        "INSERT INTO asset_details (source_id, asset_id, camera_make, camera_model) VALUES ('icloud', 'f0', 'SONY', 'A7');");
        }));
        f.index->nameFace("ben", "f0", kBenFace, {400, 300});
        f.ui.backend->info()->setOpen(true);
        f.ui.backend->setFocusedIndex(0);
        QQuickItem *file = nullptr;
        QTRY_VERIFY((file = named(f.ui.root, "infoFile")) && file->isVisible());
        QQuickItem *details = named(f.ui.root, "infoFileDetails");
        QVERIFY(!details->isVisible());
        // What is read from disk comes above it, and would move it from under the click.
        QTRY_VERIFY(f.shown().value("ready").toBool() && f.row("infoPerson", 0) && f.row("infoAlbum", 0));
        click(f.ui.window, file);
        QTRY_VERIFY(details->isVisible());
        QVERIFY(f.ui.backend->info()->isFileOpen());

        f.ui.backend->toggleSelected(0);
        f.ui.backend->toggleSelected(1);
        QTRY_VERIFY(f.shown().value("multi").toBool() && f.row("infoPerson", 0) && f.row("infoAlbum", 0) && f.row("infoCameraRow", 0));
        QVERIFY(!file->isVisible() && !named(f.ui.root, "infoPlace")->isVisible() && !named(f.ui.root, "infoTextSection")->isVisible());
        QCOMPARE(named(f.row("infoPerson", 0), "count")->property("text").toString(), QString("in 1"));
        QCOMPARE(named(f.row("infoAlbum", 0), "count")->property("text").toString(), QString("all 2"));
        QVERIFY(f.ui.snapshot("several"));
        click(f.ui.window, f.row("infoPerson", 0));
        QTRY_COMPARE(f.ui.backend->activeView(), QString("search"));
        QTRY_COMPARE(f.ui.backend->totalCount(), 1);
        QVERIFY2(f.ui.warnings.isEmpty(), qPrintable(f.ui.warnings.join('\n')));
    }
};

CHITRA_TEST_CLASS(InfoUiTests)

#include "ui_tests_info.moc"
