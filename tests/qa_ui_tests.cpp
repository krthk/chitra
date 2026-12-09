// Click-through regression tests: real QML, window input, synthetic local files.
#include <QAbstractItemModelTester>
#include <QClipboard>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QImage>
#include <QJSValue>
#include <QQmlApplicationEngine>
#include <QQmlContext>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QScopeGuard>
#include <QTemporaryDir>
#include <QWheelEvent>
#include <QtTest>
#include <functional>

#include "backend.h"
#include "catalogdb.h"
#include "filepicker.h"
#include "theme.h"
#include "thumbimageprovider.h"
#include "translator.h"

namespace {
QQuickItem *findItem(QQuickItem *root, const std::function<bool(QQuickItem *)> &matches) {
    if (matches(root))
        return root;
    for (auto *child : root->childItems())
        if (auto *found = findItem(child, matches))
            return found;
    return nullptr;
}

QQuickItem *named(QQuickItem *root, const QString &name) {
    return findItem(root, [&](QQuickItem *i) { return i->objectName() == name; });
}

QVariantMap mapProperty(QQuickItem *item, const char *name) {
    const QVariant value = item->property(name);
    return value.canConvert<QJSValue>() ? value.value<QJSValue>().toVariant().toMap() : value.toMap();
}

bool inViewport(QQuickItem *item, QQuickItem *viewport) {
    if (!item || !item->isVisible() || !item->isEnabled() || item->width() <= 0 || item->height() <= 0)
        return false;
    const QPointF point = item->mapToItem(viewport, QPointF(item->width() / 2, item->height() / 2));
    return viewport->contains(point);
}

void click(QQuickWindow *window, QQuickItem *item, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    const QPoint point = item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint();
    QTest::mouseMove(window, point);
    QTest::mouseClick(window, Qt::LeftButton, modifiers, point);
}

void wheel(QQuickWindow *window, QQuickItem *item, int delta) {
    const QPointF pos = item->mapToScene(QPointF(item->width() / 2, item->height() / 2));
    QWheelEvent event(pos, window->mapToGlobal(pos.toPoint()), QPoint(), QPoint(0, delta),
                      Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    event.setTimestamp(QTest::lastMouseTimestamp += 10);
    QCoreApplication::sendEvent(window, &event);
}

bool writeFile(const QString &path, const QByteArray &data) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
}

class CancelPicker : public chitra::FilePicker {
public:
    using FilePicker::FilePicker;
    void pickDirectory(const QString &) override { emit cancelled(); }
    void saveFile(const QString &, const QString &) override { emit cancelled(); }
};
}

class QaUiTests : public QObject {
    Q_OBJECT
private slots:
    void initTestCase() { QQuickStyle::setStyle("Material"); }

    void scrubberViewportAndMouseWorkflows_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << QString("en") << false;
        if (qEnvironmentVariable("CHITRA_QA_MATRIX") == "full") {
            QTest::newRow("light-en") << QString("en") << true;
            QTest::newRow("dark-da") << QString("da") << false;
            QTest::newRow("light-ar-rtl") << QString("ar") << true;
        }
    }

    void scrubberViewportAndMouseWorkflows() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        const QLocale oldLocale;
        const auto oldDirection = QGuiApplication::layoutDirection();
        const auto restoreLocale = qScopeGuard([&] {
            QLocale::setDefault(oldLocale);
            QGuiApplication::setLayoutDirection(oldDirection);
        });
        QTemporaryDir dir;
        QVERIFY(dir.isValid());
        QVERIFY(QDir(dir.path()).mkpath("theme"));
        QVERIFY(writeFile(dir.filePath("language"), language.toUtf8()));
        if (light)
            QVERIFY(writeFile(dir.filePath("theme/colors.toml"),
                              "mode = \"light\"\nbackground = \"#eff1f5\"\nforeground = \"#4c4f69\"\naccent = \"#1e66f5\"\n"));
        Translator translator(dir.filePath("language"));
        QCoreApplication::installTranslator(&translator);
        Theme theme(dir.path());
        QCOMPARE(theme.light(), light);
        QCOMPARE(QGuiApplication::layoutDirection(), language == "ar" ? Qt::RightToLeft : Qt::LeftToRight);

        // A fixed catalog with 108 months. Six known assets per month, one favorite.
        // Seed through the production DB contract; use local files without a running scanner.
        QVERIFY(QDir(dir.path()).mkpath("data"));
        {
            chitra::CatalogDb db(dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::SourceInfo source;
            source.sourceId = "local:qa";
            source.kind = "local";
            source.label = "Synthetic QA";
            source.configJson = "{}";
            QVERIFY(db.upsertSource(source));
            QVector<chitra::LightAsset> assets;
            for (QDate month(2018, 1, 15); month <= QDate(2026, 12, 15); month = month.addMonths(1)) {
                const QString prefix = month.toString("yyyy-MM");
                QImage image(96, 72, QImage::Format_RGB32);
                image.fill(month == QDate(2019, 3, 15) ? QColor("#d02040") : QColor("#208050"));
                const QString path = dir.filePath(prefix + ".png");
                QVERIFY(image.save(path));
                for (int i = 0; i < 6; ++i) {
                    chitra::LightAsset a;
                    a.sourceId = source.sourceId;
                    a.assetId = prefix + "-" + QString::number(i);
                    a.filename = a.assetId + ".png";
                    a.localPath = path;
                    a.localDay = month.year() * 10000 + month.month() * 100 + 15;
                    a.captureEpochMs = QDateTime(month, QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000;
                    a.flags = chitra::FlagLocal | (i == 0 ? chitra::FlagFavorite : 0);
                    a.width = 96;
                    a.height = 72;
                    assets.push_back(a);
                }
            }
            QVERIFY(db.syncLocalAssets(source.sourceId, assets));
        }
        CancelPicker picker;
        chitra::Backend::Options options;
        options.dataDir = dir.filePath("data");
        options.cacheDir = dir.filePath("cache");
        options.sessionDir = dir.filePath("session");
        options.autoStartICloud = false;
        chitra::Backend backend(options, &picker);
        QAbstractItemModelTester modelTester(backend.rowModel(), QAbstractItemModelTester::FailureReportingMode::QtTest);
        QCOMPARE(backend.totalCount(), 648);
        QQmlApplicationEngine engine;
        QStringList warnings;
        connect(&engine, &QQmlEngine::warnings, this, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.addImageProvider("chitra", backend.createImageProvider());
        const auto detach = qScopeGuard([&] { backend.detachImageProvider(); });
        engine.rootContext()->setContextProperty("backend", &backend);
        engine.rootContext()->setContextProperty("translator", &translator);
        engine.rootContext()->setContextProperty("theme", &theme);
        engine.load(QUrl("qrc:/Main.qml"));
        QVERIFY(!engine.rootObjects().isEmpty());
        auto *window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        QVERIFY(window);
        QVERIFY(QTest::qWaitForWindowExposed(window));
        window->requestActivate();
        QVERIFY(QTest::qWaitForWindowActive(window));
        const QString output = qEnvironmentVariable("CHITRA_QA_ARTIFACTS");
        auto snapshot = [&](const QString &name) {
            if (output.isEmpty())
                return true;
            return window->grabWindow().save(QDir(output).filePath(QString(QTest::currentDataTag()) + "-" + name + ".png"));
        };
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed()) snapshot("failure");
        });
        auto *root = window->contentItem();
        auto *grid = named(root, "gridList");
        auto *rail = named(root, "scrubberRail");
        QVERIFY(grid && rail);
        auto *monthList = findItem(rail, [](QQuickItem *i) { return i->property("contentY").isValid(); });
        QVERIFY(monthList);
        auto march = [&] {
            return findItem(rail, [&](QQuickItem *i) {
                const auto data = mapProperty(i, "modelData");
                return data.value("year").toInt() == 2019 && data.value("month").toInt() == 3 && inViewport(i, monthList);
            });
        };
        auto visibleTile = [&](const QString &key) {
            return findItem(grid, [&](QQuickItem *i) {
                return i->property("compositeKey").toString() == key && inViewport(i, grid);
            });
        };
        for (const QSize size : {QSize(1400, 900), QSize(760, 540), QSize(1120, 740)}) {
            QSignalSpy rendered(window, &QQuickWindow::frameSwapped);
            window->resize(size);
            window->update();
            QVERIFY(rendered.wait(2000));
            QTRY_COMPARE(window->size(), size);
            // Scroll the scrubber as a user would, instantiating its offscreen delegates.
            for (int attempt = 0; attempt < 30 && !march(); ++attempt) {
                const qreal before = monthList->property("contentY").toReal();
                wheel(window, monthList, -360);
                QTRY_VERIFY(march() || monthList->property("contentY").toReal() > before);
                QTRY_VERIFY(!monthList->property("moving").toBool());
            }
            QTRY_VERIFY(march());
            click(window, march());
            // Independent oracle: the first known March asset must occupy the actual viewport.
            QTRY_VERIFY(visibleTile("local:qa|2019-03-0"));
            auto *tile = visibleTile("local:qa|2019-03-0");
            auto *image = findItem(tile, [](QQuickItem *i) { return i->property("source").isValid() && i->property("status").isValid(); });
            QVERIFY(image);
            QTRY_COMPARE(image->property("status").toInt(), 1); // Image.Ready
            QTRY_VERIFY(march()->property("isActiveMonth").toBool());
            // Also prove pixels represent the fixture rather than a ready placeholder.
            const QImage frame = window->grabWindow();
            QVERIFY(!frame.isNull());
            const QPointF pos = tile->mapToScene(QPointF(tile->width() / 2, tile->height() / 2));
            const QColor pixel = frame.pixelColor((pos * frame.devicePixelRatio()).toPoint());
            QVERIFY2(pixel.red() > 150 && pixel.green() < 100, qPrintable(pixel.name()));
            QVERIFY(snapshot(QString("march-%1x%2").arg(size.width()).arg(size.height())));
            // Move away by real wheel input: the next jump must do useful work each time.
            const qreal before = grid->property("contentY").toReal();
            wheel(window, grid, 360);
            QTRY_VERIFY(grid->property("contentY").toReal() < before);
            QTRY_VERIFY(!grid->property("moving").toBool());
        }
        click(window, march());
        QTRY_VERIFY(visibleTile("local:qa|2019-03-0"));
        auto *first = visibleTile("local:qa|2019-03-0");
        click(window, first);
        const int firstIndex = backend.focusedIndex();
        QTRY_VERIFY(visibleTile("local:qa|2019-03-2"));
        click(window, visibleTile("local:qa|2019-03-2"), Qt::ShiftModifier);
        QCOMPARE(backend.selectedCount(), 3);
        QVERIFY(backend.isSelected(firstIndex));
        QVERIFY(backend.isSelected(firstIndex + 1));
        QVERIFY(backend.isSelected(firstIndex + 2));
        click(window, visibleTile("local:qa|2019-03-1"), Qt::ControlModifier);
        QCOMPARE(backend.selectedCount(), 2);
        QVERIFY(!backend.isSelected(firstIndex + 1));
        QTest::keyClick(window, Qt::Key_Escape);
        QCOMPARE(backend.selectedCount(), 0);
        first = visibleTile("local:qa|2019-03-0");
        QVERIFY(first);
        QTest::mouseDClick(window, Qt::LeftButton, Qt::NoModifier,
                           first->mapToScene(QPointF(first->width() / 2, first->height() / 2)).toPoint());
        QTRY_VERIFY(backend.viewerOpen());
        QCOMPARE(backend.viewerAsset().value("filename").toString(), QString("2019-03-0.png"));
        auto *viewer = named(root, "viewerImage");
        QVERIFY(viewer);
        QTRY_COMPARE(viewer->property("status").toInt(), 1);
        QSignalSpy viewerRendered(window, &QQuickWindow::frameSwapped);
        window->update();
        QVERIFY(viewerRendered.wait(2000));
        QGuiApplication::clipboard()->clear();
        click(window, named(root, "viewerCopyButton"));
        QTRY_VERIFY(!QGuiApplication::clipboard()->image().isNull());
        QCOMPARE(QGuiApplication::clipboard()->image().pixelColor(48, 36), QColor("#d02040"));
        QVERIFY(snapshot("viewer"));
        click(window, named(root, "viewerBackButton"));
        QTRY_VERIFY(!backend.viewerOpen());
        click(window, named(root, "navFavorites"));
        QTRY_COMPARE(backend.totalCount(), 108);
        click(window, named(root, "navAll"));
        QTRY_COMPARE(backend.totalCount(), 648);
        QTest::keyClick(window, Qt::Key_D);
        auto *diagnostics = window->findChild<QObject *>("debugDialog");
        QVERIFY(diagnostics);
        QTRY_VERIFY(diagnostics->property("opened").toBool());
        QVERIFY(snapshot("diagnostics"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!diagnostics->property("visible").toBool());
        QTest::keyClick(window, '?');
        auto *help = window->findChild<QObject *>("help");
        QVERIFY(help);
        QTRY_VERIFY(help->property("opened").toBool());
        QVERIFY(snapshot("shortcuts"));
        QTest::keyClick(window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());
        QVERIFY2(warnings.isEmpty(), qPrintable(warnings.join('\n')));
    }
};

QTEST_MAIN(QaUiTests)
#include "qa_ui_tests.moc"
