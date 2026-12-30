// Click-through UI tests: map. Run with `chitra_ui_tests MapUiTests [testFunction...]`.
#include "basemap.h"
#include "ui_test_support.h"
#include "mapcontroller.h"
#include "maptileprovider.h"
#include "search_worker.h"

// Hold tile delivery at the async image boundary, so intermediate frames can be
// checked deterministically without slowing a real renderer or sleeping in tests.
// Responses live on Qt's image-reader thread, which can cancel and delete one at any
// time, so the GUI thread never calls into a response or reads a pointer to one that
// may be gone: it posts the delivery to the response's own thread, under a lock that
// the response's destruction takes too (the #64 race, from the GUI side).
class HeldMapTiles : public QQuickAsyncImageProvider {
public:
    bool hold = false;
    QObject delivery;
    QVector<QPair<quint64, QImage>> pending;

    QQuickImageResponse *requestImageResponse(const QString &id, const QSize &) override {
        auto *response = new chitra::MapTileResponse(nullptr, id);
        quint64 serial = 0;
        {
            QMutexLocker lock(&m_mutex);
            serial = ++m_serial;
            m_alive.insert(serial, response);
        }
        // Runs on the deleting thread before the response's posted events are dropped. Qt
        // keeps this provider alive while any response it made exists.
        QObject::connect(response, &QObject::destroyed, response, [this, serial] {
            QMutexLocker lock(&m_mutex);
            m_alive.remove(serial);
        }, Qt::DirectConnection);
        const int z = id.section('/', 1, 1).toInt();
        QMetaObject::invokeMethod(&delivery, [this, serial, z] {
            QImage image(16, 16, QImage::Format_RGB32);
            image.fill(QColor(z <= 4 ? "#208050" : "#2050d0"));
            if (hold)
                pending.append({serial, image});
            else
                deliver(serial, image);
        }, Qt::QueuedConnection);
        return response;
    }

    void release() {
        hold = false;
        const auto ready = std::exchange(pending, {});
        for (const auto &entry : ready)
            deliver(entry.first, entry.second);
    }

private:
    void deliver(quint64 serial, const QImage &image) {
        QMutexLocker lock(&m_mutex);
        if (chitra::MapTileResponse *response = m_alive.value(serial)) {
            QMetaObject::invokeMethod(response, [response, image] { response->finishWithImage(image); },
                                      Qt::QueuedConnection);
        }
    }

    QMutex m_mutex;
    quint64 m_serial = 0;
    QHash<quint64, chitra::MapTileResponse *> m_alive;
};

class MapUiTests : public UiTestBase {
    Q_OBJECT

private slots:
    // A pin shows its cover around the faces that the index found in it (#843).
    void mapPinCropsAroundTheFaces() {
        UiHarness ui;
        QVERIFY(ui.init("map-focus", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedInfoCatalog(dataDir, rootDir) && giveWideThumbnail(dataDir, rootDir, "info-0");
        }));
        SearchWorker worker(ui.dir.filePath("data"));
        for (const int focus : {-1, 95}) {
            worker.look("info-0", 0, 0, focus, focus);
            click(ui.window, named(ui.root, "navMap"));
            auto *map = ui.backend->mapController();
            QTRY_COMPARE(qobject_cast<QAbstractItemModel *>(map->pinModel())->rowCount(), 1);
            QTRY_VERIFY(named(ui.root, "mapPin_0"));
            QTRY_COMPARE_WITH_TIMEOUT(rightEdgeOf(ui.window, named(named(ui.root, "mapPin_0"), "mapPinPicture")),
                                      QString(focus < 0 ? "#d02040" : "#2040d0"), kWorkerMs);
            click(ui.window, named(ui.root, "navAll"));
            QTRY_COMPARE(ui.backend->activeView(), QString("all"));
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Places opens on the photos and stays there: no tile of another view is drawn first.
    void mapOpensOnThePhotosWithoutAJump() {
        UiHarness ui;
        QVERIFY(ui.init("map-opening", "en", false, [](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            return seedInfoCatalog(dataDir, rootDir) && db.open() && db.setAssetLocation("icloud", "info-0", 38.7, -9.1)
                && db.setAssetLocation("icloud", "info-1", 60.2, 24.9); // apart, so the zoom depends on the size
        }));
        auto *map = ui.backend->mapController();
        auto *tiles = qobject_cast<QAbstractItemModel *>(map->tileModel());
        const auto view = [&] {
            return QString("%1 %2 %3").arg(map->zoom(), 0, 'f', 3).arg(map->centerLat(), 0, 'f', 3).arg(map->centerLon(), 0, 'f', 3);
        };
        // A small library is read before the page has its size. The last visit follows a resize elsewhere.
        for (int visit = 0; visit < 2; ++visit) {
            click(ui.window, named(ui.root, "navMap"));
            QTRY_COMPARE(map->visiblePhotoCount(), 2);
            QVERIFY(!ui.window->grabWindow().isNull());
            auto *page = named(ui.root, "mapViewport");
            QVERIFY(page);
            QTRY_COMPARE(QSizeF(map->viewportWidth(), map->viewportHeight()), QSizeF(page->width(), page->height()));
            const QString opened = view();
            map->fitAllPhotos();
            QCOMPARE(opened, view());
            click(ui.window, named(ui.root, "navAll"));
            QTRY_COMPARE(ui.backend->activeView(), QString("all"));
            const int width = ui.window->width();
            ui.window->resize(width - 250, ui.window->height());
            QTRY_COMPARE(ui.window->contentItem()->width(), qreal(width - 250));
        }
        for (int visit = 0; visit < 2; ++visit) {
            QStringList views;
            const auto drawn = connect(map, &chitra::MapController::viewportChanged, this, [&] {
                if (tiles->rowCount() > 0)
                    views << view();
            });
            // A big library is still being read when the page is there.
            QVERIFY(ui.ioPool->waitForDone(10000));
            QSemaphore busy;
            for (int i = 0; i < 2; ++i)
                ui.ioPool->start([&busy] { busy.acquire(); });
            auto free = qScopeGuard([&] { busy.release(2); ui.ioPool->waitForDone(); });
            click(ui.window, named(ui.root, "navMap"));
            QTRY_VERIFY(named(ui.root, "mapViewport") && named(ui.root, "mapViewport")->width() > 0);
            QVERIFY(!ui.window->grabWindow().isNull()); // laid out and drawn
            QCOMPARE(tiles->rowCount(), 0);
            QVERIFY(map->loading());
            free.dismiss();
            busy.release(2);
            QVERIFY(ui.ioPool->waitForDone(10000));
            QTRY_VERIFY(!map->loading());
            QTRY_VERIFY(map->visiblePhotoCount() > 0);
            QVERIFY(tiles->rowCount() > 0);
            disconnect(drawn);
            views.removeDuplicates();
            QVERIFY2(views.size() == 1, qPrintable(views.join(" | ")));
            map->setCenterAndZoom(-40, 100, 5); // left somewhere else
            click(ui.window, named(ui.root, "navAll"));
            QTRY_COMPARE(ui.backend->activeView(), QString("all"));
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The zoom column stays one clean stack: equal buttons on one axis, each icon's ink
    // centred on its button (font glyphs for + − ◎ sat off-centre and in mixed weights),
    // and the buttons zoom by one level and fit.
    void mapZoomControlsAlignAndWork() {
        UiHarness ui;
        QVERIFY(ui.init("map-zoom-controls", "en", false, seedInfoCatalog));
        click(ui.window, named(ui.root, "navMap"));
        auto *map = ui.backend->mapController();
        QTRY_VERIFY(!map->loading());
        const QStringList names{"mapZoomInButton", "mapZoomOutButton", "mapZoomFitButton"};
        QList<QQuickItem *> buttons;
        for (const QString &name : names) {
            auto *b = named(ui.root, name);
            QVERIFY2(b && b->isVisible(), qPrintable(name));
            buttons << b;
        }
        settle(ui.window);
        const QImage frame = grabScene(ui.window);
        const qreal dpr = frame.devicePixelRatio();
        for (int i = 0; i < buttons.size(); ++i) {
            QQuickItem *b = buttons[i];
            const QRectF r = b->mapRectToScene(QRectF(0, 0, b->width(), b->height()));
            QCOMPARE(r.width(), buttons[0]->width());
            QCOMPARE(r.height(), buttons[0]->height());
            QCOMPARE(r.left(), buttons[0]->mapRectToScene(QRectF(0, 0, 1, 1)).left());
            // Centroid of the icon's ink, weighted by how far each pixel is from the background.
            const QRect px((r.topLeft() * dpr).toPoint(), (r.size() * dpr).toSize());
            const QColor bg = frame.pixelColor(px.left() + 3, px.top() + px.height() / 2);
            double sum = 0, sx = 0, sy = 0;
            for (int y = px.top(); y <= px.bottom(); ++y) {
                for (int x = px.left(); x <= px.right(); ++x) {
                    const QColor c = frame.pixelColor(x, y);
                    const double d = std::abs(c.red() - bg.red()) + std::abs(c.green() - bg.green())
                                     + std::abs(c.blue() - bg.blue());
                    if (d < 90)
                        continue;
                    sum += d;
                    sx += d * (x + 0.5);
                    sy += d * (y + 0.5);
                }
            }
            QVERIFY2(sum > 0, qPrintable(names[i] + " has no visible icon"));
            const QPointF ink(sx / sum / dpr, sy / sum / dpr);
            const QPointF off = ink - r.center();
            QVERIFY2(std::abs(off.x()) <= 0.75 && std::abs(off.y()) <= 0.75,
                     qPrintable(QStringLiteral("%1 icon is %2,%3 px off centre").arg(names[i]).arg(off.x()).arg(off.y())));
        }

        map->setCenterAndZoom(0, 0, 4);
        click(ui.window, buttons[0]);
        QTRY_VERIFY(std::abs(map->zoom() - 5) < 0.001);
        click(ui.window, buttons[1]);
        QTRY_VERIFY(std::abs(map->zoom() - 4) < 0.001);
        map->fitAllPhotos();
        const double fitZoom = map->zoom();
        const double fitLon = map->centerLon();
        map->setCenterAndZoom(-60, 120, 3);
        click(ui.window, buttons[2]);
        QTRY_VERIFY(std::abs(map->zoom() - fitZoom) < 0.001 && std::abs(map->centerLon() - fitLon) < 0.001);
        QVERIFY(ui.snapshot("zoom-controls"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void mapWheelZoomKeepsPixelsWhileReplacementTilesWait() {
        UiHarness ui;
        QVERIFY(ui.init("map-zoom", "en", false, seedInfoCatalog));
        // Replace only the tile image boundary; exercise the production controller,
        // delegate lifecycle and real window input unchanged.
        ui.backend->detachMapTileProvider();
        ui.engine.removeImageProvider("maptile");
        auto *tiles = new HeldMapTiles;
        ui.engine.addImageProvider("maptile", tiles);
        click(ui.window, named(ui.root, "navMap"));
        auto *map = ui.backend->mapController();
        QTRY_VERIFY(!map->loading());
        map->setCenterAndZoom(0, 0, 4.4);
        auto *layer = named(ui.root, "mapTileLayer");
        auto *surface = named(ui.root, "mapPanArea");
        QVERIFY(layer && surface);
        const auto settled = [&] {
            int count = 0;
            for (auto *child : layer->childItems()) {
                if (!child->inherits("QQuickImage"))
                    continue;
                ++count;
                if (child->property("tileRetained").toBool() || child->property("status").toInt() != 1)
                    return false;
            }
            return count > 0;
        };
        QTRY_VERIFY(settled());
        const QPointF sampleLocal(surface->width() / 3, surface->height() / 3);
        const QPointF sampleScene = surface->mapToScene(sampleLocal);
        const auto pixel = [&] {
            const QImage frame = grabScene(ui.window);
            return frame.pixelColor((sampleScene * frame.devicePixelRatio()).toPoint());
        };
        QCOMPARE(pixel(), QColor("#208050"));
        QPointer<QQuickItem> outgoing;
        for (auto *child : layer->childItems()) {
            if (child->inherits("QQuickImage") && child->x() >= 0 && child->x() < layer->width()
                    && child->y() >= 0 && child->y() < layer->height()) {
                outgoing = child;
                break;
            }
        }
        QVERIFY(outgoing);
        tiles->hold = true;
        wheel(ui.window, surface, 120);
        QVERIFY(std::abs(map->zoom() - 4.7) < 0.001);
        QVERIFY(outgoing && outgoing->property("tileRetained").toBool());
        QCOMPARE(outgoing->property("status").toInt(), 1);
        QTRY_VERIFY(!tiles->pending.isEmpty());
        QCOMPARE(pixel(), QColor("#208050")); // no background while the next level waits
        wheel(ui.window, surface, 480);
        wheel(ui.window, surface, -120);
        QSet<int> levels;
        for (auto *child : layer->childItems()) {
            if (child->inherits("QQuickImage"))
                levels.insert(child->property("tileZ").toInt());
        }
        QVERIFY(levels.size() <= 2); // repeated input cannot accumulate outgoing layers
        QCOMPARE(pixel(), QColor("#208050"));
        QTRY_VERIFY(!tiles->pending.isEmpty());
        tiles->release();
        QTRY_VERIFY(settled());
        QCOMPARE(pixel(), QColor("#2050d0"));
        QVERIFY(!outgoing); // old texture is released after replacement
        QVERIFY(ui.snapshot("replacement-ready"));

        // One-world zoom-out must keep both partial copies of an edge tile;
        // independently wrapping each retained tile collapses them onto one side.
        // The zoom floor fills the larger side, so a map taller than 1024 (a tall native window)
        // would stop above one world.
        ui.window->resize(ui.window->width() + 1024 - qRound(surface->width()), qMin(ui.window->height(), 900));
        QTRY_COMPARE(qRound(surface->width()), 1024);
        QTRY_VERIFY(surface->height() <= 1024);
        map->setCenterAndZoom(0, 22, 2.51);
        QTRY_VERIFY(settled());
        tiles->hold = true;
        wheel(ui.window, surface, -480);
        QCOMPARE(map->zoom(), 2.0);
        QTRY_VERIFY(!tiles->pending.isEmpty());
        const QPointF rightEdge = surface->mapToScene(QPointF(1023, surface->height() / 2));
        const QImage transition = grabScene(ui.window);
        QCOMPARE(transition.pixelColor((rightEdge * transition.devicePixelRatio()).toPoint()), QColor("#208050"));
        tiles->release();
        QTRY_VERIFY(settled());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Zooming in and immediately reversing while replacement tiles are still loading (e.g. 4.0 -> 5.0 -> 4.6)
    // must keep the captured edge fallback delegates alive so viewport edges never flash the ocean backdrop.
    void mapZoomReversalKeepsEdgeFallbackDelegatesAlive() {
        UiHarness ui;
        QVERIFY(ui.init("map-zoom-reversal", "en", false, seedInfoCatalog));
        ui.backend->detachMapTileProvider();
        ui.engine.removeImageProvider("maptile");
        auto *tiles = new HeldMapTiles;
        ui.engine.addImageProvider("maptile", tiles);
        click(ui.window, named(ui.root, "navMap"));
        auto *map = ui.backend->mapController();
        QTRY_VERIFY(!map->loading());
        auto *layer = named(ui.root, "mapTileLayer");
        auto *surface = named(ui.root, "mapPanArea");
        QVERIFY(layer && surface);
        QTRY_VERIFY(surface->width() > 0 && surface->height() > 0);
        const auto settled = [&] {
            int count = 0;
            for (auto *child : layer->childItems()) {
                if (!child->inherits("QQuickImage"))
                    continue;
                ++count;
                if (child->property("tileRetained").toBool() || child->property("status").toInt() != 1)
                    return false;
            }
            return count > 0;
        };
        map->setCenterAndZoom(0, 0, 4.0);
        QTRY_VERIFY(settled());
        const QPointF edgeLocal(12.0, surface->height() * 0.5);
        const QPointF edgeScene = surface->mapToScene(edgeLocal);
        const auto edgePixel = [&] {
            const QImage frame = grabScene(ui.window);
            return frame.pixelColor((edgeScene * frame.devicePixelRatio()).toPoint());
        };
        QCOMPARE(edgePixel(), QColor("#208050"));

        QPointer<QQuickItem> edgeDelegate;
        for (auto *child : layer->childItems()) {
            if (!child->inherits("QQuickImage"))
                continue;
            const QRectF bounds(child->x(), child->y(), child->width(), child->height());
            if (bounds.contains(edgeLocal)) {
                edgeDelegate = child;
                break;
            }
        }
        QVERIFY(edgeDelegate);

        tiles->hold = true;
        map->setCenterAndZoom(0, 0, 5.0);
        QVERIFY2(edgeDelegate, "edge fallback delegate was destroyed on zoom-in");
        QVERIFY(edgeDelegate->property("tileRetained").toBool());
        QCOMPARE(edgeDelegate->property("status").toInt(), 1);

        // Reverse zoom while tileZ remains 5 and z=5 tiles are still held.
        map->setCenterAndZoom(0, 0, 4.6);
        QVERIFY2(edgeDelegate, "edge fallback delegate was destroyed during zoom reversal");
        QVERIFY(edgeDelegate->property("tileRetained").toBool());
        QCOMPARE(edgeDelegate->property("status").toInt(), 1);
        QCOMPARE(edgePixel(), QColor("#208050"));

        tiles->release();
        QTRY_VERIFY(settled());
        QCOMPARE(edgePixel(), QColor("#2050d0"));
        QVERIFY(!edgeDelegate);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // An odd-sized map centred on (0, 0) puts shared tile edges exactly on half pixels. The two
    // tiles compute that edge separately, and must not round apart and show the map behind (#298).
    void mapTilesLeaveNoSeamOnHalfPixelEdges() {
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        UiHarness ui;
        QVERIFY(ui.init("map-tile-seam", "en", false, seedInfoCatalog));
        ui.backend->detachMapTileProvider();
        ui.engine.removeImageProvider("maptile");
        ui.engine.addImageProvider("maptile", new HeldMapTiles);
        click(ui.window, named(ui.root, "navMap"));
        auto *map = ui.backend->mapController();
        QTRY_VERIFY(!map->loading());
        auto *layer = named(ui.root, "mapTileLayer");
        auto *surface = named(ui.root, "mapPanArea");
        QVERIFY(layer && surface);
        // The map can have loaded before its page is laid out: a size of 0 here made the
        // window, and so the surface, far larger than asked for.
        QTRY_VERIFY(surface->width() > 0 && surface->height() > 0);
        ui.window->resize(ui.window->width() + 899 - qRound(surface->width()),
                          ui.window->height() + 599 - qRound(surface->height()));
        QTRY_COMPARE(qRound(surface->width()), 899);
        QTRY_COMPARE(qRound(surface->height()), 599);
        map->setCenterAndZoom(0, 0, 4.4);
        QList<QQuickItem *> tiles;
        const auto settled = [&] {
            tiles.clear();
            for (auto *child : layer->childItems()) {
                if (!child->inherits("QQuickImage"))
                    continue;
                if (child->property("tileRetained").toBool() || child->property("status").toInt() != 1)
                    return false;
                tiles << child;
            }
            return !tiles.isEmpty();
        };
        QTRY_VERIFY(settled());

        const auto onHalfPixel = [&](const char *property) {
            return std::any_of(tiles.cbegin(), tiles.cend(), [&](QQuickItem *tile) {
                const double v = tile->property(property).toDouble();
                return std::abs(v - std::floor(v) - 0.5) < 1e-6;
            });
        };
        QVERIFY(onHalfPixel("screenX"));
        QVERIFY(onHalfPixel("screenY"));

        // Every tile reaches its right and lower neighbour.
        int pairs = 0;
        for (QQuickItem *a : tiles) {
            for (QQuickItem *b : tiles) {
                const int dx = qRound((b->property("screenX").toDouble() - a->property("screenX").toDouble())
                                      / a->property("tileSize").toDouble());
                const int dy = qRound((b->property("screenY").toDouble() - a->property("screenY").toDouble())
                                      / a->property("tileSize").toDouble());
                const bool right = dx == 1 && dy == 0;
                if (!right && !(dx == 0 && dy == 1))
                    continue;
                ++pairs;
                const qreal end = right ? a->x() + a->width() : a->y() + a->height();
                const qreal start = right ? b->x() : b->y();
                QVERIFY2(end >= start, qPrintable(QStringLiteral("%1 ends at %2, %3 starts at %4")
                                                      .arg(a->objectName()).arg(end).arg(b->objectName()).arg(start)));
            }
        }
        QVERIFY(pairs > 0);

        // Rendered pixels along one row and one column of the whole surface. Labels and pins may
        // cover some, so look for the colour behind the tiles rather than for tile colour only.
        settle(ui.window);
        const QImage frame = grabScene(ui.window);
        const qreal dpr = frame.devicePixelRatio();
        auto *view = surface->parentItem();
        while (view && !view->property("oceanColor").isValid())
            view = view->parentItem();
        QVERIFY(view);
        const QColor behind = view->property("oceanColor").value<QColor>();
        const QPointF origin = surface->mapToScene(QPointF(0, 0)) * dpr;
        const QSize size = (QSizeF(surface->width(), surface->height()) * dpr).toSize();
        const auto scan = [&](const QPoint &start, const QPoint &step, int length) {
            int tile = 0;
            for (int i = 0; i < length; ++i) {
                const QPoint p = start + step * i;
                const QColor c = frame.pixelColor(p);
                QVERIFY2(c != behind, qPrintable(QStringLiteral("map background at device pixel %1,%2")
                                                     .arg(p.x()).arg(p.y())));
                tile += c == QColor("#208050");
            }
            qInfo("scan: %d of %d pixels are tile colour", tile, length);
            QVERIFY(tile > length * 3 / 4);
        };
        scan(QPoint(qRound(origin.x()), qRound(origin.y()) + size.height() / 3), QPoint(1, 0), size.width());
        if (QTest::currentTestFailed())
            return;
        scan(QPoint(qRound(origin.x()) + size.width() / 3, qRound(origin.y())), QPoint(0, 1), size.height());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void mapVerticalDragNeverExposesOutsideWorldPixels() {
        UiHarness ui;
        QVERIFY(ui.init("map-vertical-bounds", "en", false, seedInfoCatalog));
        ui.backend->detachMapTileProvider();
        ui.engine.removeImageProvider("maptile");
        ui.engine.addImageProvider("maptile", new HeldMapTiles);
        click(ui.window, named(ui.root, "navMap"));
        auto *map = ui.backend->mapController();
        QTRY_VERIFY(!map->loading());
        map->setCenterAndZoom(0, 0, 2);
        auto *surface = named(ui.root, "mapPanArea");
        auto *layer = named(ui.root, "mapTileLayer");
        QVERIFY(surface && layer);
        const auto ready = [&] {
            int count = 0;
            for (auto *child : layer->childItems()) {
                if (child->inherits("QQuickImage")) {
                    ++count;
                    if (child->property("status").toInt() != 1)
                        return false;
                }
            }
            return count > 0;
        };
        QTRY_VERIFY(ready());
        for (const bool north : {true, false}) {
            const QPoint top = surface->mapToScene(QPointF(surface->width() / 3, 10)).toPoint();
            const QPoint bottom = surface->mapToScene(QPointF(surface->width() / 3, surface->height() - 10)).toPoint();
            QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, north ? top : bottom);
            QTest::mouseMove(ui.window, north ? bottom : top);
            QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, north ? bottom : top);
            QTRY_VERIFY(ready());
            const QImage frame = grabScene(ui.window);
            QCOMPARE(frame.pixelColor((QPointF(top) * frame.devicePixelRatio()).toPoint()), QColor("#208050"));
            QCOMPARE(frame.pixelColor((QPointF(bottom) * frame.devicePixelRatio()).toPoint()), QColor("#208050"));
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // `chitra show` (#18): the photo asked for opens over whatever is on screen, and Escape
    // goes back to it.
    void showRequestOpensThatPhoto() {
        UiHarness ui;
        QVERIFY(ui.init("show", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            QDir().mkpath(QDir(rootDir).filePath("cache/display"));
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            const QColor colors[] = {QColor("#e8590c"), QColor("#1971c2"), QColor("#2f9e44")};
            const QString sources[] = {"icloud", "icloud", "icloud_shared"};
            const QString ids[] = {"red", "blue", "shared"};
            QVector<chitra::LightAsset> library, shared;
            for (int i = 0; i < 3; ++i) {
                db.upsertSource({sources[i], sources[i], sources[i], "{}", 0, 0});
                const QString file = "display/" + ids[i] + ".png";
                chitra::LightAsset a;
                a.sourceId = sources[i];
                a.assetId = ids[i];
                a.filename = ids[i] + ".JPG";
                a.localDay = 20260710;
                a.captureEpochMs = 1783641600000LL - i * 1000;
                a.width = 400;
                a.height = 300;
                if (!saveSolidPng(QDir(rootDir).filePath("cache/" + file), colors[i], 400, 300)
                    || !db.recordCacheEntry(a.compositeKey(), chitra::CacheTier::Display, file, 1024, 1000)
                    || !db.recordCacheEntry(a.compositeKey(), chitra::CacheTier::Thumb, file, 1024, 1000))
                    return false;
                (i < 2 ? library : shared).push_back(a);
            }
            return fixtures::seedAssets(db, "icloud", library) && fixtures::seedAssets(db, "icloud_shared", shared);
        }));
        chitra::SingleInstance instance; // not on the bus: the request arrives as the bus delivers it
        ui.backend->serve(&instance);
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        const auto shows = [&](const QString &id, const QColor &color) {
            if (!ui.backend->viewerOpen() || ui.backend->viewerAsset().value("assetId").toString() != id)
                return false;
            const QImage frame = grabScene(ui.window);
            const QColor c = frame.pixelColor(frame.width() / 2, frame.height() / 2);
            return std::abs(c.red() - color.red()) < 12 && std::abs(c.green() - color.green()) < 12
                && std::abs(c.blue() - color.blue()) < 12;
        };

        instance.handleOpen({"file:///tmp/other.jpg"}, {});
        QVERIFY(!ui.backend->viewerOpen());
        instance.handleOpen({chitra::showUri("icloud|gone")}, {});
        QVERIFY(!ui.backend->viewerOpen());

        // From a view the photo isn't in.
        ui.backend->setView("favorites");
        instance.handleOpen({chitra::showUri("icloud|blue")}, {});
        QTRY_VERIFY(shows("blue", QColor("#1971c2")));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QCOMPARE(ui.backend->activeView(), QString("favorites"));

        // Over an open photo, and over a slideshow, which ends. Shared Albums' photos too.
        ui.backend->setView("all");
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        ui.backend->openViewer(0);
        QTRY_VERIFY(shows("red", QColor("#e8590c")));
        ui.backend->startSlideshow();
        QVERIFY(ui.backend->slideshowRunning());
        instance.handleOpen({chitra::showUri("icloud_shared|shared")}, {});
        QTRY_VERIFY(shows("shared", QColor("#2f9e44")));
        QVERIFY(!ui.backend->slideshowRunning());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(shows("red", QColor("#e8590c")));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());

        // One request after another: back through each, also across a change of view.
        instance.handleOpen({chitra::showUri("icloud|blue")}, {});
        instance.handleOpen({chitra::showUri("icloud_shared|shared")}, {});
        QTRY_VERIFY(shows("shared", QColor("#2f9e44")));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(shows("blue", QColor("#1971c2")));
        ui.backend->setView("favorites");
        QTRY_VERIFY(!ui.backend->viewerOpen());
        ui.backend->goBack();
        QTRY_VERIFY(shows("blue", QColor("#1971c2")));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void mapViewClusterZoomDrawerAndViewerRoundTrip() {
        UiHarness ui;
        QVERIFY(ui.init("map", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            const QString cacheDir = QDir(rootDir).filePath("cache");
            QDir().mkpath(cacheDir);
            const QString sfPath1 = QDir(cacheDir).filePath("thumbs/sf/01/sf1.png");
            const QString sfPath2 = QDir(cacheDir).filePath("thumbs/sf/02/sf2.png");
            const QString tkPath = QDir(cacheDir).filePath("thumbs/tk/01/tk1.png");
            QDir().mkpath(QFileInfo(sfPath1).absolutePath());
            QDir().mkpath(QFileInfo(sfPath2).absolutePath());
            QDir().mkpath(QFileInfo(tkPath).absolutePath());
            if (!saveSolidPng(sfPath1, QColor("#e8590c"), 160, 120)
                || !saveSolidPng(sfPath2, QColor("#1971c2"), 160, 120)
                || !saveSolidPng(tkPath, QColor("#2f9e44"), 160, 120)) {
                return false;
            }

            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0});

            auto mk = [](const QString &aid, const QString &fname, const QString &cs, int day, qint64 ts) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = aid;
                a.filename = fname;
                a.thumbChecksum = cs;
                a.editedChecksum = cs;
                a.localDay = day;
                a.captureEpochMs = ts;
                a.width = 160;
                a.height = 120;
                return a;
            };
            fixtures::seedAssets(db, "icloud", {
                mk("sf-1", "GOLDEN_GATE.JPG", "cs-sf1", 20260710, 1783641600000LL),
                mk("sf-2", "FERRY_BLDG.JPG", "cs-sf2", 20260709, 1783555200000LL),
                mk("tk-1", "SHIBUYA.JPG", "cs-tk1", 20260708, 1783468800000LL),
            });
            db.setAssetLocation("icloud", "sf-1", 37.8199, -122.4783);
            db.setAssetLocation("icloud", "sf-2", 37.7955, -122.3937);
            db.setAssetLocation("icloud", "tk-1", 35.6595, 139.7004);

            db.recordCacheEntry("cs-sf1", chitra::CacheTier::Thumb, "thumbs/sf/01/sf1.png", 1024, 1000);
            db.recordCacheEntry("icloud|sf-1", chitra::CacheTier::Display, "thumbs/sf/01/sf1.png", 1024, 1000);
            db.recordCacheEntry("cs-sf2", chitra::CacheTier::Thumb, "thumbs/sf/02/sf2.png", 1024, 1000);
            db.recordCacheEntry("icloud|sf-2", chitra::CacheTier::Display, "thumbs/sf/02/sf2.png", 1024, 1000);
            db.recordCacheEntry("cs-tk1", chitra::CacheTier::Thumb, "thumbs/tk/01/tk1.png", 1024, 1000);
            db.recordCacheEntry("icloud|tk-1", chitra::CacheTier::Display, "thumbs/tk/01/tk1.png", 1024, 1000);
            return true;
        }));

        // MapView Loader MUST be inactive at startup (zero startup cost!)
        auto *mapLoader = named(ui.root, "mapViewLoader");
        QVERIFY(mapLoader != nullptr);
        QVERIFY(!mapLoader->property("active").toBool());
        QTRY_COMPARE(ui.backend->geoCount(), 3);

        // Click Places in sidebar -> Loader activates, geo photos load and render as clustered pins!
        click(ui.window, named(ui.root, "navMap"));
        QTRY_COMPARE(ui.backend->activeView(), QString("map"));
        QTRY_VERIFY(mapLoader->property("active").toBool());
        QTRY_COMPARE(ui.backend->mapController()->totalGeoCount(), 3);
        QTRY_VERIFY(named(ui.root, "mapViewport") != nullptr);

        // Frame North America / Pacific view so SF (2 photos) is a cluster and Tokyo (1 photo) is a single pin
        ui.backend->mapController()->setCenterAndZoom(36.0, -170.0, 2.0);
        QTRY_COMPARE(qobject_cast<QAbstractItemModel *>(ui.backend->mapController()->pinModel())->rowCount(), 2);
        QTRY_VERIFY(named(ui.root, "mapPin_0") != nullptr);
        QTRY_VERIFY(named(ui.root, "mapPin_1") != nullptr);

        // Wait for bundled offline basemap tiles to finish rendering asynchronously.
        auto *tileLayer = named(ui.root, "mapTileLayer");
        QVERIFY(tileLayer != nullptr);
        auto allTilesReady = [tileLayer]() {
            int count = 0;
            for (QQuickItem *child : tileLayer->childItems()) {
                if (child->inherits("QQuickImage")) {
                    ++count;
                    if (child->property("status").toInt() != 1)
                        return false;
                }
            }
            return count > 0;
        };
        QTRY_VERIFY_WITH_TIMEOUT(allTilesReady(), 10000);

        // Verify attribution badge shows Natural Earth · GeoNames, and scale bar & crisp
        // screen-space labels are present.
        auto *attrLabel = named(ui.root, "mapAttributionLabel");
        QVERIFY(attrLabel != nullptr);
        QCOMPARE(attrLabel->property("text").toString(), QString("Natural Earth · GeoNames"));
        auto *labelLayer = named(ui.root, "mapLabelLayer");
        QVERIFY(labelLayer != nullptr);
        QTRY_VERIFY(labelLayer->childItems().size() > 5);
        auto *scaleBar = named(ui.root, "mapScaleBar");
        QVERIFY(scaleBar != nullptr && scaleBar->isVisible());

        // Verify rendered map viewport actually contains refined dark bathymetry ocean & land pixels!
        auto *viewport = named(ui.root, "mapViewport");
        QVERIFY(viewport != nullptr);
        const double viewportHeightBeforeDrawer = viewport->height();
        {
            const QImage frame = grabScene(ui.window);
            const QPointF vpTopLeft = viewport->mapToScene(QPointF(0, 0));
            const qreal dpr = frame.devicePixelRatio();
            const QRect vpRect(int(vpTopLeft.x() * dpr), int(vpTopLeft.y() * dpr),
                               int(viewport->width() * dpr), int(viewport->height() * dpr));
            const QRect clamped = vpRect.intersected(frame.rect());
            int oceanHits = 0;
            int landHits = 0;
            const QColor expectedOcean("#0E1622");
            const QColor expectedLand("#232A32");
            for (int y = clamped.top(); y < clamped.bottom(); y += 4) {
                for (int x = clamped.left(); x < clamped.right(); x += 4) {
                    const QColor c = frame.pixelColor(x, y);
                    if (std::abs(c.red() - expectedOcean.red()) <= 10
                        && std::abs(c.green() - expectedOcean.green()) <= 12
                        && std::abs(c.blue() - expectedOcean.blue()) <= 16) {
                        ++oceanHits;
                    } else if (std::abs(c.red() - expectedLand.red()) <= 8
                               && std::abs(c.green() - expectedLand.green()) <= 8
                               && std::abs(c.blue() - expectedLand.blue()) <= 8) {
                        ++landHits;
                    }
                }
            }
            QVERIFY2(oceanHits > 50 && landHits > 50,
                     qPrintable(QString("Expected offline basemap ocean (%1) and land (%2) pixels in mapViewport")
                                    .arg(oceanHits)
                                    .arg(landHits)));
        }
        QVERIFY(ui.snapshot("map-overview"));

        // Find the SF cluster pin (count == 2) and click it via real window mouse click!
        QQuickItem *sfClusterPin = nullptr;
        for (int i = 0; i < 2; ++i) {
            auto *pin = named(ui.root, QString("mapPin_%1").arg(i));
            if (pin && pin->property("pinCount").toInt() == 2)
                sfClusterPin = pin;
        }
        QVERIFY(sfClusterPin != nullptr);
        const double zoomBeforeClick = ui.backend->mapController()->zoom();
        click(ui.window, sfClusterPin);

        // Clicking cluster zooms in AND opens the overlay photo tray titled "San Francisco"
        // WITHOUT resizing mapViewport (zero jump/flicker)!
        QTRY_VERIFY(ui.backend->mapController()->zoom() > zoomBeforeClick + 4.0);
        QTRY_VERIFY(ui.backend->mapController()->drawerOpen());
        QCOMPARE(ui.backend->mapController()->drawerTitle(), QString("San Francisco"));
        QCOMPARE(viewport->height(), viewportHeightBeforeDrawer);
        QTRY_COMPARE(ui.backend->mapController()->drawerPhotos().size(), 2);
        auto *drawerTile0 = named(ui.root, "mapDrawerTile_0");
        QTRY_VERIFY(drawerTile0 != nullptr);
        QTRY_VERIFY(named(ui.root, "mapDrawerTile_1") != nullptr);

        // Emitting unrelated assetThumbReady must NOT bump drawerTile_0's thumbRetryRev (no flicker!).
        const int retryBefore = drawerTile0->property("thumbRetryRev").toInt();
        emit ui.backend->assetThumbReady(QStringLiteral("icloud|unrelated-key"));
        QCoreApplication::processEvents();
        QCOMPARE(drawerTile0->property("thumbRetryRev").toInt(), retryBefore);

        QTRY_VERIFY_WITH_TIMEOUT(allTilesReady(), 10000);
        QVERIFY(ui.snapshot("map-cluster-drawer"));

        // Click second photo in drawer (FERRY_BLDG.JPG) -> opens full-screen Viewer on that exact photo!
        click(ui.window, named(ui.root, "mapDrawerTile_1"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("FERRY_BLDG.JPG"));
        auto *viewerImg = named(ui.root, "viewerImage");
        QVERIFY(viewerImg != nullptr);
        QTRY_COMPARE(viewerImg->property("status").toInt(), 1);

        // Pressing Left steps within the cluster to GOLDEN_GATE.JPG
        pressKey(ui.window, Qt::Key_Left);
        QTRY_COMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("GOLDEN_GATE.JPG"));

        // Pressing Esc closes Viewer and returns directly to Map view with drawer intact!
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QCOMPARE(ui.backend->activeView(), QString("map"));
        QVERIFY(ui.backend->mapController()->drawerOpen());

        // Pressing Esc again closes the cluster drawer
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->mapController()->drawerOpen());

        // Switching back to All Photos unloads MapView Loader and frees geo memory
        click(ui.window, named(ui.root, "navAll"));
        QTRY_COMPARE(ui.backend->activeView(), QString("all"));
        QTRY_VERIFY(!mapLoader->property("active").toBool());
        QCOMPARE(ui.backend->mapController()->totalGeoCount(), 0);

        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Panning and zooming move the pins that are on the map. Rebuilding them made every photo
    // on the map blink, and cost more than the rest of the frame (#854).
    void mapPinsStayAliveWhilePanningAndZooming() {
        UiHarness ui;
        QVERIFY(ui.init("map-pins", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            const QString thumb = QDir(rootDir).filePath("cache/thumbs/pin.png");
            QDir().mkpath(QFileInfo(thumb).absolutePath());
            if (!saveSolidPng(thumb, QColor("#e8590c"), 160, 120))
                return false;
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0});
            const struct {
                const char *id;
                double lat, lon;
            } places[] = {{"sf-1", 37.8199, -122.4783}, {"sf-2", 37.7955, -122.3937}, {"denver", 39.7392, -104.9903},
                          {"chicago", 41.8781, -87.6298}, {"new-york", 40.7128, -74.0060}};
            QVector<chitra::LightAsset> assets;
            for (const auto &place : places) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = place.id;
                a.filename = a.assetId + ".JPG";
                a.thumbChecksum = "cs-pin";
                a.localDay = 20260710;
                a.captureEpochMs = 1783641600000LL - assets.size() * 1000;
                a.width = 160;
                a.height = 120;
                assets.push_back(a);
            }
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            for (const auto &place : places) {
                if (!db.setAssetLocation("icloud", place.id, place.lat, place.lon))
                    return false;
            }
            return db.recordCacheEntry("cs-pin", chitra::CacheTier::Thumb, "thumbs/pin.png", 1024, 1000);
        }));
        useDefaultWindowSize(ui.window);
        click(ui.window, named(ui.root, "navMap"));
        auto *map = ui.backend->mapController();
        QTRY_COMPARE(map->totalGeoCount(), 5);
        QTRY_VERIFY(named(ui.root, "mapPanArea"));
        settle(ui.window);
        map->setCenterAndZoom(39.5, -98.0, 4.0);

        struct Pin {
            QPointer<QQuickItem> item;
            QPointer<QQuickItem> image;
            QString key;
            QPointF tip; // the point on the map it marks
        };
        const auto keyOf = [](QQuickItem *pin) { return pin->property("pinKey").toString(); };
        const auto tipOf = [](QQuickItem *pin) { return QPointF(pin->x() + pin->width() / 2, pin->y() + pin->height()); };
        const auto shownPins = [&] {
            QVector<Pin> pins;
            for (int i = 0; auto *pin = named(ui.root, QString("mapPin_%1").arg(i)); ++i)
                pins.push_back({pin, findItem(pin, [](QQuickItem *item) { return item->inherits("QQuickImage"); }),
                                keyOf(pin), tipOf(pin)});
            return pins;
        };
        const auto thumbsReady = [&] {
            const auto pins = shownPins();
            return pins.size() == 4 && std::all_of(pins.begin(), pins.end(), [](const Pin &pin) {
                return pin.image && pin.image->property("status").toInt() == 1;
            });
        };
        QTRY_VERIFY(thumbsReady());

        // Every pin is the same item, of the same photo, still showing it, and has moved to `moved(tip)`.
        const auto verifySamePins = [&](const QVector<Pin> &before, const std::function<QPointF(QPointF)> &moved) {
            QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
            QCoreApplication::processEvents();
            for (const Pin &pin : before) {
                QVERIFY2(pin.item, qPrintable("The pin was destroyed: " + pin.key));
                QCOMPARE(keyOf(pin.item), pin.key);
                QVERIFY(pin.image);
                QCOMPARE(pin.image->property("status").toInt(), 1);
                const QPointF off = tipOf(pin.item) - moved(pin.tip);
                QVERIFY2(std::abs(off.x()) <= 1.5 && std::abs(off.y()) <= 1.5,
                         qPrintable(QString("%1 is off by %2, %3").arg(pin.key).arg(off.x()).arg(off.y())));
            }
            QCOMPARE(shownPins().size(), before.size());
        };

        auto *surface = named(ui.root, "mapPanArea");
        // Below the pins, which take a press themselves.
        const QPoint start = surface->mapToScene(QPointF(surface->width() / 2, surface->height() * 0.8)).toPoint();
        const QPoint drag(36, -24);
        QVector<Pin> before = shownPins();
        QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, start);
        for (int i = 1; i <= 4; ++i)
            QTest::mouseMove(ui.window, start + drag * i / 4);
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, start + drag);
        verifySamePins(before, [&](QPointF tip) { return tip + drag; });
        if (QTest::currentTestFailed())
            return;

        // One notch of the wheel, at a zoom where it splits and merges nothing.
        before = shownPins();
        const double zoom = map->zoom();
        const QPointF anchor = surface->mapFromScene(QPointF(start));
        wheelAt(ui.window, start, 120);
        QVERIFY(map->zoom() > zoom);
        const double scale = std::pow(2.0, map->zoom() - zoom);
        verifySamePins(before, [&](QPointF tip) { return anchor + (tip - anchor) * scale; });
        if (QTest::currentTestFailed())
            return;

        // A pin whose thumbnail came late asks for it again, at an address the provider still reads.
        const Pin retried = shownPins().first();
        retried.item->setProperty("thumbRetryRev", 1);
        const QString address = retried.image->property("source").toString();
        QVERIFY2(address.contains("?c=") && address.endsWith("&v=1"), qPrintable(address));
        QTRY_COMPARE(retried.image->property("status").toInt(), 1);
        const QImage shown = ui.window->grabWindow();
        const QPointF middle = retried.image->mapToScene(QPointF(retried.image->width() / 2, retried.image->height() / 2));
        const QColor photo = shown.pixelColor((middle * shown.devicePixelRatio()).toPoint());
        QVERIFY2(photo.red() > 200 && photo.green() > 60 && photo.green() < 120 && photo.blue() < 60, qPrintable(photo.name()));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void mapViewLightThemeBasemap() {
        UiHarness ui;
        QVERIFY(ui.init("map-light", "en", /*light=*/true, [&](const QString &dataDir, const QString &rootDir) {
            const QString cacheDir = QDir(rootDir).filePath("cache");
            QDir().mkpath(cacheDir);
            const QString sfPath = QDir(cacheDir).filePath("thumbs/sf/01/sf1.png");
            QDir().mkpath(QFileInfo(sfPath).absolutePath());
            if (!saveSolidPng(sfPath, QColor("#e8590c"), 160, 120))
                return false;

            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0});
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = "sf-1";
            a.filename = "SF.JPG";
            a.thumbChecksum = "cs-sf1";
            a.editedChecksum = "cs-sf1";
            a.localDay = 20260710;
            a.captureEpochMs = 1783641600000LL;
            a.width = 160;
            a.height = 120;
            fixtures::seedAssets(db, "icloud", {a});
            db.setAssetLocation("icloud", "sf-1", 37.7749, -122.4194);
            db.recordCacheEntry("cs-sf1", chitra::CacheTier::Thumb, "thumbs/sf/01/sf1.png", 1024, 1000);
            return true;
        }));

        click(ui.window, named(ui.root, "navMap"));
        QTRY_COMPARE(ui.backend->activeView(), QString("map"));
        QTRY_VERIFY(named(ui.root, "mapViewport") != nullptr);
        QTRY_COMPARE(ui.backend->mapController()->totalGeoCount(), 1);

        // Frame California & West Coast at state + city zoom (z=6.2) in light theme.
        ui.backend->mapController()->setCenterAndZoom(37.5, -121.0, 6.2);
        auto *tileLayer = named(ui.root, "mapTileLayer");
        QVERIFY(tileLayer != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(([tileLayer]() {
            int count = 0;
            for (QQuickItem *child : tileLayer->childItems()) {
                if (child->inherits("QQuickImage")) {
                    ++count;
                    if (child->property("status").toInt() != 1)
                        return false;
                }
            }
            return count > 0;
        })(), 10000);

        auto *viewport = named(ui.root, "mapViewport");
        const QImage frame = grabScene(ui.window);
        const QPointF vpTopLeft = viewport->mapToScene(QPointF(0, 0));
        const qreal dpr = frame.devicePixelRatio();
        const QRect clamped = QRect(int(vpTopLeft.x() * dpr), int(vpTopLeft.y() * dpr),
                                    int(viewport->width() * dpr), int(viewport->height() * dpr)).intersected(frame.rect());
        int oceanHits = 0;
        int landHits = 0;
        const QColor expectedOcean("#C6D8E9");
        const QColor expectedLand("#F2F0EB");
        for (int y = clamped.top(); y < clamped.bottom(); y += 4) {
            for (int x = clamped.left(); x < clamped.right(); x += 4) {
                const QColor c = frame.pixelColor(x, y);
                if (std::abs(c.red() - expectedOcean.red()) <= 16
                    && std::abs(c.green() - expectedOcean.green()) <= 16
                    && std::abs(c.blue() - expectedOcean.blue()) <= 16) {
                    ++oceanHits;
                } else if (std::abs(c.red() - expectedLand.red()) <= 8
                           && std::abs(c.green() - expectedLand.green()) <= 8
                           && std::abs(c.blue() - expectedLand.blue()) <= 8) {
                    ++landHits;
                }
            }
        }
        QVERIFY2(oceanHits > 50 && landHits > 50,
                 qPrintable(QString("Expected light basemap ocean (%1) and land (%2) pixels")
                                .arg(oceanHits)
                                .arg(landHits)));
        QVERIFY(ui.snapshot("map-light"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #910: a name without its accents finds the place, and a name nothing has says so.
    void mapSearchFindsWithoutAccentsOrSaysNothing() {
        UiHarness ui;
        QVERIFY(ui.init("map-search-accents", "en", false, [](const QString &dataDir, const QString &) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            return db.open() && db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0});
        }));
        ui.backend->openMap();
        QTRY_COMPARE(ui.backend->activeView(), QString("map"));
        QQuickItem *input = nullptr;
        QTRY_VERIFY((input = named(ui.root, "mapSearchInput")) && input->isVisible() && input->width() > 0);
        auto *map = qobject_cast<chitra::MapController *>(ui.backend->mapController());
        QVERIFY(map);
        const auto type = [&](std::string_view text) {
            click(ui.window, input);
            QTRY_VERIFY(input->hasActiveFocus());
            QTest::keyClick(ui.window, Qt::Key_A, Qt::ControlModifier);
            for (const char ch : text)
                pressChar(ui.window, ch);
            QTRY_COMPARE(input->property("text").toString(), QString::fromLatin1(text.data(), int(text.size())));
        };
        map->jumpToPlace(0, 0, 3);
        type("qwrtzpl");
        QTRY_VERIFY(named(ui.root, "mapSearchResults")->isVisible());
        QQuickItem *empty = named(ui.root, "mapSearchEmpty");
        QVERIFY(empty && empty->isVisible() && empty->height() > 0);
        QCOMPARE(empty->property("text").toString(), QString("No places found"));
        QTest::keyClick(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_Return);
        click(ui.window, empty);
        QCOMPARE(map->centerLat(), 0.0);
        QCOMPARE(map->centerLon(), 0.0);
        QVERIFY(ui.snapshot("map-search-empty"));

        type("zurich");
        QTRY_VERIFY(named(ui.root, "mapSearchResult_0"));
        QVERIFY(!empty->isVisible());
        QCOMPARE(named(named(ui.root, "mapSearchResult_0"), "mapSearchResultName")->property("text").toString(), QString::fromUtf8("Zürich"));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY2(qAbs(map->centerLat() - 47.37) < 0.1 && qAbs(map->centerLon() - 8.54) < 0.1,
                     qPrintable(QString("map at %1,%2").arg(map->centerLat()).arg(map->centerLon())));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Every offered place must be reachable. The popup also closes when a press falls through
    // to the map, so assert on the chosen place and where the map went.
    void mapPlaceSearchResultsNavigate() {
        UiHarness ui;
        QVERIFY(ui.init("map-search-navigate", "en", false, [](const QString &dataDir, const QString &) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            return db.open() && db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0});
        }));
        // Qt 6.12 caches whether an item's children stay inside it the first time the pointer
        // misses that item, and then skips the whole subtree. Bring the pointer in only once
        // Places is laid out: checked any earlier, the empty geometry hides the problem.
        ui.backend->openMap();
        QTRY_COMPARE(ui.backend->activeView(), QString("map"));
        QQuickItem *input = nullptr;
        QTRY_VERIFY((input = named(ui.root, "mapSearchInput")) && input->isVisible() && input->width() > 0);
        settle(ui.window);
        QQuickItem *panArea = named(ui.root, "mapPanArea");
        QVERIFY(panArea);
        QTest::mouseMove(ui.window, panArea->mapToScene(panArea->boundingRect().center()).toPoint());

        auto *map = qobject_cast<chitra::MapController *>(ui.backend->mapController());
        QVERIFY(map);
        const QVariantList places = map->searchPlaces("argen");
        QVERIFY(places.size() >= 3);
        auto search = [&] {
            map->jumpToPlace(0, 0, 3);
            click(ui.window, input);
            QTRY_VERIFY(input->hasActiveFocus());
            QTest::keyClick(ui.window, Qt::Key_A, Qt::ControlModifier);
            for (const char ch : std::string_view("argen"))
                pressChar(ui.window, ch);
            QTRY_VERIFY(named(ui.root, "mapSearchResults")->isVisible());
            settle(ui.window);
        };
        auto verifyArrived = [&](int i) {
            const QVariantMap place = places.at(i).toMap();
            const QString at = QString("result %1 (%2): map at %3,%4, text %5").arg(i).arg(place["name"].toString())
                                   .arg(map->centerLat()).arg(map->centerLon()).arg(input->property("text").toString());
            QVERIFY2(input->property("text").toString() == place["name"].toString(), qPrintable(at));
            QVERIFY2(qAbs(map->centerLat() - place["lat"].toDouble()) < 0.01, qPrintable(at));
            QVERIFY2(qAbs(map->centerLon() - place["lon"].toDouble()) < 0.01, qPrintable(at));
            QVERIFY(!named(ui.root, "mapSearchResults")->isVisible());
        };
        for (int i = 0; i < places.size(); ++i) {
            search();
            if (QTest::currentTestFailed())
                return;
            click(ui.window, named(ui.root, "mapSearchResult_" + QString::number(i)));
            verifyArrived(i);
            if (QTest::currentTestFailed())
                return;
        }
        // Cities that share a name can be told apart, on screen and by a screen reader.
        map->jumpToPlace(0, 0, 3);
        click(ui.window, input);
        QTest::keyClick(ui.window, Qt::Key_A, Qt::ControlModifier);
        for (const char ch : std::string_view("Las Vegas"))
            pressChar(ui.window, ch);
        const QStringList vegas{"Nevada, United States", "New Mexico, United States", "Cojedes, Venezuela"};
        for (int i = 0; i < vegas.size(); ++i) {
            const QString row = "mapSearchResult_" + QString::number(i);
            QTRY_COMPARE(named(named(ui.root, row), "mapSearchResultDetail")->property("text").toString(), vegas.at(i));
            QQuickItem *item = named(ui.root, row);
            for (const char *label : {"mapSearchResultName", "mapSearchResultDetail"}) {
                QVERIFY(named(item, label)->isVisible());
                QVERIFY2(!named(item, label)->property("truncated").toBool(), label);
            }
            QAccessibleInterface *a11y = QAccessible::queryAccessibleInterface(item);
            QVERIFY(a11y);
            QCOMPARE(a11y->text(QAccessible::Description), vegas.at(i));
        }
        QVERIFY(ui.snapshot("map-search-same-name"));
        click(ui.window, named(ui.root, "mapSearchResult_1"));
        QVERIFY2(qAbs(map->centerLat() - 35.6) < 0.1 && qAbs(map->centerLon() + 105.2) < 0.1,
                 qPrintable(QString("map at %1,%2").arg(map->centerLat()).arg(map->centerLon())));

        // Listing again when the outlines arrive drops the repeated towns. The highlight stays on
        // its place, or goes to the row that is left of the two; Enter opens that one.
        QQuickItem *view = named(ui.root, "mapView");
        for (const QString name : {"Denpasar", "Springfield"}) {
            QVariantList before; // as listed while the outlines load
            for (const QVariant &hit : map->basemap()->searchPlaces(name, 16)) {
                QVariantMap place = hit.toMap();
                place["detail"] = QString();
                before << place;
            }
            QVERIFY(before.size() > map->searchPlaces(name).size());
            for (int i = 0; i < std::min(8, int(before.size())); ++i) {
                click(ui.window, input);
                input->setProperty("text", name);
                view->setProperty("searchResults", before);
                view->setProperty("searchIndex", i);
                view->setProperty("searchPopupOpen", true);
                emit map->placeDetailsReady();
                pressKey(ui.window, Qt::Key_Return);
                const QVariantMap place = before.at(i).toMap();
                QVERIFY2(qAbs(map->centerLat() - place["lat"].toDouble()) < 0.15
                             && qAbs(map->centerLon() - place["lon"].toDouble()) < 0.15,
                         qPrintable(QString("%1, row %2: map at %3,%4").arg(name).arg(i)
                                        .arg(map->centerLat()).arg(map->centerLon())));
                map->jumpToPlace(0, 0, 3);
            }
        }

        // The same list from the keyboard: arrows move the highlight, and stop at the ends.
        for (int i = 0; i < places.size(); ++i) {
            search();
            if (QTest::currentTestFailed())
                return;
            pressKey(ui.window, Qt::Key_Up);
            for (int step = 0; step < i; ++step)
                pressKey(ui.window, Qt::Key_Down);
            pressKey(ui.window, Qt::Key_Return);
            verifyArrived(i);
            if (QTest::currentTestFailed())
                return;
        }
        search();
        for (int step = 0; step < 20; ++step)
            pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_Return);
        verifyArrived(places.size() - 1);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A place picked in the search field is marked with its name (#899), also Halalo, which the map has no room for at
    // any zoom, and Portugal, at the zoom it is shown at. The label of one that the map does draw gives way.
    void mapMarksThePickedPlace() {
        for (const bool light : {false, true}) {
            UiHarness ui;
            QVERIFY(ui.init(light ? "map-picked-place-light" : "map-picked-place-dark", "en", light, [](const QString &dataDir, const QString &rootDir) {
                chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
                if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                    return false;
                chitra::LightAsset photo; // in Solvang, a little north of its point
                photo.sourceId = "icloud";
                photo.assetId = photo.filename = photo.thumbChecksum = "photo";
                photo.localDay = 20261210;
                photo.width = photo.height = 100;
                fixtures::seedAssets(db, "icloud", {photo});
                const QDir cache(QDir(rootDir).filePath("cache"));
                if (!cache.mkpath("thumbs") || !saveSolidPng(cache.filePath("thumbs/photo.png"), QColor("#1971c2"), 160, 120))
                    return false;
                db.recordCacheEntry("photo", chitra::CacheTier::Thumb, "thumbs/photo.png", 1024, 1000);
                return db.setAssetLocation("icloud", "photo", 34.602, -120.138);
            }));
            ui.backend->openMap();
            QQuickItem *input = nullptr;
            QTRY_VERIFY((input = named(ui.root, "mapSearchInput")) && input->isVisible() && input->width() > 0);
            settle(ui.window);
            auto *map = qobject_cast<chitra::MapController *>(ui.backend->mapController());
            QQuickItem *marker = named(ui.root, "mapPickedPlace"), *viewport = named(ui.root, "mapViewport");
            QVERIFY(map && marker && viewport);
            QTRY_COMPARE(map->totalGeoCount(), 1);
            QVERIFY(!marker->isVisible());
            const auto type = [&](const char *text) {
                click(ui.window, input);
                QTest::keyClick(ui.window, Qt::Key_A, Qt::ControlModifier);
                for (const char ch : std::string_view(text))
                    pressChar(ui.window, ch);
            };
            const auto drawnLabels = [&](const QString &name) {
                int count = 0;
                for (QQuickItem *label : named(ui.root, "mapLabelLayer")->childItems())
                    count += label->isVisible() && !label->property("labelText").toString().compare(name, Qt::CaseInsensitive);
                return count;
            };
            // How many pixels of the name's box have the color of its text, or nearly.
            const auto inkOfTheName = [&] {
                QQuickItem *name = named(marker, "mapPickedPlaceName");
                const QColor ink = name->property("color").value<QColor>();
                const QImage frame = grabScene(ui.window);
                const qreal scale = frame.devicePixelRatio();
                const QRectF box = name->mapRectToScene(name->boundingRect());
                const QRect area = QRectF(box.topLeft() * scale, box.size() * scale).toRect() & frame.rect();
                int count = 0;
                for (int y = area.top(); y <= area.bottom(); ++y) {
                    for (int x = area.left(); x <= area.right(); ++x) {
                        const QColor at = frame.pixelColor(x, y);
                        count += qAbs(at.red() - ink.red()) + qAbs(at.green() - ink.green()) + qAbs(at.blue() - ink.blue()) < 60;
                    }
                }
                return count;
            };
            for (const char *name : {"Halalo", "Solvang"}) {
                type(name);
                QVERIFY(!marker->isVisible()); // while the field has another name
                pressKey(ui.window, Qt::Key_Return);
                QTRY_VERIFY(marker->isVisible());
                settle(ui.window);
                QCOMPARE(named(marker, "mapPickedPlaceName")->property("text").toString(), QString(name));
                QVERIFY(!named(marker, "mapPickedPlaceName")->property("truncated").toBool());
                const QPointF middle(viewport->width() / 2, viewport->height() / 2);
                QVERIFY((marker->position() - middle).manhattanLength() <= 2);
                QCOMPARE(drawnLabels(name), 0); // once, not twice
                QVERIFY(ui.snapshot(QString("map-picked-%1").arg(QString(name).toLower())));
                const auto dot = [&] {
                    const QImage frame = grabScene(ui.window);
                    return frame.pixelColor((marker->mapToScene({0, 0}) * frame.devicePixelRatio()).toPoint());
                };
                QTRY_COMPARE(dot(), named(marker, "mapPickedPlaceDot")->property("color").value<QColor>());
                QTRY_VERIFY2(inkOfTheName() > 30, qPrintable(QString("%1: %2").arg(name).arg(inkOfTheName())));
            }

            // It stays on its place as the map moves, and the label is back without it.
            const QPointF before = marker->position();
            map->panByPixels(120, -45);
            QVERIFY((marker->position() - before - QPointF(120, -45)).manhattanLength() <= 2);
            const QVariantMap town = map->searchPlaces("Solvang").value(0).toMap();
            map->zoomAt(-2, 100, 100);
            QVERIFY((marker->position() - map->toViewport(town["lat"].toDouble(), town["lon"].toDouble())).manhattanLength() <= 2);
            map->jumpToPlace(town["lat"].toDouble(), town["lon"].toDouble(), town["zoom"].toDouble());
            QCOMPARE(drawnLabels("Solvang"), 0);
            click(ui.window, named(ui.root, "mapSearchClearButton"));
            QTRY_VERIFY(!marker->isVisible());
            QCOMPARE(drawnLabels("Solvang"), 1);

            // A country is no spot on the map: its name alone, in the middle.
            for (const char *name : {"France", "Portugal"}) {
                type(name);
                pressKey(ui.window, Qt::Key_Return);
                QTRY_VERIFY(marker->isVisible());
                QCOMPARE(named(marker, "mapPickedPlaceName")->property("text").toString(), QString(name));
                QVERIFY(!named(marker, "mapPickedPlaceDot")->isVisible());
                QCOMPARE(drawnLabels(name), 0);
                settle(ui.window);
                QTRY_VERIFY2(inkOfTheName() > 30, qPrintable(QString("%1: %2").arg(name).arg(inkOfTheName())));
                QVERIFY(ui.snapshot(QString("map-picked-%1").arg(QString(name).toLower())));
                if (QString(name) == "France") {
                    click(ui.window, named(ui.root, "mapSearchClearButton"));
                    QCOMPARE(drawnLabels(name), 1);
                }
            }
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }
    }

    void mapPlaceSearchAlignmentAndInput_data() { scrubberViewportAndReflow_data(); }

    void mapPlaceSearchAlignmentAndInput() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        QVERIFY(ui.init("map-search-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        [&](const QString &dataDir, const QString &rootDir) {
                            const QString cacheDir = QDir(rootDir).filePath("cache");
                            QDir().mkpath(cacheDir);
                            const QString sfPath = QDir(cacheDir).filePath("thumbs/sf/01/sf1.png");
                            QDir().mkpath(QFileInfo(sfPath).absolutePath());
                            if (!saveSolidPng(sfPath, QColor("#e8590c"), 160, 120))
                                return false;
                            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
                            if (!db.open())
                                return false;
                            db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0});
                            chitra::LightAsset a;
                            a.sourceId = "icloud";
                            a.assetId = "sf-1";
                            a.filename = "SF.JPG";
                            a.thumbChecksum = "cs-sf1";
                            a.editedChecksum = "cs-sf1";
                            a.localDay = 20260710;
                            a.captureEpochMs = 1783641600000LL;
                            a.width = 160;
                            a.height = 120;
                            fixtures::seedAssets(db, "icloud", {a});
                            db.setAssetLocation("icloud", "sf-1", 37.7749, -122.4194);
                            db.recordCacheEntry("cs-sf1", chitra::CacheTier::Thumb, "thumbs/sf/01/sf1.png", 1024, 1000);
                            return true;
                        }));

        click(ui.window, named(ui.root, "navMap"));
        QTRY_COMPARE(ui.backend->activeView(), QString("map"));
        QQuickItem *input = nullptr;
        QTRY_VERIFY((input = named(ui.root, "mapSearchInput")) && input->isVisible());
        QQuickItem *searchBox = input->parentItem() ? input->parentItem()->parentItem() : nullptr;
        QVERIFY(searchBox != nullptr && searchBox->isVisible());
        settle(ui.window);

        const QString placeholderStr = input->property("placeholderText").toString();
        QVERIFY(!placeholderStr.isEmpty());
        QQuickItem *placeholder = findItem(searchBox, [&](QQuickItem *item) {
            return item != input && item->property("text").toString() == placeholderStr;
        });
        QVERIFY2(placeholder != nullptr, "Expected placeholder text item inside Places search box");

        auto paintedTextRect = [](QQuickItem *textItem) -> QRectF {
            const QRectF itemScene = textItem->mapRectToScene(textItem->boundingRect());
            const qreal contentH = textItem->property("contentHeight").toReal() * textItem->scale();
            if (contentH <= 0.0 || contentH >= itemScene.height())
                return itemScene;
            const int vAlign = textItem->property("verticalAlignment").toInt();
            qreal top = itemScene.top();
            if (vAlign == Qt::AlignVCenter)
                top = itemScene.center().y() - contentH / 2.0;
            else if (vAlign == Qt::AlignBottom)
                top = itemScene.bottom() - contentH;
            return QRectF(itemScene.left(), top, itemScene.width(), contentH);
        };

        const QRectF boxRect = searchBox->mapRectToScene(searchBox->boundingRect());
        QVERIFY(boxRect.height() >= 26.0);

        // 1. Unfocused: placeholder is visible, unscaled, strictly inside and vertically centered in the search box.
        QVERIFY(placeholder->isVisible());
        QCOMPARE(placeholder->scale(), 1.0);
        const QRectF unfocusedRect = paintedTextRect(placeholder);
        QVERIFY2(unfocusedRect.top() >= boxRect.top() + 2.0 && unfocusedRect.bottom() <= boxRect.bottom() - 2.0,
                 qPrintable(QString("Unfocused placeholder (%1..%2) misaligned inside search box (%3..%4)")
                                .arg(unfocusedRect.top()).arg(unfocusedRect.bottom())
                                .arg(boxRect.top()).arg(boxRect.bottom())));
        QVERIFY2(qAbs(unfocusedRect.center().y() - boxRect.center().y()) <= 2.0,
                 qPrintable(QString("Unfocused placeholder center y=%1 not centered in search box center y=%2")
                                .arg(unfocusedRect.center().y()).arg(boxRect.center().y())));

        // 2. Click search bar: placeholder must NOT float up over the border or overlap the text well.
        click(ui.window, input);
        QTRY_VERIFY(input->hasActiveFocus());
        // Wait past any Material floating animation (~150-250ms) so a floating placeholder would be caught.
        QTest::qWait(250);
        settle(ui.window);
        QVERIFY(ui.snapshot("map-search-focused"));
        QVERIFY(placeholder->isVisible());
        QCOMPARE(placeholder->scale(), 1.0);
        const QRectF focusedRect = paintedTextRect(placeholder);
        QVERIFY2(focusedRect.top() >= boxRect.top() + 2.0 && focusedRect.bottom() <= boxRect.bottom() - 2.0,
                 qPrintable(QString("Focused placeholder (%1..%2) moved outside/over search box (%3..%4)")
                                .arg(focusedRect.top()).arg(focusedRect.bottom())
                                .arg(boxRect.top()).arg(boxRect.bottom())));
        QVERIFY2(qAbs(focusedRect.center().y() - boxRect.center().y()) <= 2.0,
                 qPrintable(QString("Focused placeholder center y=%1 drifted from search box center y=%2")
                                .arg(focusedRect.center().y()).arg(boxRect.center().y())));
        QVERIFY2(qAbs(focusedRect.top() - unfocusedRect.top()) <= 1.0,
                 qPrintable(QString("Focused placeholder jumped vertically from %1 to %2")
                                .arg(unfocusedRect.top()).arg(focusedRect.top())));
        const QRectF cursorScene = input->mapRectToScene(input->property("cursorRectangle").toRectF());
        const bool rtl = (language == "ar");
        QVERIFY2(rtl ? cursorScene.center().x() > boxRect.center().x()
                     : cursorScene.center().x() < boxRect.center().x(),
                 qPrintable(QString("Cursor x=%1 on wrong side of search box center x=%2 (rtl=%3)")
                                .arg(cursorScene.center().x()).arg(boxRect.center().x()).arg(rtl)));
        QCOMPARE(placeholder->property("effectiveHorizontalAlignment").toInt(), int(rtl ? Qt::AlignRight : Qt::AlignLeft));

        // 3. Typing characters including app shortcut letters ('S', 'r', 'd') types into search
        //    without triggering sidebar/refresh/debug shortcuts, and hides the placeholder.
        auto *sidebar = named(ui.root, "sidebar");
        QVERIFY(sidebar != nullptr && sidebar->isVisible());
        for (const char ch : std::string_view("san"))
            pressChar(ui.window, ch);
        QTRY_COMPARE(input->property("text").toString(), QString("san"));
        QVERIFY2(sidebar->isVisible(), "Typing 'S' in Places search must not toggle the sidebar");
        QVERIFY2(!placeholder->isVisible(), "Placeholder must hide once search text is entered");
        QTRY_VERIFY(named(ui.root, "mapSearchResults") && named(ui.root, "mapSearchResults")->isVisible());
        QVERIFY(ui.snapshot("map-search-typed"));

        // 4. Selecting the first result jumps, closes the popup, keeps placeholder hidden, and clears focus.
        auto *firstResult = named(ui.root, "mapSearchResult_0");
        QVERIFY(firstResult != nullptr && firstResult->isVisible());
        // Names start at the row's leading edge, though most are in Latin letters.
        QCOMPARE(named(firstResult, "mapSearchResultName")->property("effectiveHorizontalAlignment").toInt(),
                 int(rtl ? Qt::AlignRight : Qt::AlignLeft));
        QQuickItem *results = named(ui.root, "mapSearchResults");
        const QRectF resultsRect = results->mapRectToScene(results->boundingRect());
        QVERIFY(qAbs(rtl ? resultsRect.left() - boxRect.left() : resultsRect.right() - boxRect.right()) <= 1.0);
        QVERIFY(qAbs(resultsRect.top() - boxRect.bottom() - 6.0) <= 1.0);
        // The map has names of its own, which must not show through between the results.
        QCOMPARE(results->property("color").value<QColor>().alpha(), 255);
        QQuickItem *lastResult = named(ui.root, "mapSearchResult_7");
        QVERIFY(lastResult);
        // Once the list has laid out its rows: right after it shows, the last may not be in place yet.
        QTRY_COMPARE(results->mapRectToScene(results->boundingRect()).bottom()
                         - lastResult->mapRectToScene(lastResult->boundingRect()).bottom(),
                     4.0);
        auto *map = qobject_cast<chitra::MapController *>(ui.backend->mapController());
        QVERIFY(map);
        const QString pickedName = map->searchPlaces("san").value(0).toMap().value("name").toString();
        click(ui.window, firstResult);
        QTRY_VERIFY(!named(ui.root, "mapSearchResults")->isVisible());
        QTRY_VERIFY(!input->hasActiveFocus());
        QCOMPARE(input->property("text").toString(), pickedName);
        QVERIFY(!placeholder->isVisible());

        // 5. Clicking clear (×) resets text and restores the centered placeholder.
        QQuickItem *clearBtn = named(searchBox, "mapSearchClearButton");
        QVERIFY(clearBtn != nullptr && clearBtn->isVisible());
        auto *clearGlyph = qobject_cast<QQuickItem *>(clearBtn->property("contentItem").value<QObject *>());
        QVERIFY(clearGlyph != nullptr);
        const QRectF clearRect = clearGlyph->mapRectToScene(clearGlyph->boundingRect());
        QVERIFY2(clearRect.left() >= boxRect.left() + 2.0 && clearRect.right() <= boxRect.right() - 2.0
                     && clearRect.top() >= boxRect.top() + 2.0 && clearRect.bottom() <= boxRect.bottom() - 2.0,
                 qPrintable(QString("Clear button glyph (%1,%2 %3x%4) misaligned inside search box (%5,%6 %7x%8)")
                                .arg(clearRect.left()).arg(clearRect.top()).arg(clearRect.width()).arg(clearRect.height())
                                .arg(boxRect.left()).arg(boxRect.top()).arg(boxRect.width()).arg(boxRect.height())));
        QVERIFY2(qAbs(clearRect.center().y() - boxRect.center().y()) <= 2.0,
                 qPrintable(QString("Clear button glyph center y=%1 not centered in search box center y=%2")
                                .arg(clearRect.center().y()).arg(boxRect.center().y())));
        click(ui.window, clearBtn);
        QTRY_COMPARE(input->property("text").toString(), QString());
        QVERIFY(placeholder->isVisible());
        const QRectF clearedRect = paintedTextRect(placeholder);
        QVERIFY2(qAbs(clearedRect.center().y() - boxRect.center().y()) <= 2.0,
                 qPrintable(QString("Cleared placeholder center y=%1 drifted from search box center y=%2")
                                .arg(clearedRect.center().y()).arg(boxRect.center().y())));

        // 6. Focus + Escape unfocuses cleanly without leaving Places.
        click(ui.window, input);
        QTRY_VERIFY(input->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!input->hasActiveFocus());
        QCOMPARE(ui.backend->activeView(), QString("map"));

        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void placesSearchDoesNotTriggerGlobalShortcutsAndKeysOpenDialogs() {
        UiHarness ui;
        QVERIFY(ui.init("places-search", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            const QString cacheDir = QDir(rootDir).filePath("cache");
            const QString thumbPath = QDir(cacheDir).filePath("thumbs/g1/01/geo1.png");
            QDir().mkpath(QFileInfo(thumbPath).absolutePath());
            if (!saveSolidPng(thumbPath, QColor("#1971c2"), 160, 120))
                return false;
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0});
            chitra::LightAsset a;
            a.sourceId = "icloud";
            a.assetId = "geo-1";
            a.filename = "paris.jpg";
            a.thumbChecksum = "cs-geo1";
            a.editedChecksum = "cs-geo1";
            a.localDay = 20250601;
            a.captureEpochMs = 1748779200000LL;
            a.width = 400;
            a.height = 300;
            fixtures::seedAssets(db, "icloud", {a});
            db.setAssetLocation("icloud", "geo-1", 48.8566, 2.3522);
            db.recordCacheEntry("cs-geo1", chitra::CacheTier::Thumb, "thumbs/g1/01/geo1.png", 1024, 1000);
            db.recordCacheEntry("icloud|geo-1", chitra::CacheTier::Display, "thumbs/g1/01/geo1.png", 1024, 1000);
            return true;
        }));

        // 1. Open Places map, focus mapSearchInput, type letters matching bare shortcuts (q, p, s, d).
        pressChar(ui.window, 'P');
        QTRY_COMPARE(ui.backend->activeView(), QString("map"));
        QQuickItem *searchInput = nullptr;
        QTRY_VERIFY((searchInput = named(ui.root, "mapSearchInput")) != nullptr && searchInput->isVisible());
        click(ui.window, searchInput);
        QTRY_VERIFY(searchInput->hasActiveFocus());

        QSignalSpy quitSpy(QCoreApplication::instance(), &QCoreApplication::aboutToQuit);
        for (const char *p = "quebec paris"; *p; ++p)
            pressChar(ui.window, *p);
        QTRY_COMPARE(searchInput->property("text").toString(), QString("quebec paris"));
        QCOMPARE(quitSpy.count(), 0);
        QCOMPARE(ui.backend->activeView(), QString("map"));
        auto *diagnostics = ui.window->findChild<QObject *>("debugDialog");
        QVERIFY(diagnostics);
        QVERIFY(!diagnostics->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        pressChar(ui.window, 'P');
        QTRY_COMPARE(ui.backend->activeView(), QString("all"));

        // 2. ? opens Shortcuts and D opens Diagnostics with version + Copy Diagnostics.
        pressChar(ui.window, '?');
        auto *help = ui.window->findChild<QObject *>("help");
        QVERIFY(help);
        QTRY_VERIFY(help->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        pressChar(ui.window, 'D');
        QTRY_VERIFY(diagnostics->property("opened").toBool());
        auto *diagContent = qvariant_cast<QQuickItem *>(diagnostics->property("contentItem"));
        QVERIFY(diagContent);
        auto *versionLabel = named(diagContent, "appVersionLabel");
        QVERIFY(versionLabel);
        QVERIFY(versionLabel->property("text").toString().contains(QStringLiteral(CHITRA_VERSION)));
        auto *copyDiagBtn = named(diagContent, "copyDiagnosticsButton");
        QVERIFY(copyDiagBtn);
        click(ui.window, copyDiagBtn);
        QTRY_VERIFY(QGuiApplication::clipboard()->text().contains(QStringLiteral("Chitra: " CHITRA_VERSION)));
        QVERIFY(QGuiApplication::clipboard()->text().contains(QStringLiteral("Qt: ")));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!diagnostics->property("visible").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void mapResponsiveAcrossMonitors_data() {
        QTest::addColumn<QString>("language");
        QTest::addRow("en") << QString("en");
        QTest::addRow("ar") << QString("ar");
    }
    void mapResponsiveAcrossMonitors() {
        QFETCH(QString, language);
        UiHarness ui;
        QVERIFY(ui.init(QStringLiteral("map-responsive-%1").arg(language), language, false,
                        [](const QString &dataDir, const QString &rootDir) {
                            return seedInfoCatalog(dataDir, rootDir) && giveWideThumbnail(dataDir, rootDir, "info-0");
                        }));
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.look("info-0", 0, 0, 95, 95);
        ui.backend->openMap();
        QQuickItem *mapView = nullptr;
        QTRY_VERIFY((mapView = named(ui.root, "mapView")) && mapView->isVisible());
        QTRY_VERIFY(named(mapView, "mapPin_0"));

        // Baseline 1440x900 keeps 34px zoom buttons.
        ui.window->resize(1440, 900);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(1440, 900));
        settle(ui.window);
        auto *zoomIn = named(mapView, "mapZoomInButton");
        auto *searchBox = named(mapView, "mapSearchBox");
        QVERIFY(zoomIn && searchBox);
        QCOMPARE(int(zoomIn->width()), 34);
        QVERIFY(searchBox->width() <= 360.5);
        auto *pinPic = named(named(mapView, "mapPin_0"), "mapPinPicture");
        QVERIFY(pinPic);
        const QSize pinDecodeSize = pinPic->property("sourceSize").toSize();
        QVERIFY(pinDecodeSize.width() > 0);
        const int basePinFrame = named(mapView, "mapPin_0")->property("framePx").toInt();

        // Open visible-photos drawer and record constant drawer decode size.
        auto *visibleBtn = named(mapView, "mapVisiblePhotosButton");
        QVERIFY(visibleBtn && visibleBtn->isVisible());
        click(ui.window, visibleBtn);
        auto *drawer = named(mapView, "mapClusterDrawer");
        QTRY_VERIFY(drawer && drawer->isVisible());
        QQuickItem *drawerPic = nullptr;
        auto *map = qobject_cast<chitra::MapController *>(ui.backend->mapController());
        QVERIFY(map);
        const auto infoDrawerPic = [&]() -> QQuickItem * {
            const QVariantList photos = map->drawerPhotos();
            for (int i = 0; i < photos.size(); ++i) {
                if (photos.at(i).toMap().value("compositeKey").toString() == "icloud|info-0") {
                    auto *tile = named(drawer, "mapDrawerTile_" + QString::number(i));
                    return tile ? named(tile, "mapDrawerPicture") : nullptr;
                }
            }
            return nullptr;
        };
        QTRY_VERIFY((drawerPic = infoDrawerPic()) != nullptr);
        const QSize drawerDecodeSize = drawerPic->property("sourceSize").toSize();
        QVERIFY(drawerDecodeSize.width() > 0);
        // Drawer CoverImage crops around the off-center focus point (blue right edge, not red center).
        QTRY_COMPARE_WITH_TIMEOUT(rightEdgeOf(ui.window, drawerPic), QString("#2040d0"), kWorkerMs);

        // Large monitors widen search box, grow zoom buttons & pins, cap drawer width, keep decode sizes constant.
        for (const QSize sz : {QSize(2080, 1386), QSize(2560, 1440)}) {
            ui.window->resize(sz);
            QTRY_COMPARE(ui.root->size().toSize(), sz);
            settle(ui.window);
            QVERIFY2(searchBox->width() > 240.0 && searchBox->width() <= 360.5, qPrintable(QString::number(searchBox->width())));
            QVERIFY2(zoomIn->width() > 34.0, qPrintable(QString::number(zoomIn->width())));
            QVERIFY(drawer->width() <= 1600.5);
            QVERIFY(drawer->height() > 220.0);
            QVERIFY(named(mapView, "mapPin_0")->property("framePx").toInt() > basePinFrame);
            auto *curPin = named(named(mapView, "mapPin_0"), "mapPinPicture");
            auto *curDrawer = infoDrawerPic();
            QVERIFY(curPin && curDrawer);
            QCOMPARE(curPin->property("sourceSize").toSize(), pinDecodeSize);
            QCOMPARE(curDrawer->property("sourceSize").toSize(), drawerDecodeSize);
            QTRY_COMPARE_WITH_TIMEOUT(rightEdgeOf(ui.window, curDrawer), QString("#2040d0"), kWorkerMs);
        }

        // Compact 720x480 with sidebar open: long drawer title elides cleanly without pushing close button out.
        ui.window->resize(720, 480);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(720, 480));
        settle(ui.window);
        auto *titleLbl = named(drawer, "mapDrawerTitle");
        auto *closeBtn = named(drawer, "mapDrawerCloseButton");
        QVERIFY(titleLbl && closeBtn);
        titleLbl->setProperty("text", QString(120, u'M'));
        settle(ui.window);
        QTRY_VERIFY(titleLbl->property("truncated").toBool());
        QVERIFY2(titleLbl->property("paintedWidth").toReal() <= titleLbl->width() + 0.5,
                 qPrintable(QStringLiteral("painted=%1 width=%2")
                                .arg(titleLbl->property("paintedWidth").toReal()).arg(titleLbl->width())));
        QVERIFY(sceneRect(drawer).adjusted(-0.5, -0.5, 0.5, 0.5).contains(sceneRect(closeBtn)));

        // Compact search toggle sits on the trailing side (left in Arabic RTL, right in English LTR)
        // with its icon strictly inside the 30x30 border (no Material inset squash).
        QVERIFY(mapView->width() < 520.0);
        auto *toggle = named(mapView, "mapSearchToggleButton");
        auto *input = named(mapView, "mapSearchInput");
        QVERIFY(toggle && input);
        QTRY_VERIFY(toggle->isVisible());
        QVERIFY(!searchBox->isVisible());
        const bool rtl = language == "ar";
        const QRectF toggleRect = sceneRect(toggle);
        const QRectF mapRect = sceneRect(mapView);
        if (rtl)
            QVERIFY(toggleRect.center().x() < mapRect.center().x());
        else
            QVERIFY(toggleRect.center().x() > mapRect.center().x());
        auto *toggleContent = toggle->property("contentItem").value<QQuickItem *>();
        QVERIFY(toggleContent);
        for (QQuickItem *child : toggleContent->childItems())
            QVERIFY2(toggleRect.adjusted(-0.5, -0.5, 0.5, 0.5).contains(sceneRect(child)),
                     "mapSearchToggleButton icon overflows button border");

        // Ctrl+F expands search, typing shows clamped results, clicking actually navigates (not pan-dismiss).
        const QVariantList hits = map->searchPlaces("Tokyo");
        QVERIFY(!hits.isEmpty());
        const QVariantMap tokyo = hits.first().toMap();
        QSignalSpy details(map, &chitra::MapController::placeDetailsReady);
        QTest::keyClick(ui.window, Qt::Key_F, Qt::ControlModifier);
        QTRY_VERIFY(searchBox->isVisible() && input->hasActiveFocus());
        QTRY_VERIFY(!details.isEmpty()); // they make the rows again, which can take one away under a click
        typeText(ui.window, "Tokyo");
        auto *results = named(mapView, "mapSearchResults");
        QTRY_VERIFY(results && results->isVisible());
        QVERIFY(QRectF(0, 0, 720, 480).adjusted(-0.5, -0.5, 0.5, 0.5).contains(sceneRect(results)));
        auto *firstHit = named(results, "mapSearchResult_0");
        QVERIFY(firstHit);
        click(ui.window, firstHit);
        QTRY_VERIFY(!results->isVisible());
        QTRY_VERIFY(toggle->isVisible());
        QCOMPARE(input->property("text").toString(), tokyo.value("name").toString());
        QVERIFY2(qAbs(map->centerLat() - tokyo.value("lat").toDouble()) < 0.05,
                 qPrintable(QStringLiteral("lat=%1 want=%2").arg(map->centerLat()).arg(tokyo.value("lat").toDouble())));
        QVERIFY2(qAbs(map->centerLon() - tokyo.value("lon").toDouble()) < 0.05,
                 qPrintable(QStringLiteral("lon=%1 want=%2").arg(map->centerLon()).arg(tokyo.value("lon").toDouble())));

        // Keyboard Return activates toggle; Escape collapses compact search even after focus leaves the field.
        toggle->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(toggle->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(searchBox->isVisible() && input->hasActiveFocus());
        named(ui.root, "sidebar")->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(!input->hasActiveFocus());
        QVERIFY(mapView->property("searchOpen").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!searchBox->isVisible() && toggle->isVisible());

        // Narrowing from wide while place search is focused keeps search visible (no hidden focus trap).
        ui.window->setProperty("sidebarOpen", false);
        QTRY_VERIFY(mapView->width() >= 520.0);
        settle(ui.window);
        QTest::keyClick(ui.window, Qt::Key_F, Qt::ControlModifier);
        QTRY_VERIFY(input->hasActiveFocus() && searchBox->isVisible());
        ui.window->setProperty("sidebarOpen", true);
        QTRY_VERIFY(mapView->width() < 520.0);
        settle(ui.window);
        QVERIFY(searchBox->isVisible() && input->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!searchBox->isVisible() && toggle->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }
};

CHITRA_TEST_CLASS(MapUiTests)

#include "ui_tests_map.moc"
