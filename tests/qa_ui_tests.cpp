// Click-through regression tests: real QML, window input, synthetic local files & mock sidecar.
#include <QAbstractItemModelTester>
#include <QAccessible>
#include <QLibraryInfo>
#include <QVersionNumber>
#include <QBuffer>
#include <QDropEvent>
#include <QMimeData>
#include <QClipboard>
#include <QDate>
#include <QDateTime>
#include <QDir>
#include <QDirIterator>
#include <QElapsedTimer>
#include <QFile>
#include <QFileInfo>
#include <QGuiApplication>
#include <QImage>
#include <QJSValue>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QProcess>
#include <QMutex>
#include <QPointer>
#include <QQmlApplicationEngine>
#include <QQmlComponent>
#include <QQmlContext>
#include <QQmlProperty>
#include <QQueue>
#include <QtQuickTest/quicktest.h>
#include <QQuickItem>
#include <QQuickStyle>
#include <QQuickWindow>
#include <QSGRendererInterface>
#include <QScopeGuard>
#include <QSettings>
#include <QSaveFile>
#include <QStandardPaths>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTemporaryDir>
#include <QTimeZone>
#include <QPointingDevice>
#include <QWheelEvent>
#include <QtTest>
#include <cmath>
#include <functional>
#include <memory>
#include <tuple>
#include <utility>
#include <sqlite3.h>

#include "backend.h"
#include "cachemanager.h"
#include "catalogdb.h"
#include "config.h"
#include "demo.h"
#include "infopanel.h"
#include "singleinstance.h"
#include "maptileprovider.h"
#include "filepicker.h"
#include "theme.h"
#include "thumbnailcap.h"
#include "thumbimageprovider.h"
#include "translator.h"

#include "fixture_assets.h"
#include "search_worker.h"

namespace {

bool isOffscreenPlatform() {
    return QGuiApplication::platformName().contains(QStringLiteral("offscreen"), Qt::CaseInsensitive);
}

QString graphicsApiName(QSGRendererInterface::GraphicsApi api) {
    switch (api) {
    case QSGRendererInterface::Software: return QStringLiteral("Software");
    case QSGRendererInterface::OpenGL: return QStringLiteral("OpenGL");
    case QSGRendererInterface::Vulkan: return QStringLiteral("Vulkan");
    case QSGRendererInterface::Direct3D11: return QStringLiteral("Direct3D11");
    case QSGRendererInterface::Direct3D12: return QStringLiteral("Direct3D12");
    case QSGRendererInterface::Metal: return QStringLiteral("Metal");
    case QSGRendererInterface::Null: return QStringLiteral("Null");
    default: return QStringLiteral("Unknown");
    }
}

QQuickItem *findItem(QQuickItem *root, const std::function<bool(QQuickItem *)> &matches) {
    if (!root)
        return nullptr;
    if (matches(root))
        return root;
    for (auto *child : root->childItems()) {
        if (auto *found = findItem(child, matches))
            return found;
    }
    return nullptr;
}

void collectNamed(QQuickItem *root, const QString &name, QList<QPointer<QQuickItem>> &out) {
    if (!root)
        return;
    if (root->objectName() == name)
        out.append(root);
    const auto children = root->childItems();
    for (QQuickItem *child : children)
        collectNamed(child, name, out);
}

QQuickItem *named(QQuickItem *root, const QString &name) {
    return findItem(root, [&](QQuickItem *i) { return i->objectName() == name; });
}

QVariantMap mapProperty(QQuickItem *item, const char *name) {
    const QVariant value = item->property(name);
    return value.canConvert<QJSValue>() ? value.value<QJSValue>().toVariant().toMap() : value.toMap();
}

bool inViewport(QQuickItem *item, QQuickItem *viewport) {
    if (!item || !viewport || !item->isVisible() || !item->isEnabled()
        || item->width() <= 0 || item->height() <= 0)
        return false;
    const QPointF point = item->mapToItem(viewport, QPointF(item->width() / 2, item->height() / 2));
    return viewport->contains(point);
}

// Layouts position items in the polish pass before the next frame. Until it runs, an
// item that just appeared still reports its old (often zero) position, and an input
// event aimed at its centre lands on something else. That lost the Sign In click in
// icloudAuthSyncBannerAndMediaBadges on a loaded machine: the banner had just become
// visible and the test clicked before the layout ran. Read positions only after it has.
void settle(QQuickWindow *window) {
    QVERIFY2(QQuickTest::qWaitForPolish(window), "window still has items waiting for polish");
}

// Clicks where the item is now, without running the event loop first.
void clickPlaced(QQuickWindow *window, QQuickItem *item, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    QVERIFY2(item != nullptr, "Attempted to click null QQuickItem");
    QVERIFY2(item->isVisible() && item->width() > 0 && item->height() > 0,
             qPrintable(QStringLiteral("Item not clickable: %1").arg(item->objectName())));
    const QPoint point = item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint();
    QTest::mouseMove(window, point);
    QTest::mouseClick(window, Qt::LeftButton, modifiers, point);
}

void click(QQuickWindow *window, QQuickItem *item, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    QPointer<QQuickItem> target(item);
    QVERIFY2(target != nullptr, "Attempted to click null QQuickItem");
    settle(window);
    QVERIFY2(target != nullptr, "Click target was destroyed during settle");
    clickPlaced(window, target, modifiers);
}

// For items a model can rebuild while the window settles, such as map pins: looks the item
// up only after that, so the click can't land on a deleted one (#345).
void clickNamed(QQuickWindow *window, QQuickItem *root, const QString &name) {
    settle(window);
    clickPlaced(window, named(root, name));
}

void rightClick(QQuickWindow *window, QQuickItem *item, QPointF localPos = QPointF(-1, -1)) {
    QPointer<QQuickItem> targetItem(item);
    QVERIFY2(targetItem != nullptr, "Attempted to right-click null QQuickItem");
    settle(window);
    QVERIFY2(targetItem != nullptr, "Right-click target was destroyed during settle");
    QVERIFY2(targetItem->isVisible() && targetItem->width() > 0 && targetItem->height() > 0,
             qPrintable(QStringLiteral("Item not right-clickable: %1").arg(targetItem->objectName())));
    const QPointF target = (localPos.x() >= 0 && localPos.y() >= 0)
                               ? localPos
                               : QPointF(targetItem->width() / 2, targetItem->height() / 2);
    const QPoint point = targetItem->mapToScene(target).toPoint();
    QTest::mouseMove(window, point);
    QTest::mouseClick(window, Qt::RightButton, Qt::NoModifier, point);
}

// Layouts place items on a later polish pass: an item that just became visible can still
// be at its old position for a frame. Waits until a frame leaves its scene rect unchanged.
void waitForPlaced(QQuickWindow *window, QQuickItem *item) {
    QRectF last;
    for (int i = 0; i < 20; ++i) {
        QSignalSpy frame(window, &QQuickWindow::frameSwapped);
        window->update();
        frame.wait(250);
        const QRectF now = item->mapRectToScene(item->boundingRect());
        if (i > 0 && now == last)
            return;
        last = now;
    }
}

// For tests whose content must overflow the window: a native window can be much taller than
// the default one, and then there is nothing left to scroll.
void useDefaultWindowSize(QQuickWindow *window) {
    window->resize(1120, 740);
    QTRY_COMPARE(window->contentItem()->size(), QSizeF(1120, 740));
}

// Presses at the item's centre and moves by delta in steps, leaving the button held: a drag
// that has not been released yet. Release with QTest::mouseRelease at the returned point.
QPoint pressAndDrag(QQuickWindow *window, QQuickItem *item, const QPoint &delta) {
    settle(window);
    const QPoint start = item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint();
    QTest::mouseMove(window, start);
    QTest::mousePress(window, Qt::LeftButton, Qt::NoModifier, start);
    constexpr int steps = 6;
    for (int i = 1; i <= steps; ++i) {
        QTest::mouseMove(window, start + delta * i / steps);
        QTest::qWait(10);
    }
    return start + delta;
}

void doubleClick(QQuickWindow *window, QQuickItem *item) {
    QVERIFY2(item != nullptr, "Attempted to double-click null QQuickItem");
    settle(window);
    const QPoint point = item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint();
    QTest::mouseMove(window, point);
    QTest::mouseDClick(window, Qt::LeftButton, Qt::NoModifier, point);
}

// The time the app reads to judge how fast and how recent wheel and touchpad input is
// (testClockMs in WheelScroller.qml and MapView.qml). For the items driven here it moves only
// with the events the helpers below send and with advance(), so a runner that stalls between
// two events doesn't turn a flick into a slow touch or a fast spin into a slow one.
struct InputClock {
    static inline InputClock *current = nullptr;
    QList<QPointer<QObject>> items;
    double ms = 1000000;

    InputClock() { current = this; }
    ~InputClock() { current = nullptr; }
    bool drive(QObject *item) {
        if (!item || item->metaObject()->indexOfProperty("testClockMs") < 0)
            return false;
        items << item;
        return item->setProperty("testClockMs", ms);
    }
    void advance(int by) {
        ms += by;
        for (const auto &item : std::as_const(items)) {
            if (item)
                item->setProperty("testClockMs", ms);
        }
    }
    static void tick(int by) {
        if (current)
            current->advance(by);
    }
};

// True once a WheelScroller has finished its wheel ease or touchpad coast. Wait for this, not
// for the position to hold still: it also holds still while no frame runs.
bool scrollStopped(const QObject *scroller) {
    return !scroller->property("easing").toBool() && !scroller->property("coasting").toBool();
}

void wheel(QQuickWindow *window, QQuickItem *item, int delta) {
    QVERIFY2(item != nullptr, "Attempted to wheel null QQuickItem");
    settle(window);
    const QPointF pos = item->mapToScene(QPointF(item->width() / 2, item->height() / 2));
    QWheelEvent event(pos, window->mapToGlobal(pos.toPoint()), QPoint(), QPoint(0, delta),
                      Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    event.setTimestamp(QTest::lastMouseTimestamp += 10);
    InputClock::tick(10);
    QCoreApplication::sendEvent(window, &event);
}

void wheelAt(QQuickWindow *window, const QPoint &scenePos, int delta) {
    const QPointF pos(scenePos);
    QWheelEvent event(pos, window->mapToGlobal(scenePos), QPoint(), QPoint(0, delta),
                      Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    event.setTimestamp(QTest::lastMouseTimestamp += 10);
    InputClock::tick(10);
    QCoreApplication::sendEvent(window, &event);
}

// A physical wheel notch as Qt Wayland delivers it: angleDelta from axis_value120 and a
// pixelDelta from the compositor's axis value (15 px per notch with libinput), with no
// scroll phase. Touchpads instead send ScrollBegin/Update/End phases.
// On compositors with pointer gestures (Hyprland) Qt registers only a "touchpad" device on
// the seat, and wheel events carry the seat's primary device: that touchpad, even for a mouse.
const QPointingDevice *waylandSeatDevice() {
    static QPointingDevice *device = [] {
        auto *d = new QPointingDevice(QStringLiteral("touchpad"), 0, QInputDevice::DeviceType::TouchPad,
                                      QPointingDevice::PointerType::Finger,
                                      QInputDevice::Capability::Position, 5, 0);
        return d;
    }();
    return device;
}

void waylandWheel(QQuickWindow *window, QQuickItem *item, int notches, int gapMs = 10) {
    QVERIFY2(item != nullptr, "Attempted to wheel null QQuickItem");
    const QPointF pos = item->mapToScene(QPointF(item->width() / 2, item->height() / 2));
    QWheelEvent event(pos, window->mapToGlobal(pos.toPoint()), QPoint(0, 15 * notches),
                      QPoint(0, 120 * notches), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase,
                      false, Qt::MouseEventNotSynthesized, waylandSeatDevice());
    event.setTimestamp(QTest::lastMouseTimestamp += gapMs);
    InputClock::tick(gapMs);
    QCoreApplication::sendEvent(window, &event);
}

// A two-finger touchpad scroll as Qt Wayland delivers it: ScrollUpdate events (no
// ScrollBegin) whose angleDelta is 12 x the unrounded pixel distance and whose pixelDelta
// is rounded, then ScrollEnd. libinput sends them about every 8 ms; pass gapMs to let frames
// run between them. A test that depends on finger speed or lift timing uses an InputClock.
void touchpadScroll(QQuickWindow *window, const QPointF &scenePos, int angleDelta, int events,
                    int gapMs = 0, Qt::Orientation orientation = Qt::Vertical) {
    const QPointF global = window->mapToGlobal(scenePos);
    const auto send = [&](Qt::ScrollPhase phase, int angle) {
        const QPoint pixels = orientation == Qt::Horizontal ? QPoint(qRound(angle / 12.0), 0)
                                                            : QPoint(0, qRound(angle / 12.0));
        const QPoint angles = orientation == Qt::Horizontal ? QPoint(angle, 0) : QPoint(0, angle);
        QWheelEvent event(scenePos, global, pixels, angles, Qt::NoButton,
                          Qt::NoModifier, phase, false, Qt::MouseEventNotSynthesized, waylandSeatDevice());
        event.setTimestamp(QTest::lastMouseTimestamp += 8);
        InputClock::tick(8);
        QCoreApplication::sendEvent(window, &event);
    };
    for (int i = 0; i < events; ++i) {
        send(Qt::ScrollUpdate, angleDelta);
        if (gapMs > 0)
            QTest::qWait(gapMs);
    }
    send(Qt::ScrollEnd, 0);
}

// A touchpad pinch as Qt Wayland delivers it (zwp_pointer_gestures): native zoom gestures
// whose value is the difference between successive finger-spread scales, so the steps
// add up to the final spread (ten steps of 0.05 end at x1.5).
void touchpadPinch(QQuickWindow *window, const QPointF &scenePos, const QList<qreal> &steps) {
    const QPointF global = window->mapToGlobal(scenePos);
    const auto send = [&](Qt::NativeGestureType type, qreal value) {
        QNativeGestureEvent event(type, waylandSeatDevice(), 2, scenePos, scenePos, global, value, QPointF());
        event.setTimestamp(QTest::lastMouseTimestamp += 8);
        InputClock::tick(8);
        QCoreApplication::sendEvent(window, &event);
    };
    send(Qt::BeginNativeGesture, 0);
    for (qreal step : steps)
        send(Qt::ZoomNativeGesture, step);
    send(Qt::EndNativeGesture, 0);
}

void pressKey(QQuickWindow *window, Qt::Key key, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    if (!window->isActive()) {
        window->requestActivate();
        QTest::qWait(25);
    }
    QTest::keyClick(window, key, modifiers);
}

void pressChar(QQuickWindow *window, char ch, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    if (!window->isActive()) {
        window->requestActivate();
        QTest::qWait(25);
    }
    QTest::keyClick(window, ch, modifiers);
}

// Types ASCII text into the focused item, a key press per character (QTest::keyClicks
// takes only widgets).
void typeText(QQuickWindow *window, const QString &text) {
    for (const QChar ch : text)
        pressChar(window, char(ch.unicode()));
}

bool writeFile(const QString &path, const QByteArray &data) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
}

bool saveSolidPng(const QString &path, const QColor &color, int w = 96, int h = 72) {
    QImage image(w, h, QImage::Format_RGB32);
    image.fill(color);
    return image.save(path, "PNG");
}

class ScriptedPicker : public chitra::FilePicker {
public:
    using FilePicker::FilePicker;

    void enqueueDirectory(const QString &dirPath) { m_dirs.enqueue(dirPath); }
    void enqueueSaveFile(const QString &filePath) { m_files.enqueue(filePath); }
    void enqueueCancelDir() { m_dirs.enqueue(QString()); }
    void enqueueCancelSave() { m_files.enqueue(QString()); }

    int directoryRequests = 0;

    void pickDirectory(const QString &) override {
        ++directoryRequests;
        if (m_dirs.isEmpty()) {
            emit cancelled();
            return;
        }
        const QString next = m_dirs.dequeue();
        if (next.isEmpty())
            emit cancelled();
        else
            emit directoryPicked(next);
    }

    void saveFile(const QString &, const QString &) override {
        if (m_files.isEmpty()) {
            emit cancelled();
            return;
        }
        const QString next = m_files.dequeue();
        if (next.isEmpty())
            emit cancelled();
        else
            emit savePathPicked(next);
    }

    QStringList nextFiles;
    void openFiles(const QString &) override {
        if (nextFiles.isEmpty())
            emit cancelled();
        else
            emit filesPicked(nextFiles);
    }

private:
    QQueue<QString> m_dirs;
    QQueue<QString> m_files;
};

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

// A capture holds physical pixels: its size relative to the window is the only reliable scale
// (under QT_SCALE_FACTOR or fractional scaling the DPR tag and windowHandle DPR can disagree
// with it). The returned frame carries that scale, so `scene point * frame.devicePixelRatio()`
// is always the physical pixel.
static QImage grabScene(QQuickWindow *window) {
    QImage frame = window->grabWindow();
    if (!frame.isNull() && window->width() > 0)
        frame.setDevicePixelRatio(qreal(frame.width()) / window->width());
    return frame;
}

// The physical pixels of a scene-coordinate rectangle.
static QImage cropScene(const QImage &frame, const QRect &scene) {
    const qreal dpr = frame.devicePixelRatio();
    return frame.copy(QRect(qRound(scene.x() * dpr), qRound(scene.y() * dpr),
                            qRound(scene.width() * dpr), qRound(scene.height() * dpr)));
}

// Records every tile the QML asks for (ids look like "dark/11/1817/1568") and answers at once with a
// colour that tells the tiles apart. Requests arrive on Qt's image-reader thread.
class RecordingMapTiles : public QQuickAsyncImageProvider {
public:
    static QColor colorOf(int x, int y) { return QColor((x * 7) % 256, (y * 13) % 256, 128); }

    QStringList requests() const {
        QMutexLocker lock(&m_mutex);
        return m_requested;
    }
    void clear() {
        QMutexLocker lock(&m_mutex);
        m_requested.clear();
    }

    QQuickImageResponse *requestImageResponse(const QString &id, const QSize &) override {
        {
            QMutexLocker lock(&m_mutex);
            m_requested.append(id);
        }
        auto *response = new chitra::MapTileResponse(nullptr, id);
        QImage image(16, 16, QImage::Format_RGB32);
        image.fill(colorOf(id.section('/', 2, 2).toInt(), id.section('/', 3, 3).toInt()));
        // Delivered on the response's own thread, and dropped if a cancel deletes it first.
        QMetaObject::invokeMethod(response, [response, image] { response->finishWithImage(image); },
                                  Qt::QueuedConnection);
        return response;
    }

private:
    mutable QMutex m_mutex;
    QStringList m_requested;
};

// Controls a pointer can operate (buttons, MouseAreas and TapHandlers taking left or right
// clicks) whose screen-reader name is missing: the nearest item carrying an Accessible role,
// the control itself or one it sits in (custom controls put the role on their outer item),
// has no name. A MouseArea marked Accessible.ignored is a convenience, not a control.
QStringList unnamedControls(QQuickItem *root) {
    QStringList missing;
    const auto ignored = [](QQuickItem *item) {
        for (QObject *child : item->children()) {
            if (child->inherits("QQuickAccessibleAttached") && child->property("ignored").toBool())
                return true;
        }
        return false;
    };
    const auto named = [](QQuickItem *item) {
        for (int depth = 0; item && depth < 4; ++depth, item = item->parentItem()) {
            QAccessibleInterface *iface = QAccessible::queryAccessibleInterface(item);
            if (iface && iface->role() != QAccessible::Client && iface->role() != QAccessible::NoRole)
                return !iface->text(QAccessible::Name).trimmed().isEmpty();
        }
        return false;
    };
    const auto describe = [](QQuickItem *item) {
        QStringList path;
        for (QQuickItem *i = item; i && path.size() < 4; i = i->parentItem())
            path << (i->objectName().isEmpty() ? QString::fromLatin1(i->metaObject()->className()) : i->objectName());
        return path.join(QStringLiteral(" < "));
    };
    std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
        if (!item->isVisible() || item->opacity() <= 0)
            return;
        const bool hasTap = std::any_of(item->children().cbegin(), item->children().cend(), [](QObject *c) {
            return c->inherits("QQuickTapHandler");
        });
        const bool interactive = item->inherits("QQuickMouseArea") || item->inherits("QQuickAbstractButton") || hasTap;
        const bool clickable = !item->inherits("QQuickMouseArea")
            || (item->property("acceptedButtons").toInt() & (Qt::LeftButton | Qt::RightButton));
        if (interactive && clickable && item->isEnabled() && item->width() > 0 && item->height() > 0
            && !ignored(item) && !named(item))
            missing << describe(item);
        for (QQuickItem *child : item->childItems())
            walk(child);
    };
    walk(root);
    missing.removeDuplicates();
    return missing;
}

struct UiHarness {
    QTemporaryDir dir;
    QLocale oldLocale;
    Qt::LayoutDirection oldDirection = QGuiApplication::layoutDirection();
    ScriptedPicker picker;
    std::unique_ptr<Translator> translator;
    std::unique_ptr<Theme> theme;
    std::unique_ptr<chitra::Backend> backend;
    std::unique_ptr<QAbstractItemModelTester> modelTester;
    QQmlApplicationEngine engine;
    QStringList warnings;
    QQuickWindow *window = nullptr;
    QQuickItem *root = nullptr;
    QString artifactPrefix;
    bool initialized = false;
    bool icloudWrites = true; // the app's default; false writes writes = false to config.toml
    QByteArray configText; // written to config.toml before the backend starts
    bool demo = false;
    bool openSignIn = false;
    bool autoIndex = false; // as in the app, but on a computer that is plugged in
    // Hyprland's input:touchpad:scroll_factor, answered by a fake hyprctl; 0 runs
    // without Hyprland. Omarchy sets 0.4, and the touchpad recordings were made there.
    // Use a factor other than 1: init waits until the theme has read it.
    qreal hyprlandTouchpadScrollFactor = 0;
    // What the app asked to open in another app (config.toml, and Open with…, as tests have no
    // app chooser); nothing is really opened.
    QList<QUrl> openedUrls;
    bool openerWorks = true;
    std::function<void()> whileOpening; // runs inside the opener, before it answers

    ~UiHarness() {
        if (backend) {
            backend->detachImageProvider();
            backend->detachMapTileProvider();
        }
        if (translator)
            QCoreApplication::removeTranslator(translator.get());
        QLocale::setDefault(oldLocale);
        QGuiApplication::setLayoutDirection(oldDirection);
    }

    bool init(const QString &prefix,
              const QString &language = QStringLiteral("en"),
              bool light = false,
              const std::function<bool(const QString &dataDir, const QString &rootDir)> &seedDb = {},
              const QString &syncExecutable = QString(),
              bool autoStartICloud = false) {
        artifactPrefix = prefix;
        if (!dir.isValid())
            return false;
        if (!QDir(dir.path()).mkpath("theme") || !QDir(dir.path()).mkpath("data"))
            return false;
        if (!writeFile(dir.filePath("language"), language.toUtf8()))
            return false;
        if (light) {
            if (!writeFile(dir.filePath("theme/colors.toml"),
                           "mode = \"light\"\nbackground = \"#eff1f5\"\nforeground = \"#4c4f69\"\naccent = \"#1e66f5\"\n"))
                return false;
        }
        if (seedDb && !seedDb(dir.filePath("data"), dir.path()))
            return false;

        translator = std::make_unique<Translator>(dir.filePath("language"));
        QCoreApplication::installTranslator(translator.get());
        QString hyprctl;
        if (hyprlandTouchpadScrollFactor > 0) {
            hyprctl = dir.filePath("hyprctl");
            if (!writeFile(hyprctl, "#!/bin/sh\necho '{\"option\": \"input:touchpad:scroll_factor\", \"float\": "
                                        + QByteArray::number(hyprlandTouchpadScrollFactor, 'f', 6)
                                        + ", \"set\": true }'\n")
                || !QFile::setPermissions(hyprctl, QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner))
                return false;
        }
        theme = std::make_unique<Theme>(dir.path(), nullptr, hyprctl);
        if (!hyprctl.isEmpty()
            && !QTest::qWaitFor([&] { return theme->touchpadScrollFactor() == hyprlandTouchpadScrollFactor; }, 5000))
            return false;

        chitra::Backend::Options options;
        options.dataDir = dir.filePath("data");
        options.cacheDir = dir.filePath("cache");
        options.sessionDir = dir.filePath("session");
        options.syncExecutable = syncExecutable;
        options.autoStartICloud = autoStartICloud;
        options.configPath = dir.filePath("config/chitra/config.toml");
        if (!icloudWrites)
            configText += "\n[icloud]\nwrites = false\n";
        if (!configText.isEmpty()) {
            QDir().mkpath(QFileInfo(options.configPath).absolutePath());
            QFile config(options.configPath);
            if (!config.open(QIODevice::WriteOnly) || config.write(configText) < 0)
                return false;
        }
        options.sampleLibrary = chitra::demo::findSampleLibrary(QCoreApplication::applicationDirPath());
        options.handoutDir = dir.filePath("handout");
        if (!QDir().mkpath(options.handoutDir))
            return false;
        options.program = SearchWorker::program(options.dataDir);
        options.demo = demo;
        options.openSignIn = openSignIn;
        options.autoIndex = autoIndex;
        options.powerSupplies = dir.filePath("power");
        options.openUrl = [this](const QUrl &url) {
            openedUrls << url;
            if (whileOpening)
                whileOpening();
            return openerWorks;
        };
        backend = std::make_unique<chitra::Backend>(options, &picker);
        modelTester = std::make_unique<QAbstractItemModelTester>(
            backend->rowModel(), QAbstractItemModelTester::FailureReportingMode::QtTest);

        QObject::connect(&engine, &QQmlEngine::warnings, &engine, [&](const QList<QQmlError> &errors) {
            for (const auto &error : errors)
                warnings << error.toString();
        });
        engine.addImageProvider("chitra", backend->createImageProvider());
        engine.addImageProvider("maptile", backend->createMapTileProvider());
        engine.addImageProvider("face", backend->createFaceImageProvider());
        engine.rootContext()->setContextProperty("backend", backend.get());
        engine.rootContext()->setContextProperty("translator", translator.get());
        engine.rootContext()->setContextProperty("theme", theme.get());
        engine.load(QUrl("qrc:/Main.qml"));
        if (engine.rootObjects().isEmpty())
            return false;
        window = qobject_cast<QQuickWindow *>(engine.rootObjects().first());
        if (!window)
            return false;
        if (!QTest::qWaitForWindowExposed(window))
            return false;
        window->requestActivate();
        (void)QTest::qWaitForWindowActive(window, 3000);
        root = window->contentItem();
        initialized = (root != nullptr);
        return initialized;
    }

    bool snapshot(const QString &name) const {
        const QString output = qEnvironmentVariable("CHITRA_QA_ARTIFACTS");
        if (output.isEmpty() || !window)
            return true;
        // The 2x run of the same tests goes on at the same time: it must not write these files too.
        const qreal scale = window->devicePixelRatio();
        const QString suffix = qFuzzyCompare(scale, 1.0) ? QString() : QStringLiteral("@%1x").arg(scale);
        return window->grabWindow().save(QDir(output).filePath(artifactPrefix + "-" + name + suffix + ".png"));
    }

    void verifyGpuIfRequired() const {
        if (qEnvironmentVariable("CHITRA_QA_REQUIRE_GPU") != QLatin1String("1") || !window)
            return;
        auto *ri = window->rendererInterface();
        QVERIFY2(ri != nullptr, "Missing QSGRendererInterface on desktop run");
        const auto api = ri->graphicsApi();
        qInfo("Desktop GPU graphicsApi: %s (platform=%s, window=%dx%d)",
              qPrintable(graphicsApiName(api)),
              qPrintable(QGuiApplication::platformName()),
              window->width(), window->height());
        QVERIFY2(api != QSGRendererInterface::Software && api != QSGRendererInterface::Null,
                 qPrintable(QStringLiteral("Expected hardware GPU graphics API, got %1").arg(graphicsApiName(api))));
    }

    QQuickItem *visibleTile(const QString &key) const {
        auto *grid = named(root, "gridList");
        return findItem(grid, [&](QQuickItem *i) {
            return i->property("compositeKey").toString() == key && inViewport(i, grid);
        });
    }

    QQuickItem *findMonthDelegate(int year, int month) const {
        auto *rail = named(root, "scrubberRail");
        if (!rail || !rail->isVisible())
            return nullptr;
        const QString feName = QStringLiteral("timelineMonth_%1_%2").arg(year).arg(month);
        if (auto *fe = named(rail, feName); fe && inViewport(fe, rail))
            return fe;
        const QString hmName = QStringLiteral("heatmapMonth_%1_%2").arg(year).arg(month);
        if (auto *hm = named(rail, hmName); hm && inViewport(hm, rail))
            return hm;
        return nullptr;
    }

    bool hasVisibleLibraryFocus() const {
        auto *focused = window->activeFocusItem();
        auto *rail = named(root, "scrubberRail");
        if (!focused || !focused->isVisible() || (rail && rail->hasActiveFocus()))
            return false;
        auto *area = named(root, "gridArea");
        for (auto *item = focused; item; item = item->parentItem())
            if (item == area)
                return true;
        return false;
    }

    QQuickItem *scrollScrubberToMonth(int year, int month) {
        auto *rail = named(root, "scrubberRail");
        if (!rail || !rail->isVisible())
            return nullptr;
        if (auto *existing = findMonthDelegate(year, month))
            return existing;

        // Elastic Fisheye fits every year on one page (zero rail scrolling): wait for layout
        // after any view switch, then hover/expand the year band.
        const QString yearName = QStringLiteral("timelineYear_%1").arg(year);
        QQuickItem *yearItem = nullptr;
        QElapsedTimer wait;
        wait.start();
        while (wait.elapsed() < 1000) {
            if (auto *m = findMonthDelegate(year, month))
                return m;
            auto *candidate = named(rail, yearName);
            if (candidate && inViewport(candidate, rail)) {
                yearItem = candidate;
                break;
            }
            QTest::qWait(15);
        }
        if (!yearItem)
            return nullptr;
        const QPoint center = yearItem->mapToScene(QPointF(yearItem->width() / 2, yearItem->height() / 2)).toPoint();
        QTest::mouseMove(window, center);
        wait.restart();
        while (wait.elapsed() < 800) {
            if (auto *m = findMonthDelegate(year, month))
                return m;
            QTest::qWait(15);
        }
        // Fallback click on the year band if offscreen hover didn't expand it yet.
        click(window, yearItem);
        wait.restart();
        while (wait.elapsed() < 800) {
            if (auto *m = findMonthDelegate(year, month))
                return m;
            QTest::qWait(15);
        }
        return findMonthDelegate(year, month);
    }

    void verifyTileRenderedColor(const QString &compositeKey,
                                 const std::function<bool(const QColor &)> &colorMatch,
                                 const QString &desc) {
        QTRY_VERIFY2(visibleTile(compositeKey) != nullptr,
                     qPrintable(QStringLiteral("Tile not visible in viewport: %1").arg(compositeKey)));
        QString observed = QStringLiteral("image not ready");
        QTRY_VERIFY2(([&] {
            // Layout can replace a delegate while we wait. Resolve the asset on
            // each attempt and keep no raw item pointer across frame delivery.
            QPointer<QQuickItem> tile = visibleTile(compositeKey);
            if (!tile || !findItem(tile, [](QQuickItem *i) {
                    // A loaded Loader or transparent sentinel is not a photo.
                    return i->property("paintedWidth").isValid() && i->property("status").toInt() == 1
                        && qFuzzyCompare(i->opacity(), 1.0)
                        && (i->objectName() != "tilePreview" || i->property("hasPreview").toBool());
                }))
                return false;
            window->update();
            const QImage frame = grabScene(window);
            if (frame.isNull() || !tile || tile->property("compositeKey").toString() != compositeKey)
                return false;
            const QPointF pos = tile->mapToScene(QPointF(tile->width() / 2, tile->height() / 2));
            const QPoint px = (pos * frame.devicePixelRatio()).toPoint();
            if (!frame.rect().contains(px))
                return false;
            const QColor pixel = frame.pixelColor(px);
            observed = pixel.name();
            return colorMatch(pixel);
        })(), qPrintable(QStringLiteral("Expected %1 for %2; observed %3").arg(desc, compositeKey, observed)));
    }
};

bool seedMultiYearCatalog(const QString &dataDir, const QString &rootDir) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!db.open())
        return false;
    chitra::SourceInfo source;
    source.sourceId = "icloud";
    source.kind = "icloud";
    source.label = "iCloud Photos";
    source.configJson = "{}";
    if (!db.upsertSource(source))
        return false;

    QVector<chitra::LightAsset> assets;
    QHash<QString, QString> files;
    assets.reserve(108 * 6);
    for (QDate month(2018, 1, 15); month <= QDate(2026, 12, 15); month = month.addMonths(1)) {
        const QString prefix = month.toString("yyyy-MM");
        const QColor color = (month == QDate(2019, 3, 15)) ? QColor("#d02040") : QColor("#208050");
        const QString path = QDir(rootDir).filePath(prefix + ".png");
        if (!saveSolidPng(path, color))
            return false;
        for (int i = 0; i < 6; ++i) {
            chitra::LightAsset a;
            a.sourceId = source.sourceId;
            a.assetId = prefix + "-" + QString::number(i);
            a.filename = a.assetId + ".png";
            a.localDay = month.year() * 10000 + month.month() * 100 + 15;
            a.captureEpochMs = QDateTime(month, QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000;
            a.flags = i == 0 ? chitra::FlagFavorite : chitra::FlagNone;
            a.width = 96;
            a.height = 72;
            files.insert(a.assetId, path);
            assets.push_back(a);
        }
    }
    return fixtures::seedAssets(db, source.sourceId, assets, files);
}

// seedMultiYearCatalog, with twenty people and a pet. Three have a face picture: those are of
// painted portraits (fixtures/portraits). "p-lost" has one that isn't there.
bool seedPeopleCatalog(const QString &dataDir, const QString &rootDir) {
    if (!seedMultiYearCatalog(dataDir, rootDir))
        return false;
    QString sql = "INSERT INTO people (source_id, person_id, full_name, detection_type) VALUES ('icloud', 'rex', 'Rex', 3)";
    const auto person = [&](const QString &id, const QString &name) {
        sql += QStringLiteral(", ('icloud', '%1', '%2', 1)").arg(id, name);
    };
    person("p-adams", "John Adams");
    person("p-jefferson", "Thomas Jefferson");
    person("p-washington", "George Washington");
    person("p-lost", "\u00c9lodie Lost");
    for (int i = 1; i <= 16; ++i)
        person(QStringLiteral("q%1").arg(i, 2, 10, QLatin1Char('0')), QStringLiteral("Q %1").arg(i, 2, 10, QLatin1Char('0')));
    sql += ";INSERT INTO face_crops (source_id, crop_id, person_id, checksum, cached) VALUES ('icloud', 'crop-lost', 'p-lost', 'v', 1)";
    for (const QString &name : {QStringLiteral("adams"), QStringLiteral("jefferson"), QStringLiteral("washington")}) {
        sql += QStringLiteral(", ('icloud', 'crop-%1', 'p-%1', 'v', 1)").arg(name);
        const QString hash = QString::fromLatin1(
            QCryptographicHash::hash("icloud|crop-" + name.toUtf8(), QCryptographicHash::Sha256).toHex());
        const QString folder = QStringLiteral("%1/cache/faces/%2/%3").arg(rootDir, hash.mid(0, 2), hash.mid(2, 2));
        if (!QDir().mkpath(folder)
            || !QFile::copy(QStringLiteral(CHITRA_SOURCE_DIR "/fixtures/portraits/crop-%1.jpg").arg(name), folder + '/' + hash + ".jpg"))
            return false;
    }
    sqlite3 *db = nullptr;
    const bool ok = sqlite3_open(QDir(dataDir).filePath("catalog.db").toUtf8().constData(), &db) == SQLITE_OK
        && sqlite3_exec(db, sql.toUtf8().constData(), nullptr, nullptr, nullptr) == SQLITE_OK;
    sqlite3_close(db);
    return ok;
}

// A small library spanning only 2023..2025 (like a single album): with so few years, each
// year's band on the fisheye rail is taller than the expanded-year height.
bool seedFewYearsCatalog(const QString &dataDir, const QString &rootDir) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!db.open())
        return false;
    chitra::SourceInfo source;
    source.sourceId = "icloud";
    source.kind = "icloud";
    source.label = "iCloud Photos";
    source.configJson = "{}";
    if (!db.upsertSource(source))
        return false;
    const QString path = QDir(rootDir).filePath("few-years.png");
    if (!saveSolidPng(path, QColor("#208050")))
        return false;
    QVector<chitra::LightAsset> assets;
    QHash<QString, QString> files;
    for (QDate month(2023, 6, 15); month <= QDate(2025, 4, 15); month = month.addMonths(2)) {
        for (int i = 0; i < 3; ++i) {
            chitra::LightAsset a;
            a.sourceId = source.sourceId;
            a.assetId = month.toString("yyyy-MM") + "-" + QString::number(i);
            a.filename = a.assetId + ".png";
            a.localDay = month.year() * 10000 + month.month() * 100 + 15;
            a.captureEpochMs = QDateTime(month, QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000;
            a.width = 96;
            a.height = 72;
            files.insert(a.assetId, path);
            assets.push_back(a);
        }
    }
    return fixtures::seedAssets(db, source.sourceId, assets, files);
}

// A 68-year family archive (1960..2026 plus a sparse 1-photo oldest decade in 1954, spanning
// 8 decades) that exceeds the flat timeline rail's vertical capacity, with distinct solid-color
// marker months in multiple decades and a short oldest decade (< 1 viewport tall).
bool seedTimelineYearsCatalog(const QString &dataDir, const QString &rootDir, int firstYear) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!db.open())
        return false;
    chitra::SourceInfo source;
    source.sourceId = "icloud";
    source.kind = "icloud";
    source.label = "iCloud Photos";
    source.configJson = "{}";
    if (!db.upsertSource(source))
        return false;

    const QString greenPath = QDir(rootDir).filePath("many-green.png");
    const QString bluePath = QDir(rootDir).filePath("many-blue.png");
    const QString redPath = QDir(rootDir).filePath("many-red.png");
    const QString purplePath = QDir(rootDir).filePath("many-purple.png");
    if (!saveSolidPng(greenPath, QColor("#208050"))
            || !saveSolidPng(bluePath, QColor("#2050d0"))
            || !saveSolidPng(redPath, QColor("#d02040"))
            || !saveSolidPng(purplePath, QColor("#9020c0")))
        return false;

    QVector<chitra::LightAsset> assets;
    QHash<QString, QString> files;
    assets.reserve(70 * 6);
    QList<int> years;
    if (firstYear > 1954)
        years.push_back(1954);
    for (int year = firstYear; year <= 2026; ++year)
        years.push_back(year);
    for (int year : years) {
        const QList<int> months = (year == 1954) ? QList<int>{5}
                                : (year == 2025) ? QList<int>{7, 11}
                                : (year == 1994) ? QList<int>{1, 6, 12}
                                : (year == 1975) ? QList<int>{9, 12}
                                : QList<int>{4, 10};
        const int countPerMonth = (year == 1954) ? 1 : 3;
        for (int month : months) {
            const QDate date(year, month, 15);
            const QString prefix = date.toString("yyyy-MM");
            const QString path = (year == 2025 && month == 7) ? bluePath
                               : (year == 1994 && month == 6) ? redPath
                               : (year == 1975 && month == 9) ? purplePath
                               : greenPath;
            for (int i = 0; i < countPerMonth; ++i) {
                chitra::LightAsset a;
                a.sourceId = source.sourceId;
                a.assetId = prefix + "-" + QString::number(i);
                a.filename = a.assetId + ".png";
                a.localDay = year * 10000 + month * 100 + 15;
                a.captureEpochMs = QDateTime(date, QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000;
                a.width = 96;
                a.height = 72;
                files.insert(a.assetId, path);
                assets.push_back(a);
            }
        }
    }
    return fixtures::seedAssets(db, source.sourceId, assets, files);
}

bool seedManyYearsCatalog(const QString &dataDir, const QString &rootDir) {
    return seedTimelineYearsCatalog(dataDir, rootDir, 1960);
}

// 14 populated years across a 122-year span (2015..2026 plus stray EXIF outlier dates 1970 & 1904):
// tests that decade collapse keys off populated year count vs rail height, not (maxYear - minYear).
bool seedOutlierYearsCatalog(const QString &dataDir, const QString &rootDir) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!db.open())
        return false;
    chitra::SourceInfo source;
    source.sourceId = "icloud";
    source.kind = "icloud";
    source.label = "iCloud Photos";
    source.configJson = "{}";
    if (!db.upsertSource(source))
        return false;

    const QString greenPath = QDir(rootDir).filePath("outlier-green.png");
    const QString redPath = QDir(rootDir).filePath("outlier-red.png");
    if (!saveSolidPng(greenPath, QColor("#208050")) || !saveSolidPng(redPath, QColor("#d02040")))
        return false;

    QList<int> years = {1904, 1970};
    for (int y = 2015; y <= 2026; ++y)
        years.push_back(y);

    QVector<chitra::LightAsset> assets;
    QHash<QString, QString> files;
    for (int year : years) {
        const QDate date(year, 5, 15);
        const QString prefix = date.toString("yyyy-MM");
        const QString path = (year == 1970) ? redPath : greenPath;
        for (int i = 0; i < 3; ++i) {
            chitra::LightAsset a;
            a.sourceId = source.sourceId;
            a.assetId = prefix + "-" + QString::number(i);
            a.filename = a.assetId + ".png";
            a.localDay = year * 10000 + 515;
            a.captureEpochMs = QDateTime(date, QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000;
            a.width = 96;
            a.height = 72;
            files.insert(a.assetId, path);
            assets.push_back(a);
        }
    }
    return fixtures::seedAssets(db, source.sourceId, assets, files);
}

// 12 iCloud photos from Nov 2026 with blue cached thumbnails and no favorites.
bool seedCachedICloudPhotos(const QString &dataDir, const QString &rootDir) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!db.open())
        return false;
    chitra::SourceInfo icloud;
    icloud.sourceId = "icloud";
    icloud.kind = "icloud";
    icloud.label = "iCloud Photos";
    if (!db.upsertSource(icloud))
        return false;

    QImage blue(96, 72, QImage::Format_RGB32);
    blue.fill(QColor("#2050d0"));
    QByteArray bluePng;
    QBuffer buffer(&bluePng);
    if (!buffer.open(QIODevice::WriteOnly) || !blue.save(&buffer, "PNG"))
        return false;
    chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
    QVector<chitra::LightAsset> cloud;
    for (int i = 0; i < 12; ++i) {
        chitra::LightAsset a;
        a.sourceId = icloud.sourceId;
        a.assetId = QString("cloud-%1").arg(i);
        a.filename = a.assetId + ".HEIC";
        a.thumbChecksum = "qa-thumb-" + a.assetId;
        a.localDay = 20261115;
        a.captureEpochMs = QDateTime(QDate(2026, 11, 15), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000;
        a.width = 96;
        a.height = 72;
        if (cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", bluePng).isEmpty())
            return false;
        cloud.push_back(a);
    }

    return fixtures::seedAssets(db, icloud.sourceId, cloud);
}

// #49 fixture: five years of iCloud photos (40 a month, ids "yyyy-MM-i") with no thumbnail on
// disk, like the years the eager prefetch hasn't reached.
bool seedUncachedICloudYears(const QString &dataDir, const QString &) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!db.open())
        return false;
    chitra::SourceInfo icloud;
    icloud.sourceId = "icloud";
    icloud.kind = "icloud";
    icloud.label = "iCloud Photos";
    if (!db.upsertSource(icloud))
        return false;
    QVector<chitra::LightAsset> assets;
    for (QDate month(2021, 1, 15); month <= QDate(2025, 12, 15); month = month.addMonths(1)) {
        for (int i = 0; i < 40; ++i) {
            chitra::LightAsset a;
            a.sourceId = icloud.sourceId;
            a.assetId = QString("%1-%2").arg(month.toString("yyyy-MM")).arg(i);
            a.filename = a.assetId + ".HEIC";
            a.thumbChecksum = "t-" + a.assetId;
            a.localDay = month.year() * 10000 + month.month() * 100 + 15;
            a.captureEpochMs = QDateTime(month, QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000;
            a.width = 96;
            a.height = 72;
            assets.push_back(a);
        }
    }
    return fixtures::seedAssets(db, icloud.sourceId, assets);
}

// A signed-in sidecar that never answers a download and appends every command it gets to
// <script>.jsonl, in the order the app sent them.
QString recordingSidecar(const QString &directory) {
    const QString file = QDir(directory).filePath("recording-sync");
    const QByteArray script = R"PY(#!/usr/bin/env python3
import json, sys
from pathlib import Path
log = Path(sys.argv[0]).with_suffix('.jsonl')
for line in sys.stdin:
    msg = json.loads(line)
    with log.open('a') as out:
        out.write(json.dumps(msg) + '\n')
    cmd = msg.get('cmd')
    if cmd == 'hello':
        print(json.dumps({'event': 'hello', 'id': msg.get('id'), 'ok': True}), flush=True)
    elif cmd == 'auth_resume':
        print(json.dumps({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'qa@example.com', 'hint': ''}), flush=True)
    elif cmd == 'shutdown':
        break
)PY";
    if (!writeFile(file, script) || !QFile::setPermissions(file, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner))
        return QString();
    return file;
}

// The commands recordingSidecar has logged so far (complete lines only).
QList<QJsonObject> recordedCommands(const QString &sidecar) {
    QFile log(QFileInfo(sidecar).path() + "/recording-sync.jsonl");
    QList<QJsonObject> out;
    if (!log.open(QIODevice::ReadOnly))
        return out;
    QList<QByteArray> lines = log.readAll().split('\n');
    lines.removeLast(); // empty after the last newline, or a line still being written
    for (const QByteArray &line : std::as_const(lines))
        out << QJsonDocument::fromJson(line).object();
    return out;
}

bool isThumbFetch(const QJsonObject &cmd, const QString &priority) {
    return cmd.value("cmd").toString() == "fetch_assets" && cmd.value("tier").toString() == "thumb"
        && cmd.value("priority").toString() == priority;
}

bool isThumbCancel(const QJsonObject &cmd) {
    return cmd.value("cmd").toString() == "cancel_fetches" && cmd.value("tier").toString() == "thumb";
}

// The recorder's log once it has caught up with the app: every command sent before this call,
// then one marker, a fetch for `markerId` alone (a photo without a thumbnail that nothing
// else asks for by itself). The recorder is another process, so a command the app has just
// sent may not be in its log yet; it logs in order. Empty on a timeout.
QList<QJsonObject> caughtUpCommands(chitra::Backend *backend, const QString &sidecar, const QString &markerId) {
    const qsizetype from = recordedCommands(sidecar).size(); // past any earlier marker, which was waited for
    QList<QJsonObject> caughtUp;
    backend->requestMapThumbnails({"icloud|" + markerId});
    (void)QTest::qWaitFor([&] {
        const QList<QJsonObject> cmds = recordedCommands(sidecar);
        for (qsizetype i = from; i < cmds.size(); ++i) {
            if (isThumbFetch(cmds.at(i), "high") && cmds.at(i).value("asset_ids").toArray() == QJsonArray{markerId})
                caughtUp = cmds.first(i + 1);
        }
        return !caughtUp.isEmpty();
    });
    return caughtUp;
}

// F0.8c fixture: 4 iCloud photos from Nov 2026 (green cached thumbnails) and 4 from
// Jun 2015 (blue cached thumbnails), with a tiny thumbnail cap in settings.ini. The cap
// is applied here, before the window exists, so 2015's thumbnails are already gone
// when tiles first ask for them; the newest year stays whatever the cap.
bool seedCappedICloud(const QString &dataDir, const QString &rootDir) {
    const QString dbPath = QDir(dataDir).filePath("catalog.db");
    const QString cacheDir = QDir(rootDir).filePath("cache");
    QStringList oldThumbs;
    {
        chitra::CatalogDb db(dbPath);
        if (!db.open())
            return false;
        chitra::SourceInfo icloud;
        icloud.sourceId = "icloud";
        icloud.kind = "icloud";
        icloud.label = "iCloud Photos";
        if (!db.upsertSource(icloud))
            return false;
        chitra::CacheManager cache(&db, cacheDir);
        QVector<chitra::LightAsset> assets;
        for (const auto &[prefix, day, color] : {std::tuple{QString("new"), QDate(2026, 11, 15), QColor("#208050")},
                                                 std::tuple{QString("old"), QDate(2015, 6, 15), QColor("#2050d0")}}) {
            QImage img(96, 72, QImage::Format_RGB32);
            img.fill(color);
            QByteArray png;
            QBuffer buffer(&png);
            if (!buffer.open(QIODevice::WriteOnly) || !img.save(&buffer, "PNG"))
                return false;
            for (int i = 0; i < 4; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString("%1-%2").arg(prefix).arg(i);
                a.filename = a.assetId + ".HEIC";
                a.thumbChecksum = "t-" + a.assetId;
                a.localDay = day.year() * 10000 + day.month() * 100 + day.day();
                a.captureEpochMs = QDateTime(day, QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000;
                a.width = 96;
                a.height = 72;
                assets.push_back(a);
                const QString path = cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", png);
                if (path.isEmpty())
                    return false;
                if (prefix == "old")
                    oldThumbs << path;
            }
        }
        if (!fixtures::seedAssets(db, "icloud", assets))
            return false;
    }
    QSettings settings(QDir(dataDir).filePath("settings.ini"), QSettings::IniFormat);
    settings.setValue("cache/limit_gb", "0.00000001"); // ~10 bytes: only the newest year's thumbnails stay
    settings.sync();
    const auto result = chitra::ThumbnailCap::enforce(dbPath, cacheDir, 1);
    if (result.evicted != 4)
        return false;
    for (const QString &path : oldThumbs)
        if (QFileInfo::exists(path))
            return false;
    return true;
}

bool isGreenPixel(const QColor &c) { return c.green() > 100 && c.red() < 80 && c.blue() < 110; }

bool isRedPixel(const QColor &c) { return c.red() > 150 && c.green() < 100 && c.blue() < 110; }
bool isBluePixel(const QColor &c) { return c.blue() > 150 && c.red() < 100; }
bool isYellowPixel(const QColor &c) { return c.red() > 180 && c.green() > 160 && c.blue() < 90; }

// #10 fixture: a 2400x1600 photo with a solid red third, a 1 px checker, and a solid blue third,
// plus a second small photo so stepping can reset zoom.
bool seedZoomCatalog(const QString &dataDir, const QString &rootDir) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!db.open())
        return false;
    chitra::SourceInfo source;
    source.sourceId = "icloud";
    source.kind = "icloud";
    source.label = "iCloud Photos";
    source.configJson = "{}";
    if (!db.upsertSource(source))
        return false;

    QImage big(2400, 1600, QImage::Format_RGB32);
    const QRgb red = qRgb(0xc0, 0x20, 0x30);
    const QRgb blue = qRgb(0x20, 0x40, 0xc0);
    for (int y = 0; y < big.height(); ++y) {
        QRgb *line = reinterpret_cast<QRgb *>(big.scanLine(y));
        for (int x = 0; x < big.width(); ++x) {
            if (x < 800)
                line[x] = red;
            else if (x < 1600)
                line[x] = ((x + y) & 1) ? qRgb(255, 255, 255) : qRgb(0, 0, 0);
            else
                line[x] = blue;
        }
    }
    const QString bigPath = QDir(rootDir).filePath("zoom.png");
    const QString smallPath = QDir(rootDir).filePath("other.png");
    if (!big.save(bigPath, "PNG") || !saveSolidPng(smallPath, QColor("#208050")))
        return false;

    chitra::LightAsset zoom;
    zoom.sourceId = source.sourceId;
    zoom.assetId = "zoom-0";
    zoom.filename = "zoom.png";
    zoom.localDay = 20240615;
    zoom.captureEpochMs = QDateTime(QDate(2024, 6, 15), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch();
    zoom.width = 2400;
    zoom.height = 1600;
    chitra::LightAsset other = zoom;
    other.assetId = "other-0";
    other.filename = "other.png";
    other.captureEpochMs -= 1000;
    other.width = 96;
    other.height = 72;
    return fixtures::seedAssets(db, source.sourceId, {zoom, other}, {{zoom.assetId, bigPath}, {other.assetId, smallPath}});
}

// Three iCloud photos on one day: the newest in Lisbon with an iPhone's EXIF in its thumbnail
// (as Apple's derivatives keep it), the others without location or camera tags.
bool seedInfoCatalog(const QString &dataDir, const QString &rootDir) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!db.open())
        return false;
    chitra::SourceInfo icloud;
    icloud.sourceId = "icloud";
    icloud.kind = "icloud";
    icloud.label = "iCloud Photos";
    if (!db.upsertSource(icloud))
        return false;
    chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));

    // Big-endian TIFF: IFD0 with Make and Model, nothing else.
    QByteArray tiff("MM\x00\x2a\x00\x00\x00\x08", 8);
    const QByteArray make("Apple\0", 6), model("iPhone 16 Pro\0", 14);
    const quint32 dataAt = 8 + 2 + 2 * 12 + 4;
    auto be16 = [](quint16 v) { return QByteArray(1, char(v >> 8)) + QByteArray(1, char(v & 0xff)); };
    auto be32 = [&](quint32 v) { return be16(quint16(v >> 16)) + be16(quint16(v & 0xffff)); };
    tiff += be16(2);
    tiff += be16(0x010F) + be16(2) + be32(quint32(make.size())) + be32(dataAt);
    tiff += be16(0x0110) + be16(2) + be32(quint32(model.size())) + be32(dataAt + quint32(make.size()));
    tiff += be32(0) + make + model;

    QVector<chitra::LightAsset> assets;
    const QList<QColor> colors{QColor("#d04040"), QColor("#40a060"), QColor("#4060d0")};
    for (int i = 0; i < 3; ++i) {
        chitra::LightAsset a;
        a.sourceId = "icloud";
        a.assetId = QString("info-%1").arg(i);
        a.filename = QString("IMG_48%1.HEIC").arg(21 + i);
        a.thumbChecksum = "t-" + a.assetId;
        a.localDay = 20250315;
        a.captureEpochMs = QDateTime(QDate(2025, 3, 15), QTime(18, 42 - i), QTimeZone::UTC).toMSecsSinceEpoch();
        a.tzOffsetSec = -8 * 3600; // taken at 10:42 local: neither UTC nor this machine's time (#455)
        a.width = 4032;
        a.height = 3024;
        assets.push_back(a);

        QImage img(96, 72, QImage::Format_RGB32);
        img.fill(colors.at(i));
        QByteArray jpeg;
        QBuffer buf(&jpeg);
        buf.open(QIODevice::WriteOnly);
        if (!img.save(&buf, "JPEG"))
            return false;
        if (i == 0) {
            const QByteArray payload = QByteArray("Exif\0\0", 6) + tiff;
            jpeg = jpeg.left(2) + QByteArray("\xff\xe1", 2) + be16(quint16(payload.size() + 2)) + payload + jpeg.mid(2);
        }
        if (cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "jpg", jpeg).isEmpty())
            return false;
    }
    return fixtures::seedAssets(db, "icloud", assets) && db.setAssetLocation("icloud", "info-0", 38.7139, -9.1334);
}

} // namespace

// Drive the real backend at its external sidecar boundary; state and media stay synthetic.
static QString syncStatusSidecar(const QString &directory) {
    const QString file = QDir(directory).filePath("sync-status.py");
    const QByteArray paths = QJsonDocument(QJsonArray{QDir(directory).filePath("state.json"),
                                                     QDir(directory).filePath("commands.jsonl")}).toJson(QJsonDocument::Compact);
    const QByteArray script = "#!/usr/bin/env python3\nimport json, sys\nstate_path, log_path = " + paths + R"PY(
def emit(obj):
    print(json.dumps(obj), flush=True)
for line in sys.stdin:
    msg = json.loads(line)
    with open(log_path, 'a') as log:
        log.write(json.dumps(msg) + '\n')
    with open(state_path) as source:
        state = json.load(source)
    cmd = msg.get('cmd')
    def progress(phase=None):
        emit({'event': 'sync_progress', 'phase': phase or state['phase'], 'synced': state.get('synced', 125480), 'total': 300000})
        if 'background' in state:
            emit({'event': 'background_progress', **state['background']})
    if cmd == 'hello':
        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True, 'protocol': 3})
    elif cmd == 'auth_resume':
        emit({'event': 'auth_state', 'state': state['auth'], 'apple_id': 'qa@example.com'})
        progress()
    elif cmd == 'sync_start':
        for event in state.get('events', []):
            emit(event)
        progress()
        if state.get('dies'):
            sys.exit(1)
    elif cmd == 'sync_stop' and not state.get('hold_stop', False):
        progress('idle')
    elif cmd == 'shutdown':
        break
)PY";
    if (!writeFile(file, script) || !QFile::setPermissions(file, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner))
        return {};
    return file;
}

static bool syncStatusState(const QString &directory, const QString &auth, const QString &phase, bool holdStop = false, int synced = 125480,
                            const QJsonObject &more = {}) {
    // The child may read between any two UI events. Never expose a half-written fixture.
    QSaveFile file(QDir(directory).filePath("state.json"));
    QJsonObject object{{"auth", auth}, {"phase", phase}, {"hold_stop", holdStop}, {"synced", synced}};
    for (auto it = more.begin(); it != more.end(); ++it)
        object.insert(it.key(), it.value());
    const QByteArray state = QJsonDocument(object).toJson();
    return file.open(QIODevice::WriteOnly) && file.write(state) == state.size() && file.commit();
}

// Runs SQL on the catalog through its own connection, as the sidecar would.
static bool execCatalog(const QString &dataDir, const QByteArray &sql) {
    sqlite3 *raw = nullptr;
    if (sqlite3_open(QDir(dataDir).filePath("catalog.db").toUtf8().constData(), &raw) != SQLITE_OK)
        return false;
    sqlite3_busy_timeout(raw, 5000);
    const int rc = sqlite3_exec(raw, sql.constData(), nullptr, nullptr, nullptr);
    sqlite3_close(raw);
    return rc == SQLITE_OK;
}

// seedMultiYearCatalog, last looked at when added times were 1000, with one photo added since.
static bool seedOneNewPhoto(const QString &dataDir, const QString &rootDir) {
    return seedMultiYearCatalog(dataDir, rootDir)
        && execCatalog(dataDir, "UPDATE sources SET last_opened_epoch_ms = 1000 WHERE source_id = 'icloud';"
                                "UPDATE assets SET added_epoch_ms = 500;"
                                "UPDATE assets SET added_epoch_ms = 2000 WHERE asset_id = '2026-12-0';");
}

// A photo newer than everything in seedMultiYearCatalog, synced with its thumbnail.
static bool addNewestPhoto(const QString &dataDir, const QByteArray &id, int day, int addedMs) {
    const QString relPath = QStringLiteral("thumb/new-%1.png").arg(QString::fromUtf8(id));
    const QString thumb = QDir(dataDir).filePath("../cache/" + relPath);
    return QDir().mkpath(QFileInfo(thumb).absolutePath()) && saveSolidPng(thumb, QColor("#208050"))
        && execCatalog(dataDir, "INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, "
                                "  local_day, added_epoch_ms) VALUES ('icloud', '" + id + "', '', '', "
                                + QByteArray::number(1797336000000LL + (day - 15) * 86400000LL) + ", "
                                + QByteArray::number(20261200 + day) + ", " + QByteArray::number(addedMs) + ");"
                                "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes) VALUES ('icloud|"
                                + id + "', 'thumb', '" + relPath.toUtf8() + "', "
                                + QByteArray::number(QFileInfo(thumb).size()) + ");");
}

static qint64 storedNewCutoff(const QString &dataDir) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!db.open())
        return -1;
    for (const auto &source : db.listSources(false))
        if (source.sourceId == QLatin1String("icloud"))
            return source.lastOpenedEpochMs;
    return -1;
}

// A signed-in sidecar that reports a catalog change for every sync it is asked for.
static QString catalogBatchSidecar(const QString &directory) {
    const QString file = QDir(directory).filePath("catalog-batch.py");
    const QByteArray script = R"PY(#!/usr/bin/env python3
import json, sys
def emit(obj):
    print(json.dumps(obj), flush=True)
for line in sys.stdin:
    msg = json.loads(line)
    cmd = msg.get('cmd')
    if cmd == 'hello':
        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True, 'protocol': 3})
    elif cmd == 'auth_resume':
        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'qa@example.com'})
    elif cmd == 'sync_start':
        emit({'event': 'catalog_batch'})
        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 1, 'total': 1})
    elif cmd == 'shutdown':
        break
)PY";
    if (!writeFile(file, script) || !QFile::setPermissions(file, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner))
        return {};
    return file;
}

// seedMultiYearCatalog as the iCloud library of the account that signed in first.
static bool seedICloudLibrary(const QString &dataDir, const QString &rootDir) {
    return seedMultiYearCatalog(dataDir, rootDir)
        && execCatalog(dataDir, "UPDATE sources SET last_opened_epoch_ms = 1000, account_id = 'first' "
                                "WHERE source_id = 'icloud';");
}

// A sidecar whose cached session belongs to another account than the library. The first
// clear_library fails, the next one works and the new account's only photo is synced.
static QString otherAccountSidecar(const QString &directory) {
    const QString file = QDir(directory).filePath("other-account.py");
    const QByteArray script = R"PY(#!/usr/bin/env python3
import json, sqlite3, sys
from pathlib import Path
db = sys.argv[sys.argv.index('--db') + 1]
log = Path(sys.argv[0]).with_suffix('.commands')
clears = 0
def emit(event, **fields):
    print(json.dumps({'event': event, **fields}), flush=True)
def auth(state, apple_id='new@example.com'):
    emit('auth_state', state=state, apple_id=apple_id)
for line in sys.stdin:
    msg = json.loads(line)
    cmd = msg.get('cmd')
    with log.open('a') as out:
        out.write(cmd + '\n')
    if cmd == 'hello':
        emit('hello', id=msg.get('id'), ok=True, protocol=6)
    elif cmd == 'auth_resume':
        auth('account_mismatch')
    elif cmd == 'sign_out':
        auth('needs_login', '')
    elif cmd == 'clear_library':
        clears += 1
        auth('clearing_library')
        if clears == 1:
            emit('error', code='clear_library', message='Could not clear the library: disk full')
            auth('account_mismatch')
            continue
        with sqlite3.connect(db) as catalog:
            catalog.execute("DELETE FROM assets WHERE source_id = 'icloud'")
        emit('library_cleared')
        auth('authenticated')
    elif cmd == 'sync_start':
        with sqlite3.connect(db) as catalog:
            catalog.execute("INSERT OR IGNORE INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, "
                            "local_day, added_epoch_ms) VALUES ('icloud', 'theirs', '', '', 1797336000000, 20261215, 2000)")
        emit('catalog_batch')
        emit('sync_progress', phase='idle', synced=1, total=1)
    elif cmd == 'shutdown':
        break
)PY";
    if (!writeFile(file, script) || !QFile::setPermissions(file, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner))
        return {};
    return file;
}

// A sidecar that signs out (v11). Removing the library deletes its rows, reports 40 percent and
// then waits until `finish` exists next to it.
static QString signOutSidecar(const QString &directory, const QString &state = QStringLiteral("authenticated")) {
    const QString file = QDir(directory).filePath("sign-out.py");
    const QByteArray script = R"PY(#!/usr/bin/env python3
import json, sqlite3, sys, time
from pathlib import Path
db = sys.argv[sys.argv.index('--db') + 1]
log = Path(sys.argv[0]).with_suffix('.commands')
finish = Path(sys.argv[0]).with_name('finish')
def emit(event, **fields):
    print(json.dumps({'event': event, **fields}), flush=True)
def auth(state, apple_id=''):
    emit('auth_state', state=state, apple_id=apple_id)
for line in sys.stdin:
    msg = json.loads(line)
    cmd = msg.get('cmd')
    with log.open('a') as out:
        out.write(cmd + (' remove' if msg.get('remove_library') else '') + '\n')
    if cmd == 'hello':
        emit('hello', id=msg.get('id'), ok=True, protocol=15)
    elif cmd == 'auth_resume':
        auth('@STATE@', 'qa@example.com')
    elif cmd == 'sign_out' and msg.get('remove_library'):
        auth('clearing_library')
        with sqlite3.connect(db) as catalog:
            for table in ('upload_queue', 'assets', 'masters', 'albums'):
                catalog.execute('DELETE FROM ' + table)
        emit('library_cleared')
        emit('library_removal', percent=40)
        while not finish.exists():
            time.sleep(0.02)
        if finish.read_text() == 'fail':
            emit('error', code='clear_library', reason='remove_library', message='disk trouble')
        auth('needs_login')
    elif cmd == 'sign_out':
        auth('needs_login')
    elif cmd == 'shutdown':
        break
)PY";
    if (!writeFile(file, QByteArray(script).replace("@STATE@", state.toUtf8()))
        || !QFile::setPermissions(file, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner))
        return {};
    return file;
}

static int sentToSignOutSidecar(const QTemporaryDir &dir, const QByteArray &command) {
    QFile log(dir.filePath("sign-out.commands"));
    return log.open(QIODevice::ReadOnly) ? int(log.readAll().split('\n').count(command)) : 0;
}

// F1.18 slideshow fixture: six iCloud photos on one day, newest first. s2's display image is
// corrupt, s3 is a video whose still is blue, s4 a Live Photo with its clip on disk, and s5
// wraps round to s0. Each photo is 1-coloured, so a pixel names it. The interval is long
// enough never to pass by itself: tests trigger the timer instead.
const QColor kSlideRed("#d02040"), kSlideGreen("#20a050"), kSlideBlue("#2050d0"), kSlideAmber("#c88a20"),
    kSlidePurple("#8040c0");

bool writeSlideshowConfig(const QString &rootDir) {
    return QDir().mkpath(QDir(rootDir).filePath("config/chitra"))
        && writeFile(QDir(rootDir).filePath("config/chitra/config.toml"), "[slideshow]\ninterval_s = 600\n");
}

QByteArray solidPngBytes(const QColor &color, int w = 160, int h = 120) {
    QImage img(w, h, QImage::Format_RGB32);
    img.fill(color);
    QByteArray out;
    QBuffer buffer(&out);
    buffer.open(QIODevice::WriteOnly);
    img.save(&buffer, "PNG");
    return out;
}

chitra::LightAsset slideshowAsset(int i, quint8 flags = chitra::FlagNone) {
    chitra::LightAsset a;
    a.sourceId = "icloud";
    a.assetId = QStringLiteral("s%1").arg(i);
    a.filename = a.assetId + (flags & chitra::FlagVideo ? ".MOV" : ".PNG");
    a.localDay = 20261210;
    a.captureEpochMs = QDateTime(QDate(2026, 12, 10), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000;
    a.width = 160;
    a.height = 120;
    a.flags = flags;
    return a;
}

bool seedSlideshowCatalog(const QString &dataDir, const QString &rootDir) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}) || !writeSlideshowConfig(rootDir))
        return false;
    QVector<chitra::LightAsset> assets;
    QHash<QString, QString> files;
    const QList<QColor> colors = {kSlideRed, kSlideGreen, QColor(), kSlideBlue, kSlideAmber, kSlidePurple};
    for (int i = 0; i < colors.size(); ++i) {
        assets << slideshowAsset(i, i == 3 ? quint8(chitra::FlagVideo) : i == 4 ? quint8(chitra::FlagLivePhoto) : quint8(0));
        const QString path = QDir(rootDir).filePath(assets.last().filename);
        // s4 is portrait among landscape photos, so a crossfade into it has sides to fade.
        const QByteArray bytes = i == 2 ? QByteArray("not an image") : i == 3 ? QByteArray("fake-mov")
            : i == 4 ? solidPngBytes(colors.at(i), 60, 120) : solidPngBytes(colors.at(i));
        if (!writeFile(path, bytes))
            return false;
        files.insert(assets.last().assetId, path);
    }
    if (!fixtures::seedAssets(db, "icloud", assets, files))
        return false;
    // The video's still, and the Live Photo's clip: what the viewer would play.
    chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
    return !cache.storeBytes("icloud|s3", chitra::CacheTier::Display, "png", solidPngBytes(kSlideBlue)).isEmpty()
        && !cache.storeBytes("icloud|s3", chitra::CacheTier::Thumb, "png", solidPngBytes(kSlideBlue)).isEmpty()
        && !cache.storeBytes("icloud|s4", chitra::CacheTier::Video, "mov", "fake-live-mov").isEmpty()
        && execCatalog(dataDir, "UPDATE assets SET is_live_photo = 1 WHERE asset_id = 's4';");
}

// The slideshow the window has open, if any.
QObject *slideshowPopup(QQuickItem *root) {
    auto *loader = named(root, "slideshowLoader");
    return loader ? loader->property("item").value<QObject *>() : nullptr;
}

// Whether c lies on the line from a to b (a crossfade's frame), within tol per channel.
bool isBlendOf(const QColor &c, const QColor &a, const QColor &b, int tol = 14) {
    double best = 1e9;
    for (int step = 0; step <= 100; ++step) {
        const double t = step / 100.0;
        const double dr = c.red() - (a.red() + t * (b.red() - a.red()));
        const double dg = c.green() - (a.green() + t * (b.green() - a.green()));
        const double db = c.blue() - (a.blue() + t * (b.blue() - a.blue()));
        best = std::min(best, std::max({std::abs(dr), std::abs(dg), std::abs(db)}));
    }
    return best <= tol;
}

bool sameColor(const QColor &a, const QColor &b, int tol = 14) {
    return isBlendOf(a, b, b, tol);
}

class QaUiTests : public QObject {
    Q_OBJECT

private slots:
    void initTestCase() {
        QQuickStyle::setStyle("Material");
        letNewChildrenBeStopped();
    }

    void signInActionsWaitForAuth_data() { scrubberViewportAndReflow_data(); }

    // Keep the session check pending across rendered frames. Tests that only waited
    // for authenticated missed the sign-in flash during startup and reconnection.
    void signInActionsWaitForAuth() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        for (bool cachedLibrary : {false, true}) {
            QTemporaryDir script;
            QVERIFY(syncStatusState(script.path(), "resuming", "idle"));
            UiHarness ui;
            QVERIFY(ui.init("auth-startup-" + QString::fromLatin1(QTest::currentDataTag())
                                + (cachedLibrary ? "-cached" : "-empty"), language, light,
                            cachedLibrary ? seedCachedICloudPhotos
                                          : std::function<bool(const QString &, const QString &)>(),
                            syncStatusSidecar(script.path()), true));
            QTRY_COMPARE(ui.backend->authState(), QString("resuming"));
            auto *sidebar = named(ui.root, "sidebarSignInButton");
            auto *empty = named(ui.root, "emptySignInButton");
            auto *hint = named(ui.root, "emptyHint");
            auto *demo = named(ui.root, "emptyDemoButton");
            QVERIFY(sidebar && empty && hint && demo);
            settle(ui.window);
            QVERIFY(!sidebar->isVisible());
            QVERIFY(!empty->isVisible());
            QVERIFY(!hint->isVisible());
            QVERIFY(!demo->isVisible());
            QVERIFY(!named(ui.root, "demoBanner")->isVisible());
            QVERIFY(ui.snapshot("resuming"));
            if (cachedLibrary) {
                QTRY_VERIFY(ui.visibleTile("icloud|cloud-0"));
                ui.verifyTileRenderedColor("icloud|cloud-0", isBluePixel,
                                           "cached browsing survives the session check");
            }

            for (const QString &state : {QString("needs_login"), QString("session_expired"),
                                         QString("needs_2fa"), QString("offline"),
                                         QString("clearing_library"), QString("authenticated")}) {
                QVERIFY(syncStatusState(script.path(), state, "idle"));
                ui.backend->retryAuth();
                QTRY_COMPARE(ui.backend->authState(), state);
                settle(ui.window);
                const bool needsInput = state != "authenticated" && state != "clearing_library";
                QCOMPARE(sidebar->isVisible(), needsInput);
                QCOMPARE(empty->isVisible(), needsInput && !cachedLibrary);
                QCOMPARE(hint->isVisible(), needsInput && !cachedLibrary);
                // The sample library is offered only on the signed-out start screen (#178).
                QCOMPARE(demo->isVisible(), state == "needs_login" && !cachedLibrary);
                if (state == "needs_login" && !cachedLibrary) {
                    QSignalSpy relaunch(ui.backend.get(), &chitra::Backend::relaunchRequested);
                    demo->forceActiveFocus(Qt::TabFocusReason);
                    pressKey(ui.window, Qt::Key_Return);
                    QTRY_COMPARE(relaunch.count(), 1);
                    QCOMPARE(relaunch.takeFirst().at(0).toStringList(), QStringList{"--demo"});
                }
                if (state == "needs_login") {
                    click(ui.window, sidebar);
                    auto *dialog = ui.window->findChild<QObject *>("signInDialog");
                    QVERIFY(dialog);
                    QTRY_VERIFY(dialog->property("opened").toBool());
                    pressKey(ui.window, Qt::Key_Escape);
                    QTRY_VERIFY(!dialog->property("opened").toBool());
                }
                if (state == "needs_2fa") {
                    auto *dialog = ui.window->findChild<QObject *>("twoFactorDialog");
                    QVERIFY(dialog);
                    QTRY_VERIFY(dialog->property("opened").toBool());
                    pressKey(ui.window, Qt::Key_Escape);
                    QTRY_VERIFY(!dialog->property("opened").toBool());
                }
            }
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }
    }

    void demoModeShowsSamplesReadOnly_data() { scrubberViewportAndReflow_data(); }

    // #178: the sample library opens with its photos, offers no iCloud writes and no sign-in
    // inside the demo, and its one way out relaunches normal Chitra, never the demo again.
    void demoModeShowsSamplesReadOnly() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        const QString sample = chitra::demo::findSampleLibrary(QCoreApplication::applicationDirPath());
        QVERIFY2(!sample.isEmpty(), "build/demo is missing: build the chitra_demo target");
        UiHarness ui;
        ui.demo = true;
        QVERIFY(ui.init("demo-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        [&](const QString &dataDir, const QString &rootDir) {
                            return chitra::demo::installSampleLibrary(sample, dataDir,
                                                                      QDir(rootDir).filePath("cache"), nullptr);
                        }));

        // The two newest photos and their files, straight from the sample catalog.
        QVector<QPair<QString, QString>> newest;
        {
            sqlite3 *db = nullptr;
            QCOMPARE(sqlite3_open_v2(QDir(ui.dir.filePath("data")).filePath("catalog.db").toUtf8().constData(),
                                     &db, SQLITE_OPEN_READONLY, nullptr), SQLITE_OK);
            sqlite3_stmt *stmt = nullptr;
            QCOMPARE(sqlite3_prepare_v2(db, "SELECT a.asset_id, c.rel_path FROM assets a JOIN cache_entries c "
                                            "ON c.cache_key = 'icloud|' || a.asset_id AND c.tier = 'display' "
                                            "ORDER BY a.capture_epoch_ms DESC LIMIT 2", -1, &stmt, nullptr), SQLITE_OK);
            while (sqlite3_step(stmt) == SQLITE_ROW)
                newest.append({QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0))),
                               ui.dir.filePath("cache/" + QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 1))))});
            sqlite3_finalize(stmt);
            sqlite3_close(db);
        }
        QCOMPARE(newest.size(), 2);

        auto *banner = named(ui.root, "demoBanner");
        auto *leave = named(ui.root, "demoSignInButton");
        QVERIFY(banner && leave);
        settle(ui.window);
        QVERIFY(banner->isVisible() && leave->isVisible());
        QVERIFY(!named(ui.root, "sidebarSignInButton")->isVisible());
        QVERIFY(named(ui.root, "applicationMenuButton")->isVisible());
        QVERIFY(!named(ui.root, "syncStatusButton")->isVisible());
        QVERIFY(!named(ui.root, "syncPauseButton")->isVisible());
        QVERIFY(!named(ui.root, "emptyState")->isVisible());
        // The banner pushes the grid down; it never covers photos.
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid->mapToScene(QPointF(0, 0)).y() >= banner->height());

        // Pixels: the newest tile shows its sample photo, not another one or a placeholder.
        const QString key = "icloud|" + newest.at(0).first;
        ui.verifyTileRenderedColor(key, [](const QColor &) { return true; }, "sample photo loaded");
        const auto tileDifference = [&](const QString &file) {
            QQuickItem *tile = ui.visibleTile(key);
            const QImage frame = grabScene(ui.window);
            const QRect area = tile->mapRectToScene(QRectF(0, 0, tile->width(), tile->height())).toAlignedRect();
            const QImage rendered = frame.copy(QRect(area.topLeft() * frame.devicePixelRatio(),
                                                     area.size() * frame.devicePixelRatio()))
                                        .scaled(8, 8, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                                        .convertToFormat(QImage::Format_RGB32);
            QImage source(file);
            const QSize crop = QSizeF(area.size()).scaled(source.size(), Qt::KeepAspectRatio).toSize();
            source = source.copy(QRect(QPoint((source.width() - crop.width()) / 2, (source.height() - crop.height()) / 2), crop))
                         .scaled(8, 8, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)
                         .convertToFormat(QImage::Format_RGB32);
            double sum = 0;
            for (int y = 0; y < 8; ++y)
                for (int x = 0; x < 8; ++x) {
                    const QColor a = rendered.pixelColor(x, y), b = source.pixelColor(x, y);
                    sum += std::abs(a.red() - b.red()) + std::abs(a.green() - b.green()) + std::abs(a.blue() - b.blue());
                }
            return sum / (64 * 3);
        };
        const double own = tileDifference(newest.at(0).second);
        const double other = tileDifference(newest.at(1).second);
        QVERIFY2(own < 30 && own < other,
                 qPrintable(QStringLiteral("tile vs its photo %1, vs another photo %2").arg(own).arg(other)));
        QVERIFY(ui.snapshot("grid"));

        // Read-only: no favorite, delete or import anywhere, in the grid or the viewer.
        QVERIFY(!ui.backend->canFavorite() && !ui.backend->canDelete() && !ui.backend->canHide()
                && !ui.backend->canUpload() && !ui.backend->canAlbums());
        click(ui.window, ui.visibleTile(key));
        QVERIFY(!ui.backend->favoriteTarget().value("available").toBool());
        QVERIFY(!ui.backend->deleteTarget().value("available").toBool());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), newest.at(0).first);
        settle(ui.window);
        QVERIFY(!named(ui.root, "viewerFavoriteButton")->isVisible());
        QVERIFY(banner->isVisible());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());

        // Export Original hands out the bundled file, byte for byte, without a network.
        const QString exported = ui.dir.filePath("exported.jpg");
        ui.picker.enqueueSaveFile(exported);
        QTest::keyClick(ui.window, Qt::Key_S, Qt::ControlModifier);
        QTRY_VERIFY(QFileInfo(exported).size() > 0);
        {
            QFile a(exported), b(newest.at(0).second);
            QVERIFY(a.open(QIODevice::ReadOnly) && b.open(QIODevice::ReadOnly));
            QCOMPARE(a.readAll(), b.readAll());
        }

        // The video and a Live Photo play their bundled clips.
        const auto keyWhere = [&](const char *where) {
            sqlite3 *db = nullptr;
            sqlite3_open_v2(QDir(ui.dir.filePath("data")).filePath("catalog.db").toUtf8().constData(),
                            &db, SQLITE_OPEN_READONLY, nullptr);
            sqlite3_stmt *stmt = nullptr;
            sqlite3_prepare_v2(db, QByteArray("SELECT asset_id FROM assets WHERE ") + where + " LIMIT 1", -1, &stmt, nullptr);
            const QString id = sqlite3_step(stmt) == SQLITE_ROW
                ? QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0))) : QString();
            sqlite3_finalize(stmt);
            sqlite3_close(db);
            return "icloud|" + id;
        };
        ui.backend->openViewerForKeys({keyWhere("media_kinds & 1")});
        QTRY_VERIFY(ui.backend->viewerOpen());
        QTRY_VERIFY(ui.backend->viewerMediaUrl().contains("/cache/demo/"));
        QQuickItem *player = nullptr;
        QTRY_VERIFY((player = named(ui.root, "videoPlayerView")) != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(player->property("durationMs").toInt() > 0, 5000);
        QVERIFY(!player->property("hasError").toBool());
        QVERIFY(ui.backend->viewerMediaError().isEmpty());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        ui.backend->openViewerForKeys({keyWhere("is_live_photo = 1")});
        QTRY_VERIFY(ui.backend->viewerOpen());
        QTest::keyClick(ui.window, Qt::Key_Space, Qt::ShiftModifier);
        QTRY_VERIFY(ui.backend->viewerLivePlaying());
        QTRY_VERIFY((player = named(ui.root, "videoPlayerView")) != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(player->property("durationMs").toInt() > 0, 5000);
        QVERIFY(!player->property("hasError").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->viewerLivePlaying(), 8000);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());

        // The sample media can't be downloaded again, so nothing clears it.
        pressKey(ui.window, Qt::Key_D);
        auto *diagnostics = ui.window->findChild<QObject *>("debugDialog");
        QTRY_VERIFY(diagnostics && diagnostics->property("opened").toBool());
        settle(ui.window);
        QVERIFY(!named(ui.root, "clearCacheButton")->isVisible());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!diagnostics->property("opened").toBool());
        ui.backend->clearOriginalsCache();
        QTest::qWait(200);
        QVERIFY(QFileInfo::exists(newest.at(0).second));
        QCOMPARE(QDir(ui.dir.filePath("cache/demo")).entryList(QDir::Files).size(), 54);

        // Nothing to refresh or pause: no Refresh button, R and Shift+R start nothing, and the
        // shortcuts overlay doesn't list them.
        settle(ui.window);
        QVERIFY(!named(ui.root, "refreshButton")->isVisible());
        const QStringList logBefore = ui.backend->debugLogs();
        pressKey(ui.window, Qt::Key_R);
        pressKey(ui.window, Qt::Key_R, Qt::ShiftModifier);
        QTest::qWait(100);
        QCOMPARE(ui.backend->debugLogs(), logBefore);
        QVERIFY(!ui.backend->syncPaused());
        ui.backend->refreshNow();
        ui.backend->toggleSyncPaused();
        QCOMPARE(ui.backend->debugLogs(), logBefore);
        QVERIFY(!ui.backend->syncPaused());
        auto *help = ui.window->findChild<QObject *>("help");
        QVERIFY(help);
        QTest::keyClick(ui.window, '?');
        QTRY_VERIFY(help->property("opened").toBool());
        auto *rows = named(qvariant_cast<QQuickItem *>(help->property("contentItem")), "shortcutRows");
        QVERIFY(rows);
        const QVariant model = rows->property("model");
        QStringList keys;
        for (const QVariant &row : model.canConvert<QJSValue>() ? model.value<QJSValue>().toVariant().toList()
                                                                 : model.toList())
            keys << row.toMap().value("keys").toString();
        QVERIFY2(keys.contains("P") && !keys.contains("R") && !keys.contains("Shift+R"), qPrintable(keys.join(", ")));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        // With the sidebar hidden, its button sits below the banner, level with the headers.
        ui.window->setProperty("sidebarOpen", false);
        auto *showSidebar = named(ui.root, "showSidebarButton");
        QTRY_VERIFY(showSidebar->isVisible());
        settle(ui.window);
        QVERIFY(showSidebar->mapToScene(QPointF(0, 0)).y() >= banner->mapToScene(QPointF(0, banner->height())).y());
        ui.window->setProperty("sidebarOpen", true);
        QTRY_VERIFY(!showSidebar->isVisible());

        // The way out, by keyboard: normal Chitra at its sign-in dialog, without --demo.
        QSignalSpy relaunch(ui.backend.get(), &chitra::Backend::relaunchRequested);
        leave->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(relaunch.count(), 1);
        const QStringList args = relaunch.takeFirst().at(0).toStringList();
        QCOMPARE(args, QStringList{"--sign-in"});
        QVERIFY(!args.contains("--demo"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Relaunched from the demo's Sign in to iCloud: the dialog opens once the saved-session
    // check says sign-in is needed, and only that once.
    void signInOnStartOpensTheDialogOnce() {
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "resuming", "idle"));
        UiHarness ui;
        ui.openSignIn = true;
        QVERIFY(ui.init("sign-in-on-start", "en", false, {}, syncStatusSidecar(script.path()), true));
        auto *dialog = ui.window->findChild<QObject *>("signInDialog");
        QVERIFY(dialog);
        QTRY_COMPARE(ui.backend->authState(), QString("resuming"));
        QVERIFY(!dialog->property("opened").toBool());
        QVERIFY(syncStatusState(script.path(), "needs_login", "idle"));
        ui.backend->retryAuth();
        QTRY_VERIFY(dialog->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("opened").toBool());
        QVERIFY(syncStatusState(script.path(), "session_expired", "idle"));
        ui.backend->retryAuth();
        QTRY_COMPARE(ui.backend->authState(), QString("session_expired"));
        settle(ui.window);
        QVERIFY(!dialog->property("opened").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void signOutAsksAboutTheLibrary_data() { scrubberViewportAndReflow_data(); }

    // Sign Out is in the cloud's popover. It asks first, an absent-minded Return keeps the
    // library, and a library kept can still be removed later from the same place.
    void signOutAsksAboutTheLibrary() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QTemporaryDir script;
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("sign-out-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        seedICloudLibrary, signOutSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        auto *cloud = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        auto *dialog = ui.window->findChild<QObject *>("signOutDialog");
        QVERIFY(cloud && popup && dialog);
        auto *loader = dialog->findChild<QObject *>("signOutLoader");
        QVERIFY(loader);
        QVERIFY(!loader->property("item").value<QObject *>()); // costs nothing before first use

        // Mouse: the account, then Sign Out…; Escape and Cancel leave everything as it was.
        for (const bool escape : {true, false}) {
            click(ui.window, cloud);
            QTRY_VERIFY(popup->property("opened").toBool());
            auto *account = popup->findChild<QQuickItem *>("syncAccountLabel");
            QVERIFY(account && account->isVisible());
            QCOMPARE(account->property("text").toString(), QString("qa@example.com"));
            QVERIFY(!popup->findChild<QQuickItem *>("removeLibraryAction")->isVisible());
            if (escape) {
                QTest::qWait(250); // the popup's fade, for the picture
                QVERIFY(ui.snapshot("popover"));
            }
            click(ui.window, popup->findChild<QQuickItem *>("signOutAction"));
            QTRY_VERIFY(dialog->property("opened").toBool());
            auto *keep = named(ui.root, "keepLibraryChoice");
            QVERIFY(keep);
            QTRY_VERIFY(keep->hasActiveFocus());
            QVERIFY(keep->property("chosen").toBool());
            if (escape) {
                QVERIFY(ui.snapshot("dialog"));
                pressKey(ui.window, Qt::Key_Down); // the next time starts from Keep again
                QVERIFY(named(ui.root, "removeLibraryChoice")->property("chosen").toBool());
                pressKey(ui.window, Qt::Key_Escape);
            } else {
                click(ui.window, named(ui.root, "signOutCancelButton"));
            }
            QTRY_VERIFY(!dialog->property("visible").toBool());
            QCOMPARE(ui.backend->authState(), QString("authenticated"));
            QVERIFY(!cloud->hasActiveFocus()); // no ring after a mouse
        }

        // Keyboard: End reaches Sign Out, and Return on the dialog keeps the library.
        cloud->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(popup->property("opened").toBool());
        pressKey(ui.window, Qt::Key_End);
        QTRY_VERIFY(popup->findChild<QQuickItem *>("signOutAction")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTRY_VERIFY(named(ui.root, "keepLibraryChoice")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
        QTRY_COMPARE(sentToSignOutSidecar(script, "sign_out"), 1);
        QCOMPARE(ui.backend->totalCount(), 648);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        QVERIFY(!ui.backend->noticeMessage().isEmpty());

        // Later: Remove Library…, with Cancel as the default.
        for (const bool remove : {false, true}) {
            click(ui.window, cloud);
            QTRY_VERIFY(popup->property("opened").toBool());
            QVERIFY(!popup->findChild<QQuickItem *>("signOutAction")->isVisible());
            QVERIFY(!popup->findChild<QQuickItem *>("syncAccountLabel")->isVisible());
            click(ui.window, popup->findChild<QQuickItem *>("removeLibraryAction"));
            QTRY_VERIFY(dialog->property("opened").toBool());
            QVERIFY(!named(ui.root, "keepLibraryChoice")->isVisible());
            QTRY_VERIFY(named(ui.root, "signOutCancelButton")->hasActiveFocus());
            if (remove) {
                QVERIFY(ui.snapshot("remove-later"));
                click(ui.window, named(ui.root, "removeLibraryButton"));
            } else {
                pressKey(ui.window, Qt::Key_Return);
            }
            QTRY_VERIFY(!dialog->property("visible").toBool());
            QCOMPARE(ui.backend->authState(), QString(remove ? "clearing_library" : "needs_login"));
        }
        QTRY_COMPARE(sentToSignOutSidecar(script, "sign_out remove"), 1);
        QVERIFY(writeFile(script.filePath("finish"), {}));
        QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
        QTRY_COMPARE(ui.backend->totalCount(), 0);
        click(ui.window, cloud);
        QTRY_VERIFY(popup->property("opened").toBool());
        QVERIFY(!popup->findChild<QQuickItem *>("removeLibraryAction")->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The way most people answer: with the mouse only, anywhere on the answer.
    void signOutAndRemoveWithTheMouse_data() {
        QTest::addColumn<QSize>("window");
        QTest::addColumn<QPointF>("spot");
        QTest::newRow("on its radio button") << QSize(1280, 900) << QPointF(0.04, 0.2);
        QTest::newRow("anywhere, in a small window") << QSize(720, 480) << QPointF(0.5, 0.5);
    }

    void signOutAndRemoveWithTheMouse() {
        QFETCH(QSize, window);
        QFETCH(QPointF, spot);
        QTemporaryDir script;
        UiHarness ui;
        QVERIFY(ui.init("sign-out-mouse", "en", false, seedICloudLibrary, signOutSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        ui.window->resize(window);
        QTRY_COMPARE(ui.root->size().toSize(), window);
        settle(ui.window);
        auto *dialog = ui.window->findChild<QObject *>("signOutDialog");
        click(ui.window, named(ui.root, "syncStatusButton"));
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        QTRY_VERIFY(popup->property("opened").toBool());
        click(ui.window, popup->findChild<QQuickItem *>("signOutAction"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        settle(ui.window);
        auto *remove = named(ui.root, "removeLibraryChoice");
        const QPoint at = remove->mapToScene(QPointF(remove->width() * spot.x(), remove->height() * spot.y())).toPoint();
        QTest::mouseMove(ui.window, at);
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier, at);
        QTRY_VERIFY(remove->property("chosen").toBool());
        click(ui.window, named(ui.root, "signOutConfirmButton"));
        QTRY_COMPARE(sentToSignOutSidecar(script, "sign_out") + sentToSignOutSidecar(script, "sign_out remove"), 1);
        QCOMPARE(sentToSignOutSidecar(script, "sign_out remove"), 1);
        QTRY_COMPARE(ui.backend->totalCount(), 0);
    }

    void signOutAndRemoveTheLibrary_data() {
        QTest::addColumn<bool>("failing");
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << false << "en" << false;
        QTest::newRow("light-ar-rtl") << false << "ar" << true;
        QTest::newRow("failing") << true << "en" << false;
    }

    // With uploads waiting, one of them pasted and so maybe the only copy, the dialog says what
    // each answer does to them. Removing hides the photos at once and ends on the start screen.
    void signOutAndRemoveTheLibrary() {
        QFETCH(bool, failing);
        QFETCH(QString, language);
        QFETCH(bool, light);
        QTemporaryDir script;
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        const auto seed = [](const QString &dataDir, const QString &rootDir) {
            return seedICloudLibrary(dataDir, rootDir) && QDir(rootDir).mkpath("cache/originals/aa/bb")
                && writeFile(QDir(rootDir).filePath("cache/originals/aa/bb/photo.jpg"), QByteArray(3 * 1024 * 1024, 'x'))
                && execCatalog(dataDir, "INSERT INTO cache_entries (cache_key, tier, rel_path, size_bytes, last_access_epoch_ms)"
                                        " VALUES ('photo', 'original', 'originals/aa/bb/photo.jpg', 3145728, 1);")
                && execCatalog(dataDir, "INSERT INTO upload_queue (upload_id, path, state, created_ms) VALUES"
                                        " (1, '/nowhere/a.jpg', 'queued', 1), (2, '/nowhere/b.jpg', 'failed', 1), (3, '"
                                            + QDir(dataDir).filePath("pasted/Pasted image.png").toUtf8() + "', 'queued', 1);");
        };
        // An expired session can sign out too.
        QVERIFY(ui.init("sign-out-remove-" + QString::fromLatin1(QTest::currentDataTag()), language, light, seed,
                        signOutSidecar(script.path(), "session_expired"), true));
        QTRY_COMPARE(ui.backend->authState(), QString("session_expired"));
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        auto *uploads = ui.backend->property("uploads").value<QObject *>();
        QVERIFY(uploads);
        QTRY_COMPARE(uploads->property("pendingCount").toInt(), 2);
        QCOMPARE(uploads->property("pastedCount").toInt(), 1);

        auto *cloud = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        auto *dialog = ui.window->findChild<QObject *>("signOutDialog");
        ui.window->resize(720, 480); // the smallest window, with the most text
        QTRY_COMPARE(ui.root->size().toSize(), QSize(720, 480));
        settle(ui.window);
        click(ui.window, cloud);
        QTRY_VERIFY(popup->property("opened").toBool());
        click(ui.window, popup->findChild<QQuickItem *>("signOutAction"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *keep = named(ui.root, "keepLibraryChoice");
        auto *remove = named(ui.root, "removeLibraryChoice");
        auto *confirm = named(ui.root, "signOutConfirmButton");
        QVERIFY(keep && remove && confirm);
        QCOMPARE(keep->property("warnings").toStringList().size(), 1);
        QCOMPARE(remove->property("warnings").toStringList().size(), 2);
        if (language == "en") {
            QVERIFY(keep->property("warnings").toStringList().at(0).startsWith("2 photos"));
            QVERIFY(remove->property("warnings").toStringList().at(0).startsWith("3 photos"));
            QVERIFY(remove->property("warnings").toStringList().at(1).startsWith("1 was pasted"));
        }
        const QRectF window = ui.root->boundingRect();
        auto *frame = qvariant_cast<QQuickItem *>(dialog->property("background"));
        QVERIFY(window.adjusted(20, 20, -20, -20).contains(frame->mapRectToItem(ui.root, frame->boundingRect())));

        QTRY_VERIFY(keep->hasActiveFocus());
        const QString plain = confirm->property("text").toString();
        pressKey(ui.window, Qt::Key_Down);
        QTRY_VERIFY(remove->hasActiveFocus());
        QVERIFY(confirm->property("text").toString() != plain);
        QVERIFY(ui.snapshot("dialog-minimum"));
        // Even where the dialog has to scroll, the answer chosen and the buttons are whole.
        const auto visibleIn = [&](QQuickItem *item, QQuickItem *area) {
            return area->mapRectToItem(ui.root, area->boundingRect()).adjusted(-1, -1, 1, 1)
                .contains(item->mapRectToItem(ui.root, item->boundingRect()));
        };
        QTRY_VERIFY(visibleIn(remove, named(ui.root, "signOutScroller")));
        QVERIFY(visibleIn(confirm, frame));
        // Also when the window shrinks, as a tiling desktop does, after the answer was chosen.
        const auto resizeBackAndForth = [&] {
            ui.window->resize(1280, 900);
            QTRY_COMPARE(named(ui.root, "signOutScroller")->property("contentY").toReal(), 0.0);
            ui.window->resize(720, 480);
            QTRY_COMPARE(ui.root->size().toSize(), QSize(720, 480));
            QTRY_VERIFY(visibleIn(remove, named(ui.root, "signOutScroller")));
        };
        resizeBackAndForth();
        if (QTest::currentTestFailed())
            return;
        pressKey(ui.window, Qt::Key_Tab);
        pressKey(ui.window, Qt::Key_Tab);
        QTRY_VERIFY(confirm->hasActiveFocus());
        resizeBackAndForth();
        if (QTest::currentTestFailed())
            return;
        pressKey(ui.window, Qt::Key_Return);

        QTRY_COMPARE(ui.backend->libraryRemovalPercent(), 40);
        QCOMPARE(sentToSignOutSidecar(script, "sign_out remove"), 1);
        auto *progress = named(ui.root, "libraryRemovalState");
        QVERIFY(progress && progress->isVisible());
        QTRY_COMPARE(ui.backend->totalCount(), 0);
        QVERIFY(!named(ui.root, "emptyState")->isVisible());
        QVERIFY(!named(ui.root, "sidebarSignInButton")->isVisible());
        QCOMPARE(uploads->property("pendingCount").toInt(), 0);
        ui.window->resize(1120, 740);
        QTRY_COMPARE(ui.root->width(), 1120.0);
        settle(ui.window);
        QVERIFY(ui.snapshot("removing"));
        // The progress stays in view whatever is picked meanwhile, Places included.
        pressChar(ui.window, 'P');
        QCOMPARE(ui.backend->activeView(), QString("map"));
        settle(ui.window);
        QVERIFY(progress->isVisible());
        ui.backend->setView("all");
        if (failing) {
            QVERIFY(writeFile(script.filePath("finish"), "fail"));
            QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
            QCOMPARE(ui.backend->errorMessage(),
                     QCoreApplication::translate("chitra::ICloudSource", "Could not remove the whole library from this computer."
                                                 " Chitra tries again the next time it starts."));
            QVERIFY(ui.backend->noticeMessage().isEmpty()); // never "Library removed"
            QVERIFY(!progress->isVisible());
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
            return;
        }
        QVERIFY(writeFile(script.filePath("finish"), {}));
        QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
        QTRY_VERIFY(named(ui.root, "emptySignInButton")->isVisible());
        QVERIFY(!progress->isVisible());
        if (language == "en")
            QCOMPARE(ui.backend->noticeMessage(), QString("Library removed. 3.5 MB freed.")); // and its thumbnails
        QVERIFY(!ui.backend->noticeMessage().isEmpty());
        QVERIFY(ui.backend->errorMessage().isEmpty());
        QVERIFY(ui.snapshot("removed"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void otherAccountKeepsOrClearsTheLibrary_data() { scrubberViewportAndReflow_data(); }

    // Signed in to another account: nothing happens to the old library until the user
    // chooses, by keyboard or mouse, and Cancel is what an absent-minded Return gets.
    void otherAccountKeepsOrClearsTheLibrary() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        const auto sent = [](const QTemporaryDir &dir, const QByteArray &command) {
            QFile log(dir.filePath("other-account.commands"));
            return log.open(QIODevice::ReadOnly) ? log.readAll().split('\n').count(command) : 0;
        };
        for (const auto key : {Qt::Key_Return, Qt::Key_Escape}) {
            QTemporaryDir script;
            UiHarness ui;
            QVERIFY(ui.init("account-keep-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                            seedICloudLibrary, otherAccountSidecar(script.path()), true));
            auto *dialog = ui.window->findChild<QObject *>("accountDialog");
            QVERIFY(dialog);
            QTRY_VERIFY(dialog->property("opened").toBool());
            QTRY_VERIFY(ui.window->activeFocusItem());
            QCOMPARE(ui.window->activeFocusItem()->objectName(), QString("keepLibraryButton"));
            pressKey(ui.window, key);
            QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
            QTRY_VERIFY(!dialog->property("visible").toBool());
            QCOMPARE(ui.backend->totalCount(), 648);
            QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
            QCOMPARE(sent(script, "clear_library"), 0);
            QCOMPARE(sent(script, "sign_out"), 1);
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }

        QTemporaryDir script;
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("account-clear-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        seedICloudLibrary, otherAccountSidecar(script.path()), true));
        auto *dialog = ui.window->findChild<QObject *>("accountDialog");
        QVERIFY(dialog);
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *keep = named(ui.root, "keepLibraryButton");
        auto *clear = named(ui.root, "clearLibraryButton");
        auto *text = named(ui.root, "accountDialogText");
        QVERIFY(keep && clear && text);
        QVERIFY(text->property("text").toString().contains("new@example.com"));
        // Everything is readable and inside the window, in every language and direction.
        for (auto *item : {keep, clear, text}) {
            QVERIFY(ui.root->boundingRect().contains(item->mapRectToItem(ui.root, item->boundingRect())));
            QVERIFY(item->width() >= item->implicitWidth() || item == text);
        }
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        QTest::qWait(250); // the dialog's fade, for the picture
        QVERIFY(ui.snapshot("dialog"));

        // App shortcuts and focus changes can't get past the question.
        pressChar(ui.window, 'R');
        QCOMPARE(ui.backend->totalCount(), 648);
        QCOMPARE(sent(script, "sync_start"), 0);

        pressKey(ui.window, Qt::Key_Backtab);
        QTRY_VERIFY(clear->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(sent(script, "clear_library"), 1);
        // It failed: the library is still there, and the question with it, on the safe button.
        QTRY_VERIFY(ui.backend->errorMessage().contains("disk full"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTRY_VERIFY(keep->hasActiveFocus());
        QCOMPARE(ui.backend->totalCount(), 648);

        ui.backend->setView("favorites");
        QVERIFY(ui.backend->canGoBack());
        click(ui.window, clear);
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(!dialog->property("visible").toBool());
        // The new library only: no tile, view, history or "new" badge left from the old one.
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QTRY_VERIFY(ui.visibleTile("icloud|theirs"));
        QVERIFY(!ui.visibleTile("icloud|2026-12-0"));
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QVERIFY(!ui.backend->canGoBack());
        QVERIFY(!ui.backend->hasUnseenNewPhotos());
        QTRY_VERIFY(storedNewCutoff(ui.dir.filePath("data")) > 2000);
        QCOMPARE(sent(script, "sign_out"), 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void heldDeletionsBannerReviewsAppliesAndIgnores_data() { scrubberViewportAndReflow_data(); }

    // The mass-delete guard (F2.14): the banner pushes the photos down, Review shows exactly
    // the held ones, and nothing goes before Apply. Ignore hides it until the set grows.
    void heldDeletionsBannerReviewsAppliesAndIgnores() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        // Held: all of March 2019, the fixture's only red photos, and one of the newest.
        const auto seed = [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "INSERT INTO pending_deletions (source_id, asset_id, held) SELECT source_id, asset_id, 1 "
                                        "FROM assets WHERE local_day = 20190315 OR asset_id = '2026-12-0';"
                                        // Another sync is still counting this one: not part of the held set.
                                        "INSERT INTO pending_deletions VALUES ('icloud', '2026-12-1', 0);");
        };
        QTemporaryDir scripts;
        const QString script = QDir(scripts.path()).filePath("deletions.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/deletions_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto applied = [&] {
            QList<int> counts;
            QFile log(QDir(scripts.path()).filePath("deletions.commands"));
            if (log.open(QIODevice::ReadOnly)) {
                for (const QByteArray &line : log.readAll().split('\n')) {
                    const QJsonObject message = QJsonDocument::fromJson(line).object();
                    if (message.value("cmd") == "deletions_apply")
                        counts << message.value("revision").toInt() - 100; // the fake numbers sets by size
                }
            }
            return counts;
        };
        const auto syncReports = [&](const QByteArray &events) {
            return writeFile(QDir(scripts.path()).filePath("deletions.events"), events);
        };

        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        QVERIFY(ui.init("deletions-" + QString::fromLatin1(QTest::currentDataTag()), language, light, seed, script, true));
        auto *banner = named(ui.root, "deletionsBanner");
        auto *text = named(ui.root, "deletionsText");
        auto *review = named(ui.root, "reviewDeletionsButton");
        auto *apply = named(ui.root, "applyDeletionsButton");
        auto *ignore = named(ui.root, "ignoreDeletionsButton");
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(banner && text && review && apply && ignore && gridArea);
        QTRY_VERIFY(banner->isVisible());
        QCOMPARE(ui.backend->totalCount(), 648);

        // Above the photos, never over them, and whole at every width.
        for (const int width : {720, 1280}) {
            ui.window->resize(width, 800);
            QTRY_COMPARE(int(ui.root->width()), width);
            settle(ui.window);
            QTRY_VERIFY(gridArea->mapToScene(QPointF()).y() >= banner->mapToScene(QPointF(0, banner->height())).y());
            QVERIFY(text->property("text").toString().contains("7") || language == "ar");
            for (auto *item : {text, review, apply, ignore}) {
                QVERIFY(banner->boundingRect().contains(item->mapRectToItem(banner, item->boundingRect())));
                QVERIFY(item == text || item->width() >= item->implicitWidth());
            }
            QVERIFY(!text->mapRectToScene(text->boundingRect()).intersects(review->mapRectToScene(review->boundingRect())));
            QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
            QVERIFY(ui.snapshot(QStringLiteral("banner-%1").arg(width)));
        }

        // Review: the held photos, and only those, in the ordinary grid.
        click(ui.window, review);
        QTRY_COMPARE(ui.backend->activeView(), QString("deletions"));
        QTRY_COMPARE(ui.backend->totalCount(), 7);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        QVERIFY(!ui.visibleTile("icloud|2026-12-1"));
        ui.verifyTileRenderedColor("icloud|2019-03-5", [](QColor c) { return c.red() > 150 && c.green() < 100; }, "held photo");
        QVERIFY(banner->isVisible() && !review->isVisible());
        QVERIFY(ui.snapshot("review"));

        // Ignore by keyboard: Return presses the button, not a photo, and the photos stay.
        ignore->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!banner->isVisible());
        QVERIFY(!ui.backend->viewerOpen());
        QTRY_COMPARE(ui.backend->activeView(), QString("all"));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QVERIFY(applied().isEmpty());
        // The hidden button gave the keyboard back to the photos.
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        pressKey(ui.window, Qt::Key_Home);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());

        // Later syncs don't ask again, unless more deletions joined.
        QVERIFY(syncReports(R"([{"count": 6, "notify": false}, {"count": 7, "notify": false}])"));
        QSignalSpy synced(ui.backend.get(), &chitra::Backend::heldDeletionsChanged);
        ui.backend->refreshNow();
        QTRY_VERIFY(!QFile::exists(QDir(scripts.path()).filePath("deletions.events"))); // reported
        QTest::qWait(100);
        QCOMPARE(synced.count(), 0);
        QVERIFY(!banner->isVisible());
        QVERIFY(syncReports(R"([{"count": 7, "notify": true}])"));
        ui.backend->refreshNow();
        QTRY_VERIFY(banner->isVisible());

        // Apply: the count it showed, and exactly those photos go.
        click(ui.window, apply);
        QTRY_VERIFY(!banner->isVisible());
        QTRY_COMPARE(applied(), QList<int>{7});
        QTRY_COMPARE(ui.backend->totalCount(), 641);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-1"));
        QVERIFY(!ui.visibleTile("icloud|2026-12-0"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Review shows the held photos of both libraries while the user looks at one, and says so:
    // no library name in its header, and Shift+L is announced when the sidebar can't show it.
    void heldDeletionsReviewIsNotHeldToOneLibrary() {
        const auto seed = [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "UPDATE assets SET zone_name = 'SharedSync-1' WHERE asset_id = '2026-12-0';"
                                        "INSERT INTO pending_deletions (source_id, asset_id, held) SELECT source_id, asset_id, 1 "
                                        "FROM assets WHERE asset_id IN ('2026-12-0', '2026-12-1');");
        };
        QTemporaryDir scripts;
        const QString script = QDir(scripts.path()).filePath("deletions.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/deletions_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        UiHarness ui;
        QVERIFY(ui.init("deletions-libraries", "en", false, seed, script, true));
        auto *banner = named(ui.root, "deletionsBanner");
        auto *label = named(ui.root, "viewLibraryLabel");
        QVERIFY(banner && label);
        QTRY_VERIFY(banner->isVisible());
        QTRY_VERIFY(ui.backend->hasSharedLibrary());
        ui.backend->setLibrary("personal");
        QTRY_COMPARE(ui.backend->totalCount(), 647);
        QTRY_VERIFY(label->isVisible());

        click(ui.window, named(ui.root, "reviewDeletionsButton"));
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") && ui.visibleTile("icloud|2026-12-1"));
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        QVERIFY(!label->isVisible());
        QVERIFY(ui.snapshot("review"));

        auto *combo = named(ui.root, "librarySwitcher"); // still says which library the counts are
        QVERIFY(combo && combo->isVisible());
        QCOMPARE(combo->property("displayText").toString(), QString("Personal Library"));
        pressKey(ui.window, Qt::Key_L, Qt::ShiftModifier);
        QCOMPARE(ui.backend->library(), QString("shared"));
        QVERIFY(ui.backend->noticeMessage().isEmpty());
        QTRY_COMPARE(ui.backend->allCount(), 1);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") && ui.visibleTile("icloud|2026-12-1"));
        pressKey(ui.window, Qt::Key_S);
        QTRY_VERIFY(!named(ui.root, "sidebar")->isVisible());
        pressKey(ui.window, Qt::Key_L, Qt::ShiftModifier);
        QCOMPARE(ui.backend->library(), QString("both"));
        QCOMPARE(ui.backend->noticeMessage(), QString("Both Libraries"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void syncRecoveryKeyboardWithSidebarHidden_data() { scrubberViewportAndReflow_data(); }

    void syncRecoveryKeyboardWithSidebarHidden() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "session_expired", "idle"));
        UiHarness ui;
        QVERIFY(ui.init("sync-hidden-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("session_expired"));
        pressChar(ui.window, 'S');
        QTRY_VERIFY(!named(ui.root, "sidebar")->isVisible());
        auto *fallback = named(ui.root, "bannerActionButton");
        QVERIFY(fallback && inViewport(fallback, ui.root));
        auto *signIn = ui.window->findChild<QObject *>("signInDialog");
        QVERIFY(signIn);
        click(ui.window, fallback);
        QTRY_VERIFY(signIn->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!signIn->property("visible").toBool());
        QTRY_VERIFY(fallback->hasActiveFocus());
        for (const auto key : {Qt::Key_Space, Qt::Key_Return}) {
            pressKey(ui.window, key);
            QTRY_VERIFY(signIn->property("opened").toBool());
            QVERIFY(!ui.backend->viewerOpen());
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!signIn->property("visible").toBool());
        }
        auto *background = fallback->property("background").value<QObject *>();
        QVERIFY(background);
        QVERIFY2(QQmlProperty(background, "border.width").read().toInt() > 0, "keyboard recovery action has no visible focus ring");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The "N new" badge and dots mean "not looked at yet": they outlive the look itself, go on the
    // next view change or window focus, and come back only for photos that arrive later.
    void newPhotosClearOnceSeen() {
        QTemporaryDir script;
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("new-photos", "en", false, seedOneNewPhoto, catalogBatchSidecar(script.path()), true));
        const QString dataDir = ui.dir.filePath("data");
        const auto isNew = [&](const QString &key) {
            auto *tile = ui.visibleTile(key);
            return tile && tile->property("isNew").toBool();
        };
        const QString first = QStringLiteral("icloud|2026-12-0");
        auto *badge = named(ui.root, "newPhotosBadge");
        auto *grid = named(ui.root, "gridList");
        auto *timer = ui.window->findChild<QObject *>("newestSeenTimer");
        QVERIFY(badge && grid && timer);
        QTRY_VERIFY(badge->isVisible());
        QCOMPARE(badge->property("text").toString(), QString("1 new"));
        QTRY_VERIFY(isNew(first));
        QVERIFY(!isNew("icloud|2026-12-1"));
        // The dot is drawn on the new photo's tile, and on no other.
        auto *dot = ui.visibleTile(first)->findChild<QQuickItem *>("tileNewDot");
        QVERIFY(dot && dot->isVisible() && dot->width() > 0 && inViewport(dot, ui.visibleTile(first)));
        QVERIFY(!ui.visibleTile("icloud|2026-12-1")->findChild<QQuickItem *>("tileNewDot"));
        QCOMPARE(storedNewCutoff(dataDir), 1000); // launching alone doesn't count as looking
        QVERIFY(ui.snapshot("badge"));

        // Seen after a moment at the top: saved at once, still marked during this visit.
        QTRY_VERIFY(!ui.backend->hasUnseenNewPhotos());
        QTRY_COMPARE(storedNewCutoff(dataDir), 2000);
        QVERIFY(badge->isVisible() && isNew(first));
        QVERIFY2(!timer->property("running").toBool(), "the timer must not run with nothing left to see");

        timer->setProperty("interval", 500); // the rest needs the order of events, not the real wait

        // Leaving the view takes the marks away, and they stay away.
        ui.backend->setView("favorites");
        QVERIFY(!badge->isVisible());
        QTRY_COMPARE(ui.backend->totalCount(), 108);
        ui.backend->setView("all");
        QTRY_VERIFY(ui.visibleTile(first));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QVERIFY(!badge->isVisible() && !isNew(first));

        // One that arrives while scrolled back in time stays new until its place is on screen.
        pressKey(ui.window, Qt::Key_End);
        QTRY_VERIFY(ui.visibleTile("icloud|2018-01-5"));
        QVERIFY(addNewestPhoto(dataDir, "later", 16, 3000));
        ui.backend->refreshNow();
        QTRY_VERIFY(badge->isVisible());
        QCOMPARE(badge->property("text").toString(), QString("1 new"));
        QTest::qWait(timer->property("interval").toInt() + 300);
        QVERIFY(ui.backend->hasUnseenNewPhotos());
        QCOMPARE(storedNewCutoff(dataDir), 2000);

        click(ui.window, badge);
        QTRY_VERIFY(isNew("icloud|later"));
        QVERIFY(!isNew(first));
        QTRY_COMPARE(storedNewCutoff(dataDir), 3000);
        QVERIFY(badge->isVisible());

        // Another arrives after the look, then the window is focused again: only it is new.
        pressKey(ui.window, Qt::Key_End);
        QTRY_VERIFY(!ui.visibleTile("icloud|later"));
        QVERIFY(addNewestPhoto(dataDir, "latest", 17, 4000));
        ui.backend->refreshNow();
        QTRY_COMPARE(badge->property("text").toString(), QString("2 new"));
        ui.backend->onWindowActivated();
        QTRY_COMPARE(badge->property("text").toString(), QString("1 new"));
        pressKey(ui.window, Qt::Key_Home);
        QTRY_VERIFY(isNew("icloud|latest"));
        QVERIFY(!isNew("icloud|later"));
        QTRY_COMPARE(storedNewCutoff(dataDir), 4000);
        ui.backend->onWindowActivated();
        QVERIFY(!badge->isVisible() && !isNew("icloud|latest"));

        // One that arrives with the top on screen is shown there, and seen.
        QVERIFY(grid->property("atYBeginning").toBool());
        QVERIFY(addNewestPhoto(dataDir, "live", 18, 5000));
        ui.backend->refreshNow();
        QTRY_VERIFY(isNew("icloud|live"));
        QTRY_COMPARE(storedNewCutoff(dataDir), 5000);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Q28: Media Types rows appear only for kinds the library has; a click or the keyboard
    // opens one, and the grid then holds exactly those photos (checked by pixels too).
    void mediaTypeRowsOpenTheirPhotos() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("media-types", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "UPDATE assets SET media_kinds = "
                                            + QByteArray::number(chitra::MediaPanorama)
                                            + " WHERE asset_id IN ('2019-03-0', '2019-03-1', '2019-03-2');"
                                              "UPDATE assets SET media_kinds = "
                                            + QByteArray::number(chitra::MediaScreenshot)
                                            + " WHERE asset_id = '2020-01-0';");
        }));
        QTRY_VERIFY(named(ui.root, "mediaType_panoramas")->isVisible());
        QVERIFY(named(ui.root, "mediaType_screenshots")->isVisible());
        QVERIFY(named(ui.root, "mediaTypesHeading")->isVisible());
        QVERIFY(!named(ui.root, "mediaType_portrait")->isVisible()); // no Portrait photos, no row
        QVERIFY(!named(ui.root, "mediaType_videos")->isVisible());
        QCOMPARE(named(ui.root, "mediaType_screenshots")->y() - named(ui.root, "mediaType_panoramas")->y(),
                 named(ui.root, "mediaType_panoramas")->height() + named(ui.root, "mediaType_panoramas")->parentItem()->property("spacing").toReal());

        click(ui.window, named(ui.root, "mediaType_panoramas"));
        QCOMPARE(ui.backend->activeView(), QString("panoramas"));
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        QCOMPARE(named(ui.root, "viewHeading")->property("text").toString(), QString("Panoramas"));
        QVERIFY(named(ui.root, "mediaType_panoramas")->property("isActive").toBool());
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "panorama tile red");
        QVERIFY(ui.snapshot("panoramas"));

        // Keyboard: Tab moves to the next row; Return opens it and hands focus to the grid,
        // so Return again opens the photo rather than reopening the view. Alt+Left goes back.
        named(ui.root, "mediaType_panoramas")->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(named(ui.root, "mediaType_screenshots")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QCOMPARE(ui.backend->activeView(), QString("screenshots"));
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QCOMPARE(ui.backend->rowModel()->assetAt(0).value("assetId").toString(), QString("2020-01-0"));
        QCOMPARE(named(ui.root, "viewHeading")->property("text").toString(), QString("Screenshots"));
        QVERIFY(named(ui.root, "gridArea")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("2020-01-0"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        pressKey(ui.window, Qt::Key_Left, Qt::AltModifier);
        QCOMPARE(ui.backend->activeView(), QString("panoramas"));
        QTRY_COMPARE(ui.backend->totalCount(), 3);

        // New counts keep the focused row alive (the rows' model is fixed), so focus stays put.
        auto *screenshots = named(ui.root, "mediaType_screenshots");
        screenshots->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(addNewestPhoto(ui.dir.filePath("data"), "new-screenshot", 18, 5000));
        QVERIFY(execCatalog(ui.dir.filePath("data"), "UPDATE assets SET media_kinds = "
                                                         + QByteArray::number(chitra::MediaScreenshot)
                                                         + " WHERE asset_id = 'new-screenshot';"));
        ui.backend->setView("all"); // a full load, which reads the counts again
        QTRY_COMPARE(screenshots->property("count").toInt(), 2);
        QCOMPARE(named(ui.root, "mediaType_screenshots"), screenshots);
        QVERIFY(screenshots->hasActiveFocus());

        // A row that sync empties hides, and gives its focus to the grid: a hidden row
        // must not keep Return (or block the grid's shortcuts).
        QVERIFY(execCatalog(ui.dir.filePath("data"), "UPDATE assets SET media_kinds = 0"
                                                     " WHERE asset_id IN ('2020-01-0', 'new-screenshot');"));
        ui.backend->setView("panoramas");
        QTRY_VERIFY(!screenshots->isVisible());
        QVERIFY(!screenshots->hasActiveFocus());
        QVERIFY(named(ui.root, "gridArea")->hasActiveFocus());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void focusedSidebarRowScrollsIntoView() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("sidebar-reveal", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "UPDATE assets SET media_kinds = 511;"); // every type
        }));
        ui.window->resize(QSize(900, 480)); // the supported minimum height
        QTRY_COMPARE(ui.window->size(), QSize(900, 480));
        auto *scroll = named(ui.root, "sidebarScroll");
        QTRY_VERIFY(scroll->height() < 400);
        auto *first = named(ui.root, "mediaType_videos");
        auto *last = named(ui.root, "mediaType_animated");
        QTRY_VERIFY(last->isVisible());
        QTRY_VERIFY(scroll->property("contentHeight").toReal() > scroll->height());
        const auto onScreen = [&](QQuickItem *row) {
            const QRectF r = row->mapRectToItem(scroll, QRectF(0, 0, row->width(), row->height()));
            return r.top() >= 0 && r.bottom() <= scroll->height();
        };
        scroll->setProperty("contentY", 0);
        QVERIFY(!onScreen(last));
        last->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(onScreen(last));
        scroll->setProperty("contentY", scroll->property("contentHeight").toReal() - scroll->height());
        QVERIFY(!onScreen(first));
        first->forceActiveFocus(Qt::BacktabFocusReason);
        QTRY_VERIFY(onScreen(first));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Q28: Recently Added (Library) and Edited (Utilities) open their photos, by click and by
    // keyboard; Utilities only shows once something is edited.
    void recentlyAddedAndEditedRowsOpenTheirPhotos() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("recent-edited", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "UPDATE assets SET added_epoch_ms = "
                                            + QByteArray::number(QDateTime::currentMSecsSinceEpoch())
                                            + " WHERE asset_id IN ('2019-03-0', '2019-03-1', '2019-03-2');"
                                              "UPDATE assets SET has_adjustments = 1 WHERE asset_id = '2020-01-0';");
        }));
        auto *recent = named(ui.root, "navRecent");
        auto *edited = named(ui.root, "navEdited");
        QVERIFY(recent && edited);
        QTRY_COMPARE(recent->property("count").toInt(), 3);
        QVERIFY(edited->isVisible() && named(ui.root, "utilitiesHeading")->isVisible());

        click(ui.window, recent);
        QCOMPARE(ui.backend->activeView(), QString("recent"));
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        QCOMPARE(named(ui.root, "viewHeading")->property("text").toString(), QString("Recently Added"));
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "recently added tile red");
        QVERIFY(ui.snapshot("recent"));

        // Edited by keyboard: a focused row owns Return, not the grid's open-photo shortcut.
        edited->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QCOMPARE(ui.backend->activeView(), QString("edited"));
        QVERIFY(!ui.backend->viewerOpen());
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QCOMPARE(ui.backend->rowModel()->assetAt(0).value("assetId").toString(), QString("2020-01-0"));
        QCOMPARE(named(ui.root, "viewHeading")->property("text").toString(), QString("Edited"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Recently Deleted (#24): its sidebar row, the deleted photos iCloud still holds, days
    // remaining only where iCloud gave a believable date, and nothing in it can be changed.
    void recentlyDeletedRowShowsDeletedPhotosReadOnly() {
        UiHarness ui;
        const QString script = ui.dir.filePath("favorite.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/favorite_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        // Noon twelve days from now is twelve calendar days away at any time of day.
        const qint64 expiry = QDateTime(QDate::currentDate().addDays(12), QTime(12, 0)).toMSecsSinceEpoch();
        QVERIFY(ui.init("recently-deleted", "en", false, [expiry](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir,
                    "UPDATE assets SET is_deleted = 1 WHERE asset_id IN ('2019-03-0', '2019-03-1', '2019-03-2', '2020-01-0');"
                    // iCloud still holds three of them; 2019-03-2 is gone for good.
                    "UPDATE assets SET in_recently_deleted = 1 WHERE asset_id IN ('2019-03-0', '2019-03-1', '2020-01-0');"
                    "UPDATE assets SET expunge_epoch_ms = " + QByteArray::number(expiry) + " WHERE asset_id = '2019-03-0';"
                    // A date in the past is not a removal time: no number for it.
                    "UPDATE assets SET expunge_epoch_ms = 1500000000000 WHERE asset_id = '2020-01-0';");
        }, script, true));
        QTRY_VERIFY(ui.backend->canDelete() && ui.backend->canFavorite());
        auto *row = named(ui.root, "navRecentlyDeleted");
        QVERIFY(row);
        QTRY_COMPARE(row->property("count").toInt(), 3);
        QVERIFY(row->isVisible() && named(ui.root, "utilitiesHeading")->isVisible());
        const int allPhotos = ui.backend->totalCount();
        QVERIFY(allPhotos > 600);

        click(ui.window, row);
        QCOMPARE(ui.backend->activeView(), QString("deleted"));
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        QCOMPARE(named(ui.root, "viewHeading")->property("text").toString(), QString("Recently Deleted"));
        QStringList ids;
        for (int i = 0; i < 3; ++i)
            ids << ui.backend->rowModel()->assetAt(i).value("assetId").toString();
        QCOMPARE(ids, QStringList({"2020-01-0", "2019-03-0", "2019-03-1"}));
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "deleted March 2019 tile red");
        // An ordinary grid: the timeline rail stays beside it.
        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(rail && rail->isVisible() && rail->width() > 0);

        const auto badgeText = [&](const QString &key) -> QString {
            QQuickItem *tile = ui.visibleTile(key);
            if (!tile)
                return QStringLiteral("<no tile>");
            auto *text = tile->findChild<QQuickItem *>("tileDaysLeftText");
            return text && text->isVisible() ? text->property("text").toString() : QString();
        };
        QTRY_COMPARE(badgeText("icloud|2019-03-0"), QString("12 days"));
        QCOMPARE(badgeText("icloud|2019-03-1"), QString()); // iCloud gave no date
        QCOMPARE(badgeText("icloud|2020-01-0"), QString()); // nor one that makes sense
        auto *badge = ui.visibleTile("icloud|2019-03-0")->findChild<QQuickItem *>("tileDaysLeftBadge");
        QVERIFY(badge && inViewport(badge, ui.visibleTile("icloud|2019-03-0")));
        QVERIFY(ui.snapshot("grid"));

        // Read-only: Del, Backspace and F do nothing, and the menu offers neither.
        auto dialogOpen = [&] {
            auto *d = ui.window->findChild<QObject *>("deleteDialog");
            return d && d->property("opened").toBool();
        };
        auto menuOpen = [&] {
            auto *p = ui.window->findChild<QObject *>("contextMenu");
            return p && p->property("opened").toBool();
        };
        ui.backend->setFocusedIndex(1);
        pressKey(ui.window, Qt::Key_Delete);
        pressKey(ui.window, Qt::Key_Backspace);
        pressKey(ui.window, Qt::Key_F);
        QTest::qWait(100);
        QVERIFY(!dialogOpen());
        QVERIFY(!QFile::exists(ui.dir.filePath("favorite.commands")));
        pressKey(ui.window, Qt::Key_Menu);
        QTRY_VERIFY(menuOpen());
        for (const char *item : {"contextMenuItem_delete", "contextMenuItem_favorite"})
            QVERIFY2(!named(ui.root, item) || !named(ui.root, item)->isVisible(), item);
        // What only reads the photo stays: iCloud still holds it.
        for (const char *item : {"contextMenuItem_openWith", "contextMenuItem_copy", "contextMenuItem_export"})
            QVERIFY2(named(ui.root, item) && named(ui.root, item)->isVisible(), item);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!menuOpen());
        // The viewer opens it, and offers no delete there either.
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("2019-03-0"));
        pressKey(ui.window, Qt::Key_Delete);
        QTest::qWait(100);
        QVERIFY(!dialogOpen());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());

        // The same keys do work outside it: the checks above weren't passing for want of a sidecar.
        click(ui.window, named(ui.root, "navAll"));
        QTRY_COMPARE(ui.backend->totalCount(), allPhotos);
        ui.backend->setFocusedIndex(0);
        const QString deleted = ui.backend->rowModel()->assetAt(0).value("assetId").toString();
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(dialogOpen());
        // A photo deleted here joins the view at once, without a date until a sync brings one.
        click(ui.window, named(ui.root, "deleteConfirmButton"));
        QTRY_VERIFY(!dialogOpen());
        QTRY_COMPARE(row->property("count").toInt(), 4);
        click(ui.window, row);
        QTRY_COMPARE(ui.backend->totalCount(), 4);
        QCOMPARE(ui.backend->rowModel()->assetAt(0).value("assetId").toString(), deleted);
        QTRY_COMPARE(badgeText("icloud|" + deleted), QString());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void newPhotosBadgeJumpsFromAnyView() {
        UiHarness ui;
        QVERIFY(ui.init("new-photos-jump", "en", false, seedOneNewPhoto));
        const QString first = QStringLiteral("icloud|2026-12-0");
        auto *badge = named(ui.root, "newPhotosBadge");
        QVERIFY(badge);

        // Months shows no photo of its own at the top, so nothing counts as seen there.
        ui.backend->setGridGranularity("months");
        QTRY_VERIFY(!ui.visibleTile(first));
        auto *timer = ui.window->findChild<QObject *>("newestSeenTimer");
        QVERIFY(timer && !timer->property("running").toBool());
        click(ui.window, badge);
        QCOMPARE(ui.backend->gridGranularity(), QString("all"));
        QTRY_VERIFY(ui.visibleTile(first));

        // From another view, by keyboard: Return presses the badge, it doesn't open a photo.
        ui.backend->setView("favorites");
        QTRY_VERIFY(badge->isVisible());
        QVERIFY(!timer->property("running").toBool());
        badge->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QVERIFY(!ui.backend->viewerOpen());
        QTRY_VERIFY(ui.visibleTile(first));
        QTRY_COMPARE(storedNewCutoff(ui.dir.filePath("data")), 2000);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void newPhotosBadgeSpaceDoesNotOpenViewer() {
        UiHarness ui;
        QVERIFY(ui.init("new-photos-space", "en", false, seedOneNewPhoto));
        auto *badge = named(ui.root, "newPhotosBadge");
        QVERIFY(badge);
        ui.backend->setView("favorites");
        QTRY_VERIFY(badge->isVisible());
        badge->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Space);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QVERIFY(!ui.backend->viewerOpen());
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void syncStatusAccessibleNameDoesNotAnnounceProgress() {
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "crawl"));
        UiHarness ui;
        QVERIFY(ui.init("sync-progress-name", "en", false, seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->syncSynced(), 125480);
        auto *button = named(ui.root, "syncStatusButton");
        QVERIFY(button);
        auto *accessible = QAccessible::queryAccessibleInterface(button);
        QVERIFY(accessible);
        const QString name = accessible->text(QAccessible::Name);
        QVERIFY(!name.isEmpty());
        QVERIFY(syncStatusState(script.path(), "authenticated", "crawl", false, 125481));
        ui.backend->retryAuth();
        QTRY_COMPARE(ui.backend->syncSynced(), 125481);
        QCOMPARE(accessible->text(QAccessible::Name), name);
    }

    void syncControlsReturnFocusToPhotos() {
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "crawl"));
        UiHarness ui;
        QVERIFY(ui.init("sync-grid-focus", "en", false, seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->syncPhase(), QString("crawl"));
        auto *action = named(ui.root, "syncPauseButton");
        click(ui.window, action);
        QVERIFY(ui.backend->syncPaused());
        // A clicked control must not keep a focus ring, or the keyboard.
        QVERIFY(!action->hasActiveFocus());
        auto *status = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        click(ui.window, status);
        QTRY_VERIFY(popup->property("opened").toBool());
        click(ui.window, status); // The icon closes what it opened.
        QTRY_VERIFY(!popup->property("visible").toBool());
        QVERIFY(!status->hasActiveFocus());
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        click(ui.window, ui.visibleTile("icloud|2026-12-0"));
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY2(ui.backend->syncPaused(), "Return toggled the previously clicked sync control instead of opening the selected photo");
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("2026-12-0"));
    }

    // Pausing must stay possible without a mouse now that an idle header shows no pause button.
    void syncDetailsKeyboardPausesAndReturnsFocus() {
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
        UiHarness ui;
        QVERIFY(ui.init("sync-details-keyboard", "en", false, seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        auto *status = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        QVERIFY(status && popup);
        for (int i = 0; i < 2; ++i) {
            status->forceActiveFocus(Qt::TabFocusReason);
            pressKey(ui.window, Qt::Key_Return);
            QTRY_VERIFY(popup->property("opened").toBool());
            auto *updates = popup->findChild<QQuickItem *>("syncUpdatesAction");
            auto *refresh = popup->findChild<QQuickItem *>("syncRefreshAction");
            QVERIFY(updates && refresh);
            if (!ui.backend->syncPaused()) {
                QTRY_VERIFY(refresh->hasActiveFocus());
                pressKey(ui.window, Qt::Key_Down);
            }
            QTRY_VERIFY(updates->hasActiveFocus());
            auto *accessible = QAccessible::queryAccessibleInterface(updates);
            QVERIFY(accessible);
            QCOMPARE(accessible->role(), QAccessible::Button);
            const bool paused = ui.backend->syncPaused();
            pressKey(ui.window, Qt::Key_Space);
            QCOMPARE(ui.backend->syncPaused(), !paused);
            QVERIFY(!ui.backend->viewerOpen());
            QTRY_VERIFY(!popup->property("visible").toBool());
            QTRY_VERIFY(status->hasActiveFocus());
        }
        for (const auto closeKey : {Qt::Key_Tab, Qt::Key_Backtab, Qt::Key_Escape}) {
            pressKey(ui.window, Qt::Key_Return);
            QTRY_VERIFY(popup->property("opened").toBool());
            if (closeKey == Qt::Key_Tab) {
                pressKey(ui.window, Qt::Key_End);
                QTRY_VERIFY(popup->findChild<QQuickItem *>("signOutAction")->hasActiveFocus());
            }
            pressKey(ui.window, closeKey);
            QTRY_VERIFY(!popup->property("visible").toBool());
            QTRY_VERIFY(status->hasActiveFocus());
        }
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(popup->property("opened").toBool());
        pressKey(ui.window, Qt::Key_R, Qt::ShiftModifier);
        QVERIFY(ui.backend->syncPaused());
        QTRY_VERIFY(!popup->property("visible").toBool());
        QTRY_VERIFY(status->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(popup->property("opened").toBool());
        pressKey(ui.window, Qt::Key_R);
        QVERIFY(ui.backend->syncPaused());
        QTRY_VERIFY(!popup->property("visible").toBool());
        QVERIFY(!ui.backend->noticeMessage().isEmpty());
        QTRY_VERIFY(status->hasActiveFocus());
    }

    void syncMenuActionsDismissAndRecover_data() { scrubberViewportAndReflow_data(); }

    void syncMenuActionsDismissAndRecover() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
        UiHarness ui;
        QVERIFY(ui.init("sync-menu-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        auto *status = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        QVERIFY(status && popup);
        click(ui.window, status);
        QTRY_VERIFY(popup->property("opened").toBool());
        QVERIFY(ui.snapshot("initial"));
        auto *refresh = named(ui.root, "syncRefreshAction");
        auto *updates = named(ui.root, "syncUpdatesAction");
        auto *recovery = named(ui.root, "syncAttentionAction");
        auto *downloadNote = named(ui.root, "syncDownloadNote");
        QVERIFY(refresh && updates && recovery && downloadNote);
        QVERIFY(refresh->isVisible() && updates->isVisible());
        QVERIFY(!recovery->isVisible() && !downloadNote->isVisible());
        const auto starts = [&] {
            QFile log(script.filePath("commands.jsonl"));
            if (!log.open(QIODevice::ReadOnly))
                return -1;
            int count = 0;
            for (const auto &line : log.readAll().split('\n'))
                count += QJsonDocument::fromJson(line).object().value("cmd").toString() == "sync_start";
            return count;
        };
        const int before = starts();
        QVERIFY(before >= 0);
        QVERIFY(ui.snapshot("connected"));
        click(ui.window, refresh);
        QTRY_COMPARE(starts(), before + 1);
        QTRY_VERIFY(!popup->property("visible").toBool());
        QVERIFY(!status->hasActiveFocus());

        click(ui.window, status);
        QTRY_VERIFY(popup->property("opened").toBool());
        click(ui.window, updates);
        QVERIFY(ui.backend->syncPaused());
        QTRY_VERIFY(!popup->property("visible").toBool());
        click(ui.window, status);
        QTRY_VERIFY(popup->property("opened").toBool());
        QVERIFY(!refresh->isVisible() && downloadNote->isVisible());
        QVERIFY(ui.snapshot("paused"));
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        click(ui.window, ui.visibleTile("icloud|2026-12-0"));
        QTRY_VERIFY(!popup->property("visible").toBool());
        click(ui.window, ui.visibleTile("icloud|2026-12-0"));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("2026-12-0"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());

        for (const QString &auth : {QString("offline"), QString("needs_login"), QString("session_expired"),
                                   QString("needs_2fa"), QString("adp_blocked"), QString("account_mismatch")}) {
            QVERIFY(syncStatusState(script.path(), auth, "idle"));
            ui.backend->retryAuth();
            QTRY_COMPARE(ui.backend->authState(), auth);
            if (auth == "account_mismatch") {
                // The account safety dialog takes priority over the status menu.
                auto *account = ui.window->findChild<QObject *>("accountDialog");
                QVERIFY(account);
                QTRY_VERIFY(account->property("opened").toBool());
                pressKey(ui.window, Qt::Key_Escape);
                QTRY_VERIFY(!account->property("visible").toBool());
                QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
                QVERIFY(ui.backend->syncPaused());
                QCOMPARE(ui.backend->totalCount(), 648);
                continue;
            }
            auto *twoFactor = ui.window->findChild<QObject *>("twoFactorDialog");
            if (auth == "needs_2fa") {
                QTRY_VERIFY(twoFactor->property("opened").toBool());
                pressKey(ui.window, Qt::Key_Escape);
                QTRY_VERIFY(!twoFactor->property("visible").toBool());
            }
            status->forceActiveFocus(Qt::TabFocusReason);
            pressKey(ui.window, Qt::Key_Return);
            QTRY_VERIFY(popup->property("opened").toBool());
            QTRY_VERIFY(recovery->hasActiveFocus());
            QVERIFY(!refresh->isVisible() && !updates->isVisible() && !downloadNote->isVisible());
            auto *background = recovery->property("background").value<QObject *>();
            QVERIFY(background);
            QCOMPARE(background->property("color").value<QColor>(), ui.theme->accent());
            auto *label = named(ui.root, "syncAttentionActionLabel");
            QVERIFY(label && label->property("contentWidth").toReal() <= label->width() + 1);
            QVERIFY(ui.snapshot(auth));
            if (auth == "offline" || auth == "adp_blocked") {
                QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
                pressKey(ui.window, Qt::Key_Return);
                QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
            } else {
                pressKey(ui.window, Qt::Key_Return);
                auto *dialog = ui.window->findChild<QObject *>(auth == "needs_2fa" ? "twoFactorDialog" : "signInDialog");
                QVERIFY(dialog);
                QTRY_VERIFY(dialog->property("opened").toBool());
                pressKey(ui.window, Qt::Key_Escape);
                QTRY_VERIFY2(!dialog->property("visible").toBool(), qPrintable(auth));
            }
            QTRY_VERIFY(!popup->property("visible").toBool());
            QVERIFY(ui.backend->syncPaused());
            QCOMPARE(ui.backend->totalCount(), 648);
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The header offers an action only when it helps: quick checks run on every focus and must not flash one.
    void syncHeaderOffersActionOnlyWhenUseful() {
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
        UiHarness ui;
        QVERIFY(ui.init("sync-header-action", "en", false, seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        auto *action = named(ui.root, "syncPauseButton");
        auto *status = named(ui.root, "syncStatusButton");
        QVERIFY(action && status);
        settle(ui.window);
        const QPointF position = status->mapToScene(QPointF());
        for (const QString &phase : {QString("changes"), QString("albums"), QString("crawl"), QString("idle")}) {
            QVERIFY(syncStatusState(script.path(), "authenticated", phase));
            ui.backend->retryAuth();
            QTRY_COMPARE(ui.backend->syncPhase(), phase);
            QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
            settle(ui.window);
            QVERIFY2(action->isVisible() == (phase == "crawl"), qPrintable(phase));
            QCOMPARE(status->mapToScene(QPointF()), position);
        }
        QVERIFY(syncStatusState(script.path(), "offline", "idle"));
        ui.backend->retryAuth();
        QTRY_COMPARE(ui.backend->authState(), QString("offline"));
        QTRY_VERIFY(action->isVisible());
        QCOMPARE(action->property("text").toString(), QString("Retry"));
        QCOMPARE(status->mapToScene(QPointF()), position);
    }

    void syncAttentionTabDoesNotTrapFocus() {
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "session_expired", "idle"));
        UiHarness ui;
        QVERIFY(ui.init("sync-tab-attention", "en", false, seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("session_expired"));
        // A test-only third focus target detects a cycle confined to the two sync controls.
        QQuickItem sentinel(ui.root);
        sentinel.setWidth(32);
        sentinel.setHeight(32);
        sentinel.setActiveFocusOnTab(true);
        click(ui.window, named(ui.root, "syncStatusButton"));
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        QTRY_VERIFY(popup->property("opened").toBool());
        click(ui.window, named(ui.root, "syncAttentionAction"));
        auto *signIn = ui.window->findChild<QObject *>("signInDialog");
        QTRY_VERIFY(signIn->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!signIn->property("visible").toBool());
        bool escaped = false;
        // Walk the actual focus chain: new timeline controls legitimately add Tab stops.
        QSet<QQuickItem *> visited;
        while (!escaped) {
            pressKey(ui.window, Qt::Key_Tab);
            escaped = sentinel.hasActiveFocus();
            auto *focused = ui.window->activeFocusItem();
            if (visited.contains(focused))
                break;
            visited.insert(focused);
        }
        QVERIFY2(escaped, "Tab is trapped between the attention action and status icon");
    }

    void syncHeaderNeverOverlapsBrand_data() { scrubberViewportAndReflow_data(); }

    // Reproduces the original paint overflow: long sync text shrank the brand below its glyph width.
    void syncHeaderNeverOverlapsBrand() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "crawl"));
        const QString executable = syncStatusSidecar(script.path());
        QVERIFY(!executable.isEmpty());
        UiHarness ui;
        QVERIFY(ui.init("sync-header-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        seedMultiYearCatalog, executable, true));
        QTRY_COMPARE(ui.backend->syncPhase(), QString("crawl"));
        auto *sidebar = named(ui.root, "sidebar");
        auto *brand = findItem(sidebar, [](QQuickItem *item) { return item->property("text").toString() == "Chitra"; });
        QVERIFY(brand);
        const QList<QSize> sizes = isOffscreenPlatform() ? QList<QSize>{QSize(720, 540), QSize(1120, 740)}
                                                        : QList<QSize>{ui.window->size()};
        for (const auto size : sizes) {
            if (isOffscreenPlatform())
                ui.window->resize(size);
            QTRY_COMPARE(ui.root->width(), qreal(size.width()));
            settle(ui.window);
            QVERIFY2(brand->width() >= brand->property("contentWidth").toReal(), "sync controls squeeze the app name below its painted text width");
            const QRectF brandRect = brand->mapRectToItem(sidebar, brand->boundingRect());
            for (const QString &name : {QString("syncStatusButton"), QString("syncPauseButton")}) {
                auto *control = named(ui.root, name);
                QVERIFY(control && inViewport(control, sidebar));
                QVERIFY(!brandRect.intersects(control->mapRectToItem(sidebar, control->boundingRect())));
                QVERIFY(control->height() >= 32);
            }
            const QRectF statusRect = named(ui.root, "syncStatusButton")->mapRectToItem(sidebar, named(ui.root, "syncStatusButton")->boundingRect());
            QCOMPARE(qRound(language == "ar" ? statusRect.left() : sidebar->width() - statusRect.right()), 12);
        }
        auto *status = named(ui.root, "syncStatusButton");
        const QPointF position = status->mapToScene(QPointF());
        click(ui.window, named(ui.root, "syncPauseButton"));
        QTRY_VERIFY(ui.backend->syncPaused());
        QTRY_VERIFY(!ui.backend->syncBusy());
        settle(ui.window);
        QCOMPARE(status->mapToScene(QPointF()), position);
        auto *resume = named(ui.root, "syncPauseButton");
        QVERIFY(resume->isVisible() && !resume->property("text").toString().isEmpty());
        QVERIFY(!brand->mapRectToItem(sidebar, brand->boundingRect()).intersects(resume->mapRectToItem(sidebar, resume->boundingRect())));
        QVERIFY(brand->width() >= brand->property("contentWidth").toReal());
        QVERIFY(ui.snapshot("paused"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void syncStatusActionsAndDetails_data() { scrubberViewportAndReflow_data(); }

    void syncStatusActionsAndDetails() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "session_expired", "idle"));
        const QString executable = syncStatusSidecar(script.path());
        QVERIFY(!executable.isEmpty());
        UiHarness ui;
        QVERIFY(ui.init("sync-actions-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        seedMultiYearCatalog, executable, true));
        QTRY_COMPARE(ui.backend->authState(), QString("session_expired"));
        auto *header = named(ui.root, "syncHeader");
        QVERIFY(header);
        auto *status = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        QVERIFY(status && popup);
        click(ui.window, status);
        QTRY_VERIFY(popup->property("opened").toBool());
        auto *attentionAction = named(ui.root, "syncAttentionAction");
        QVERIFY(attentionAction);
        QMap<QString, QByteArray> iconMasks;
        const auto rememberIcon = [&] {
            auto *glyph = named(ui.root, "syncStateIcon");
            QVERIFY(glyph);
            glyph->setProperty("animate", false); // Deterministic pixels, including the reduced-motion appearance.
            QSignalSpy rendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->update();
            QVERIFY(rendered.wait(2000));
            const QImage frame = grabScene(ui.window);
            const QRect bounds = (glyph->mapRectToScene(glyph->boundingRect()).toAlignedRect());
            // Derive the backing-buffer scale: grabWindow's DPR metadata can be rounded
            // differently from its actual dimensions under fractional software rendering.
            const qreal scaleX = qreal(frame.width()) / ui.window->width();
            const qreal scaleY = qreal(frame.height()) / ui.window->height();
            const QImage image = frame.copy(QRect(qRound(bounds.x() * scaleX), qRound(bounds.y() * scaleY),
                                                  qRound(bounds.width() * scaleX), qRound(bounds.height() * scaleY)));
            QVERIFY(!image.isNull());
            const QColor background = image.pixelColor(0, 0);
            QByteArray mask;
            int ink = 0;
            for (int y = 0; y < image.height(); ++y) {
                for (int x = 0; x < image.width(); ++x) {
                    const QColor pixel = image.pixelColor(x, y);
                    const bool painted = std::abs(pixel.red() - background.red()) + std::abs(pixel.green() - background.green())
                                       + std::abs(pixel.blue() - background.blue()) > 40;
                    mask.append(painted ? '1' : '0');
                    ink += painted;
                }
            }
            QVERIFY2(ink > 10, "status glyph did not render");
            iconMasks.insert(header->property("coreState").toString(), mask);
            const QString artifacts = qEnvironmentVariable("CHITRA_QA_ARTIFACTS");
            if (!artifacts.isEmpty())
                QVERIFY(image.save(QDir(artifacts).filePath(ui.artifactPrefix + "-icon-" + header->property("coreState").toString() + ".png")));
        };
        QCOMPARE(header->property("coreState").toString(), QString("attention"));
        QVERIFY(inViewport(attentionAction, named(ui.root, "sidebar")));
        rememberIcon();
        QVERIFY(ui.snapshot("attention"));
        click(ui.window, attentionAction);
        auto *signIn = ui.window->findChild<QObject *>("signInDialog");
        QVERIFY(signIn);
        QTRY_VERIFY(signIn->property("opened").toBool());
        QTRY_VERIFY(!popup->property("visible").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!signIn->property("visible").toBool());

        // The shortcut changes the saved preference, never the recovery action or auth state.
        pressKey(ui.window, Qt::Key_R, Qt::ShiftModifier);
        QVERIFY(ui.backend->syncPaused());
        QCOMPARE(ui.backend->authState(), QString("session_expired"));
        QCOMPARE(header->property("coreState").toString(), QString("attention"));
        QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
        ui.backend->retryAuth();
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QVERIFY(ui.backend->syncPaused());
        QTRY_COMPARE(header->property("coreState").toString(), QString("paused"));
        rememberIcon();
        auto *action = named(ui.root, "syncPauseButton");
        QVERIFY(action && inViewport(action, named(ui.root, "sidebar")));
        auto *accessible = QAccessible::queryAccessibleInterface(action);
        QVERIFY(accessible);
        QCOMPARE(accessible->role(), QAccessible::Button);
        QVERIFY(!accessible->text(QAccessible::Name).isEmpty());
        QCOMPARE(action->property("activeFocusOnTab").toBool(), true);
        const auto statusPosition = status->mapToScene(QPointF());

        // Details are optional, close on Escape, and drop over the sidebar, never over photos.
        status->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(popup->property("opened").toBool());
        QVERIFY(ui.backend->syncPaused());
        auto *sidebar = named(ui.root, "sidebar");
        auto *details = popup->property("contentItem").value<QQuickItem *>();
        QVERIFY(details);
        QVERIFY(sidebar->mapRectToScene(sidebar->boundingRect()).contains(details->mapRectToScene(details->boundingRect())));
        auto *updatesLabel = named(details, "syncUpdatesActionLabel");
        auto *updatesShortcut = named(details, "syncUpdatesActionShortcut");
        QVERIFY(updatesLabel && updatesShortcut);
        QVERIFY2(updatesLabel->property("contentWidth").toReal() <= updatesLabel->width() + 1, "the action label is cut off");
        QVERIFY(!updatesLabel->mapRectToScene(updatesLabel->boundingRect()).intersects(updatesShortcut->mapRectToScene(updatesShortcut->boundingRect())));
        QCOMPARE(updatesShortcut->mapToScene(QPointF()).x() < updatesLabel->mapToScene(QPointF()).x(), language == "ar");
        QVERIFY(ui.snapshot("details"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!popup->property("opened").toBool());
        QTRY_VERIFY(status->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Backtab);
        QVERIFY(action->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(!ui.backend->syncPaused());
        QTRY_COMPARE(header->property("coreState").toString(), QString("connected"));
        QVERIFY(!ui.backend->viewerOpen()); // Space belongs to the focused button, not the grid shortcut.
        QVERIFY(!action->isVisible());
        QVERIFY2(status->hasActiveFocus(), "the keyboard stayed on the Resume button after it went away");
        rememberIcon();
        QCOMPARE(status->mapToScene(QPointF()), statusPosition);

        // Changing only the external protocol state exercises icon precedence and recovery.
        for (const auto &auth : {QString("offline"), QString("needs_login"), QString("adp_blocked")}) {
            QVERIFY(syncStatusState(script.path(), auth, "idle"));
            ui.backend->retryAuth();
            QTRY_COMPARE(ui.backend->authState(), auth);
            QTRY_COMPARE(header->property("coreState").toString(), auth == "offline" ? QString("unreachable") : QString("attention"));
            if (auth == "offline") {
                rememberIcon();
                QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
                click(ui.window, action); // Retry is available with details closed.
                QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
                QVERIFY(syncStatusState(script.path(), "offline", "idle"));
                ui.backend->retryAuth();
                QTRY_COMPARE(ui.backend->authState(), QString("offline"));
            }
            pressKey(ui.window, Qt::Key_R, Qt::ShiftModifier);
            QVERIFY(ui.backend->syncPaused());
            QCOMPARE(ui.backend->authState(), auth);
            pressKey(ui.window, Qt::Key_R, Qt::ShiftModifier);
            QVERIFY(!ui.backend->syncPaused());
        }
        QVERIFY(syncStatusState(script.path(), "authenticated", "crawl", true));
        ui.backend->retryAuth();
        QTRY_COMPARE(ui.backend->syncPhase(), QString("crawl"));
        QTRY_COMPARE(header->property("coreState").toString(), QString("syncing"));
        rememberIcon();
        QCOMPARE(iconMasks.size(), 5);
        QSet<QByteArray> distinctMasks;
        for (const auto &mask : iconMasks)
            distinctMasks.insert(mask);
        QCOMPARE(distinctMasks.size(), 5); // Shapes differ independently of the theme colors.
        QTRY_VERIFY(action->isVisible());
        QVERIFY(ui.snapshot("importing"));
        click(ui.window, action);
        QVERIFY(ui.backend->syncPaused());
        QVERIFY(action->isEnabled());
        click(ui.window, action); // PR #103 permits a quick resume while stopping.
        QVERIFY(!ui.backend->syncPaused());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 1. Scrubber jump + reflow across window sizes (offscreen) or sidebar reflow (tiling Wayland),
    //    plus dark/light/Danish/Arabic-RTL matrix in full release mode.
    void scrubberViewportAndReflow_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << QString("en") << false;
        if (qEnvironmentVariable("CHITRA_QA_MATRIX") == "full") {
            QTest::newRow("light-en") << QString("en") << true;
            QTest::newRow("dark-da") << QString("da") << false;
            QTest::newRow("light-ar-rtl") << QString("ar") << true;
        }
    }

    void scrubberViewportAndReflow() {
        QFETCH(QString, language);
        QFETCH(bool, light);

        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init(QString::fromLatin1(QTest::currentDataTag()), language, light, seedMultiYearCatalog));
        QCOMPARE(ui.theme->light(), light);
        QCOMPARE(QGuiApplication::layoutDirection(), language == "ar" ? Qt::RightToLeft : Qt::LeftToRight);
        QCOMPARE(ui.backend->totalCount(), 648);
        ui.verifyGpuIfRequired();

        auto *grid = named(ui.root, "gridList");
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(grid && gridArea);

        auto verifyMarchJump = [&](const QString &shotSuffix) {
            auto *marchItem = ui.scrollScrubberToMonth(2019, 3);
            QVERIFY2(marchItem != nullptr, "Could not scroll scrubber rail to March 2019");
            click(ui.window, marchItem);
            ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "March 2019 red");
            QTRY_VERIFY(ui.findMonthDelegate(2019, 3) && ui.findMonthDelegate(2019, 3)->property("isActiveMonth").toBool());
            QVERIFY(ui.snapshot(shotSuffix));

            // Wheel away so the next jump proves it actually scrolls again.
            const qreal before = grid->property("contentY").toReal();
            wheel(ui.window, grid, 360);
            QTRY_VERIFY(grid->property("contentY").toReal() < before);
            QTRY_VERIFY(!grid->property("moving").toBool());
        };

        if (isOffscreenPlatform()) {
            for (const QSize size : {QSize(1400, 900), QSize(760, 540), QSize(1120, 740)}) {
                QSignalSpy rendered(ui.window, &QQuickWindow::frameSwapped);
                ui.window->resize(size);
                ui.window->update();
                QVERIFY(rendered.wait(2000));
                QTRY_COMPARE(ui.window->size(), size);
                verifyMarchJump(QString("march-%1x%2").arg(size.width()).arg(size.height()));
            }
        } else {
            // Tiling Wayland compositors (e.g. Hyprland) own window geometry; verify scrubber jump
            // at native compositor geometry AND after sidebar collapse reflows column count.
            verifyMarchJump(QString("march-wayland-%1x%2").arg(ui.window->width()).arg(ui.window->height()));
            const int colsOpen = gridArea->property("computedColumns").toInt();
            pressChar(ui.window, 'S');
            QTRY_VERIFY(!named(ui.root, "sidebar")->isVisible());
            QTRY_VERIFY(gridArea->property("computedColumns").toInt() >= colsOpen);
            verifyMarchJump(QString("march-wayland-nosidebar"));
            pressChar(ui.window, 'S');
            QTRY_VERIFY(named(ui.root, "sidebar")->isVisible());
        }

        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }


    // F0.8: a column change keeps the grid's rows (no model reset), the photo at the top of
    // the viewport and the focused photo in view, and the selection on its photos. At the
    // top of the library it stays at the top.
    // A catalog change leaves the grid where the user was, in both views that show it.
    void catalogChangesKeepTheScrollPosition_data() {
        QTest::addColumn<QString>("view");
        QTest::addColumn<QString>("change");
        for (const char *view : {"days", "all"})
            for (const char *change : {"delete", "delete-in-viewer", "delete-last-of-day", "sync-newer", "sync-newer-at-top"})
                QTest::addRow("%s-%s", view, change) << QString(view) << QString(change);
    }
    void catalogChangesKeepTheScrollPosition() {
        QFETCH(QString, view);
        QFETCH(QString, change);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        const QString script = ui.dir.filePath("favorite.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/favorite_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const bool lastOfDay = change == "delete-last-of-day";
        auto seed = [lastOfDay](const QString &data, const QString &root) {
            return seedMultiYearCatalog(data, root)
                && (!lastOfDay || execCatalog(data, "UPDATE assets SET is_deleted = 1 WHERE asset_id LIKE '2022-03-%' "
                                                    "AND asset_id <> '2022-03-3';"));
        };
        const bool deletes = change.startsWith("delete");
        QVERIFY(ui.init(QStringLiteral("keep-scroll-%1-%2").arg(view, change), "en", false, seed,
                        deletes ? script : catalogBatchSidecar(ui.dir.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(!deletes || ui.backend->canDelete());
        auto *model = ui.backend->rowModel();
        const int total = ui.backend->totalCount();
        ui.backend->setGridGranularity(view);
        auto *grid = named(ui.root, "gridList");
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(grid && gridArea);
        settle(ui.window);

        // Several rows' worth, so a view that kept its pixel offset shows other photos.
        auto syncNewer = [&] {
            for (int i = 0; i < 60; ++i)
                if (!addNewestPhoto(ui.dir.filePath("data"), "new-" + QByteArray::number(i), 16 + i / 20, 3000))
                    return false;
            ui.backend->refreshNow();
            return QTest::qWaitFor([&] { return ui.backend->totalCount() == total + 60; }, 5000);
        };
        if (change == "sync-newer-at-top") { // at the top, the newest photos come into view
            QVERIFY(grid->property("atYBeginning").toBool());
            QVERIFY(syncNewer());
            settle(ui.window);
            QTRY_VERIFY(ui.visibleTile(model->compositeKeyAt(0)));
            QVERIFY(model->compositeKeyAt(0).startsWith("icloud|new-"));
            QVERIFY(grid->property("atYBeginning").toBool());
            return;
        }

        // April 2022 at the top of the viewport; March, whose photo goes, comes right after it.
        QVERIFY(QMetaObject::invokeMethod(gridArea, "jumpGridToYearMonth", Q_ARG(QVariant, 2022), Q_ARG(QVariant, 4),
                                          Q_ARG(QVariant, QString())));
        const QString anchorKey = "icloud|2022-04-5", goneKey = "icloud|2022-03-3";
        QTRY_VERIFY(ui.visibleTile(anchorKey) && ui.visibleTile(goneKey));
        settle(ui.window);
        QVERIFY(!grid->property("atYBeginning").toBool());
        QVERIFY(!grid->property("atYEnd").toBool());
        auto anchorY = [&] {
            auto *tile = ui.visibleTile(anchorKey);
            return tile ? tile->mapToItem(grid, QPointF(0, 0)).y() : -1.0;
        };
        const qreal before = anchorY();
        const qreal rowHeight = ui.visibleTile(anchorKey)->height() + grid->property("spacing").toReal();
        QSignalSpy resets(model, &QAbstractItemModel::modelReset);

        if (change == "sync-newer") {
            QVERIFY(syncNewer());
        } else {
            click(ui.window, ui.visibleTile(goneKey));
            QTRY_COMPARE(model->compositeKeyAt(ui.backend->focusedIndex()), goneKey);
            if (change == "delete-in-viewer") {
                ui.backend->openViewer(ui.backend->focusedIndex());
                QTRY_VERIFY(ui.backend->viewerOpen());
            }
            pressKey(ui.window, Qt::Key_Delete);
            auto *dialog = ui.window->findChild<QObject *>("deleteDialog");
            QVERIFY(dialog);
            QTRY_VERIFY(dialog->property("opened").toBool());
            click(ui.window, named(ui.root, "deleteConfirmButton"));
            QTRY_COMPARE(ui.backend->totalCount(), total - 1);
            QCOMPARE(model->indexForKey(goneKey), -1);
            if (change == "delete-in-viewer") {
                ui.backend->closeViewer();
                QTRY_VERIFY(!ui.backend->viewerOpen());
            }
        }
        settle(ui.window);
        QTRY_VERIFY2(ui.visibleTile(anchorKey), "the photos on screen were scrolled away");
        // Photos added above shift the tiles along their rows in All, so by a row at most.
        const qreal allowed = view == "all" && change == "sync-newer" ? rowHeight : 0;
        QVERIFY2(qAbs(anchorY() - before) <= allowed + 0.5,
                 qPrintable(QString("moved from y=%1 to y=%2").arg(before).arg(anchorY())));
        QCOMPARE(resets.count(), 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #422: the same for the Years and Months cards.
    void catalogChangesKeepTheCardsInPlace_data() {
        QTest::addColumn<QString>("view");
        QTest::addColumn<bool>("newYear");
        QTest::addColumn<bool>("atTop");
        for (const char *view : {"years", "months"}) {
            QTest::addRow("%s-same-cards", view) << QString(view) << false << false;
            QTest::addRow("%s-new-year", view) << QString(view) << true << false;
            QTest::addRow("%s-same-cards-at-top", view) << QString(view) << false << true;
            QTest::addRow("%s-new-year-at-top", view) << QString(view) << true << true;
        }
        QTest::newRow("years-new-year-two-columns") << QString("years") << true << false;
    }
    void catalogChangesKeepTheCardsInPlace() {
        QFETCH(QString, view);
        QFETCH(bool, newYear);
        QFETCH(bool, atTop);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        QVERIFY(ui.init(QStringLiteral("keep-cards-") + QString::fromLatin1(QTest::currentDataTag()), "en", false,
                        seedMultiYearCatalog, catalogBatchSidecar(ui.dir.path()), true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        ui.backend->setGridGranularity(view);
        QTRY_VERIFY(named(ui.root, view + "List") && named(ui.root, view + "List")->isVisible());
        auto *list = named(ui.root, view + "List");
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        settle(ui.window);
        auto *cards = ui.window->property("activeCompressedView").value<QObject *>();
        QVERIFY(cards);
        // Two years to a row: a new one moves every other card to the row below.
        if (QByteArray(QTest::currentDataTag()).endsWith("two-columns")) {
            if (!isOffscreenPlatform())
                QSKIP("Window sizes are owned by the compositor on a live session");
            ui.window->resize(QSize(1900, 740));
            QTRY_COMPARE(cards->property("yearColumns").toInt(), 2);
            settle(ui.window);
        }

        const QString cardName = view == "years" ? "yearCard_2022" : "monthCard_2022_4";
        auto cardY = [&] {
            auto *card = named(ui.root, cardName);
            return card && inViewport(card, list) ? card->mapToItem(list, QPointF(0, 0)).y() : -1e6;
        };
        if (!atTop) {
            QVERIFY(QMetaObject::invokeMethod(cards, "scrollToYearMonth", Q_ARG(QVariant, 2022), Q_ARG(QVariant, 4)));
            settle(ui.window);
            list->setProperty("contentY", list->property("contentY").toReal() - 57); // resting between rows
            settle(ui.window);
            QVERIFY(!list->property("atYBeginning").toBool() && !list->property("atYEnd").toBool());
        }
        const qreal before = cardY();
        QVERIFY(atTop || before > -1e6);
        const qreal contentY = list->property("contentY").toReal();
        const int activeYear = gridArea->property("activeYear").toInt();
        QSignalSpy activeYears(gridArea, SIGNAL(activeYearChanged()));

        QVERIFY(addNewestPhoto(ui.dir.filePath("data"), "newer", 16, 3000));
        if (newYear)
            QVERIFY(execCatalog(ui.dir.filePath("data"),
                                "UPDATE assets SET local_day = 20270115, capture_epoch_ms = 1800014400000 "
                                "WHERE asset_id = 'newer';"));
        QSignalSpy summaries(ui.backend.get(), &chitra::Backend::summariesChanged);
        ui.backend->refreshNow();
        QTRY_COMPARE(ui.backend->totalCount(), 108 * 6 + 1);
        QVERIFY(!summaries.isEmpty());
        if (atTop && !newYear) {
            settle(ui.window);
            QCOMPARE(list->property("contentY").toReal(), contentY);
        } else if (atTop) { // the new newest card comes into view
            settle(ui.window);
            auto *card = named(ui.root, view == "years" ? "yearCard_2027" : "monthCard_2027_1");
            QVERIFY(card && inViewport(card, list));
            QVERIFY(list->property("atYBeginning").toBool());
        } else {
            QCOMPARE(cardY(), before); // at once: no frame is drawn from the top
            settle(ui.window);
            QCOMPARE(cardY(), before);
            QCOMPARE(gridArea->property("activeYear").toInt(), activeYear);
            QCOMPARE(activeYears.count(), 0); // the timeline rail doesn't flash the newest year
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Keeping the place is for changes to the photos shown: another view opens at its newest.
    void switchingViewsOpensTheNewestCards_data() {
        QTest::addColumn<QString>("view");
        QTest::newRow("years") << QString("years");
        QTest::newRow("months") << QString("months");
    }
    void switchingViewsOpensTheNewestCards() {
        QFETCH(QString, view);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        QVERIFY(ui.init("switch-view-cards-" + view, "en", false, seedMultiYearCatalog));
        ui.backend->setGridGranularity(view);
        QTRY_VERIFY(named(ui.root, view + "List") && named(ui.root, view + "List")->isVisible());
        settle(ui.window);
        auto *cards = ui.window->property("activeCompressedView").value<QObject *>();
        QVERIFY(cards);
        QVERIFY(QMetaObject::invokeMethod(cards, "scrollToYearMonth", Q_ARG(QVariant, 2022), Q_ARG(QVariant, 4)));
        settle(ui.window);
        QVERIFY(!named(ui.root, view + "List")->property("atYBeginning").toBool());

        ui.backend->setView("favorites"); // one photo of every month
        QTRY_COMPARE(ui.backend->totalCount(), 108);
        settle(ui.window);
        auto *list = named(ui.root, view + "List");
        QVERIFY(list && list->property("atYBeginning").toBool());
        auto *card = named(ui.root, view == "years" ? "yearCard_2026" : "monthCard_2026_12");
        QVERIFY(card && inViewport(card, list));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void resizeKeepsAnchorFocusAndSelection() {
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("resize-anchor", "en", false, seedMultiYearCatalog));
        auto *grid = named(ui.root, "gridList");
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(grid && gridArea);
        chitra::PhotoRowModel *model = ui.backend->rowModel();
        QSignalSpy resets(model, &QAbstractItemModel::modelReset);

        auto resizeTo = [&](const QSize &size) {
            QSignalSpy rendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->resize(size);
            ui.window->update();
            QVERIFY(rendered.wait(2000));
            QTRY_COMPARE(ui.window->size(), size);
        };

        // At the top: stays at the top whatever the column count.
        resizeTo(QSize(1400, 900));
        QTRY_VERIFY(grid->property("atYBeginning").toBool());
        resizeTo(QSize(760, 540));
        QTRY_VERIFY(grid->property("atYBeginning").toBool());
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);

        // Deep in the library: jump to March 2019, select two photos, focus one of them.
        resizeTo(QSize(1400, 900));
        auto *march = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(march);
        click(ui.window, march);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0") != nullptr);
        QTRY_VERIFY(!grid->property("moving").toBool());
        click(ui.window, ui.visibleTile("icloud|2019-03-1"), Qt::ControlModifier);
        click(ui.window, ui.visibleTile("icloud|2019-03-2"), Qt::ControlModifier);
        QCOMPARE(ui.backend->selectedCount(), 2);
        QCOMPARE(model->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2019-03-2"));

        int previousColumns = gridArea->property("computedColumns").toInt();
        for (const QSize size : {QSize(760, 540), QSize(1700, 1000), QSize(1000, 700), QSize(1400, 900)}) {
            resizeTo(size);
            const int columns = gridArea->property("computedColumns").toInt();
            QVERIFY2(columns != previousColumns, "each size must change the column count");
            QCOMPARE(model->columns(), columns);
            previousColumns = columns;
            ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "March 2019 anchor after resize");
            QVERIFY(ui.visibleTile("icloud|2019-03-2") != nullptr); // the focused photo
            QCOMPARE(model->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2019-03-2"));
            QCOMPARE(ui.backend->selectedCount(), 2);
            QVERIFY(ui.backend->isSelected(model->indexForKey("icloud|2019-03-1")));
            QVERIFY(ui.backend->isSelected(model->indexForKey("icloud|2019-03-2")));
            QVERIFY(ui.snapshot(QString("%1x%2").arg(size.width()).arg(size.height())));
        }
        QCOMPARE(resets.count(), 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 2. Multi-select, batch export, toast dismiss, viewer prev/next/copy/export-original, back.
    void selectionViewerClipboardAndExport() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("workflow-viewer-export", "en", false, seedMultiYearCatalog));

        auto *marchItem = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(marchItem);
        click(ui.window, marchItem);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0"));
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-2"));

        // Click -> Shift+Click (3 selected) -> Ctrl+Click middle (2 selected)
        click(ui.window, ui.visibleTile("icloud|2019-03-0"));
        const int firstIndex = ui.backend->focusedIndex();
        click(ui.window, ui.visibleTile("icloud|2019-03-2"), Qt::ShiftModifier);
        QCOMPARE(ui.backend->selectedCount(), 3);
        QVERIFY(ui.backend->isSelected(firstIndex));
        QVERIFY(ui.backend->isSelected(firstIndex + 1));
        QVERIFY(ui.backend->isSelected(firstIndex + 2));

        click(ui.window, ui.visibleTile("icloud|2019-03-1"), Qt::ControlModifier);
        QCOMPARE(ui.backend->selectedCount(), 2);
        QVERIFY(!ui.backend->isSelected(firstIndex + 1));

        auto *selLabel = named(ui.root, "selectionCountLabel");
        auto *exportBtn = named(ui.root, "exportButton");
        QVERIFY(selLabel && selLabel->isVisible());
        QVERIFY(exportBtn && exportBtn->property("text").toString().contains("Selected"));

        // Click Export Selected -> verify 2 actual PNG files written to disk with red pixels!
        const QString batchDir = ui.dir.filePath("exported-batch");
        QVERIFY(QDir().mkpath(batchDir));
        ui.picker.enqueueDirectory(batchDir);
        click(ui.window, exportBtn);
        QTRY_VERIFY(QFileInfo::exists(QDir(batchDir).filePath("2019-03-0.png")));
        QTRY_VERIFY(QFileInfo::exists(QDir(batchDir).filePath("2019-03-2.png")));
        QImage batchImg(QDir(batchDir).filePath("2019-03-0.png"));
        QVERIFY(!batchImg.isNull());
        QCOMPARE(batchImg.pixelColor(48, 36), QColor("#d02040"));

        // Verify notice toast appears and Dismiss button clears it.
        auto *toast = named(ui.root, "noticeToast");
        QTRY_VERIFY(toast && toast->isVisible());
        click(ui.window, named(ui.root, "toastDismissButton"));
        QTRY_VERIFY(!toast->isVisible());

        // Escape clears selection.
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE(ui.backend->selectedCount(), 0);

        // Double-click opens full-window viewer.
        doubleClick(ui.window, ui.visibleTile("icloud|2019-03-0"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("2019-03-0.png"));
        auto *viewerImg = named(ui.root, "viewerImage");
        QVERIFY(viewerImg);
        QTRY_COMPARE(viewerImg->property("status").toInt(), 1);
        {
            QSignalSpy viewerRendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->update();
            QVERIFY(viewerRendered.wait(2000));
        }

        // Click viewer Next (›) and Prev (‹) buttons.
        click(ui.window, named(ui.root, "viewerNextButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("2019-03-1.png"));
        click(ui.window, named(ui.root, "viewerPrevButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("2019-03-0.png"));
        QTest::qWait(50);

        // Click viewer Copy button -> verify clipboard pixels -> dismiss toast.
        QGuiApplication::clipboard()->clear();
        click(ui.window, named(ui.root, "viewerCopyButton"));
        QTRY_VERIFY(!QGuiApplication::clipboard()->image().isNull());
        QCOMPARE(QGuiApplication::clipboard()->image().pixelColor(48, 36), QColor("#d02040"));
        QVERIFY(ui.snapshot("viewer"));
        QTRY_VERIFY(toast->isVisible());
        click(ui.window, named(ui.root, "toastDismissButton"));
        QTRY_VERIFY(!toast->isVisible());

        // Click viewer Export Original -> verify real single PNG file written to disk!
        const QString singleExport = ui.dir.filePath("exported-single.png");
        ui.picker.enqueueSaveFile(singleExport);
        click(ui.window, named(ui.root, "viewerExportButton"));
        QTRY_VERIFY(QFileInfo::exists(singleExport));
        QImage singleImg(singleExport);
        QVERIFY(!singleImg.isNull());
        QCOMPARE(singleImg.pixelColor(48, 36), QColor("#d02040"));

        // Click Back -> closes viewer.
        click(ui.window, named(ui.root, "viewerBackButton"));
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #2: a plain mouse drag on a tile drags it out (no modifier), a selected tile drags the
    // selection, a drag is not a click and never scrolls the grid, and the viewer drags its photo.
    void plainDragOnTileDragsPhotosOut() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("workflow-drag-out", "en", false, seedMultiYearCatalog));
        QList<QStringList> launched;
        ui.backend->setDragLauncher([&](const QList<QUrl> &urls, const QImage &) {
            QStringList names;
            for (const QUrl &url : urls)
                names << QFileInfo(url.toLocalFile()).fileName();
            launched << names;
        });

        auto *marchItem = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(marchItem);
        click(ui.window, marchItem);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0"));
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-2"));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        const qreal contentY = grid->property("contentY").toReal();

        // A downloaded photo goes out as a staged copy under its catalog filename.
        QPoint end = pressAndDrag(ui.window, ui.visibleTile("icloud|2019-03-1"), QPoint(60, 40));
        QTRY_COMPARE(launched.size(), 1);
        QCOMPARE(launched.at(0), QStringList({"2019-03-1.png"}));
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, end);
        QCOMPARE(grid->property("contentY").toReal(), contentY);
        QCOMPARE(ui.backend->selectedCount(), 0);
        QVERIFY(!ui.backend->dragOutPreparing());

        click(ui.window, ui.visibleTile("icloud|2019-03-0"), Qt::ControlModifier);
        click(ui.window, ui.visibleTile("icloud|2019-03-2"), Qt::ControlModifier);
        QCOMPARE(ui.backend->selectedCount(), 2);
        end = pressAndDrag(ui.window, ui.visibleTile("icloud|2019-03-2"), QPoint(-50, 30));
        QTRY_COMPARE(launched.size(), 2);
        QCOMPARE(launched.at(1).size(), 2);
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, end);
        QCOMPARE(ui.backend->selectedCount(), 2);
        QCOMPARE(grid->property("contentY").toReal(), contentY);

        // A plain click still clears the selection and focuses the tile.
        click(ui.window, ui.visibleTile("icloud|2019-03-1"));
        QCOMPARE(ui.backend->selectedCount(), 0);
        QCOMPARE(launched.size(), 2);

        doubleClick(ui.window, ui.visibleTile("icloud|2019-03-0"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        auto *viewerImg = named(ui.root, "viewerImage");
        QVERIFY(viewerImg);
        QTRY_COMPARE(viewerImg->property("status").toInt(), 1);
        ui.window->update();
        // Width is source pixels; the on-screen size is width * scale (zoom transform).
        QTRY_VERIFY(viewerImg->width() * viewerImg->scale() > 100
                    && viewerImg->height() * viewerImg->scale() > 100);
        end = pressAndDrag(ui.window, viewerImg, QPoint(80, 20));
        QTRY_COMPARE(launched.size(), 3);
        QCOMPARE(launched.at(2), QStringList({"2019-03-0.png"}));
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, end);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #2: while an uncached photo downloads, a placeholder with its thumbnail follows the pointer
    // (with a count for a selection); releasing early hides it and says to drag again.
    void dragOutPlaceholderWhileDownloading() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        // A signed-in sidecar that never answers, so the display JPEGs these drags ask for
        // stay downloading.
        const QString fakeSync = ui.dir.filePath("fake-sync");
        QVERIFY(writeFile(fakeSync,
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    if msg.get('cmd') == 'hello':\n"
            "        print(json.dumps({'event': 'hello', 'id': msg.get('id'), 'ok': True}), flush=True)\n"
            "    elif msg.get('cmd') == 'auth_resume':\n"
            "        print(json.dumps({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'qa@example.com', 'hint': ''}), flush=True)\n"
            "    elif msg.get('cmd') == 'shutdown':\n"
            "        break\n"));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY(ui.init("workflow-drag-out-wait", "en", false, seedCachedICloudPhotos, fakeSync, true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        int launches = 0;
        ui.backend->setDragLauncher([&](const QList<QUrl> &, const QImage &) { ++launches; });
        QTRY_VERIFY(ui.visibleTile("icloud|cloud-0"));
        QTRY_VERIFY(ui.visibleTile("icloud|cloud-1"));

        auto *ghost = named(ui.root, "dragOutGhost");
        auto *badge = named(ui.root, "dragOutGhostBadge");
        QVERIFY(ghost && badge);
        QPoint end = pressAndDrag(ui.window, ui.visibleTile("icloud|cloud-0"), QPoint(70, 50));
        QVERIFY(ui.backend->dragOutPreparing());
        QTRY_VERIFY(ghost->isVisible());
        QVERIFY(!badge->isVisible());
        const QPointF ghostCenter = ghost->mapToScene(QPointF(ghost->width() / 2, ghost->height() / 2));
        QVERIFY2(QLineF(ghostCenter, end).length() < 2, qPrintable(QStringLiteral("ghost at %1,%2").arg(ghostCenter.x()).arg(ghostCenter.y())));
        {
            // The cached thumbnail is blue: the placeholder shows it, not an empty card.
            const QImage frame = grabScene(ui.window);
            const qreal dpr = frame.devicePixelRatio();
            const QPointF probe = ghost->mapToScene(QPointF(22, 22)) * dpr;
            const QColor c = frame.pixelColor(probe.toPoint());
            QVERIFY2(c.blue() > c.red() + 40 && c.blue() > c.green() + 20, qPrintable(c.name()));
        }
        QVERIFY(ui.snapshot("drag-placeholder"));
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, end);
        QTRY_VERIFY(!ghost->isVisible());
        QVERIFY(!ui.backend->dragOutPreparing());
        QVERIFY(ui.backend->noticeMessage().contains("Still downloading"));

        click(ui.window, ui.visibleTile("icloud|cloud-0"), Qt::ControlModifier);
        click(ui.window, ui.visibleTile("icloud|cloud-1"), Qt::ControlModifier);
        end = pressAndDrag(ui.window, ui.visibleTile("icloud|cloud-1"), QPoint(40, 60));
        QTRY_VERIFY(ghost->isVisible());
        QVERIFY(badge->isVisible());
        auto *countLabel = badge->childItems().value(0);
        QVERIFY(countLabel);
        QCOMPARE(countLabel->property("text").toString(), QString("2"));
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, end);
        QTRY_VERIFY(!ghost->isVisible());
        QCOMPARE(launches, 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #152: when one photo of an export fails to download, the toast says so after the others
    // succeed, until it is dismissed.
    void exportFailureStaysInToast() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        const QString fakeSync = ui.dir.filePath("fake-sync");
        QVERIFY(writeFile(fakeSync,
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "from pathlib import Path\n"
            "cache_dir = Path(sys.argv[sys.argv.index('--cache-dir') + 1])\n"
            "def emit(obj):\n"
            "    print(json.dumps(obj), flush=True)\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    if msg.get('cmd') == 'hello':\n"
            "        emit({'event': 'hello', 'id': msg.get('id'), 'ok': True})\n"
            "    elif msg.get('cmd') == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'qa@example.com', 'hint': ''})\n"
            "    elif msg.get('cmd') == 'fetch_assets' and msg.get('tier') == 'original':\n"
            "        for aid in msg['asset_ids']:\n"
            "            if aid == 'cloud-0':\n"
            "                emit({'event': 'asset_failed', 'asset_id': aid, 'tier': 'original', 'reason': 'Download returned no data'})\n"
            "                continue\n"
            "            rel = 'originals/dd/ee/' + aid + '.heic'\n"
            "            (cache_dir / rel).parent.mkdir(parents=True, exist_ok=True)\n"
            "            (cache_dir / rel).write_bytes(aid.encode())\n"
            "            emit({'event': 'asset_ready', 'asset_id': aid, 'tier': 'original', 'cache_key': 'icloud|' + aid, 'rel_path': rel})\n"
            "    elif msg.get('cmd') == 'shutdown':\n"
            "        break\n"));
        QVERIFY(QFile::setPermissions(fakeSync, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY(ui.init("workflow-export-failure", "en", false, seedCachedICloudPhotos, fakeSync, true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        for (const char *id : {"icloud|cloud-0", "icloud|cloud-1", "icloud|cloud-2"}) {
            QTRY_VERIFY(ui.visibleTile(id));
            click(ui.window, ui.visibleTile(id), Qt::ControlModifier);
        }
        const QString out = ui.dir.filePath("exported");
        QVERIFY(QDir().mkpath(out));
        ui.picker.enqueueDirectory(out);
        click(ui.window, named(ui.root, "exportButton"));

        QTRY_COMPARE(ui.backend->errorMessage(), QString("Exported 2 of 3 photos. Download returned no data"));
        QCOMPARE(QDir(out).entryList(QDir::Files, QDir::Name), QStringList({"cloud-1.HEIC", "cloud-2.HEIC"}));
        QTest::qWait(4500); // a notice goes after 4 s
        auto *toast = named(ui.root, "noticeToast");
        QVERIFY(toast && toast->isVisible());
        QVERIFY(ui.snapshot("toast"));
        click(ui.window, named(ui.root, "toastDismissButton"));
        QTRY_VERIFY(!toast->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Go to date (#41): Ctrl+G opens a box loaded on first use; it reads the date back as
    // you type, refuses one that doesn't exist, and Return focuses the first photo on or
    // after it (shown, with its pixels) so the arrows carry on from there. Works from
    // Months, falls back to the newest photo with a notice, and reopens after closing.
    void goToDateBox_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::addColumn<QString>("typed");
        QTest::newRow("dark-en") << QString("en") << false << QString("Mar 2019");
        QTest::newRow("light-da") << QString("da") << true << QString("15. marts 2019");
        QTest::newRow("light-ar-rtl") << QString("ar") << true << QString("2019-03");
    }

    void goToDateBox() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(QString, typed);
        const bool rtl = language == "ar";
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init(QString::fromLatin1(QTest::currentDataTag()), language, light, seedMultiYearCatalog));
        const auto focusedKey = [&] { return ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()); };

        // Nothing of the box exists until it is first opened.
        auto *dialog = ui.window->findChild<QObject *>("goToDateDialog");
        auto *loader = dialog ? dialog->findChild<QQuickItem *>("goToDateLoader") : nullptr;
        QVERIFY(dialog && loader);
        QVERIFY(!loader->property("item").value<QObject *>());

        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *field = named(ui.root, "goToDateField");
        auto *hint = named(ui.root, "goToDateHint");
        auto *goButton = named(ui.root, "goToDateButton");
        auto *cancelButton = named(ui.root, "goToDateCancelButton");
        QVERIFY(field && hint && goButton && cancelButton);
        QTRY_VERIFY(field->hasActiveFocus());

        // Typing goes to the box, not to the bare-key shortcuts (S would hide the sidebar).
        typeText(ui.window, "s");
        QCOMPARE(field->property("text").toString(), QString("s"));
        QVERIFY(named(ui.root, "sidebar")->isVisible());

        // A date that doesn't exist says why, and neither Return nor Go does anything.
        pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
        typeText(ui.window, "2019-02-30");
        QTRY_COMPARE(hint->property("text").toString(), ui.backend->describeDate("2019-02-30").value("text").toString());
        QVERIFY(hint->property("text").toString().contains(QLocale().toString(QDate(2019, 2, 1), "MMMM yyyy")));
        QVERIFY(!goButton->isEnabled());
        const QString before = focusedKey();
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(dialog->property("opened").toBool());
        QCOMPARE(focusedKey(), before);

        // The date as understood, in the language's own words.
        pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
        typeText(ui.window, typed);
        const QDate march15(2019, 3, 15);
        const QString understood = typed.count(' ') == 2 ? QLocale().toString(march15, QLocale::LongFormat)
                                                          : QLocale().toString(march15, "MMMM yyyy");
        QTRY_COMPARE(hint->property("text").toString(), understood);
        QVERIFY(goButton->isEnabled());
        settle(ui.window);
        // RTL puts Go on the left of Cancel.
        QCOMPARE(goButton->mapToScene(QPointF()).x() < cancelButton->mapToScene(QPointF()).x(), rtl);
        QVERIFY(ui.snapshot("go-to-date-box"));

        // Return lands on March 2019's first photo, shown with its own (red) pixels.
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(!dialog->property("visible").toBool());
        QCOMPARE(focusedKey(), QString("icloud|2019-03-0"));
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "March 2019 red after go to date");
        QVERIFY(ui.backend->noticeMessage().isEmpty());
        // An arrow handled before the jump's second positioning (queued with Qt.callLater)
        // must not be undone by it: April's photo above March's heading stays in view. Keys
        // sent here are delivered at once, so the jump and the step are made directly.
        QVERIFY(ui.backend->goToDate(typed));
        ui.backend->moveFocusRow(-1);
        const QString above = focusedKey();
        QVERIFY2(above.startsWith("icloud|2019-04-"), qPrintable(above));
        QCoreApplication::processEvents();
        settle(ui.window);
        QVERIFY2(ui.visibleTile(above), qPrintable(above + " scrolled out of view"));
        // Nor may a month picked on the timeline rail put March back on the rail.
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(QMetaObject::invokeMethod(gridArea, "jumpGridToYearMonth", Q_ARG(QVariant, 2019),
                                          Q_ARG(QVariant, 3), Q_ARG(QVariant, QString())));
        QCOMPARE(focusedKey(), QString("icloud|2019-03-0"));
        ui.backend->moveFocusRow(-1);
        QCOMPARE(focusedKey(), above);
        QCoreApplication::processEvents();
        QCOMPARE(gridArea->property("activeMonth").toInt(), 4);
        pressKey(ui.window, Qt::Key_Down);
        QCOMPARE(focusedKey(), QString("icloud|2019-03-0"));
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(focusedKey(), QString("icloud|2019-03-1"));

        // Ctrl+G again reopens it (#278's trap), with the last date selected; Ctrl+G closes it
        // and, pressed straight away, opens it again.
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTRY_VERIFY(field->hasActiveFocus());
        QCOMPARE(field->property("selectedText").toString(), typed);
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QVERIFY(!dialog->property("visible").toBool());
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QVERIFY(dialog->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("opened").toBool());
        QCOMPARE(focusedKey(), QString("icloud|2019-03-1"));

        // From Months: Days opens at the photo. Typed by mouse-and-keyboard: Go clicked.
        pressChar(ui.window, '2');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("months"));
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QTRY_VERIFY(field->hasActiveFocus());
        typeText(ui.window, "2018-06-02");
        QTRY_VERIFY(goButton->isEnabled());
        click(ui.window, goButton);
        QTRY_VERIFY(!dialog->property("opened").toBool());
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));
        QCOMPARE(focusedKey(), QString("icloud|2018-06-0")); // 15 June: the next day with photos
        ui.verifyTileRenderedColor("icloud|2018-06-0", isGreenPixel, "June 2018 after go to date");
        QTRY_VERIFY(named(ui.root, "noticeToast")->isVisible());

        // After the newest photo: the newest, and a notice. Typed at once, with no pause after
        // Ctrl+G, and an arrow at once after Return: no key falls between box and grid.
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        typeText(ui.window, "2031");
        QCOMPARE(field->property("text").toString(), QString("2031"));
        pressKey(ui.window, Qt::Key_Return);
        pressKey(ui.window, Qt::Key_Right);
        QVERIFY(!dialog->property("visible").toBool());
        QCOMPARE(focusedKey(), QString("icloud|2026-12-1"));
        QVERIFY(!ui.backend->noticeMessage().isEmpty());
        pressKey(ui.window, Qt::Key_Left);
        QCOMPARE(focusedKey(), QString("icloud|2026-12-0"));
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "newest photo after go to date");
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        click(ui.window, cancelButton);
        QTRY_VERIFY(!dialog->property("opened").toBool());
        QCOMPARE(focusedKey(), QString("icloud|2026-12-0"));

        // Each jump is a history step: Back returns to June 2018.
        pressKey(ui.window, Qt::Key_Left, Qt::AltModifier);
        QTRY_COMPARE(focusedKey(), QString("icloud|2018-06-0"));

        // From a focused sidebar row: Esc gives the row its focus back; a jump hands the keys
        // to the grid, so Return opens the photo rather than the row's view.
        auto *recentRow = named(ui.root, "navRecent");
        QVERIFY(recentRow);
        recentRow->forceActiveFocus(Qt::TabFocusReason);
        QTRY_VERIFY(recentRow->hasActiveFocus());
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QVERIFY(dialog->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(!dialog->property("visible").toBool());
        QTRY_VERIFY(recentRow->hasActiveFocus());
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        typeText(ui.window, "2019-03-15");
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(!dialog->property("visible").toBool());
        QTRY_COMPARE(ui.window->activeFocusItem(), named(ui.root, "gridArea"));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), QString("icloud|2019-03-0"));

        // Ctrl+G does nothing over a photo, on the map or in an empty view.
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QCoreApplication::processEvents();
        QVERIFY(!dialog->property("visible").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        pressChar(ui.window, 'P');
        QTRY_COMPARE(ui.backend->activeView(), QString("map"));
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QCoreApplication::processEvents();
        QVERIFY(!dialog->property("visible").toBool());
        pressChar(ui.window, 'P');
        QTRY_COMPARE(ui.backend->activeView(), QString("all"));
        ui.backend->setView("edited"); // the fixture has no edited photos
        QTRY_COMPARE(ui.backend->totalCount(), 0);
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QCoreApplication::processEvents();
        QVERIFY(!dialog->property("visible").toBool());

        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 4. Diagnostics dialog controls (SpinBox, Clear Cache), shortcut suppression while dialog open,
    //    help overlay, sidebar toggle reflow, and keyboard navigation combinations.
    // Preferences (Q31): an in-window sheet loaded on first open, one control per setting,
    // keyboard-first, saving to config.toml as you go.
    void applicationMenu_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::addColumn<bool>("demo");
        QTest::newRow("dark-en") << QString("en") << false << false;
        QTest::newRow("light-da") << QString("da") << true << false;
        QTest::newRow("light-ar-rtl") << QString("ar") << true << false;
        QTest::newRow("demo") << QString("en") << false << true;
    }

    void applicationMenu() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(bool, demo);
        UiHarness ui;
        ui.demo = demo;
        const auto seed = [&](const QString &dataDir, const QString &rootDir) {
            if (!demo)
                return seedMultiYearCatalog(dataDir, rootDir);
            return chitra::demo::installSampleLibrary(
                chitra::demo::findSampleLibrary(QCoreApplication::applicationDirPath()),
                dataDir, QDir(rootDir).filePath("cache"), nullptr);
        };
        QVERIFY(ui.init("app-menu-" + QString::fromLatin1(QTest::currentDataTag()),
                        language, light, seed));
        auto *button = named(ui.root, "applicationMenuButton");
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        QVERIFY(button && menu);
        QVERIFY(inViewport(button, ui.root));
        // Its highlight hugs the label, which starts at the edge of the sidebar's rows.
        auto *brand = named(ui.root, "appBrandLabel");
        auto *navRow = named(ui.root, "navAll");
        QVERIFY(brand && navRow);
        const auto sceneRect = [&](QQuickItem *item) { return item->mapRectToItem(ui.root, item->boundingRect()); };
        QVERIFY(button->width() < brand->width() + 40);
        const bool rtl = ui.root->property("rightToLeft").toBool() || QGuiApplication::layoutDirection() == Qt::RightToLeft;
        const qreal gap = rtl ? sceneRect(navRow).right() - sceneRect(brand).right()
                              : sceneRect(brand).left() - sceneRect(navRow).left();
        QVERIFY2(qAbs(gap) <= 1, qPrintable(QString::number(gap))); // text widths aren't whole pixels
        QVERIFY(!named(ui.root, "preferencesButton"));
        auto *accessible = QAccessible::queryAccessibleInterface(button);
        QVERIFY(accessible);
        QCOMPARE(accessible->role(), QAccessible::Button);
        QVERIFY(!accessible->text(QAccessible::Name).isEmpty());
        const QString focusedKey = ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex());
        const QList<QPair<QString, QString>> actions = {
            {"appPreferences", "preferencesDialog"}, {"appShortcuts", "help"},
            {"appDiagnostics", "debugDialog"}, {"appAbout", "aboutDialog"}
        };
        const QList<QSize> sizes = isOffscreenPlatform() ? QList<QSize>{QSize(720, 540), QSize(1120, 740)}
                                                        : QList<QSize>{ui.window->size()};
        for (const auto size : sizes) {
            if (isOffscreenPlatform())
                ui.window->resize(size);
            QTRY_COMPARE(ui.root->width(), qreal(size.width()));
            settle(ui.window);
            // Enter the window only after popup layout, and click every action: closing alone
            // would also pass if a popup drawn outside the sidebar swallowed/fell through input.
            for (const auto &action : actions) {
                click(ui.window, button);
                QTRY_VERIFY(menu->property("opened").toBool());
                auto *entry = named(ui.root, "contextMenuItem_" + action.first);
                QVERIFY(entry && inViewport(entry, ui.root));
                click(ui.window, entry);
                auto *dialog = ui.window->findChild<QObject *>(action.second);
                QTRY_VERIFY(dialog && dialog->property("opened").toBool());
                QVERIFY(!menu->property("opened").toBool());
                QVERIFY(!ui.backend->viewerOpen());
                QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), focusedKey);
                if (action.first == "appAbout") {
                    auto *version = named(ui.root, "aboutVersionLabel");
                    QVERIFY(version);
                    QVERIFY(version->property("text").toString().contains(ui.backend->appVersion()));
                }
                pressKey(ui.window, Qt::Key_Escape);
                QTRY_VERIFY(!dialog->property("visible").toBool());
                QTRY_VERIFY(!button->hasActiveFocus()); // opened by mouse: no focus ring left behind
            }
        }
        button->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(menu->property("opened").toBool());
        auto *first = named(ui.root, "contextMenuItem_appPreferences");
        QTRY_VERIFY(first && first->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_Down); // past Connect AI agents
        pressKey(ui.window, Qt::Key_Return);
        auto *help = ui.window->findChild<QObject *>("help");
        QTRY_VERIFY(help->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(button->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(menu->property("opened").toBool());
        if (demo) {
            // Screenshots use real CC0 media and wait for visible thumbnails, rather than
            // preserving an intermediate frame full of image-loading placeholders.
            ui.verifyTileRenderedColor(focusedKey, [](const QColor &) { return true; }, "sample photo loaded");
            auto *grid = named(ui.root, "gridList");
            QTRY_VERIFY(!findItem(grid, [&](QQuickItem *item) {
                return item->objectName() == "tileThumbnail" && inViewport(item, grid)
                    && item->property("status").toInt() != 1;
            }));
            QVERIFY(ui.snapshot("menu"));
        }
        pressKey(ui.window, Qt::Key_End);
        QTRY_VERIFY(named(ui.root, "contextMenuItem_appAbout")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!menu->property("opened").toBool());
        QTRY_VERIFY(button->hasActiveFocus());
        click(ui.window, button);
        QTRY_VERIFY(menu->property("opened").toBool());
        click(ui.window, button);
        QTRY_VERIFY(!menu->property("opened").toBool()); // A second brand click dismisses it.
        click(ui.window, button);
        QTRY_VERIFY(menu->property("opened").toBool());
        QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier,
                          QPoint(ui.window->width() - 8, ui.window->height() - 8));
        QTRY_VERIFY(!menu->property("opened").toBool());
        pressKey(ui.window, Qt::Key_S);
        QTRY_VERIFY(!named(ui.root, "sidebar")->isVisible());
        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        auto *preferences = ui.window->findChild<QObject *>("preferencesDialog");
        QTRY_VERIFY(preferences->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!preferences->property("visible").toBool());
        QVERIFY(!ui.backend->viewerOpen());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #464: the menu's Connect AI agents, by keyboard, with stand-ins for the agents.
    void applicationMenuConnectsAgents() {
        UiHarness ui;
        QVERIFY(ui.init("app-menu-connect-agents", "en", false, seedMultiYearCatalog));
        QTemporaryDir agents;
        QVERIFY(fixtures::fakeAgent(agents.path(), "claude") && fixtures::fakeAgent(agents.path(), "codex"));
        const QByteArray oldPath = qgetenv("PATH"), oldHome = qgetenv("HOME");
        const auto restore = qScopeGuard([&] {
            qputenv("PATH", oldPath);
            qputenv("HOME", oldHome);
        });
        qputenv("PATH", agents.filePath("bin").toUtf8()); // never the real agents
        qputenv("HOME", agents.path().toUtf8());
        auto *button = named(ui.root, "applicationMenuButton");
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        auto *toast = named(ui.root, "noticeToast");
        QVERIFY(button && menu && toast && !toast->isVisible());
        button->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(menu->property("opened").toBool());
        QTRY_VERIFY(named(ui.root, "contextMenuItem_appPreferences")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Down);
        auto *entry = named(ui.root, "contextMenuItem_appConnectAgents");
        QVERIFY(entry);
        QTRY_VERIFY(entry->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!menu->property("opened").toBool());
        QTRY_VERIFY(button->hasActiveFocus()); // no dialog: focus comes straight back
        QTRY_VERIFY_WITH_TIMEOUT(toast->isVisible(), 60000);
        QVERIFY(findItem(toast, [](QQuickItem *item) {
            return item->property("text").toString()
                == "Chitra is connected to Claude Code and Codex. Start a new agent session to use it.";
        }));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Every mouse way of dismissing the menu: none may leave the button focused (its ring would
    // linger and the next click would count as a keyboard open) or take the keys from the grid.
    void applicationMenuMouseDismissalLeavesNoFocus() {
        UiHarness ui;
        // A Media Types row sits below the open menu, which covers the rows above it: the third
        // one, so that a menu a row taller or a wider font still leaves it clear.
        QVERIFY(ui.init("app-menu-mouse-dismiss", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "UPDATE assets SET media_kinds = "
                                            + QByteArray::number(chitra::MediaLive | chitra::MediaPortrait
                                                                 | chitra::MediaPanorama)
                                            + " WHERE asset_id IN ('2019-03-0', '2019-03-1');");
        }));
        auto *button = named(ui.root, "applicationMenuButton");
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        QVERIFY(button && menu);
        const int last = ui.backend->totalCount() - 1;
        QVERIFY(last > 0);
        for (const char *route : {"button", "outside", "sidebar", "escape"}) {
            pressKey(ui.window, Qt::Key_Home);
            QTRY_COMPARE(ui.backend->focusedIndex(), 0);
            click(ui.window, button);
            QTRY_VERIFY(menu->property("opened").toBool());
            // A mouse open highlights no entry.
            QVERIFY2(!named(ui.root, "contextMenuItem_appPreferences")->hasActiveFocus(), route);
            if (qstrcmp(route, "button") == 0) {
                click(ui.window, button);
            } else if (qstrcmp(route, "outside") == 0) {
                QTest::mouseClick(ui.window, Qt::LeftButton, Qt::NoModifier,
                                  QPoint(ui.window->width() - 8, ui.window->height() - 8));
            } else if (qstrcmp(route, "sidebar") == 0) {
                auto *row = named(ui.root, "mediaType_panoramas");
                QVERIFY(row && row->isVisible());
                QVERIFY(row->mapToScene(QPointF(0, 0)).y()
                        > button->mapToScene(QPointF(0, menu->property("y").toReal() + menu->property("height").toReal())).y());
                click(ui.window, row);
                QTRY_COMPARE(ui.backend->activeView(), row->property("view").toString());
                click(ui.window, named(ui.root, "navAll"));
                QTRY_COMPARE(ui.backend->activeView(), QString("all"));
                QTRY_COMPARE(ui.backend->totalCount(), last + 1); // the library is back before End
            } else {
                pressKey(ui.window, Qt::Key_Escape);
            }
            QTRY_VERIFY2(!menu->property("opened").toBool(), route);
            settle(ui.window);
            QVERIFY2(!button->hasActiveFocus(), route);
            QVERIFY2(!button->property("down").toBool(), route);
            pressKey(ui.window, Qt::Key_End);
            QTRY_VERIFY2(ui.backend->focusedIndex() == last, route);
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void applicationMenuSurvivesSyncFailure() {
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "offline", "idle"));
        const QString executable = syncStatusSidecar(script.path());
        QVERIFY(!executable.isEmpty());
        UiHarness ui;
        QVERIFY(ui.init("app-menu-offline", "en", false, seedMultiYearCatalog, executable, true));
        QTRY_COMPARE(ui.backend->authState(), QString("offline"));
        const int count = ui.backend->totalCount();
        const QString key = ui.backend->rowModel()->compositeKeyAt(0);
        auto *button = named(ui.root, "applicationMenuButton");
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        QVERIFY(button && menu);
        for (const QString &auth : {QString("offline"), QString("session_expired"), QString("authenticated")}) {
            QVERIFY(syncStatusState(script.path(), auth, "idle"));
            ui.backend->retryAuth();
            QTRY_COMPARE(ui.backend->authState(), auth);
            click(ui.window, button);
            QTRY_VERIFY(menu->property("opened").toBool());
            click(ui.window, named(ui.root, "contextMenuItem_appPreferences"));
            auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
            QTRY_VERIFY(dialog && dialog->property("opened").toBool());
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!dialog->property("visible").toBool());
            QTRY_VERIFY(!button->hasActiveFocus());
            QCOMPARE(ui.backend->totalCount(), count);
            QCOMPARE(ui.backend->rowModel()->compositeKeyAt(0), key);
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void applicationMenuDownOverridesWindowNavigation() {
        UiHarness ui;
        QVERIFY(ui.init("app-menu-down", "en", false, seedMultiYearCatalog));
        auto *button = named(ui.root, "applicationMenuButton");
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        QVERIFY(button && menu);
        for (const bool places : {false, true}) {
            if (places) {
                pressKey(ui.window, Qt::Key_P);
                QTRY_COMPARE(ui.backend->activeView(), QString("map"));
            }
            const QString key = ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex());
            button->forceActiveFocus(Qt::TabFocusReason);
            pressKey(ui.window, Qt::Key_Down);
            QTRY_VERIFY(menu->property("opened").toBool());
            QTRY_VERIFY(named(ui.root, "contextMenuItem_appPreferences")->hasActiveFocus());
            QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), key);
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!menu->property("opened").toBool());
            QTRY_VERIFY(button->hasActiveFocus());
        }
        QVERIFY(!ui.backend->viewerOpen());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void aboutContentSurvivesTransitions() {
        UiHarness ui;
        QVERIFY(ui.init("about-transitions", "en", false, seedMultiYearCatalog));
        auto *about = ui.window->findChild<QObject *>("aboutDialog");
        QVERIFY(about);
        auto *loader = about->property("contentItem").value<QQuickItem *>();
        QVERIFY(loader);
        QVERIFY(!loader->property("active").toBool());
        // Hold both phases so content/geometry assertions depend on lifecycle, not on
        // how fast the host happens to execute the Material animations.
        QQmlComponent held(&ui.engine);
        held.setData("import QtQuick\nTransition { PauseAnimation { duration: 60000 } }", QUrl());
        for (const char *phase : {"enter", "exit"}) {
            QObject *transition = held.create();
            QVERIFY2(transition, qPrintable(held.errorString()));
            transition->setParent(about);
            QVERIFY(about->setProperty(phase, QVariant::fromValue(transition)));
        }
        click(ui.window, named(ui.root, "applicationMenuButton"));
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        QTRY_VERIFY(menu && menu->property("opened").toBool());
        click(ui.window, named(ui.root, "contextMenuItem_appAbout"));
        QTRY_VERIFY(about->property("visible").toBool());
        QVERIFY(!about->property("opened").toBool());
        QVERIFY(loader->property("active").toBool());
        auto *version = named(ui.root, "aboutVersionLabel");
        QVERIFY(version);
        settle(ui.window);
        const qreal height = about->property("height").toReal();
        QVERIFY(height > 100);
        const QRect area = version->mapRectToScene(version->boundingRect()).toAlignedRect();
        const QImage opening = cropScene(grabScene(ui.window), area);
        QVERIFY(!opening.isNull());
        const QColor background = opening.pixelColor(opening.width() - 1, opening.height() - 1);
        int ink = 0;
        for (int y = 0; y < opening.height(); ++y)
            for (int x = 0; x < opening.width(); ++x) {
                const QColor pixel = opening.pixelColor(x, y);
                ink += std::abs(pixel.red() - background.red()) + std::abs(pixel.green() - background.green())
                           + std::abs(pixel.blue() - background.blue()) > 45;
            }
        QVERIFY2(ink > 10, "About text must render while its enter transition is held");
        QSignalSpy hiding(about, SIGNAL(aboutToHide()));
        click(ui.window, named(ui.root, "aboutCloseButton"));
        QTRY_COMPARE(hiding.count(), 1);
        QVERIFY(about->property("visible").toBool());
        QVERIFY(!about->property("opened").toBool());
        QVERIFY(loader->property("active").toBool());
        QCOMPARE(about->property("height").toReal(), height);
        settle(ui.window);
        QCOMPARE(cropScene(grabScene(ui.window), area), opening);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void applicationMenuReleasesHiddenHeaderFocus() {
        UiHarness ui;
        QVERIFY(ui.init("app-menu-hidden-focus", "en", false, seedMultiYearCatalog));
        auto *button = named(ui.root, "applicationMenuButton");
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        QVERIFY(button && menu);
        const QString assetId = ui.backend->rowModel()->assetAt(ui.backend->focusedIndex()).value("assetId").toString();
        for (int route = 0; route < 3; ++route) {
            auto *focusedControl = route == 2 ? named(ui.root, "navRecent") : button;
            QVERIFY(focusedControl);
            focusedControl->forceActiveFocus(Qt::TabFocusReason);
            if (route != 2) {
                pressKey(ui.window, Qt::Key_Return);
                QTRY_VERIFY(menu->property("opened").toBool());
            }
            if (route == 1) {
                click(ui.window, named(ui.root, "contextMenuItem_appPreferences"));
                auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
                QTRY_VERIFY(dialog && dialog->property("opened").toBool());
                pressKey(ui.window, Qt::Key_Escape);
                QTRY_VERIFY(!dialog->property("visible").toBool());
            } else if (route == 0) {
                pressKey(ui.window, Qt::Key_Escape);
                QTRY_VERIFY(!menu->property("opened").toBool());
            }
            QTRY_VERIFY(focusedControl->hasActiveFocus());
            pressKey(ui.window, Qt::Key_S);
            QTRY_VERIFY(!named(ui.root, "sidebar")->isVisible());
            QVERIFY2(!focusedControl->hasActiveFocus(), "hiding the sidebar must release its controls' focus");
            pressKey(ui.window, Qt::Key_Return);
            QTRY_VERIFY(ui.backend->viewerOpen());
            QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), assetId);
            QVERIFY(!menu->property("opened").toBool());
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!ui.backend->viewerOpen());
            pressKey(ui.window, Qt::Key_S);
            QTRY_VERIFY(named(ui.root, "sidebar")->isVisible());
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void preferencesSheet_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << QString("en") << false;
        QTest::newRow("light-ar-rtl") << QString("ar") << true;
    }

    void preferencesSheet() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        const bool rtl = language == "ar";
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init(QString::fromLatin1(QTest::currentDataTag()), language, light, seedMultiYearCatalog));
        const QString configPath = ui.dir.filePath("config/chitra/config.toml");
        const auto saved = [&] { QFile f(configPath); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); };
        const auto settingValue = [&](const QString &id) {
            for (const QVariant &entry : ui.backend->settings())
                if (entry.toMap().value("id") == id)
                    return entry.toMap().value("value");
            return QVariant();
        };

        // Nothing of the sheet exists until it is first opened.
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        auto *loader = dialog ? dialog->findChild<QQuickItem *>("preferencesLoader") : nullptr;
        QVERIFY(dialog && loader);
        QVERIFY(!loader->property("item").value<QObject *>());
        QVERIFY(!named(ui.root, "preferencesSheet"));

        // Ctrl+, opens it with the sections focused, on Storage.
        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *sheet = named(ui.root, "preferencesSheet");
        auto *sections = named(ui.root, "preferencesSections");
        QVERIFY(sheet && sections);
        QTRY_VERIFY(sections->hasActiveFocus());
        QCOMPARE(sheet->property("sectionIndex").toInt(), 0);
        // RTL puts the sections column on the right, beside the settings.
        settle(ui.window);
        auto *settings = named(ui.root, "preferencesSettings");
        QCOMPARE(sections->mapToScene(QPointF()).x() > settings->mapToScene(QPointF()).x(), rtl);

        // Every setting in the schema has a row in exactly one section.
        const QVariant sectionList = sheet->property("sections");
        const int sectionCount = int((sectionList.canConvert<QJSValue>() ? sectionList.value<QJSValue>().toVariant()
                                                                         : sectionList).toList().size());
        QVERIFY(sectionCount >= 2);
        QStringList shown;
        for (int i = 0; i < sectionCount; ++i) {
            QVERIFY(sheet->setProperty("sectionIndex", i));
            settle(ui.window);
            for (const auto &setting : chitra::config::schema()) {
                auto *row = named(ui.root, "setting_" + setting.id);
                QVERIFY2(row, qPrintable(setting.id));
                if (row->isVisible())
                    shown << setting.id;
            }
        }
        shown.sort();
        QStringList schemaIds;
        for (const auto &setting : chitra::config::schema())
            schemaIds << setting.id;
        schemaIds.sort();
        QCOMPARE(shown, schemaIds);
        QVERIFY(sheet->setProperty("sectionIndex", 0));
        QVERIFY(ui.snapshot("preferences-storage"));
        QVERIFY(sheet->setProperty("sectionIndex", 3));
        settle(ui.window);
        QVERIFY(named(ui.root, "settingToggle_viewer.videos_start_muted")->isVisible());
        QVERIFY(ui.snapshot("preferences-viewer"));
        QVERIFY(sheet->setProperty("sectionIndex", 0));
        settle(ui.window);

        // Slideshow (F1.18): the interval, 5 s by default, applies at once and saves.
        QVERIFY(sheet->setProperty("sectionIndex", sectionCount - 1));
        settle(ui.window);
        auto *interval = named(ui.root, "settingNumber_slideshow.interval_s");
        QVERIFY(interval && interval->isVisible());
        QVERIFY(!named(ui.root, "settingRestartNote_slideshow.interval_s")->isVisible());
        QCOMPARE(interval->property("value").toInt(), 5);
        QCOMPARE(ui.backend->slideshowIntervalMs(), 5000);
        QVERIFY(ui.snapshot("preferences-slideshow"));
        QVERIFY(interval->setProperty("value", 8));
        QMetaObject::invokeMethod(interval, "valueModified");
        QTRY_COMPARE(ui.backend->slideshowIntervalMs(), 8000);
        QTRY_VERIFY(saved().contains("[slideshow]\ninterval_s = 8"));
        QVERIFY(sheet->setProperty("sectionIndex", 0));
        settle(ui.window);

        // Down moves to iCloud; the arrow toward the settings enters them.
        pressKey(ui.window, Qt::Key_Down);
        QTRY_COMPARE(sheet->property("sectionIndex").toInt(), 1);
        settle(ui.window);
        QVERIFY(named(ui.root, "setting_icloud.writes")->isVisible());
        QVERIFY(!named(ui.root, "setting_cache.limit_gb")->isVisible());
        QVERIFY(named(ui.root, "settingRestartNote_icloud.writes")->isVisible());
        pressKey(ui.window, rtl ? Qt::Key_Left : Qt::Key_Right);
        auto *writes = named(ui.root, "settingToggle_icloud.writes");
        QTRY_VERIFY(writes->hasActiveFocus());
        // Space turns it off and saves it; again turns it on, which is the default, so the
        // line goes. The bare shortcuts stay off while the sheet is open (S would hide the sidebar).
        QVERIFY(writes->property("on").toBool());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(saved().contains("[icloud]\nwrites = false"));
        QCOMPARE(settingValue("icloud.writes"), QVariant(false));
        QVERIFY(!writes->property("on").toBool());
        pressChar(ui.window, 'S');
        QVERIFY(named(ui.root, "sidebar")->isVisible());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(!saved().contains("writes"));
        QCOMPARE(settingValue("icloud.writes"), QVariant(true));
        QVERIFY(writes->hasActiveFocus()); // a change keeps the row and its focus

        // Storage, by mouse: prepare_previews applies at the next start and says so; the
        // cache limit applies at once.
        // A screen reader's press action selects a section, like a click.
        auto *storageTab = QAccessible::queryAccessibleInterface(named(ui.root, "preferencesSection_storage"));
        QVERIFY(storageTab && storageTab->actionInterface());
        QCOMPARE(storageTab->role(), QAccessible::PageTab);
        storageTab->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
        QTRY_COMPARE(sheet->property("sectionIndex").toInt(), 0);
        QVERIFY(sections->hasActiveFocus());
        QVERIFY(sheet->setProperty("sectionIndex", 1));
        click(ui.window, named(ui.root, "preferencesSection_storage"));
        QTRY_COMPARE(sheet->property("sectionIndex").toInt(), 0);
        QVERIFY(named(ui.root, "settingRestartNote_cache.prepare_previews")->isVisible());
        QVERIFY(!named(ui.root, "settingRestartNote_cache.limit_gb")->isVisible());
        click(ui.window, named(ui.root, "settingToggle_cache.prepare_previews"));
        QTRY_VERIFY(saved().contains("prepare_previews = false"));

        // Cache limit (moved here from Diagnostics): Auto by default; turning Auto off fixes
        // it at the limit in force (no eviction from the click itself), the spin box then
        // sets it, an edit on disk shows, and Auto comes back.
        auto *autoBox = named(ui.root, "settingAuto_cache.limit_gb");
        auto *spinBox = named(ui.root, "settingNumber_cache.limit_gb");
        QVERIFY(autoBox && spinBox);
        QCOMPARE(ui.backend->cacheLimitGb(), 0);
        QTRY_VERIFY(ui.backend->cacheLimitInForceGb() > 0);
        QVERIFY(autoBox->property("on").toBool());
        QVERIFY(!spinBox->property("enabled").toBool());
        QVERIFY(named(ui.root, "settingAutoHint_cache.limit_gb")->isVisible());
        const int inForce = qMax(1, qRound(ui.backend->cacheLimitInForceGb()));
        click(ui.window, autoBox);
        QTRY_COMPARE(ui.backend->cacheLimitGb(), inForce);
        QTRY_VERIFY(spinBox->property("enabled").toBool());
        QCOMPARE(spinBox->property("value").toInt(), inForce);
        const int target = inForce == 8 ? 10 : 8;
        QVERIFY(spinBox->setProperty("value", target));
        QMetaObject::invokeMethod(spinBox, "valueModified");
        QTRY_COMPARE(ui.backend->cacheLimitGb(), target);
        QTRY_VERIFY(saved().contains("limit_gb = " + QByteArray::number(target)));
        // By keyboard: Tab from Auto into the number, type a new one, Return commits it.
        const int typed = 17;
        autoBox->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Tab);
        QTRY_VERIFY(spinBox->hasActiveFocus());
        pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
        for (const QChar digit : QString::number(typed))
            pressChar(ui.window, char(digit.unicode()));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(ui.backend->cacheLimitGb(), typed);
        QTRY_VERIFY(saved().contains("limit_gb = " + QByteArray::number(typed)));
        QVERIFY(spinBox->hasActiveFocus());
        QVERIFY(dialog->property("opened").toBool()); // Return didn't close the sheet
        const int edited = qMax(inForce, typed) + 5; // unlike the app's own value and Auto's
        {
            QFile config(configPath);
            QVERIFY(config.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(config.write("[cache]\nlimit_gb = " + QByteArray::number(edited) + "\n") > 0);
        }
        QTRY_COMPARE(ui.backend->cacheLimitGb(), edited);
        QTRY_COMPARE(spinBox->property("value").toInt(), edited);
        QTRY_VERIFY(named(ui.root, "settingToggle_cache.prepare_previews")->property("on").toBool()); // the edit dropped it
        // limit_gb = 0 is Auto too: the sheet shows it so, and turning Auto off still works.
        {
            QFile config(configPath);
            QVERIFY(config.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(config.write("[cache]\nlimit_gb = 0\n") > 0);
        }
        QTRY_COMPARE(ui.backend->cacheLimitGb(), 0);
        QTRY_VERIFY(autoBox->property("on").toBool());
        QVERIFY(!spinBox->property("enabled").toBool());
        // The disabled box shows Auto's limit once it is worked out, not the old fixed one.
        QTRY_VERIFY(qAbs(ui.backend->cacheLimitInForceGb() - edited) > 1);
        QTRY_COMPARE(spinBox->property("value").toInt(), qMax(1, qRound(ui.backend->cacheLimitInForceGb())));
        click(ui.window, autoBox);
        QTRY_COMPARE(ui.backend->cacheLimitGb(), inForce);
        QTRY_VERIFY(!autoBox->property("on").toBool());
        click(ui.window, autoBox);
        QTRY_COMPARE(ui.backend->cacheLimitGb(), 0);

        // Ctrl+, closes it and the grid has the keys again; the app menu reopens it, Esc closes it.
        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        pressKey(ui.window, Qt::Key_End);
        QTRY_COMPARE(ui.backend->focusedIndex(), ui.backend->totalCount() - 1);
        click(ui.window, named(ui.root, "applicationMenuButton"));
        auto *menu = ui.window->findChild<QObject *>("applicationMenu");
        QTRY_VERIFY(menu && menu->property("opened").toBool());
        click(ui.window, named(ui.root, "contextMenuItem_appPreferences"));
        QTRY_VERIFY(dialog->property("opened").toBool());
        QCOMPARE(named(ui.root, "preferencesSheet"), sheet); // loaded once
        QTRY_VERIFY(sections->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        // Opened with the mouse: no focus ring may linger on the menu button afterwards.
        QVERIFY(!named(ui.root, "applicationMenuButton")->property("activeFocus").toBool());
        // Ctrl+, opens it again after any way of closing it (the sheet's own Ctrl+, must not
        // stay armed while hidden, or it makes the sequence ambiguous with the opener's).
        for (int route = 0; route < 3; ++route) {
            pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
            QTRY_VERIFY2(dialog->property("opened").toBool(), qPrintable(QString::number(route)));
            if (route == 0)
                pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
            else if (route == 1)
                pressKey(ui.window, Qt::Key_Escape);
            else
                click(ui.window, named(ui.root, "preferencesCloseButton"));
            QTRY_VERIFY2(!dialog->property("visible").toBool(), qPrintable(QString::number(route)));
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #283: a choice setting is a group of options: the one in force is marked, Left and Right
    // (mirrored in RTL) move the choice and the focus, Reset puts the default back, and the
    // environment locks it.
    void preferencesChoiceSetting_data() {
        preferencesSheet_data();
    }

    void preferencesChoiceSetting() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        const bool rtl = language == "ar";
        const QByteArray savedEnv = qgetenv("CHITRA_DRAG_FORMAT");
        qunsetenv("CHITRA_DRAG_FORMAT");
        const auto restoreEnv = qScopeGuard([&] {
            if (!savedEnv.isNull())
                qputenv("CHITRA_DRAG_FORMAT", savedEnv);
        });
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init(QString::fromLatin1(QTest::currentDataTag()), language, light, seedMultiYearCatalog));
        const QString configPath = ui.dir.filePath("config/chitra/config.toml");
        const auto saved = [&] { QFile f(configPath); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); };
        const auto format = [&] {
            for (const QVariant &entry : ui.backend->settings())
                if (entry.toMap().value("id") == "drag.format")
                    return entry.toMap().value("value").toString();
            return QString();
        };

        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        QTRY_VERIFY(dialog && dialog->property("opened").toBool());
        auto *sheet = named(ui.root, "preferencesSheet");
        QVERIFY(sheet);
        QVERIFY(sheet->setProperty("sectionIndex", 2)); // Sharing
        settle(ui.window);
        auto *autoOption = named(ui.root, "settingChoice_drag.format_auto");
        auto *jpegOption = named(ui.root, "settingChoice_drag.format_jpeg");
        auto *originalOption = named(ui.root, "settingChoice_drag.format_original");
        auto *reset = named(ui.root, "settingReset_drag.format");
        QVERIFY(autoOption && jpegOption && originalOption && reset);
        QVERIFY(autoOption->isVisible() && jpegOption->isVisible() && originalOption->isVisible());
        QVERIFY(autoOption->property("chosen").toBool());
        QVERIFY(!reset->isVisible());
        QVERIFY(!named(ui.root, "settingRestartNote_drag.format")->isVisible()); // applies at once
        // Reading order: Automatic first, mirrored in RTL.
        QCOMPARE(autoOption->mapToScene(QPointF()).x() < jpegOption->mapToScene(QPointF()).x(), !rtl);
        QCOMPARE(jpegOption->mapToScene(QPointF()).x() < originalOption->mapToScene(QPointF()).x(), !rtl);
        auto *iface = QAccessible::queryAccessibleInterface(jpegOption);
        QVERIFY(iface);
        QCOMPARE(iface->role(), QAccessible::RadioButton);
        QCOMPARE(iface->text(QAccessible::Name), QString("JPEG"));
        QVERIFY(ui.snapshot("preferences-choice"));

        // Keyboard: the arrow toward the end of the row chooses the next option and takes the focus.
        autoOption->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, rtl ? Qt::Key_Left : Qt::Key_Right);
        QTRY_COMPARE(format(), QString("jpeg"));
        QTRY_VERIFY(jpegOption->hasActiveFocus());
        QTRY_COMPARE(saved(), QByteArray("[drag]\nformat = \"jpeg\"\n"));
        QVERIFY(jpegOption->property("chosen").toBool() && !autoOption->property("chosen").toBool());
        QTRY_VERIFY(reset->isVisible());
        pressKey(ui.window, rtl ? Qt::Key_Left : Qt::Key_Right);
        QTRY_COMPARE(format(), QString("original"));
        pressKey(ui.window, rtl ? Qt::Key_Left : Qt::Key_Right); // the end: stays
        QCOMPARE(format(), QString("original"));
        QVERIFY(originalOption->hasActiveFocus());

        // Mouse on an option, then Reset puts the default back, removes the line and keeps the focus on the group.
        click(ui.window, jpegOption);
        QTRY_COMPARE(format(), QString("jpeg"));
        click(ui.window, reset);
        QTRY_COMPARE(format(), QString("auto"));
        QTRY_VERIFY(!saved().contains("format"));
        QTRY_VERIFY(autoOption->hasActiveFocus());
        QVERIFY(!reset->isVisible());

        // An edit in config.toml shows too (it is live).
        {
            QFile config(configPath);
            QVERIFY(config.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(config.write("[drag]\nformat = \"original\"\n") > 0);
        }
        QTRY_VERIFY(originalOption->property("chosen").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void preferencesChoiceLockedByEnvironment() {
        const QByteArray savedEnv = qgetenv("CHITRA_DRAG_FORMAT");
        qputenv("CHITRA_DRAG_FORMAT", "jpeg");
        const auto restoreEnv = qScopeGuard([&] {
            if (savedEnv.isNull())
                qunsetenv("CHITRA_DRAG_FORMAT");
            else
                qputenv("CHITRA_DRAG_FORMAT", savedEnv);
        });
        UiHarness ui;
        QVERIFY(ui.init("preferences-choice-locked", "en", false, seedMultiYearCatalog));
        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        QTRY_VERIFY(dialog && dialog->property("opened").toBool());
        auto *sheet = named(ui.root, "preferencesSheet");
        QVERIFY(sheet && sheet->setProperty("sectionIndex", 2));
        settle(ui.window);
        auto *jpegOption = named(ui.root, "settingChoice_drag.format_jpeg");
        auto *originalOption = named(ui.root, "settingChoice_drag.format_original");
        QVERIFY(jpegOption && originalOption);
        QVERIFY(jpegOption->property("chosen").toBool()); // the environment's value
        QVERIFY(!originalOption->isEnabled());
        QVERIFY(named(ui.root, "settingLockedNote_drag.format")->isVisible());
        QVERIFY(!named(ui.root, "settingReset_drag.format")->isVisible());
        click(ui.window, originalOption);
        QVERIFY(jpegOption->property("chosen").toBool()); // a click changes nothing
    }

    // #282: the grid view setting in Preferences: a choice that applies at the next start (the
    // open view stays), resets to Days, and is locked by CHITRA_GRID_VIEW.
    void preferencesGridDefaultView_data() {
        QTest::addColumn<bool>("light");
        QTest::addColumn<bool>("locked");
        QTest::newRow("dark") << false << false;
        QTest::newRow("light") << true << false;
        QTest::newRow("locked") << false << true;
    }
    void preferencesGridDefaultView() {
        QFETCH(bool, light);
        QFETCH(bool, locked);
        const QByteArray savedEnv = qgetenv("CHITRA_GRID_VIEW");
        qunsetenv("CHITRA_GRID_VIEW");
        if (locked)
            qputenv("CHITRA_GRID_VIEW", "months");
        const auto restoreEnv = qScopeGuard([&] {
            if (savedEnv.isNull())
                qunsetenv("CHITRA_GRID_VIEW");
            else
                qputenv("CHITRA_GRID_VIEW", savedEnv);
        });
        UiHarness ui;
        QVERIFY(ui.init(QString::fromLatin1(QTest::currentDataTag()) + "-grid-view", "en", light, seedMultiYearCatalog));
        const QString configPath = ui.dir.filePath("config/chitra/config.toml");
        const auto saved = [&] { QFile f(configPath); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); };
        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        QTRY_VERIFY(dialog && dialog->property("opened").toBool());
        auto *sheet = named(ui.root, "preferencesSheet");
        QVERIFY(sheet && sheet->setProperty("sectionIndex", 4)); // View
        settle(ui.window);
        auto *years = named(ui.root, "settingChoice_grid.default_view_years");
        auto *days = named(ui.root, "settingChoice_grid.default_view_days");
        auto *reset = named(ui.root, "settingReset_grid.default_view");
        QVERIFY(years && days && reset);
        QCOMPARE(ui.backend->gridGranularity(), locked ? QString("months") : QString("days"));
        QVERIFY(ui.snapshot("preferences-view"));
        if (locked) {
            QVERIFY(named(ui.root, "settingLockedNote_grid.default_view")->isVisible());
            click(ui.window, years);
            QVERIFY(!years->property("chosen").toBool());
            QVERIFY(saved().isEmpty());
            return;
        }
        QVERIFY(days->property("chosen").toBool());
        QVERIFY(named(ui.root, "settingRestartNote_grid.default_view")->isVisible());
        const QPointF place = years->mapToScene({});
        click(ui.window, years);
        QTRY_COMPARE(saved(), QByteArray("[grid]\ndefault_view = \"years\"\n"));
        settle(ui.window);
        QVERIFY(reset->isVisible() && named(ui.root, "preferencesResetSection")->isVisible());
        QCOMPARE(years->mapToScene({}), place); // the next click finds it where it was
        QVERIFY(years->property("chosen").toBool());
        QCOMPARE(ui.backend->gridGranularity(), QString("days")); // applies at the next start
        click(ui.window, reset);
        QTRY_VERIFY(!saved().contains("default_view"));
        QTRY_VERIFY(days->property("chosen").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #279: a reset for each setting away from its default and for its section, by keyboard
    // and mouse, removing the lines and keeping the rest of config.toml; none for a setting
    // the environment sets. "Open config file" creates a missing file from defaultsText()
    // and hands it to the opener (a stub here), and says so when that fails.
    void preferencesResetAndOpenConfig_data() {
        preferencesSheet_data();
    }

    void preferencesResetAndOpenConfig() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        const bool rtl = language == "ar";
        const QByteArray savedEnv = qgetenv("CHITRA_ICLOUD_WRITES");
        qputenv("CHITRA_ICLOUD_WRITES", "1");
        const auto restoreEnv = qScopeGuard([&] {
            if (savedEnv.isNull())
                qunsetenv("CHITRA_ICLOUD_WRITES");
            else
                qputenv("CHITRA_ICLOUD_WRITES", savedEnv);
        });
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init(QString::fromLatin1(QTest::currentDataTag()), language, light, seedMultiYearCatalog));
        const QString configPath = ui.dir.filePath("config/chitra/config.toml");
        const auto saved = [&] { QFile f(configPath); return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray(); };
        {
            QFile config(configPath);
            QVERIFY(config.open(QIODevice::WriteOnly | QIODevice::Truncate));
            QVERIFY(config.write("# mine\n[cache]\nlimit_gb = 12\nprepare_previews = false # off\n\n"
                                 "# writes\n[icloud]\nwrites = false\n") > 0);
        }
        QTRY_COMPARE(ui.backend->cacheLimitGb(), 12);

        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        auto *dialog = ui.window->findChild<QObject *>("preferencesDialog");
        QTRY_VERIFY(dialog && dialog->property("opened").toBool());
        auto *sheet = named(ui.root, "preferencesSheet");
        auto *sections = named(ui.root, "preferencesSections");
        QTRY_VERIFY(sections->hasActiveFocus());
        settle(ui.window);
        auto *resetLimit = named(ui.root, "settingReset_cache.limit_gb");
        auto *resetPreviews = named(ui.root, "settingReset_cache.prepare_previews");
        auto *resetSection = named(ui.root, "preferencesResetSection");
        auto *previews = named(ui.root, "settingToggle_cache.prepare_previews");
        auto *autoBox = named(ui.root, "settingAuto_cache.limit_gb");
        QVERIFY(resetLimit && resetPreviews && resetSection && previews && autoBox);
        QTRY_VERIFY(resetLimit->isVisible());
        QVERIFY(resetPreviews->isVisible());
        QVERIFY(resetSection->isVisible());
        // Between the title and the control, mirrored in RTL.
        QCOMPARE(resetPreviews->mapToScene(QPointF()).x() < previews->mapToScene(QPointF()).x(), !rtl);
        auto *resetIface = QAccessible::queryAccessibleInterface(resetPreviews);
        QVERIFY(resetIface);
        QCOMPARE(resetIface->role(), QAccessible::Button);
        QCOMPARE(resetIface->text(QAccessible::Name),
                 QCoreApplication::translate("PreferencesSheet", "Reset %1 to its default")
                     .arg(QCoreApplication::translate("PreferencesSheet", "Prepare previews in the background")));
        QVERIFY(ui.snapshot("preferences-reset"));

        // Keyboard: back from the switch to its reset; Space resets it, the line goes, the
        // rest stays, the switch has the focus, and the restart label still says when.
        previews->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QTRY_VERIFY(resetPreviews->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_COMPARE(saved(), QByteArray("# mine\n[cache]\nlimit_gb = 12\n\n# writes\n[icloud]\nwrites = false\n"));
        QTRY_VERIFY(previews->property("on").toBool());
        QVERIFY(!resetPreviews->isVisible());
        QVERIFY(previews->hasActiveFocus());
        QVERIFY(named(ui.root, "settingRestartNote_cache.prepare_previews")->isVisible());

        // Mouse: the cache limit is back to Auto at once.
        click(ui.window, resetLimit);
        QTRY_COMPARE(ui.backend->cacheLimitGb(), 0);
        QTRY_VERIFY(autoBox->property("on").toBool());
        QTRY_COMPARE(saved(), QByteArray("# mine\n[cache]\n\n# writes\n[icloud]\nwrites = false\n"));
        QVERIFY(!resetLimit->isVisible());
        QVERIFY(!resetSection->isVisible()); // nothing left to reset here

        // The section's reset, by keyboard: first after the sections, Return resets them all
        // and the focus goes to the first setting.
        click(ui.window, previews);
        click(ui.window, autoBox);
        QTRY_VERIFY(saved().contains("prepare_previews = false"));
        QTRY_VERIFY(saved().contains("limit_gb = "));
        QTRY_VERIFY(resetSection->isVisible());
        sections->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Tab);
        QTRY_VERIFY(resetSection->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(saved(), QByteArray("# mine\n[cache]\n\n# writes\n[icloud]\nwrites = false\n"));
        QTRY_COMPARE(ui.backend->cacheLimitGb(), 0);
        QVERIFY(!resetSection->isVisible());
        QTRY_VERIFY(autoBox->hasActiveFocus());
        QVERIFY(dialog->property("opened").toBool()); // Return didn't close the sheet

        // iCloud: the environment sets writes, so neither it nor the section offers a reset.
        click(ui.window, named(ui.root, "preferencesSection_icloud"));
        QTRY_COMPARE(sheet->property("sectionIndex").toInt(), 1);
        settle(ui.window);
        QVERIFY(named(ui.root, "settingLockedNote_icloud.writes")->isVisible());
        QVERIFY(!named(ui.root, "settingReset_icloud.writes")->isVisible());
        QVERIFY(!resetSection->isVisible());

        // Open config file, with none there: created from defaultsText(), then opened.
        QVERIFY(QFile::remove(configPath));
        auto *openButton = named(ui.root, "preferencesOpenConfig");
        auto *footer = named(ui.root, "preferencesFooterNote");
        QVERIFY(openButton && footer);
        const QString footerText = footer->property("text").toString();
        click(ui.window, openButton);
        QTRY_COMPARE(ui.openedUrls.size(), 1);
        QCOMPARE(ui.openedUrls.first(), QUrl::fromLocalFile(configPath));
        QCOMPARE(QString::fromUtf8(saved()), chitra::config::defaultsText());
        // By keyboard, with no app to take it: the footer says so until the sheet closes.
        ui.openerWorks = false;
        openButton->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        const QString expectedOpenErr = QCoreApplication::translate(
            "chitra::Backend", "Couldn't open %1. Is there an app for text files?").arg(configPath);
        QTRY_COMPARE(footer->property("text").toString(), expectedOpenErr);
        QCOMPARE(ui.openedUrls.size(), 2);
        QCOMPARE(QString::fromUtf8(saved()), chitra::config::defaultsText());
        QVERIFY(ui.snapshot("preferences-open-failed"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QCOMPARE(footer->property("text").toString(), footerText);
        // A failure that comes back after the sheet closed isn't shown when it reopens.
        ui.whileOpening = [&] {
            QMetaObject::invokeMethod(dialog, "close");
            QVERIFY(QTest::qWaitFor([&] { return !dialog->property("visible").toBool(); }));
        };
        click(ui.window, openButton);
        QTRY_COMPARE(ui.openedUrls.size(), 3);
        ui.whileOpening = nullptr;
        QTRY_VERIFY(!dialog->property("visible").toBool());
        pressKey(ui.window, Qt::Key_Comma, Qt::ControlModifier);
        QTRY_VERIFY(dialog->property("opened").toBool());
        QCOMPARE(footer->property("text").toString(), footerText);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Dialogs stay inside the window whatever they hold. Diagnostics grew by a line for each
    // log entry, and the sign-in dialogs were as wide as their longest sentence.
    void dialogsFitTheWindow_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::addColumn<QSize>("size");
        QTest::newRow("en-minimum") << "en" << false << QSize(720, 480);
        QTest::newRow("en-large") << "en" << true << QSize(1280, 800);
        QTest::newRow("ru-minimum") << "ru" << false << QSize(720, 480);
        QTest::newRow("ar-minimum") << "ar" << true << QSize(720, 480);
    }

    void dialogsFitTheWindow() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(QSize, size);

        QTemporaryDir script;
        const QString sidecar = QDir(script.path()).filePath("chatty-sync.py");
        // A full log (200 entries), each too long for one line, and one unbroken word.
        QVERIFY(writeFile(sidecar, R"PY(#!/usr/bin/env python3
import json, sys
for n in range(220):
    print(f'entry {n} ' + 'Batch resolve failed for PrimarySync: connection timed out ' * 3, file=sys.stderr)
print('w' * 400, file=sys.stderr)
print('newest entry', file=sys.stderr, flush=True)
for line in sys.stdin:
    cmd = json.loads(line).get('cmd')
    if cmd == 'hello':
        print(json.dumps({'event': 'hello', 'protocol': 3, 'ok': True}), flush=True)
    elif cmd == 'auth_resume':
        print(json.dumps({'event': 'auth_state', 'state': 'authenticated'}), flush=True)
    elif cmd == 'sync_start':
        print('tall entry ' + 'x' * 1500, file=sys.stderr, flush=True)
        print(json.dumps({'event': 'sync_progress', 'phase': 'idle', 'synced': 1, 'total': 1}), flush=True)
    elif cmd == 'shutdown':
        break
)PY"));
        QVERIFY(QFile::setPermissions(sidecar, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        UiHarness ui;
        QVERIFY(ui.init("dialogs-fit-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        seedMultiYearCatalog, sidecar, true));
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        ui.window->resize(size);
        QTRY_COMPARE(ui.root->size().toSize(), size);
        QTRY_VERIFY(ui.backend->debugLogs().join('\n').contains("newest entry"));
        QCOMPARE(ui.backend->debugLogs().size(), 200);
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));

        const QRectF window(QPointF(0, 0), QSizeF(size));
        const auto sceneRect = [](QQuickItem *item) {
            return item->mapRectToScene(QRectF(0, 0, item->width(), item->height()));
        };
        const auto dialogRect = [&](QObject *dialog) {
            return sceneRect(qvariant_cast<QQuickItem *>(dialog->property("background")));
        };

        for (const char *name : {"signInDialog", "twoFactorDialog"}) {
            auto *dialog = ui.window->findChild<QObject *>(name);
            QVERIFY(dialog && QMetaObject::invokeMethod(dialog, "open"));
            QTRY_VERIFY(dialog->property("opened").toBool());
            const QRectF rect = dialogRect(dialog);
            QVERIFY2(window.contains(rect) && rect.width() <= 440,
                     qPrintable(QStringLiteral("%1 is %2x%3").arg(name).arg(rect.width()).arg(rect.height())));
            QVERIFY(QMetaObject::invokeMethod(dialog, "close"));
            QTRY_VERIFY(!dialog->property("visible").toBool());
        }

        ui.root->forceActiveFocus();
        pressChar(ui.window, 'D');
        auto *diagnostics = ui.window->findChild<QObject *>("debugDialog");
        QTRY_VERIFY(diagnostics && diagnostics->property("opened").toBool());
        // Let the cache numbers arrive, then the size must hold.
        QTRY_VERIFY(ui.backend->thumbnailFiles() > 0);
        QTRY_VERIFY(window.adjusted(20, 20, -20, -20).contains(dialogRect(diagnostics)));
        const QRectF rect = dialogRect(diagnostics);
        QVERIFY2(rect.width() <= 560 && rect.height() <= 440,
                 qPrintable(QStringLiteral("Diagnostics is %1x%2").arg(rect.width()).arg(rect.height())));

        // Every button is inside, whole, and clear of the others and of the log.
        auto *log = named(ui.root, "debugLog");
        QVERIFY(log && log->height() >= 60 && rect.contains(sceneRect(log)));
        // It has the focus on opening, so a screen reader needs a name for it.
        QVERIFY(log->hasActiveFocus());
        QAccessibleInterface *accessibleLog = QAccessible::queryAccessibleInterface(log);
        QVERIFY(accessibleLog && accessibleLog->role() == QAccessible::Pane);
        QCOMPARE(accessibleLog->text(QAccessible::Name), QCoreApplication::translate("Main", "Diagnostics"));
        QList<QRectF> taken{sceneRect(log)};
        for (const char *name : {"clearCacheButton", "copyDiagnosticsButton", "debugCloseButton"}) {
            auto *button = named(ui.root, name);
            QVERIFY2(button && button->isVisible(), name);
            const QRectF area = sceneRect(button);
            QVERIFY2(rect.contains(area) && button->width() >= button->implicitWidth() - 0.5, name);
            for (const QRectF &other : std::as_const(taken))
                QVERIFY2(!other.intersects(area), name);
            taken << area;
        }

        // It opens at the newest entry, wraps the unbroken word, and scrolls to the oldest.
        const auto logAtEnd = [&] {
            return qAbs(log->property("contentY").toReal() + log->height() - log->property("contentHeight").toReal()) < 1;
        };
        QVERIFY(log->property("contentHeight").toReal() > 10 * log->height());
        QCOMPARE(log->property("contentWidth").toReal(), log->width());
        QTRY_VERIFY(logAtEnd());
        QVERIFY(ui.snapshot("diagnostics"));
        const qreal end = log->property("contentY").toReal();
        wheel(ui.window, log, 120);
        QTRY_VERIFY(log->property("contentY").toReal() < end - 20);
        pressKey(ui.window, Qt::Key_Home);
        QTRY_COMPARE(log->property("contentY").toReal(), 0.0);
        pressKey(ui.window, Qt::Key_PageDown);
        QVERIFY(log->property("contentY").toReal() > 0);
        pressKey(ui.window, Qt::Key_End);
        QTRY_VERIFY(logAtEnd());

        // The text stays clear of the scroll bar, on either side.
        auto *text = named(ui.root, "debugLogText");
        QObject *barObject = nullptr;
        for (QQuickItem *child : log->childItems())
            if (child->inherits("QQuickScrollBar"))
                barObject = child;
        auto *bar = qobject_cast<QQuickItem *>(barObject);
        QVERIFY(text && bar && bar->property("size").toReal() < 1);
        const QRectF textArea = sceneRect(text), barArea = sceneRect(bar);
        QVERIFY2(textArea.right() <= barArea.left() + 0.5 || textArea.left() >= barArea.right() - 0.5,
                 qPrintable(QStringLiteral("text %1-%2, bar %3-%4").arg(textArea.left()).arg(textArea.right())
                                .arg(barArea.left()).arg(barArea.right())));

        // Entries that replace old ones, taller or shorter, keep the newest in view...
        const qreal shortLog = log->property("contentHeight").toReal();
        ui.backend->refreshNow();
        QTRY_VERIFY(ui.backend->debugLogs().last().contains("tall entry"));
        QTRY_VERIFY(log->property("contentHeight").toReal() > shortLog);
        QTRY_VERIFY(logAtEnd());
        const auto appendShort = [&] {
            const QStringList old = ui.backend->debugLogs();
            click(ui.window, named(ui.root, "clearCacheButton"));
            return QTest::qWaitFor([&] { return ui.backend->debugLogs() != old; }, 5000);
        };
        const qreal tallLog = log->property("contentHeight").toReal();
        QVERIFY(appendShort());
        QTRY_VERIFY(log->property("contentHeight").toReal() < tallLog);
        QTRY_VERIFY(logAtEnd());
        // ...unless scrolled away from it. A click in the text leaves the keys scrolling.
        click(ui.window, log);
        QVERIFY(text->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Home);
        QCOMPARE(log->property("contentY").toReal(), 0.0);
        pressKey(ui.window, Qt::Key_Down);
        const qreal reading = log->property("contentY").toReal();
        QVERIFY(reading > 0);
        QVERIFY(appendShort());
        settle(ui.window);
        QCOMPARE(log->property("contentY").toReal(), reading);
        pressKey(ui.window, Qt::Key_End);
        QVERIFY(logAtEnd());

        // Tab reaches the buttons and Return presses them.
        auto *close = named(ui.root, "debugCloseButton");
        for (int i = 0; i < 8 && !close->hasActiveFocus(); ++i)
            pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(close->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!diagnostics->property("visible").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void dialogContentLoadsOnFirstOpen_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << "en" << false;
        QTest::newRow("light-ar") << "ar" << true;
    }

    // The occasional dialogs cost nothing until used. The first open must still be a whole
    // dialog from its first frame, with the focus and the keys it has on every later one.
    void dialogContentLoadsOnFirstOpen() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        QVERIFY(ui.init("dialogs-first-open-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        seedMultiYearCatalog));
        const QList<std::array<QString, 3>> dialogs = {
            // dialog, its loader, the item focused on opening
            {"signInDialog", "signInSheetLoader", "appleIdField"},
            {"twoFactorDialog", "twoFactorSheetLoader", "twoFactorCodeField"},
            {"accountDialog", "accountSheetLoader", "keepLibraryButton"},
            {"uploadConfirmDialog", "uploadConfirmSheetLoader", "uploadConfirmAddButton"},
            {"deleteDialog", "deleteSheetLoader", "deleteCancelButton"},
            {"debugDialog", "debugSheetLoader", "debugLog"},
        };
        const auto loaderOf = [&](const std::array<QString, 3> &d) {
            auto *dialog = ui.window->findChild<QObject *>(d[0]);
            return dialog ? dialog->property("contentItem").value<QQuickItem *>() : nullptr;
        };
        for (const auto &d : dialogs) {
            auto *loader = loaderOf(d);
            QVERIFY2(loader && loader->objectName() == d[1], qPrintable(d[0]));
            QVERIFY2(!loader->property("item").value<QObject *>(), qPrintable(d[0] + " loaded at startup"));
        }

        for (const auto &d : dialogs) {
            auto *dialog = ui.window->findChild<QObject *>(d[0]);
            QList<QSizeF> frames[2];
            for (auto &sizes : frames) {
                ui.root->forceActiveFocus();
                const auto watch = connect(ui.window, &QQuickWindow::afterRendering, this, [&] {
                    if (dialog->property("visible").toBool())
                        sizes << QSizeF(dialog->property("width").toReal(), dialog->property("height").toReal());
                });
                QVERIFY(QMetaObject::invokeMethod(dialog, "open"));
                // Before any event is handled: the content is already there.
                QVERIFY2(loaderOf(d)->property("item").value<QObject *>(), qPrintable(d[0]));
                QTRY_VERIFY(dialog->property("opened").toBool());
                QTRY_VERIFY2(ui.window->activeFocusItem() && ui.window->activeFocusItem()->objectName() == d[2],
                             qPrintable(d[0]));
                QTRY_VERIFY(!sizes.isEmpty());
                settle(ui.window);
                QCOMPARE(sizes.first(), QSizeF(dialog->property("width").toReal(), dialog->property("height").toReal()));
                ui.snapshot(d[0]);
                pressKey(ui.window, Qt::Key_Escape);
                QTRY_VERIFY2(!dialog->property("visible").toBool(), qPrintable(d[0]));
                disconnect(watch);
            }
            // The Diagnostics text grows as cache numbers and log lines arrive.
            if (d[0] != "debugDialog")
                QCOMPARE(frames[0].first(), frames[1].first());
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void diagnosticsAndKeyboardCombinations() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("workflow-diag-keys", "en", false, seedMultiYearCatalog));

        // Seed a real dummy file in Tier-2 originals cache so Clear Cache has observable disk effect.
        const QString cachedOrig = ui.backend->cacheManager()->storeBytes(
            "icloud|2019-03-0", chitra::CacheTier::Original, ".png", QByteArray(4096, 'X'));
        QVERIFY(!cachedOrig.isEmpty() && QFileInfo::exists(cachedOrig));

        // Open Diagnostics via D key.
        pressChar(ui.window, 'D');
        auto *diagnostics = ui.window->findChild<QObject *>("debugDialog");
        QVERIFY(diagnostics);
        QTRY_VERIFY(diagnostics->property("opened").toBool());
        QVERIFY(ui.snapshot("diagnostics"));

        // Verify dialogTyping suppresses bare shortcuts (pressing S must NOT close the sidebar!).
        auto *sidebar = named(ui.root, "sidebar");
        QVERIFY(sidebar && sidebar->isVisible());
        pressChar(ui.window, 'S');
        QTest::qWait(50);
        QVERIFY(sidebar->isVisible());

        // Click Clear Cache -> verify original file evicted from disk and toast appears.
        click(ui.window, named(ui.root, "clearCacheButton"));
        QTRY_VERIFY(!QFileInfo::exists(cachedOrig));
        QTRY_VERIFY(ui.backend->noticeMessage().contains("Cleared", Qt::CaseInsensitive));

        // Esc closes Diagnostics.
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!diagnostics->property("visible").toBool());

        // ? opens keyboard shortcuts overlay; Esc closes it.
        pressChar(ui.window, '?');
        auto *help = ui.window->findChild<QObject *>("help");
        QVERIFY(help);
        QTRY_VERIFY(help->property("opened").toBool());
        QVERIFY(ui.snapshot("shortcuts"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());

        // Keyboard navigation combinations: Right/L, Down/J, Up/K, PgDown, PgUp, End, Home, X, Space.
        QCOMPARE(ui.backend->focusedIndex(), 0);
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->focusedIndex(), 1);
        pressChar(ui.window, 'L');
        QTRY_COMPARE(ui.backend->focusedIndex(), 2);
        pressChar(ui.window, 'H');
        QTRY_COMPARE(ui.backend->focusedIndex(), 1);
        pressKey(ui.window, Qt::Key_Down);
        QTRY_VERIFY(ui.backend->focusedIndex() > 1);
        const int afterDown = ui.backend->focusedIndex();
        pressKey(ui.window, Qt::Key_Up);
        QTRY_VERIFY(ui.backend->focusedIndex() < afterDown);
        pressKey(ui.window, Qt::Key_PageDown);
        QTRY_VERIFY(ui.backend->focusedIndex() > 10);
        pressKey(ui.window, Qt::Key_End);
        QTRY_COMPARE(ui.backend->focusedIndex(), ui.backend->totalCount() - 1);
        pressKey(ui.window, Qt::Key_Home);
        QTRY_COMPARE(ui.backend->focusedIndex(), 0);

        pressChar(ui.window, 'X');
        QTRY_COMPARE(ui.backend->selectedCount(), 1);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE(ui.backend->selectedCount(), 0);

        // Clear Cache emptied the display tier and there is no sidecar, so the photo
        // about to open is downloaded again first; offline, it would fail to load.
        const QString focusedKey = ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex());
        QImage display(96, 72, QImage::Format_RGB32);
        display.fill(QColor("#208050"));
        QByteArray displayPng;
        QBuffer displayBuffer(&displayPng);
        QVERIFY(displayBuffer.open(QIODevice::WriteOnly) && display.save(&displayBuffer, "PNG"));
        QVERIFY(!ui.backend->cacheManager()->storeBytes(focusedKey, chitra::CacheTier::Display, "png", displayPng).isEmpty());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QTRY_COMPARE(named(ui.root, "viewerImage")->property("status").toInt(), 1); // Image.Ready
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(!ui.backend->viewerOpen());

        // Sidebar collapse S toggles visibility and widens gridArea.
        auto *gridArea = named(ui.root, "gridArea");
        const qreal widthOpen = gridArea->width();
        pressChar(ui.window, 'S');
        QTRY_VERIFY(!sidebar->isVisible());
        QTRY_VERIFY(gridArea->width() > widthOpen + 150);
        pressChar(ui.window, 'S');
        QTRY_VERIFY(sidebar->isVisible());

        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void hiddenSidebarLeavesButtonOnEveryPage_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << QString("en") << false;
        QTest::newRow("light-ar-rtl") << QString("ar") << true;
    }

    // Hiding the sidebar must leave a visible way back, clear of each page's own header.
    void hiddenSidebarLeavesButtonOnEveryPage() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        QVERIFY(ui.init("show-sidebar-" + QString::fromLatin1(QTest::currentDataTag()), language, light, seedMultiYearCatalog));
        ui.window->resize(ui.window->minimumWidth(), 620);
        QTRY_COMPARE(ui.root->width(), qreal(ui.window->minimumWidth()));
        auto *sidebar = named(ui.root, "sidebar");
        auto *button = named(ui.root, "showSidebarButton");
        QVERIFY(sidebar && button);

        const auto check = [&](const char *neighbour) {
            QVERIFY(sidebar->isVisible());
            QVERIFY(!button->isVisible());
            pressChar(ui.window, 'S');
            QTRY_VERIFY(!sidebar->isVisible());
            settle(ui.window);
            QVERIFY(inViewport(button, ui.root));
            auto *item = named(ui.root, neighbour);
            QVERIFY2(item && item->isVisible(), neighbour);
            const QRectF buttonRect = button->mapRectToScene(button->boundingRect());
            const QRectF itemRect = item->mapRectToScene(item->boundingRect());
            const bool rtl = language == "ar";
            QCOMPARE(qRound(rtl ? ui.root->width() - buttonRect.right() : buttonRect.left()), 12);
            QVERIFY2(rtl ? itemRect.right() < buttonRect.left() : itemRect.left() > buttonRect.right(), neighbour);
            QVERIFY(ui.snapshot(neighbour));
            click(ui.window, button);
            QTRY_VERIFY(sidebar->isVisible());
            QVERIFY(!button->isVisible());
        };
        check("viewHeading");
        if (QTest::currentTestFailed())
            return;
        ui.backend->openViewer(0);
        QTRY_VERIFY(ui.backend->viewerOpen());
        check("viewerBackButton");
        if (QTest::currentTestFailed())
            return;
        ui.backend->closeViewer();
        ui.backend->openMap();
        QTRY_VERIFY(named(ui.root, "mapHeading"));
        check("mapHeading");
        if (QTest::currentTestFailed())
            return;
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 5. View-switch & reflow combinations: Favorites -> scrubber jump -> viewer step -> All Photos -> sidebar collapse -> scrubber jump.
    void favoritesAndReflowScrubberCombinations() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("workflow-combos", "en", false, seedMultiYearCatalog));

        // Switch to Favorites (108 items: 1 per month) and jump to March 2019 via scrubber.
        click(ui.window, named(ui.root, "navFavorites"));
        QTRY_COMPARE(ui.backend->totalCount(), 108);
        auto *favMarch = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY2(favMarch != nullptr, "Scrubber missing March 2019 in Favorites view");
        click(ui.window, favMarch);
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "Favorites March 2019 red");

        // Open viewer from Favorites, step forward to February 2019 favorite, close viewer.
        doubleClick(ui.window, ui.visibleTile("icloud|2019-03-0"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("2019-03-0.png"));
        {
            QSignalSpy viewerRendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->update();
            QVERIFY(viewerRendered.wait(2000));
        }
        click(ui.window, named(ui.root, "viewerNextButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("2019-02-0.png"));
        QTest::qWait(50);
        click(ui.window, named(ui.root, "viewerBackButton"));
        QTRY_VERIFY(!ui.backend->viewerOpen());

        // Return to All Photos, collapse sidebar (changes column count), jump to March 2019 again.
        click(ui.window, named(ui.root, "navAll"));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        pressChar(ui.window, 'S');
        QTRY_VERIFY(!named(ui.root, "sidebar")->isVisible());
        {
            QSignalSpy reflowed(ui.window, &QQuickWindow::frameSwapped);
            ui.window->update();
            QVERIFY(reflowed.wait(2000));
        }
        auto *allMarch = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(allMarch);
        click(ui.window, allMarch);
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "All Photos March 2019 after sidebar collapse");
        pressChar(ui.window, 'S');
        QTRY_VERIFY(named(ui.root, "sidebar")->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 6. End-to-end iCloud UI states via mock JSONL sidecar:
    //    needs_login -> Sign In dialog -> needs_2fa auto-open -> 2FA submit -> authenticated + sync progress
    //    -> adp_blocked Retry -> Sign Out in Diagnostics, plus media glyphs and LIVE badges.
    // Adding to iCloud from the window (F3.7, Q29): a drop shows the hint, then the file as a
    // placeholder drawn from the file itself, with its badge and an Undo toast; Ctrl+Z, the
    // toast's Undo, a paste of image data and Ctrl+Shift+I all work from the keyboard. The
    // sidecar keeps the queue with chitra-sync's own SyncDatabase.
    void uploadDropPasteImportAndUndoInTheWindow() {
        UiHarness ui;
        const QString script = ui.dir.filePath("upload.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        QVERIFY(ui.init("upload", "en", false, {}, script, true));
        QTRY_VERIFY(ui.backend->canUpload());
        QVERIFY(named(ui.root, "importButton")->isVisible());
        QImage red(64, 48, QImage::Format_RGB32);
        red.fill(QColor(220, 30, 30));
        const QString photo = ui.dir.filePath("red.png");
        QVERIFY(red.save(photo));

        QMimeData mime;
        mime.setUrls({QUrl::fromLocalFile(photo)});
        const QPointF middle(ui.window->width() / 2.0, ui.window->height() / 2.0);
        QDragEnterEvent enter(middle, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(ui.window, &enter);
        QDragMoveEvent move(middle, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(ui.window, &move);
        QTRY_VERIFY(named(ui.root, "uploadDropHint")->isVisible());
        QVERIFY(ui.snapshot("drop-hint"));
        QDropEvent drop(middle, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(ui.window, &drop);
        QTRY_VERIFY(!named(ui.root, "uploadDropHint")->isVisible());

        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QCOMPARE(ui.backend->rowModel()->assetAt(0).value("sourceId").toString(), QString("upload"));
        auto *toast = named(ui.root, "uploadUndoToast");
        QTRY_VERIFY(toast->isVisible());
        QTRY_VERIFY(named(ui.root, "tileUploadBadge") && named(ui.root, "tileUploadBadge")->isVisible());
        // The tile shows the dropped file's pixels.
        QQuickItem *thumb = nullptr;
        QTRY_VERIFY((thumb = findItem(ui.root, [](QQuickItem *i) {
            return i->objectName() == "tileThumbnail" && i->isVisible() && i->property("status").toInt() == 1;
        })));
        settle(ui.window);
        const QPoint centre = thumb->mapToScene(QPointF(thumb->width() / 2, thumb->height() / 2)).toPoint();
        const QImage frame = grabScene(ui.window);
        const QColor seen = frame.pixelColor(qRound(centre.x() * frame.devicePixelRatio()), qRound(centre.y() * frame.devicePixelRatio()));
        QVERIFY2(seen.red() > 180 && seen.green() < 80 && seen.blue() < 80, qPrintable(seen.name()));

        pressKey(ui.window, Qt::Key_Z, Qt::ControlModifier);
        QTRY_COMPARE(ui.backend->totalCount(), 0);
        QVERIFY(!toast->isVisible());
        QVERIFY(QFile::exists(photo));

        // Image data on the clipboard becomes a "Pasted image" file; the toast's Undo takes it
        // back and the file, which only existed to be uploaded, goes too.
        QByteArray png;
        QBuffer buffer(&png);
        QVERIFY(buffer.open(QIODevice::WriteOnly));
        QVERIFY(red.save(&buffer, "PNG"));
        auto *clip = new QMimeData;
        clip->setData("image/png", png);
        QGuiApplication::clipboard()->setMimeData(clip);
        pressKey(ui.window, Qt::Key_V, Qt::ControlModifier);
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QVERIFY(ui.backend->rowModel()->assetAt(0).value("filename").toString().startsWith("Pasted image "));
        const QDir pasted(ui.dir.filePath("data/pasted"));
        QCOMPARE(pasted.entryList(QDir::Files).size(), 1);
        QTRY_VERIFY(toast->isVisible());
        click(ui.window, named(ui.root, "uploadUndoButton"));
        QTRY_COMPARE(ui.backend->totalCount(), 0);
        QTRY_COMPARE(pasted.entryList(QDir::Files).size(), 0);

        // Ctrl+Shift+I opens the picker; its files are added.
        ui.picker.nextFiles = {QFINDTESTDATA("../fixtures/cc0/001-matterhorn-sunset.jpg"),
                               QFINDTESTDATA("../fixtures/cc0/002-copenhagen-nyhavn.jpg"),
                               QFINDTESTDATA("../fixtures/cc0/004-emerald-alpine-lake.jpg")};
        pressKey(ui.window, Qt::Key_I, Qt::ControlModifier | Qt::ShiftModifier);
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        QTRY_VERIFY(toast->isVisible());
        QTRY_VERIFY(findItem(ui.root, [](QQuickItem *i) {
            return i->objectName() == "tileThumbnail" && i->isVisible() && i->property("status").toInt() == 1;
        }));
        settle(ui.window);
        QVERIFY(ui.snapshot("import-undo"));
        // A placeholder has nothing to copy yet: it says so instead of waiting on a download.
        pressKey(ui.window, Qt::Key_C, Qt::ControlModifier);
        QTRY_VERIFY2(ui.backend->noticeMessage().contains("on its way"), qPrintable(ui.backend->noticeMessage()));
        QVERIFY(!ui.backend->info()->property("open").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Q29 album targets (#237): a drop on a sidebar album goes into it; a shared album says
    // why it can't take photos while the drag is over it, and nothing is sent.
    void uploadDropOnASidebarAlbumAddsToItAndSharedAlbumsSayWhy() {
        UiHarness ui;
        const QString script = ui.dir.filePath("upload.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        QVERIFY(ui.init("upload-album", "en", false, [](const QString &dataDir, const QString &) {
            {
                chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
                if (!db.open())
                    return false;
            }
            return execCatalog(dataDir,
                               "INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud Photos'),"
                               " ('icloud-shared', 'icloud_shared', 'Shared');"
                               "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES"
                               " ('icloud', 'TRIP', 'PrimarySync', 'album', 'Trip'),"
                               " ('icloud-shared', 'SH1', '', 'shared', 'Family');");
        }, script, true));
        QTRY_VERIFY(ui.backend->canUpload() && ui.backend->canAlbums());
        const QString photo = QFINDTESTDATA("../fixtures/cc0/001-matterhorn-sunset.jpg");
        const auto uploads = [&] {
            QList<QJsonObject> out;
            for (const QByteArray &line : fixtures::readFile(script.left(script.size() - 3) + ".commands").split('\n')) {
                const QJsonObject o = QJsonDocument::fromJson(line).object();
                if (o.value("cmd").toString() == "upload")
                    out << o;
            }
            return out;
        };
        const auto dropOn = [&](QQuickItem *row, const std::function<void()> &whileOver) {
            QMimeData mime;
            mime.setUrls({QUrl::fromLocalFile(photo)});
            const QPointF at = row->mapToScene(QPointF(row->width() / 2, row->height() / 2));
            QDragEnterEvent enter(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(ui.window, &enter);
            QDragMoveEvent move(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(ui.window, &move);
            whileOver();
            QDropEvent drop(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(ui.window, &drop);
        };
        auto *label = named(ui.root, "uploadDropHintLabel");

        QQuickItem *trip = nullptr;
        QTRY_VERIFY((trip = named(ui.root, "userAlbum_0")) && trip->isVisible());
        dropOn(trip, [&] {
            QTRY_COMPARE(label->property("text").toString(), QString("Drop to add 1 item to “Trip”"));
            QVERIFY(trip->property("isDropTarget").toBool());
            QVERIFY(ui.snapshot("album-drop"));
        });
        QTRY_COMPARE(uploads().size(), 1);
        QCOMPARE(uploads().first().value("album_id").toString(), QString("TRIP"));
        QVERIFY(!trip->property("isDropTarget").toBool());

        QQuickItem *family = nullptr;
        QTRY_VERIFY((family = named(ui.root, "sharedAlbum_0")) && family->isVisible());
        dropOn(family, [&] {
            QTRY_COMPARE(label->property("text").toString(), QString("Shared albums can’t take photos from Chitra yet."));
        });
        QTRY_VERIFY2(ui.backend->errorMessage().contains("Shared albums"), qPrintable(ui.backend->errorMessage()));
        QTest::qWait(50);
        QCOMPARE(uploads().size(), 1);

        // While files are over the window a New Album row appears. A drop on it asks for the
        // album's name first (#237); what is typed names the album, Return adds.
        auto *newRow = named(ui.root, "newAlbumDropRow");
        QVERIFY(newRow && !newRow->isVisible());
        {
            QMimeData mime;
            mime.setUrls({QUrl::fromLocalFile(photo)});
            const QPointF middle(ui.window->width() / 2.0, ui.window->height() / 2.0);
            QDragEnterEvent enter(middle, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(ui.window, &enter);
            QTRY_VERIFY(newRow->isVisible() && newRow->height() > 0);
            const QPointF at = newRow->mapToScene(QPointF(newRow->width() / 2, newRow->height() / 2));
            QDragMoveEvent move(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(ui.window, &move);
            QTRY_COMPARE(label->property("text").toString(), QString("Drop to add 1 item to a new album"));
            QVERIFY(newRow->property("isDropTarget").toBool());
            QVERIFY(ui.snapshot("new-album-drop"));
            QDropEvent drop(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
            QCoreApplication::sendEvent(ui.window, &drop);
        }
        QTRY_VERIFY(!newRow->isVisible());
        auto *dialog = ui.window->findChild<QObject *>("uploadConfirmDialog");
        QTRY_VERIFY(dialog && dialog->property("opened").toBool());
        auto *name = named(ui.root, "uploadConfirmAlbumName");
        QVERIFY(name && name->isVisible());
        QTRY_VERIFY(name->hasActiveFocus());
        QCOMPARE(name->property("text").toString(), QString("New Album"));
        QVERIFY(ui.snapshot("new-album-name"));
        for (const char ch : QByteArray("Peaks")) // replaces the selected suggestion
            pressChar(ui.window, ch);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QTRY_COMPARE(uploads().size(), 2);
        // The upload command and the worker's refreshed album list arrive independently.
        const auto createdAlbum = [&]() {
            for (const QVariant &a : ui.backend->userAlbums())
                if (a.toMap().value("title").toString() == "Peaks")
                    return a.toMap().value("albumId").toString();
            return QString();
        };
        QString created;
        QTRY_VERIFY(!(created = createdAlbum()).isEmpty());
        QCOMPARE(uploads().last().value("album_id").toString(), created);
    }

    // The sidebar's list can arrive after its album is open, and can swap one album for another
    // without changing length. The hint of a drag already over the window follows it.
    void uploadDropHintFollowsTheSharedAlbumList_data() {
        QTest::addColumn<bool>("replaces");
        QTest::newRow("arrives") << false;
        QTest::newRow("replaces") << true;
    }

    void uploadDropHintFollowsTheSharedAlbumList() {
        QFETCH(bool, replaces);
        UiHarness ui;
        const QString script = ui.dir.filePath("sidecar.py");
        QVERIFY(writeFile(script, "#!/usr/bin/env python3\n"
                                  "import json, sys\n"
                                  "def emit(obj):\n"
                                  "    print(json.dumps(obj), flush=True)\n"
                                  "resumes = 0\n"
                                  "for line in sys.stdin:\n"
                                  "    msg = json.loads(line)\n"
                                  "    if msg.get('cmd') == 'hello':\n"
                                  "        emit({'event': 'hello', 'id': msg['id'], 'protocol': 8, 'ok': True})\n"
                                  "    elif msg.get('cmd') == 'auth_resume':\n"
                                  "        resumes += 1\n"
                                  "        if resumes == 1:\n"
                                  "            emit({'event': 'auth_state', 'state': 'authenticated'})\n"
                                  "            emit({'event': 'capabilities', 'canUpload': True, 'canAlbums': True})\n"
                                  "        else:\n"
                                  "            emit({'event': 'albums_updated'})\n"));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY(ui.init("upload-hint-list", "en", false, [&](const QString &dataDir, const QString &) {
            {
                chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
                if (!db.open())
                    return false;
            }
            return execCatalog(dataDir,
                               "INSERT INTO sources (source_id, kind, label) VALUES ('icloud', 'icloud', 'iCloud Photos'),"
                               " ('icloud-shared', 'icloud_shared', 'Shared');")
                && (!replaces || execCatalog(dataDir, "INSERT INTO albums (source_id, album_id, zone_name, kind, title) "
                                                      "VALUES ('icloud-shared', 'SH0', '', 'shared', 'Old');"));
        }, script, true));
        QTRY_VERIFY(ui.backend->canUpload() && ui.backend->canAlbums());
        QTRY_COMPARE(ui.backend->sharedAlbums().size(), replaces ? 1 : 0);
        ui.backend->openAlbum("icloud-shared", "SH1");
        QTRY_VERIFY(!ui.backend->viewLoading());

        QMimeData mime;
        mime.setUrls({QUrl::fromLocalFile(QFINDTESTDATA("../fixtures/cc0/001-matterhorn-sunset.jpg"))});
        const QPointF at(ui.window->width() / 2.0, ui.window->height() / 2.0);
        QDragEnterEvent enter(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(ui.window, &enter);
        auto *label = named(ui.root, "uploadDropHintLabel");
        QTRY_COMPARE(label->property("text").toString(), QString("Drop to add 1 item to “SH1”"));

        QVERIFY(execCatalog(ui.dir.filePath("data"),
                            "DELETE FROM albums WHERE album_id = 'SH0';"
                            "INSERT INTO albums (source_id, album_id, zone_name, kind, title) VALUES"
                            " ('icloud-shared', 'SH1', '', 'shared', 'Family');"));
        ui.backend->retryAuth();
        QTRY_VERIFY(ui.backend->sharedAlbums().size() == 1
                    && ui.backend->sharedAlbums().first().toMap().value("albumId").toString() == "SH1");
        QTRY_COMPARE(label->property("text").toString(), QString("Shared albums can’t take photos from Chitra yet."));

        QDropEvent drop(at, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(ui.window, &drop);
        QTRY_VERIFY2(ui.backend->errorMessage().contains("Shared albums"), qPrintable(ui.backend->errorMessage()));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #436: the sheet an album proposal opens. Its photos are the proposed ones, drawn; keys and
    // mouse answer it; the grid gets the focus back.
    void albumProposalSheet_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::addColumn<QSize>("size");
        QTest::newRow("dark-en") << "en" << false << QSize(1280, 800);
        QTest::newRow("light-ar-minimum") << "ar" << true << QSize(720, 480);
        QTest::newRow("dark-ru-minimum") << "ru" << false << QSize(720, 480);
    }
    void albumProposalSheet() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QFETCH(QSize, size);
        QStringList outcomes; // outlives ui, whose backend answers an open proposal as it goes
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        const QString script = ui.dir.filePath("upload.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        // 40 photos, each its own colour.
        const auto colorOf = [](int i) { return QColor::fromHsv(i * 9, 200, 220); };
        QVERIFY(ui.init("album-proposal-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            QVector<chitra::LightAsset> photos;
            for (int i = 0; i < 40; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QStringLiteral("p%1").arg(i);
                a.filename = a.assetId + ".HEIC";
                a.thumbChecksum = "proposal-" + a.assetId;
                a.localDay = 20261115;
                a.captureEpochMs = 1794744000000LL - i * 1000;
                a.width = 96;
                a.height = 72;
                QImage image(96, 72, QImage::Format_RGB32);
                image.fill(colorOf(i));
                QByteArray png;
                QBuffer buffer(&png);
                if (!buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "PNG")
                    || cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", png).isEmpty())
                    return false;
                photos.push_back(a);
            }
            return fixtures::seedAssets(db, "icloud", photos);
        }, script, true));
        ui.window->resize(size);
        QTRY_COMPARE(ui.root->size().toSize(), size);
        QTRY_VERIFY(ui.backend->canAlbums());
        QTRY_COMPARE(ui.backend->totalCount(), 40);
        const auto commands = [&] {
            QStringList out;
            for (const QByteArray &line : fixtures::readFile(ui.dir.filePath("upload.commands")).split('\n'))
                if (const QJsonObject o = QJsonDocument::fromJson(line).object(); !o.isEmpty())
                    out << o.value("cmd").toString();
            return out;
        };
        const auto propose = [&](const QString &title, const QStringList &ids) {
            ui.backend->albumProposal()->propose(title, ids, {}, [&](const QString &json) {
                outcomes << QJsonDocument::fromJson(json.toUtf8()).object().value("outcome").toString();
            });
        };
        auto *dialog = ui.window->findChild<QObject *>("albumProposalDialog");
        auto *loader = dialog ? qvariant_cast<QQuickItem *>(dialog->property("contentItem")) : nullptr;
        QVERIFY(loader && !loader->property("active").toBool()); // costs nothing until asked
        ui.root->forceActiveFocus();
        QTRY_VERIFY(ui.visibleTile("icloud|p0"));
        click(ui.window, ui.visibleTile("icloud|p0"));
        QTRY_VERIFY(ui.hasVisibleLibraryFocus());
        const int focused = ui.backend->focusedIndex();

        // A long title and one photo that can't be added, so every line shows.
        QStringList ids{"nope"};
        for (int i = 39; i >= 0; --i)
            ids << QStringLiteral("p%1").arg(i);
        const QString title = QStringLiteral("<b>Peaks</b> ") + QString("long title ").repeated(22).trimmed();
        QVERIFY(title.size() > 200 && title.size() <= chitra::AlbumProposal::kMaxTitleLength);
        propose(title, ids);
        QTRY_VERIFY(dialog->property("opened").toBool());
        auto *photos = named(ui.root, "albumProposalPhotos");
        QVERIFY(photos && photos->hasActiveFocus()); // not a button: typing can't answer it
        QCOMPARE(photos->property("count").toInt(), 40);
        auto *titleLabel = named(ui.root, "albumProposalTitle");
        QCOMPARE(titleLabel->property("text").toString(), title);
        QCOMPARE(titleLabel->property("textFormat").toInt(), int(Qt::PlainText));
        QTRY_VERIFY(!titleLabel->property("truncated").toBool()); // once laid out
        QVERIFY(named(ui.root, "albumProposalLeftOut")->isVisible());
        QVERIFY(!named(ui.root, "albumProposalBlocked")->isVisible());
        settle(ui.window);

        // Everything is inside the dialog, and the dialog inside the window.
        const auto sceneRect = [](QQuickItem *item) { return item->mapRectToScene(QRectF(0, 0, item->width(), item->height())); };
        const QRectF frame = sceneRect(qvariant_cast<QQuickItem *>(dialog->property("background")));
        QVERIFY(QRectF(QPointF(), QSizeF(size)).contains(frame));
        QRectF above;
        for (const char *name : {"albumProposalTitle", "albumProposalText", "albumProposalPhotos", "albumProposalLeftOut",
                                 "albumProposalCreateButton"}) {
            const QRectF rect = sceneRect(named(ui.root, name));
            QVERIFY2(frame.contains(rect) && rect.height() > 10, name);
            QVERIFY2(above.isNull() || rect.top() >= above.bottom() - 0.5, name);
            above = rect;
        }
        auto *cancelButton = named(ui.root, "albumProposalCancelButton");
        auto *createButton = named(ui.root, "albumProposalCreateButton");
        QVERIFY(frame.contains(sceneRect(cancelButton)));
        QCOMPARE(sceneRect(cancelButton).center().x() > sceneRect(createButton).center().x(), language == "ar");

        // The first tiles show the first proposed photos: by identity and by pixels.
        for (int i = 0; i < 4; ++i) {
            auto *tile = named(ui.root, QStringLiteral("albumProposalPhoto_%1").arg(i));
            QVERIFY(tile);
            QCOMPARE(mapProperty(tile, "modelData").value("key").toString(), QStringLiteral("icloud|p%1").arg(39 - i));
            auto *thumb = named(tile, "albumProposalThumbnail");
            QTRY_COMPARE(thumb->property("status").toInt(), 1);
            const auto drawn = [&] {
                const QImage shot = ui.window->grabWindow();
                const QPointF at = tile->mapToScene(QPointF(tile->width() / 2, 12));
                const QColor pixel = shot.pixelColor((at * shot.devicePixelRatio()).toPoint()), want = colorOf(39 - i);
                return qAbs(pixel.red() - want.red()) < 6 && qAbs(pixel.green() - want.green()) < 6
                    && qAbs(pixel.blue() - want.blue()) < 6;
            };
            QTRY_VERIFY(drawn());
        }
        const QPointF first = named(ui.root, "albumProposalPhoto_0")->mapToScene(QPointF());
        QCOMPARE(named(ui.root, "albumProposalPhoto_1")->mapToScene(QPointF()).x() < first.x(), language == "ar");
        QVERIFY(ui.snapshot("open"));

        // Return, and the grid's own keys, do nothing here. Arrows and the wheel look through the photos.
        pressKey(ui.window, Qt::Key_Return);
        pressChar(ui.window, 'F');
        pressKey(ui.window, Qt::Key_Down);
        QVERIFY(photos->property("currentIndex").toInt() > 0);
        QVERIFY(dialog->property("opened").toBool() && !ui.backend->viewerOpen());
        const QPointF middle = photos->mapToScene(QPointF(photos->width() / 2, photos->height() / 2));
        QWheelEvent wheel(middle, middle, QPoint(), QPoint(0, -120), Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
        QCoreApplication::sendEvent(ui.window, &wheel);
        QTRY_VERIFY(photos->property("contentY").toReal() > 0);

        // Escape: cancelled, nothing sent, the grid as it was.
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(outcomes, QStringList{"cancelled"});
        QTRY_VERIFY(!loader->property("active").toBool());
        QTRY_VERIFY(ui.hasVisibleLibraryFocus());
        QCOMPARE(ui.backend->focusedIndex(), focused);

        // Cancel by mouse.
        propose("Peaks", {"p1"});
        QTRY_VERIFY(dialog->property("opened").toBool());
        click(ui.window, named(ui.root, "albumProposalCancelButton"));
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(outcomes, (QStringList{"cancelled", "cancelled"}));
        QVERIFY(commands().isEmpty());

        // Tab, Tab, Return: created, with its photos in the sidebar, and no view change.
        propose("Peaks", {"p1", "p2"});
        QTRY_VERIFY(dialog->property("opened").toBool());
        QVERIFY(ui.snapshot("short"));
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(named(ui.root, "albumProposalCancelButton")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(named(ui.root, "albumProposalCreateButton")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QTRY_COMPARE(outcomes.size(), 3);
        QCOMPARE(outcomes.last(), QString("created"));
        QCOMPARE(commands(), (QStringList{"album_create", "album_add"}));
        QTRY_COMPARE(ui.backend->userAlbums().size(), 1);
        QTRY_COMPARE(ui.backend->userAlbums().first().toMap().value("itemCount").toInt(), 2);
        QTRY_VERIFY(named(ui.root, "userAlbum_0") && named(ui.root, "userAlbum_0")->isVisible());
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QTRY_VERIFY(ui.hasVisibleLibraryFocus());

        // The libraries close while it asks: Create turns off until they are back, and the sheet
        // says why. When they can't be opened it goes away, and gives the keys back.
        propose("Peaks", {"p1"});
        QTRY_VERIFY(dialog->property("opened").toBool());
        QVERIFY(named(ui.root, "albumProposalCreateButton")->isEnabled());
        const auto setMode = [&](const QByteArray &mode) {
            QFile file(ui.dir.filePath("upload.mode"));
            return file.open(QIODevice::WriteOnly) && file.write(mode) == mode.size();
        };
        QVERIFY(setMode("libraries_closed"));
        ui.backend->refreshNow();
        QTRY_VERIFY(!ui.backend->canAlbums());
        QTRY_VERIFY(!named(ui.root, "albumProposalCreateButton")->isEnabled());
        QVERIFY(named(ui.root, "albumProposalBlocked")->isVisible());
        QVERIFY(ui.snapshot("blocked"));
        QVERIFY(setMode("libraries_fail"));
        ui.backend->refreshNow();
        QTRY_VERIFY(!dialog->property("visible").toBool());
        QCOMPARE(outcomes.last(), QString("unavailable"));
        QTRY_VERIFY(ui.hasVisibleLibraryFocus());
        QCOMPARE(commands().size(), 2);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Nothing in a title may displace the photos or the buttons, at the smallest window.
    void albumProposalTitleCannotDisplaceTheButtons() {
        UiHarness ui;
        const QString script = ui.dir.filePath("upload.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        QVERIFY(ui.init("album-proposal-title", "en", false, [](const QString &dataDir, const QString &) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            QVector<chitra::LightAsset> photos;
            for (int i = 0; i < 12; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QStringLiteral("p%1").arg(i);
                a.localDay = 20261115;
                a.captureEpochMs = 1794744000000LL - i * 1000;
                a.width = a.height = 96;
                photos.push_back(a);
            }
            return fixtures::seedAssets(db, "icloud", photos);
        }, script, true));
        ui.window->resize(720, 480);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(720, 480));
        QTRY_VERIFY(ui.backend->canAlbums());
        auto *dialog = ui.window->findChild<QObject *>("albumProposalDialog");
        QStringList ids{"nope"};
        for (int i = 0; i < 12; ++i)
            ids << QStringLiteral("p%1").arg(i);
        // As wide as 255 characters get.
        ui.backend->albumProposal()->propose(QString(255, QChar(0x9F98)), ids, {}, [](const QString &) {});
        QTRY_VERIFY(dialog->property("opened").toBool());
        settle(ui.window);
        const auto sceneRect = [](QQuickItem *item) { return item->mapRectToScene(QRectF(0, 0, item->width(), item->height())); };
        const QRectF frame = sceneRect(qvariant_cast<QQuickItem *>(dialog->property("background")));
        QVERIFY(QRectF(0, 0, 720, 480).contains(frame));
        auto *title = named(ui.root, "albumProposalTitle");
        QVERIFY2(title->property("lineCount").toInt() <= 4, qPrintable(QString::number(title->property("lineCount").toInt())));
        QRectF above;
        for (const char *name : {"albumProposalTitle", "albumProposalText", "albumProposalPhotos", "albumProposalLeftOut",
                                 "albumProposalCreateButton"}) {
            const QRectF rect = sceneRect(named(ui.root, name));
            QVERIFY2(frame.contains(rect) && rect.height() > 10, name);
            QVERIFY2(above.isNull() || rect.top() >= above.bottom() - 0.5, name);
            above = rect;
        }
        QVERIFY(sceneRect(named(ui.root, "albumProposalPhotos")).height() >= 59);
        QVERIFY(ui.snapshot("open"));
        ui.backend->albumProposal()->cancel();
    }

    void uploadDropWithWritesOffSaysWhyAndSendsNothing() {
        UiHarness ui;
        ui.icloudWrites = false;
        const QString script = ui.dir.filePath("upload.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/upload_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        qputenv("CHITRA_TEST_SYNC_SRC", QFileInfo(QFINDTESTDATA("../sync/src/chitra_sync/db.py")).absolutePath().toUtf8() + "/..");
        QVERIFY(ui.init("upload-off", "en", false, {}, script, true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QVERIFY(!named(ui.root, "importButton")->isVisible());
        const QString photo = ui.dir.filePath("a.png");
        QImage img(8, 8, QImage::Format_RGB32);
        img.fill(Qt::green);
        QVERIFY(img.save(photo));
        QMimeData mime;
        mime.setUrls({QUrl::fromLocalFile(photo)});
        const QPointF middle(ui.window->width() / 2.0, ui.window->height() / 2.0);
        QDragEnterEvent enter(middle, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(ui.window, &enter);
        QDropEvent drop(middle, Qt::CopyAction, &mime, Qt::LeftButton, Qt::NoModifier);
        QCoreApplication::sendEvent(ui.window, &drop);
        auto *toast = named(ui.root, "noticeToast");
        QTRY_VERIFY(toast->isVisible());
        QVERIFY2(ui.backend->errorMessage().contains("writes = true"), qPrintable(ui.backend->errorMessage()));
        pressKey(ui.window, Qt::Key_V, Qt::ControlModifier);
        QTest::qWait(50);
        QVERIFY(!QFile::exists(ui.dir.filePath("upload.commands")));
        QCOMPARE(ui.backend->totalCount(), 0);
    }

    void favoriteSwitchOffHidesActionAndIgnoresShortcut() {
        UiHarness ui;
        ui.icloudWrites = false;
        const QString script = ui.dir.filePath("favorite.py");
        // "../tests" also resolves from build/: makepkg maps __FILE__ to a path that doesn't exist.
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/favorite_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY(ui.init("favorite-disabled", "en", false, seedInfoCatalog, script, true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QVERIFY(!ui.backend->canFavorite());
        pressKey(ui.window, Qt::Key_Home);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        auto *heart = named(ui.root, "viewerFavoriteButton");
        QVERIFY(heart);
        QVERIFY(!heart->isVisible());
        pressChar(ui.window, 'f');
        QVERIFY(!ui.backend->viewerAsset().value("isFavorite").toBool());
        QVERIFY(!QFile::exists(ui.dir.filePath("favorite.commands")));
    }

    void favoritePhotoAndVideoWriteAndRollback_data() {
        scrubberViewportAndReflow_data();
    }

    void favoritePhotoAndVideoWriteAndRollback() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        const QString script = ui.dir.filePath("favorite.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/favorite_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto mode = [&](const char *value) { return writeFile(ui.dir.filePath("favorite.mode"), value); };
        auto seed = [](const QString &data, const QString &root) {
            if (!seedInfoCatalog(data, root)) return false;
            sqlite3 *db = nullptr;
            if (sqlite3_open(QDir(data).filePath("catalog.db").toUtf8().constData(), &db) != SQLITE_OK) return false;
            const int result = sqlite3_exec(db,
                "UPDATE masters SET item_type='video' WHERE master_id=(SELECT master_id FROM assets WHERE asset_id='info-1');",
                nullptr, nullptr, nullptr);
            sqlite3_close(db);
            return result == SQLITE_OK;
        };
        QVERIFY(mode("hold"));
        QVERIFY(ui.init(QStringLiteral("workflow-favorite-%1-%2").arg(language, light ? "light" : "dark"),
                        language, light, seed, script, true));
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        QTRY_VERIFY(ui.backend->canFavorite());
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        ui.verifyTileRenderedColor("icloud|info-0", [](QColor c) { return c.red() > 150 && c.green() < 100; }, "favorite photo identity");
        pressKey(ui.window, Qt::Key_Home);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-0"));
        auto *heart = named(ui.root, "viewerFavoriteButton");
        QTRY_VERIFY(inViewport(heart, ui.root));
        auto *accessible = QAccessible::queryAccessibleInterface(heart);
        QVERIFY(accessible);
        QVERIFY(!accessible->text(QAccessible::Name).isEmpty());
        QVERIFY(accessible->state().checkable);
        QVERIFY(!accessible->state().checked);
        QVERIFY(ui.snapshot("unhearted"));
        click(ui.window, heart);
        // Optimistic frame while the mocked network request is explicitly held.
        QTRY_VERIFY(ui.backend->favoriteTarget().value("pending").toBool());
        QVERIFY(ui.backend->viewerAsset().value("isFavorite").toBool());
        QVERIFY(heart->property("checked").toBool());
        QVERIFY(!heart->isEnabled());
        QVERIFY(!ui.backend->database()->getAsset("icloud", "info-0")->isFavorite());
        QVERIFY(writeFile(ui.dir.filePath("favorite.release"), "release"));
        QTRY_VERIFY(ui.backend->favoriteTarget().value("enabled").toBool());
        QTRY_COMPARE(ui.backend->favoritesCount(), 1);
        QVERIFY(ui.backend->database()->getAsset("icloud", "info-0")->isFavorite());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-0"));
        // The heart must actually render, centred in the button. A font glyph sat several
        // pixels high, and a larger one touched the top border.
        settle(ui.window);
        QSignalSpy heartFrame(ui.window, &QQuickWindow::frameSwapped);
        ui.window->update();
        QVERIFY(heartFrame.wait(1500));
        auto *heartBackground = qobject_cast<QQuickItem *>(heart->property("background").value<QObject *>());
        QVERIFY(heartBackground);
        const QImage heartPixels = grabScene(ui.window);
        const qreal dpr = heartPixels.devicePixelRatio();
        const QRectF scene = heartBackground->mapRectToScene(heartBackground->boundingRect());
        const QRect border = QRectF(scene.topLeft() * dpr, scene.size() * dpr).toAlignedRect();
        const QColor foreground = ui.theme->foreground();
        QRect ink;
        for (int y = border.top() + 1; y < border.bottom(); ++y) {
            for (int x = border.left() + 5; x < border.right() - 5; ++x) {
                const QColor pixel = heartPixels.pixelColor(x, y);
                if (qAbs(pixel.red() - foreground.red()) + qAbs(pixel.green() - foreground.green())
                    + qAbs(pixel.blue() - foreground.blue()) < 40) {
                    ink |= QRect(x, y, 1, 1);
                }
            }
        }
        QVERIFY2(ink.width() >= 10 * dpr && ink.height() >= 10 * dpr, "filled heart is missing or clipped");
        const QPointF off = (QRectF(ink).center() - QRectF(border).center()) / dpr;
        QVERIFY2(qAbs(off.x()) <= 1 && qAbs(off.y()) <= 1,
                 qPrintable(QStringLiteral("heart is %1,%2 px off centre").arg(off.x()).arg(off.y())));
        QVERIFY(ui.snapshot("hearted"));
        auto *backLabel = named(ui.root, "viewerBackButton")->property("contentItem").value<QQuickItem *>();
        QVERIFY(backLabel);
        QVERIFY2(!backLabel->property("truncated").toBool(), "back button is cut short with room to spare");
        const int index = ui.backend->rowModel()->indexForKey("icloud|info-0");
        QVERIFY(ui.backend->rowModel()->assetAt(index).value("isFavorite").toBool());

        // The native button accepts keyboard activation; Space must not close the viewer.
        QTRY_VERIFY(heart->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(!ui.backend->viewerAsset().value("isFavorite").toBool());
        QTRY_COMPARE(ui.backend->favoritesCount(), 0);
        QVERIFY(ui.backend->viewerOpen());
        QTRY_VERIFY(ui.backend->favoriteTarget().value("enabled").toBool());

        // Failure rolls back this photo, even if the viewer moves to a different one.
        QVERIFY(QFile::remove(ui.dir.filePath("favorite.release")));
        QVERIFY(mode("hold-fail"));
        pressChar(ui.window, 'f');
        QTRY_VERIFY(ui.backend->favoriteTarget().value("pending").toBool());
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-1"));
        QVERIFY(!ui.backend->viewerAsset().value("isFavorite").toBool());
        QVERIFY(writeFile(ui.dir.filePath("favorite.release"), "release"));
        QTRY_VERIFY(!ui.backend->errorMessage().isEmpty());
        QVERIFY(!ui.backend->viewerAsset().value("isFavorite").toBool());
        QVERIFY(!ui.backend->rowModel()->assetAt(index).value("isFavorite").toBool());
        pressKey(ui.window, Qt::Key_Left);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-0"));
        QVERIFY(!ui.backend->database()->getAsset("icloud", "info-0")->isFavorite());
        ui.backend->clearNotice();
        QVERIFY(mode("success"));
        pressChar(ui.window, 'f');
        QTRY_COMPARE(ui.backend->favoritesCount(), 1);
        QTRY_VERIFY(ui.backend->favoriteTarget().value("enabled").toBool());

        // A video uses the same write path. No playback is needed to change its heart.
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-1"));
        QVERIFY(ui.backend->viewerAsset().value("isVideo").toBool());
        pressChar(ui.window, 'f');
        QTRY_COMPARE(ui.backend->favoritesCount(), 2);
        QVERIFY(ui.backend->database()->getAsset("icloud", "info-1")->isFavorite());
        QTRY_VERIFY(ui.backend->favoriteTarget().value("enabled").toBool());
        // Every toolbar button stays inside the window at its minimum width, beside the sidebar.
        ui.window->resize(ui.window->minimumWidth(), 620);
        QTRY_COMPARE(ui.root->width(), qreal(ui.window->minimumWidth()));
        QVERIFY(ui.window->property("sidebarOpen").toBool());
        settle(ui.window);
        QRectF previous;
        for (const char *name : {"viewerBackButton", "viewerFavoriteButton", "viewerCopyButton",
                                 "viewerExportButton", "viewerInfoButton"}) {
            auto *button = named(ui.root, name);
            QVERIFY2(button && button->isVisible(), name);
            const QRectF rect = button->mapRectToScene(button->boundingRect());
            QVERIFY2(rect.left() >= 0 && rect.right() <= ui.root->width(),
                     qPrintable(QStringLiteral("%1 spans %2..%3 of %4").arg(QLatin1String(name))
                                    .arg(rect.left()).arg(rect.right()).arg(ui.root->width())));
            QVERIFY2(!rect.intersects(previous), name);
            previous = rect;
        }
        QVERIFY(ui.snapshot("video-narrow"));

        // Unhearting in Favorites removes exactly that asset after confirmation.
        ui.backend->closeViewer();
        ui.backend->setView("favorites");
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        ui.backend->setFocusedIndex(0);
        pressChar(ui.window, 'f');
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(0), QString("icloud|info-1"));
        QVERIFY(!ui.backend->database()->getAsset("icloud", "info-0")->isFavorite());
        QTRY_VERIFY(ui.backend->favoriteTarget().value("enabled").toBool());

        // Losing the sidecar rolls back an in-flight video write and hides write actions.
        QVERIFY(mode("crash"));
        pressChar(ui.window, 'f');
        QTRY_VERIFY(!ui.backend->canFavorite());
        QVERIFY(ui.backend->rowModel()->assetAt(0).value("isFavorite").toBool());
        QVERIFY(ui.backend->database()->getAsset("icloud", "info-1")->isFavorite());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void icloudAuthSyncBannerAndMediaBadges_data() {
        scrubberViewportAndReflow_data();
    }

    void icloudAuthSyncBannerAndMediaBadges() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QTemporaryDir scriptDir;
        QVERIFY(scriptDir.isValid());
        const QString cmdLogPath = scriptDir.filePath("commands.jsonl");
        const QString mockPath = scriptDir.filePath("mock_sidecar.py");
        const QByteArray mockScript = QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "log_path = ") + QStringLiteral("\"%1\"\n").arg(cmdLogPath).toUtf8() + QByteArray(
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "resumes = 0\n"
            "for line in sys.stdin:\n"
            "    line = line.strip()\n"
            "    if not line:\n"
            "        continue\n"
            "    msg = json.loads(line)\n"
            "    with open(log_path, 'a') as f:\n"
            "        f.write(json.dumps(msg) + '\\n')\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'auth_resume':\n"
            "        resumes += 1\n"
            "        if resumes == 1:\n"
            "            emit({'event': 'auth_state', 'state': 'needs_login'})\n"
            "        else:\n"
            "            emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'qa@example.com'})\n"
            "    elif cmd == 'auth_login':\n"
            "        emit({'event': 'auth_state', 'state': 'needs_2fa', 'apple_id': msg.get('apple_id', '')})\n"
            "    elif cmd == 'auth_2fa':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'qa@example.com'})\n"
            "        emit({'event': 'sync_progress', 'phase': 'crawl', 'synced': 50, 'total': 100})\n"
            "    elif cmd == 'sync_start':\n"
            "        if resumes == 1:\n"
            "            emit({'event': 'sync_progress', 'phase': 'crawl', 'synced': 50, 'total': 100})\n"
            "            emit({'event': 'auth_state', 'state': 'adp_blocked', 'hint': 'ADP blocks web access'})\n"
            "    elif cmd == 'sync_stop':\n"
            "        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 0, 'total': 0})\n"
            "    elif cmd == 'sign_out':\n"
            "        emit({'event': 'auth_state', 'state': 'needs_login'})\n"
            "    elif cmd == 'shutdown':\n"
            "        break\n");
        QVERIFY(writeFile(mockPath, mockScript));
        QVERIFY(QFile::setPermissions(mockPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        auto seedBadges = [](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::SourceInfo source;
            source.sourceId = "icloud";
            source.kind = "icloud";
            source.label = "iCloud Photos";
            source.configJson = "{}";
            if (!db.upsertSource(source))
                return false;
            const QString pngPath = QDir(rootDir).filePath("sample.png");
            if (!saveSolidPng(pngPath, QColor("#208050")))
                return false;
            QVector<chitra::LightAsset> assets;
            chitra::LightAsset vid;
            vid.sourceId = source.sourceId;
            vid.assetId = "vid-1";
            vid.filename = "clip.mov";
            vid.localDay = 20261201;
            vid.captureEpochMs = 1796126400000LL;
            vid.flags = chitra::FlagVideo;
            vid.width = 96;
            vid.height = 72;
            assets.push_back(vid);

            // A favorite video with a known runtime: the widest badge text next to the heart.
            chitra::LightAsset timed = vid;
            timed.assetId = "vid-2";
            timed.filename = "long.mov";
            timed.captureEpochMs = 1796126350000LL;
            timed.flags = chitra::FlagVideo | chitra::FlagFavorite;
            assets.push_back(timed);

            chitra::LightAsset live;
            live.sourceId = source.sourceId;
            live.assetId = "live-1";
            live.filename = "live.heic";
            live.localDay = 20261201;
            live.captureEpochMs = 1796126300000LL;
            live.flags = chitra::FlagLivePhoto | chitra::FlagFavorite;
            live.width = 96;
            live.height = 72;
            assets.push_back(live);
            chitra::LightAsset still = live;
            still.assetId = "photo-1";
            still.filename = "still.heic";
            still.captureEpochMs -= 1000;
            still.flags = chitra::FlagNone;
            assets.push_back(still);
            if (!fixtures::seedAssets(db, source.sourceId, assets, {{live.assetId, pngPath}, {still.assetId, pngPath}}))
                return false;
            // The videos are not downloaded; only their thumbnails are cached.
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            for (const chitra::LightAsset &video : {vid, timed})
                if (cache.storeBytes(video.compositeKey(), chitra::CacheTier::Thumb, "png", fixtures::readFile(pngPath)).isEmpty())
                    return false;
            // Mark live-1 as is_live_photo=1 (as iCloud sidecar does in catalog.db) so the LIVE badge renders.
            sqlite3 *raw = nullptr;
            if (sqlite3_open(QDir(dataDir).filePath("catalog.db").toUtf8().constData(), &raw) != SQLITE_OK)
                return false;
            const int rc = sqlite3_exec(raw,
                                        "UPDATE assets SET is_live_photo = 1 WHERE asset_id = 'live-1';"
                                        "UPDATE assets SET duration_ms = 3725000 WHERE asset_id = 'vid-2';",
                                        nullptr, nullptr, nullptr);
            sqlite3_close(raw);
            return rc == SQLITE_OK;
        };

        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("workflow-icloud-" + QString::fromLatin1(QTest::currentDataTag()), language, light, seedBadges, mockPath, true));

        // The same known assets must render different media glyphs; LIVE supplements the photo glyph.
        auto *vidTile = ui.visibleTile("icloud|vid-1");
        auto *liveTile = ui.visibleTile("icloud|live-1");
        QTRY_VERIFY(ui.visibleTile("icloud|vid-1") && ui.visibleTile("icloud|live-1"));
        vidTile = ui.visibleTile("icloud|vid-1");
        liveTile = ui.visibleTile("icloud|live-1");
        auto *glyphFont = ui.window->findChild<QObject *>("mediaGlyphFont");
        QVERIFY(glyphFont);
        QTRY_COMPARE(glyphFont->property("status").toInt(), 1);
        auto glyphPixels = [&](QQuickItem *tile) -> QImage {
            auto *glyph = named(tile, "tileMediaGlyph");
            if (!glyph || !glyph->isVisible())
                return {};
            const QRect rect = glyph->mapRectToScene(glyph->boundingRect()).toAlignedRect();
            return cropScene(grabScene(ui.window), rect);
        };
        QTRY_VERIFY(named(vidTile, "tileMediaGlyph"));
        QCOMPARE(named(vidTile, "tileMediaGlyph")->property("text").toString(), QString(QChar(0xe001)));
        QTRY_VERIFY(!glyphPixels(vidTile).isNull());
        auto glyphWhitePixels = [&](QQuickItem *tile) {
            const QImage pixels = glyphPixels(tile);
            int white = 0;
            for (int y = 0; y < pixels.height(); ++y)
                for (int x = 0; x < pixels.width(); ++x)
                    if (pixels.pixelColor(x, y).lightness() > 200)
                        ++white;
            return white;
        };
        QTRY_VERIFY2(glyphWhitePixels(vidTile) > 10, "video glyph must actually render white pixels");
        const auto videoPixels = glyphPixels(vidTile);
        QCOMPARE(named(liveTile, "tileMediaGlyph")->property("text").toString(), QString(QChar(0xe000)));
        QTRY_VERIFY(glyphWhitePixels(liveTile) > 10);
        QVERIFY(glyphPixels(liveTile) != videoPixels);
        ui.verifyTileRenderedColor("icloud|photo-1", [](const QColor &c) { return c.green() > c.red() * 2; }, "still photo");
        auto *photoTile = ui.visibleTile("icloud|photo-1");
        QVERIFY(photoTile);
        QCOMPARE(named(photoTile, "tileMediaGlyph")->property("text").toString(), QString(QChar(0xe000)));
        QVERIFY(!named(photoTile, "tileKindBadge")->isVisible());
        const QString liveLabel = QCoreApplication::translate("Main", "LIVE");
        QVERIFY(findItem(liveTile, [&](QQuickItem *i) { return i->isVisible() && i->property("text").toString() == liveLabel; }));

        // A video with a known runtime shows it beside its glyph, bottom-left,
        // inside the tile and clear of the favorite heart in the bottom-right corner.
        QTRY_VERIFY(ui.visibleTile("icloud|vid-2"));
        auto *timedTile = ui.visibleTile("icloud|vid-2");
        auto *runtimeBadge = named(timedTile, "tileKindBadge");
        QVERIFY(runtimeBadge && runtimeBadge->isVisible());
        QCOMPARE(runtimeBadge->property("badgeText").toString(), QString("1:02:05"));
        QVERIFY(findItem(runtimeBadge, [](QQuickItem *i) { return i->property("text").toString() == "1:02:05"; }));
        QVERIFY(!named(vidTile, "tileKindBadge")->isVisible());
        const QRectF tileRect = timedTile->mapRectToScene(timedTile->boundingRect());
        const QRectF badgeRect = runtimeBadge->mapRectToScene(runtimeBadge->boundingRect());
        QVERIFY2(tileRect.contains(badgeRect), "runtime badge is clipped by its tile");
        QCOMPARE(badgeRect.center().x() < tileRect.center().x(), language != "ar");
        QVERIFY(badgeRect.center().y() > tileRect.center().y());
        auto *heart = findItem(timedTile, [](QQuickItem *i) { return i->isVisible() && i->property("text").toString() == QStringLiteral("♥"); });
        QVERIFY(heart);
        QVERIFY(!badgeRect.intersects(heart->mapRectToScene(heart->boundingRect())));
        if (isOffscreenPlatform()) {
            QSignalSpy rendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->resize(QSize(760, 540));
            ui.window->update();
            QVERIFY(rendered.wait(2000));
            QTRY_COMPARE(ui.window->size(), QSize(760, 540));
            QTRY_COMPARE(ui.root->width(), qreal(760));
            QTRY_VERIFY(ui.visibleTile("icloud|vid-2"));
            auto *narrowTile = ui.visibleTile("icloud|vid-2");
            auto *overlay = named(narrowTile, "tileMediaOverlay");
            QVERIFY(overlay);
            const QRectF narrowRect = narrowTile->mapRectToScene(narrowTile->boundingRect());
            const QRectF overlayRect = overlay->mapRectToScene(overlay->boundingRect());
            QVERIFY(narrowRect.contains(overlayRect));
            auto *narrowHeart = findItem(narrowTile, [](QQuickItem *i) { return i->isVisible() && i->property("text").toString() == QStringLiteral("♥"); });
            QVERIFY(narrowHeart);
            QVERIFY(!overlayRect.intersects(narrowHeart->mapRectToScene(narrowHeart->boundingRect())));
            QTRY_VERIFY(glyphWhitePixels(narrowTile) > 10);
            QTRY_VERIFY(ui.visibleTile("icloud|vid-1") && glyphWhitePixels(ui.visibleTile("icloud|vid-1")) > 10);
            ui.verifyTileRenderedColor("icloud|live-1", [](const QColor &c) { return c.green() > c.red() * 2; }, "Live Photo after resize");
            QTRY_VERIFY(ui.visibleTile("icloud|live-1") && glyphWhitePixels(ui.visibleTile("icloud|live-1")) > 10);

            // Compact tiles drop runtime labels but keep LIVE: it is all that tells a Live
            // Photo from a still, whose glyph is the same.
            auto *gridArea = named(ui.root, "gridArea");
            QVERIFY(gridArea);
            for (int i = 0; i < 12 && gridArea->property("chromeTier").toInt() != 1; ++i)
                pressChar(ui.window, '-');
            QCOMPARE(gridArea->property("chromeTier").toInt(), 1);
            QTRY_VERIFY(ui.visibleTile("icloud|live-1") && ui.visibleTile("icloud|photo-1"));
            QTRY_VERIFY(findItem(ui.visibleTile("icloud|live-1"), [&](QQuickItem *i) {
                return i->isVisible() && i->property("text").toString() == liveLabel;
            }));
            QVERIFY(!named(ui.visibleTile("icloud|photo-1"), "tileKindBadge")->isVisible());
            pressChar(ui.window, '0');
            QTRY_COMPARE(gridArea->property("currentTileZoom").toReal(), 1.0);
        }
        QVERIFY(ui.snapshot("media-badges"));

        // 1. Mock starts in needs_login -> the popup offers a prominent Sign In action.
        QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
        auto *statusButton = named(ui.root, "syncStatusButton");
        auto *syncDetails = ui.window->findChild<QObject *>("syncDetailsPopup");
        QVERIFY(statusButton && syncDetails);
        click(ui.window, statusButton);
        QTRY_VERIFY(syncDetails->property("opened").toBool());
        auto *bannerBtn = named(ui.root, "syncAttentionAction");
        QVERIFY(bannerBtn && bannerBtn->isVisible());

        // 2. Sign In closes the menu and opens signInDialog; fill fields and accept.
        waitForPlaced(ui.window, bannerBtn);
        click(ui.window, bannerBtn);
        auto *signInDialog = ui.window->findChild<QObject *>("signInDialog");
        QVERIFY(signInDialog);
        QTRY_VERIFY(signInDialog->property("opened").toBool());
        auto *appleIdField = named(ui.root, "appleIdField");
        auto *passwordField = named(ui.root, "passwordField");
        QVERIFY(appleIdField && passwordField);
        appleIdField->setProperty("text", "qa@example.com");
        passwordField->setProperty("text", "synthetic-secret");
        QMetaObject::invokeMethod(signInDialog, "accept");

        // 3. Mock responds needs_2fa -> twoFactorDialog auto-opens -> fill 6-digit code & accept.
        auto *twoFaDialog = ui.window->findChild<QObject *>("twoFactorDialog");
        QVERIFY(twoFaDialog);
        QTRY_COMPARE(ui.backend->authState(), QString("needs_2fa"));
        QTRY_VERIFY(twoFaDialog->property("opened").toBool());
        auto *codeField = named(ui.root, "twoFactorCodeField");
        QVERIFY(codeField);
        codeField->setProperty("text", "123456");
        QMetaObject::invokeMethod(twoFaDialog, "accept");

        // 4. Mock emits authenticated; sync_start reports progress and blocked access.
        QTRY_VERIFY(!twoFaDialog->property("visible").toBool());
        QTRY_COMPARE(ui.backend->authState(), QString("adp_blocked"));
        auto *syncBar = named(ui.root, "syncProgressBar");
        QVERIFY(syncBar && syncBar->isVisible());
        click(ui.window, statusButton);
        QTRY_VERIFY(syncDetails->property("opened").toBool());
        QVERIFY(bannerBtn->isVisible());
        QCOMPARE(bannerBtn->property("text").toString(), QCoreApplication::translate("Main", "Retry"));
        {
            QSignalSpy bannerRendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->update();
            QVERIFY(bannerRendered.wait(2000));
        }
        QVERIFY(ui.snapshot("adp-banner"));

        // 5. Retry closes the popup and recovers without leaving focus in the closing menu.
        click(ui.window, bannerBtn);
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(!syncDetails->property("visible").toBool());

        // 5b. Pause Sync: the sidebar button stops the running crawl (the bar goes away and
        //     the status says so), and Shift+R resumes it with a new incremental sync.
        const auto sidecarCommands = [&cmdLogPath](const QString &cmd) {
            QFile f(cmdLogPath);
            if (!f.open(QIODevice::ReadOnly))
                return -1;
            return int(QString::fromUtf8(f.readAll()).count("\"" + cmd + "\""));
        };
        auto *pauseBtn = named(ui.root, "syncPauseButton");
        auto *syncLabel = named(ui.root, "syncHeader");
        QVERIFY(pauseBtn && syncLabel);
        QVERIFY(syncBar->isVisible());
        // The retry's auth_state reaches QML before the subprocess necessarily
        // reads/logs the resulting sync_start. A hidden banner isn't its ack.
        // Await both intended starts (2FA and retry) before testing pause.
        constexpr int syncStarts = 2;
        QTRY_COMPARE(sidecarCommands("sync_start"), syncStarts);
        click(ui.window, pauseBtn);
        QVERIFY(ui.backend->syncPaused());
        QTRY_COMPARE(sidecarCommands("sync_stop"), 1);
        QTRY_VERIFY(!syncBar->isVisible());
        QTRY_COMPARE(syncLabel->property("statusText").toString(), QCoreApplication::translate("SyncStatus", "Library updates paused"));
        QVERIFY(pauseBtn->isVisible());
        // Neither focus nor R starts a sync while paused.
        pressChar(ui.window, 'R');
        {
            QSignalSpy pausedRendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->update();
            QVERIFY(pausedRendered.wait(2000));
        }
        QVERIFY(ui.snapshot("sync-paused"));
        QCOMPARE(sidecarCommands("sync_start"), syncStarts);

        pressKey(ui.window, Qt::Key_R, Qt::ShiftModifier);
        QVERIFY(!ui.backend->syncPaused());
        QTRY_COMPARE(sidecarCommands("sync_start"), syncStarts + 1);
        QTRY_COMPARE(syncLabel->property("statusText").toString(), QCoreApplication::translate("Main", "iCloud connected"));

        // 6. Sign out from the cloud's popover (signOutAsksAboutTheLibrary covers the dialog).
        click(ui.window, named(ui.root, "syncStatusButton"));
        QTRY_VERIFY(syncDetails && syncDetails->property("opened").toBool());
        click(ui.window, syncDetails->findChild<QQuickItem *>("signOutAction"));
        auto *signOutDialog = ui.window->findChild<QObject *>("signOutDialog");
        QTRY_VERIFY(signOutDialog && signOutDialog->property("opened").toBool());
        click(ui.window, named(ui.root, "signOutConfirmButton"));
        QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
        QTRY_VERIFY(!signOutDialog->property("visible").toBool());

        // Verify mock sidecar actually observed the full JSONL command sequence.
        QTRY_COMPARE(sidecarCommands("sign_out"), 1);
        QFile logFile(cmdLogPath);
        QVERIFY(logFile.open(QIODevice::ReadOnly));
        const QString cmds = QString::fromUtf8(logFile.readAll());
        QVERIFY2(cmds.contains("\"auth_login\""), qPrintable(cmds));
        QVERIFY2(cmds.contains("\"auth_2fa\""), qPrintable(cmds));
        QVERIFY2(cmds.contains("\"auth_resume\""), qPrintable(cmds));
        QVERIFY2(cmds.contains("\"sign_out\""), qPrintable(cmds));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 8. F0.8c thumbnail cap: a thumbnail the cap removed is fetched again through the
    //    sidecar's unchanged fetch_assets when its tile shows, and Diagnostics reports
    //    the cap and what it kept (screenshots for the dark/light/da/RTL matrix).
    void thumbnailCapRefetchesEvictedThumbnails_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << QString("en") << false;
        if (qEnvironmentVariable("CHITRA_QA_MATRIX") == "full") {
            QTest::newRow("light-en") << QString("en") << true;
            QTest::newRow("dark-da") << QString("da") << false;
            QTest::newRow("light-ar-rtl") << QString("ar") << true;
        }
    }

    void thumbnailCapRefetchesEvictedThumbnails() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        QTemporaryDir scriptDir;
        QVERIFY(scriptDir.isValid());
        const QString cmdLogPath = scriptDir.filePath("commands.jsonl");
        const QString redPath = scriptDir.filePath("red.png");
        QVERIFY(saveSolidPng(redPath, QColor("#d02040")));
        const QString mockPath = scriptDir.filePath("mock_sidecar.py");

        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        // The mock serves each thumbnail fetch with a red image written into the cache,
        // as chitra-sync does: file first, then asset_ready with its rel_path.
        const QByteArray mockScript = QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, os, shutil, sys\n"
            "log_path, red, cache = ") + QStringLiteral("\"%1\", \"%2\", \"%3\"\n")
                .arg(cmdLogPath, redPath, ui.dir.filePath("cache")).toUtf8() + QByteArray(
            "def emit(obj):\n"
            "    sys.stdout.write(json.dumps(obj) + '\\n')\n"
            "    sys.stdout.flush()\n"
            "for line in sys.stdin:\n"
            "    line = line.strip()\n"
            "    if not line:\n"
            "        continue\n"
            "    msg = json.loads(line)\n"
            "    with open(log_path, 'a') as f:\n"
            "        f.write(json.dumps(msg) + '\\n')\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated', 'apple_id': 'qa@example.com'})\n"
            "    elif cmd == 'fetch_assets' and msg.get('tier') == 'thumb':\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            rel = 'thumbs/qa/' + aid + '.png'\n"
            "            os.makedirs(os.path.join(cache, 'thumbs/qa'), exist_ok=True)\n"
            "            shutil.copy(red, os.path.join(cache, rel) + '.tmp')\n"
            "            os.replace(os.path.join(cache, rel) + '.tmp', os.path.join(cache, rel)) # atomic, like the real sidecar\n"
            "            emit({'event': 'asset_ready', 'asset_id': aid, 'tier': 'thumb', 'rel_path': rel, 'cache_key': 't-' + aid})\n"
            "    elif cmd == 'shutdown':\n"
            "        break\n");
        QVERIFY(writeFile(mockPath, mockScript));
        QVERIFY(QFile::setPermissions(mockPath, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        QVERIFY(ui.init("thumbnail-cap-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        seedCappedICloud, mockPath, true));
        QCOMPARE(ui.backend->totalCount(), 8);

        ui.verifyTileRenderedColor("icloud|new-0", isGreenPixel, "kept 2026 thumbnail, from disk");
        for (int i = 0; i < 4; ++i)
            ui.verifyTileRenderedColor(QString("icloud|old-%1").arg(i), isRedPixel, "evicted 2015 thumbnail, refetched");

        QFile logFile(cmdLogPath);
        QVERIFY(logFile.open(QIODevice::ReadOnly));
        QStringList fetched;
        for (const QByteArray &line : logFile.readAll().split('\n')) {
            const QJsonObject msg = QJsonDocument::fromJson(line).object();
            if (msg.value("cmd").toString() == "fetch_assets" && msg.value("tier").toString() == "thumb")
                for (const QJsonValue &id : msg.value("asset_ids").toArray())
                    fetched << id.toString();
        }
        fetched.sort();
        fetched.removeDuplicates();
        QCOMPARE(fetched, (QStringList{"old-0", "old-1", "old-2", "old-3"}));

        // Diagnostics: disk use and the cap. The newest year was kept whatever the cap.
        QTRY_COMPARE(ui.backend->thumbnailsKeptSince(), QDate(2026, 11, 15));
        pressChar(ui.window, 'D');
        auto *diagnostics = ui.window->findChild<QObject *>("debugDialog");
        QVERIFY(diagnostics);
        QTRY_VERIFY(diagnostics->property("opened").toBool());
        QTRY_COMPARE(ui.backend->thumbnailFiles(), 8);
        auto *label = named(ui.root, "thumbnailDiskLabel");
        QVERIFY(label);
        // The UI formats dates in the active locale, including Arabic digits.
        // Asset identity, thumbnail pixels and the kept date are asserted above.
        const QString keptMonth = QLocale().toString(QDate(2026, 11, 15), QStringLiteral("MMMM yyyy"));
        QTRY_VERIFY2(label->property("text").toString().contains(keptMonth),
                     qPrintable(label->property("text").toString()));
        QVERIFY(label->isVisible() && label->height() > 0);
        QVERIFY(ui.snapshot("diagnostics"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!diagnostics->property("visible").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void delayedGridThumbnailKeepsPlaceholderThenShowsCorrectPixels() {
        UiHarness ui;
        const QString red = ui.dir.filePath("red.png");
        const QString release = ui.dir.filePath("release-thumbnails");
        const QString mock = ui.dir.filePath("delayed-sync");
        QVERIFY(saveSolidPng(red, QColor("#d02040")));
        const QByteArray script = QByteArray(
            "#!/usr/bin/env python3\n"
            "import json, os, shutil, sys, time\n"
            "from pathlib import Path\n"
            "args = sys.argv[1:]\n"
            "cache = Path(args[args.index('--cache-dir') + 1])\n"
            "red, release = ") + QStringLiteral("'%1', '%2'\n").arg(red, release).toUtf8() + QByteArray(
            "def emit(obj):\n"
            "    print(json.dumps(obj), flush=True)\n"
            "for line in sys.stdin:\n"
            "    msg = json.loads(line)\n"
            "    if msg.get('cmd') == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated'})\n"
            "    elif msg.get('cmd') == 'fetch_assets' and msg.get('tier') == 'thumb':\n"
            "        while not os.path.exists(release): time.sleep(0.01)\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            rel = 'thumbs/test/' + aid + '.png'\n"
            "            target = cache / rel\n"
            "            target.parent.mkdir(parents=True, exist_ok=True)\n"
            "            shutil.copy(red, str(target) + '.tmp')\n"
            "            os.replace(str(target) + '.tmp', target) # atomic, like the real sidecar\n"
            "            emit({'event': 'asset_ready', 'asset_id': aid, 'tier': 'thumb', 'rel_path': rel, 'cache_key': 't-' + aid})\n"
            "    elif msg.get('cmd') == 'shutdown': break\n");
        QVERIFY(writeFile(mock, script));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto seedWithoutPixels = [](const QString &data, const QString &root) {
            if (!seedCappedICloud(data, root))
                return false;
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open())
                return false;
            for (const QString &path : db.clearTiers({chitra::CacheTier::Preview}))
                QFile::remove(QDir(root).filePath("cache/" + path));
            return true; // model a first visit before any preview has been acquired
        };
        QVERIFY(ui.init("delayed-grid", "en", false, seedWithoutPixels, mock, true));
        ui.verifyTileRenderedColor("icloud|new-0", isGreenPixel, "warm thumbnail stays immediate");
        auto *warm = ui.visibleTile("icloud|new-0");
        QVERIFY(warm);
        auto *warmImage = named(warm, "tileThumbnail");
        QVERIFY(warmImage);
        QVERIFY(!warmImage->property("delayedLoad").toBool());
        auto *tile = ui.visibleTile("icloud|old-0");
        QVERIFY(tile);
        auto *image = named(tile, "tileThumbnail");
        QVERIFY(image);
        QTRY_VERIFY(image->property("delayedLoad").toBool());
        QCOMPARE(image->opacity(), 0.0);
        QVERIFY(named(tile, "tilePhotoPlaceholder"));
        const QSizeF size = tile->size();
        QVERIFY(ui.snapshot("waiting"));
        QVERIFY(writeFile(release, "ready"));
        ui.verifyTileRenderedColor("icloud|old-0", isRedPixel, "delayed thumbnail has correct asset pixels");
        QTRY_COMPARE(image->opacity(), 1.0);
        QCOMPARE(tile->size(), size);
        QVERIFY(image->property("delayedLoad").toBool());
        QVERIFY(ui.snapshot("ready"));
    }

    void cachedThumbnailsDoNotInstantiatePreviews() {
        UiHarness ui;
        QVERIFY(ui.init("cached-without-preview-work", "en", false, seedCappedICloud));
        ui.verifyTileRenderedColor("icloud|new-0", isGreenPixel, "sharp cached asset");
        auto *tile = ui.visibleTile("icloud|new-0");
        QVERIFY(tile);
        QVERIFY2(!named(tile, "tilePreview"), "cached tiles must not instantiate a second image");
        click(ui.window, named(ui.root, "granularity_years"));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("years"));
        auto *card = named(ui.root, "yearCard_2026");
        QTRY_VERIFY(card != nullptr);
        auto *hero = findItem(card, [](QQuickItem *item) {
            return item->property("compositeKey").toString().startsWith("icloud|new-");
        });
        QVERIFY(hero);
        QTRY_VERIFY(findItem(hero, [](QQuickItem *item) {
            return item->property("paintedWidth").isValid() && item->property("status").toInt() == 1;
        }));
        QVERIFY2(!named(hero, "heroPreview"), "cached heroes must not instantiate a second image");
    }

    void mixedMediaKeepsCachedPixelsDuringReflow() {
        UiHarness ui;
        const auto seed = [](const QString &data, const QString &root) {
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "Synthetic", "{}", 0, 0}))
                return false;
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            QVector<chitra::LightAsset> assets;
            for (int i = 0; i < 72; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString(i % 2 == 0 ? "video-%1" : "photo-%1").arg(i);
                a.filename = a.assetId + (i % 2 == 0 ? ".MP4" : ".HEIC");
                a.flags = i % 2 == 0 ? chitra::FlagVideo : 0;
                a.thumbChecksum = "t-" + a.assetId;
                const QDate day = QDate(2026, 11, 15).addDays(-i / 6);
                a.localDay = day.year() * 10000 + day.month() * 100 + day.day();
                a.captureEpochMs = QDateTime(day, QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000;
                a.width = 96; a.height = 72;
                QImage image(96, 72, QImage::Format_RGB32);
                image.fill(i % 2 == 0 ? QColor("#208050") : QColor("#d02040"));
                QByteArray png; QBuffer buffer(&png);
                if (!buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "PNG")
                    || cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", png).isEmpty())
                    return false;
                assets.push_back(a);
            }
            return fixtures::seedAssets(db, "icloud", assets);
        };
        QVERIFY(ui.init("video-cue-reflow", "en", false, seed));
        ui.verifyTileRenderedColor("icloud|video-0", isGreenPixel, "known cached video poster");
        for (const int width : {760, 1120, 800, 1000, 760, 1120}) {
            ui.window->resize(width, 740);
            ui.verifyTileRenderedColor("icloud|video-0", isGreenPixel, "same video after window reflow");
        }

    }

    void gridPreviewRemainsVisibleDuringDelayedThumbnail_data() {
        QTest::addColumn<bool>("light");
        QTest::newRow("dark") << false;
        QTest::newRow("light") << true;
    }

    void gridPreviewRemainsVisibleDuringDelayedThumbnail() {
        QFETCH(bool, light);
        UiHarness ui;
        const QString blue = ui.dir.filePath("blue.png"), red = ui.dir.filePath("red.png");
        const QString release = ui.dir.filePath("release"), mock = ui.dir.filePath("delayed-sync");
        QVERIFY(saveSolidPng(blue, QColor("#2050d0")));
        QVERIFY(saveSolidPng(red, QColor("#d02040")));
        const QByteArray script = QByteArray(
            "#!/usr/bin/env python3\nimport json, os, shutil, sys, time\nfrom pathlib import Path\n"
            "args=sys.argv[1:]\ncache=Path(args[args.index('--cache-dir')+1])\n"
            "red, release = ") + QStringLiteral("'%1', '%2'\n").arg(red, release).toUtf8() + QByteArray(
            "for line in sys.stdin:\n"
            "    msg=json.loads(line)\n"
            "    if msg.get('cmd')=='auth_resume':\n"
            "        print(json.dumps({'event':'auth_state','state':'authenticated'}),flush=True)\n"
            "    elif msg.get('cmd')=='fetch_assets' and msg.get('tier')=='thumb':\n"
            "        while not os.path.exists(release): time.sleep(0.01)\n"
            "        for aid in msg.get('asset_ids',[]):\n"
            "            rel='thumbs/test/'+aid+'.png'\n"
            "            target=cache/rel\n"
            "            target.parent.mkdir(parents=True,exist_ok=True)\n"
            "            shutil.copy(red,str(target)+'.tmp')\n"
            "            os.replace(str(target)+'.tmp',target) # atomic, like the real sidecar\n"
            "            print(json.dumps({'event':'asset_ready','asset_id':aid,'tier':'thumb','rel_path':rel,'cache_key':'t-'+aid}),flush=True)\n"
            "    elif msg.get('cmd')=='shutdown': break\n");
        QVERIFY(writeFile(mock, script));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto seed = [&blue](const QString &data, const QString &root) {
            if (!seedCappedICloud(data, root))
                return false;
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            return !cache.ensurePreview("t-old-0", blue).isEmpty();
        };
        QVERIFY(ui.init("preview-" + QString(light ? "light" : "dark"), "en", light, seed, mock, true));
        auto *tile = ui.visibleTile("icloud|old-0");
        QVERIFY(tile);
        ui.verifyTileRenderedColor("icloud|old-0", isBluePixel, "recognizable preview while larger thumbnail is held");
        auto *sharp = named(tile, "tileThumbnail");
        QVERIFY(sharp);
        QVERIFY(sharp->property("delayedLoad").toBool());
        QTRY_COMPARE(sharp->property("status").toInt(), 2);
        const QUrl pendingSource = sharp->property("source").toUrl();
        // Preview readiness uses the same keyed notification as cache arrival.
        // It must not cancel/restart the sharp request already in flight.
        ui.backend->assetThumbReady("icloud|old-0");
        QCOMPARE(sharp->property("source").toUrl(), pendingSource);
        QVERIFY(!named(tile, "tilePhotoPlaceholder"));
        QVERIFY(ui.snapshot("waiting"));
        QVERIFY(writeFile(release, "ready"));
        QTRY_COMPARE(named(tile, "tileThumbnail")->property("status").toInt(), 1);
        QTRY_COMPARE(named(tile, "tileThumbnail")->opacity(), 1.0);
        ui.verifyTileRenderedColor("icloud|old-0", isRedPixel, "sharp thumbnail replaces the same asset preview");
        QVERIFY(ui.snapshot("ready"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void tileFocusAndSelectionRingsArePainted_data() {
        QTest::addColumn<bool>("light");
        QTest::newRow("dark") << false;
        QTest::newRow("light") << true;
    }

    // The accent ring at a tile's edge, 2 px for the focus and 3 px for the selection, with a
    // dark hairline inside it, and none of it on any other tile.
    void tileFocusAndSelectionRingsArePainted() {
        QFETCH(bool, light);
        UiHarness ui;
        QVERIFY(ui.init(QStringLiteral("tile-rings-") + (light ? "light" : "dark"), "en", light, seedMultiYearCatalog));
        const QString first = QStringLiteral("icloud|2026-12-0"), second = QStringLiteral("icloud|2026-12-1");
        const QColor photo("#208050");
        ui.verifyTileRenderedColor(first, [&](const QColor &c) { return sameColor(c, photo); }, "the first photo");
        ui.verifyTileRenderedColor(second, [&](const QColor &c) { return sameColor(c, photo); }, "the second photo");
        // The colors from the tile's left edge inwards, halfway down.
        const auto edge = [&](const QString &key) {
            QStringList colors;
            const QImage frame = grabScene(ui.window);
            auto *tile = ui.visibleTile(key);
            for (int x = 0; tile && x < 6; ++x) {
                const QPointF at = tile->mapToScene(QPointF(x + 0.5, tile->height() / 2)) * frame.devicePixelRatio();
                const QColor c = frame.pixelColor(int(at.x()), int(at.y()));
                colors << (sameColor(c, ui.theme->accent()) ? "accent" : sameColor(c, photo) ? "photo"
                           : c.lightness() < photo.lightness() / 2 ? "dark" : c.name());
            }
            return colors.join(' ');
        };
        const QString plain = "photo photo photo photo photo photo";
        const QString focused = "accent accent dark photo photo photo";
        const QString selected = "accent accent accent dark photo photo";
        ui.backend->setFocusedIndex(0);
        QTRY_COMPARE(edge(first), focused);
        QCOMPARE(edge(second), plain);
        ui.backend->toggleSelected(1);
        QTRY_COMPARE(edge(second), selected);
        QCOMPARE(edge(first), focused);
        ui.backend->toggleSelected(0); // focused and selected: drawn as selected
        QTRY_COMPARE(edge(first), selected);
        ui.backend->clearSelection();
        ui.backend->setFocusedIndex(1);
        QTRY_COMPARE(edge(first), plain);
        QCOMPARE(edge(second), focused);
    }

    // Day headers build no tiles, and a tile row reused as a header and back shows its own photos.
    void dayHeadersBuildNoTiles() {
        UiHarness ui;
        QVERIFY(ui.init("day-headers", "en", false, seedMultiYearCatalog));
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        auto *grid = named(ui.root, "gridList");
        const auto rows = [&] {
            QList<QQuickItem *> out;
            for (QQuickItem *row : grid->property("contentItem").value<QQuickItem *>()->childItems())
                if (row->property("isHeader").isValid() && row->isVisible())
                    out << row;
            return out;
        };
        const auto tilesOf = [](QQuickItem *row) {
            QList<QQuickItem *> out;
            std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                if (item->property("compositeKey").isValid())
                    out << item;
                else
                    for (QQuickItem *child : item->childItems())
                        walk(child);
            };
            walk(row);
            return out;
        };
        int headers = 0;
        for (QQuickItem *row : rows()) {
            const bool header = row->property("isHeader").toBool();
            headers += header;
            QCOMPARE(tilesOf(row).isEmpty(), header);
        }
        QVERIFY(headers > 0);

        // Column changes and scrolling turn headers into tile rows and back.
        auto *model = ui.backend->rowModel();
        auto *area = named(ui.root, "gridArea");
        QVERIFY(area);
        const auto check = [&] {
            settle(ui.window);
            for (QQuickItem *row : rows()) {
                const int shown = row->property("isHeader").toBool() ? 0 : row->property("rowTileCount").toInt();
                int visible = 0;
                for (QQuickItem *tile : tilesOf(row)) {
                    if (!tile->isVisible())
                        continue;
                    ++visible;
                    QCOMPARE(tile->property("compositeKey").toString(),
                             model->compositeKeyAt(tile->property("flatIdx").toInt()));
                }
                QCOMPARE(visible, shown);
            }
        };
        check();
        for (const int width : {760, 1280, 980}) {
            const int before = model->columns();
            ui.window->resize(width, 740);
            QTRY_VERIFY(model->columns() != before);
            check();
            for (const qreal y : {900.0, 2500.0, 0.0}) {
                grid->setProperty("contentY", grid->property("originY").toReal() + y);
                check();
            }
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // An arriving thumbnail reaches the tile that shows its photo and no other, also after the
    // view has handed that tile another photo.
    void thumbnailArrivalsReachOnlyTheirTile() {
        UiHarness ui;
        QVERIFY(ui.init("thumb-arrivals", "en", false, seedMultiYearCatalog));
        const QString key = QStringLiteral("icloud|2026-12-1");
        QTRY_VERIFY(ui.visibleTile(key));
        auto *grid = named(ui.root, "gridList");
        const auto retries = [&] {
            QStringList out;
            std::function<void(QQuickItem *)> walk = [&](QQuickItem *item) {
                if (item->property("previewRetryRev").toInt() > 0)
                    out << item->property("compositeKey").toString();
                for (QQuickItem *child : item->childItems())
                    walk(child);
            };
            walk(grid);
            return out;
        };
        // Drawn sharp, a tile has no preview up, so an arrival asks for it again.
        QTRY_COMPARE(named(ui.visibleTile(key), "tileThumbnail")->opacity(), 1.0);
        QCOMPARE(retries(), QStringList());
        emit ui.backend->assetThumbReady("icloud|not-on-screen");
        QCOMPARE(retries(), QStringList());
        emit ui.backend->assetThumbReady(key);
        QCOMPARE(retries(), QStringList{key});

        // Scrolled away: whichever photos its tile shows now, the old one's arrival is not theirs.
        grid->setProperty("contentY", grid->property("originY").toReal() + 3000);
        settle(ui.window);
        QVERIFY(!ui.visibleTile(key));
        const QStringList before = retries();
        emit ui.backend->assetThumbReady(key);
        QCOMPARE(retries(), before);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A refreshed row hands its tiles their data again. Only what differs may reach the bindings
    // that draw a tile.
    void refreshedRowsRedrawOnlyWhatChanged() {
        UiHarness ui;
        QVERIFY(ui.init("tile-refresh", "en", false, seedMultiYearCatalog));
        const QString key = QStringLiteral("icloud|2026-12-1");
        QTRY_VERIFY(ui.visibleTile(key));
        auto *tile = ui.visibleTile(key);
        auto *model = ui.backend->rowModel();
        QCOMPARE(tile->property("thumbUrl"), model->assetAt(tile->property("flatIdx").toInt()).value("thumbUrl"));

        QSignalSpy data(tile, SIGNAL(tileDataChanged()));
        QSignalSpy favorite(tile, SIGNAL(isFavoriteChanged()));
        std::vector<std::unique_ptr<QSignalSpy>> quiet;
        for (const char *signal : {SIGNAL(flatIdxChanged()), SIGNAL(compositeKeyChanged()), SIGNAL(thumbUrlChanged()),
                                   SIGNAL(isVideoChanged()), SIGNAL(isLivePhotoChanged()), SIGNAL(isNewChanged()),
                                   SIGNAL(durationTextChanged()), SIGNAL(uploadIdChanged())}) {
            quiet.push_back(std::make_unique<QSignalSpy>(tile, signal));
            QVERIFY2(quiet.back()->isValid(), signal);
        }
        quiet.push_back(std::make_unique<QSignalSpy>(named(tile, "tileThumbnail"), SIGNAL(sourceChanged(QUrl))));
        QVERIFY(quiet.back()->isValid() && data.isValid() && favorite.isValid());

        model->reformatLabels(); // refreshes every row
        QCOMPARE(data.count(), 1);
        QCOMPARE(favorite.count(), 0);
        model->setFavoriteOverride(model->locatorAt(tile->property("flatIdx").toInt()), true);
        QCOMPARE(favorite.count(), 1);
        QVERIFY(tile->property("isFavorite").toBool());
        for (const auto &spy : quiet)
            QCOMPARE(spy->count(), 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // A sort moves the sidebar's rows: every album keeps its row item and its decoded cover, and
    // only the names the rows go by follow the new order.
    void albumSortMovesRowsAndKeepsTheirCovers() {
        UiHarness ui;
        const QStringList ids{"delta", "alpha", "charlie", "bravo"};
        QVERIFY(ui.init("album-rows", "en", false, [&](const QString &data, const QString &root) {
            if (!seedMultiYearCatalog(data, root))
                return false;
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open())
                return false;
            for (int i = 0; i < ids.size(); ++i) {
                const QString cover = QStringLiteral("2026-%1-0").arg(12 - i, 2, 10, QLatin1Char('0'));
                if (!db.upsertAlbum({"icloud", ids[i], "PrimarySync", "album", ids[i], "", i, true, cover, 1})
                    || !db.replaceAlbumAssets("icloud", ids[i], {cover}))
                    return false;
            }
            return true;
        }));
        ui.backend->setAlbumSortOrder("custom");
        QTRY_COMPARE(ui.backend->userAlbums().size(), 4);
        const auto rowOf = [&](const QString &id) {
            auto *list = named(ui.root, "userAlbumsList");
            return findItem(list, [&](QQuickItem *i) { return mapProperty(i, "modelData").value("albumId") == id; });
        };
        const auto coverOf = [&](QQuickItem *row) {
            return findItem(row, [](QQuickItem *i) {
                return i->property("source").isValid() && i->property("status").isValid();
            });
        };
        QHash<QString, QQuickItem *> rows;
        QHash<QString, std::shared_ptr<QSignalSpy>> covers;
        for (const QString &id : ids) {
            rows[id] = rowOf(id);
            QVERIFY(rows[id]);
            QTRY_COMPARE(coverOf(rows[id])->property("status").toInt(), 1);
            covers[id] = std::make_shared<QSignalSpy>(coverOf(rows[id]), SIGNAL(statusChanged(QQuickImageBase::Status)));
            QVERIFY(covers[id]->isValid());
        }
        for (const QString &order : {QString("name_asc"), QString("name_desc"), QString("custom")}) {
            ui.backend->setAlbumSortOrder(order);
            settle(ui.window);
            QStringList expected = ids;
            if (order != "custom")
                std::sort(expected.begin(), expected.end());
            if (order == "name_desc")
                std::reverse(expected.begin(), expected.end());
            qreal y = -1;
            for (int i = 0; i < expected.size(); ++i) {
                QQuickItem *row = named(ui.root, "userAlbum_" + QString::number(i));
                QVERIFY(row);
                QCOMPARE(row, rows[expected[i]]);
                QVERIFY2(row->y() > y && row->height() == 34, qPrintable(order));
                y = row->y();
                QCOMPARE(covers[expected[i]]->count(), 0);
            }
        }
        // The rows still open what they name.
        click(ui.window, named(ui.root, "userAlbum_1"));
        QTRY_COMPARE(ui.backend->activeAlbumId(), ids[1]);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void gridPreviewSurvivesCorruptThumbnailAndRecovers() {
        UiHarness ui;
        QString corrupt;
        const auto seed = [&corrupt](const QString &data, const QString &root) {
            if (!seedCappedICloud(data, root))
                return false;
            // This case isolates decode failure, rather than racing a startup
            // cap pass that intentionally removes this newly reintroduced file.
            QSettings settings(QDir(data).filePath("settings.ini"), QSettings::IniFormat);
            settings.remove("cache/limit_gb");
            settings.sync();
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            corrupt = cache.storeBytes("t-old-0", chitra::CacheTier::Thumb, "jpg", "broken thumbnail");
            return !corrupt.isEmpty();
        };
        QVERIFY(ui.init("preview-corrupt", "en", false, seed));
        auto *tile = ui.visibleTile("icloud|old-0");
        QVERIFY(tile);
        auto *image = named(tile, "tileThumbnail");
        QVERIFY(image);
        QTRY_COMPARE(image->property("status").toInt(), 3); // failed sharp decode keeps the preview
        ui.verifyTileRenderedColor("icloud|old-0", isBluePixel, "preview remains after corrupt thumbnail decode");
        QVERIFY(saveSolidPng(corrupt, QColor("#d02040")));
        // The production signal for repaired/downloaded pixels; no input handler is invoked.
        ui.backend->assetThumbReady("icloud|old-0");
        QTRY_COMPARE(image->property("status").toInt(), 1);
        QTRY_COMPARE(image->opacity(), 1.0);
        ui.verifyTileRenderedColor("icloud|old-0", isRedPixel, "repaired thumbnail replaces preview");
    }

    // The same for a thumbnail that arrives while the tile is waiting: pixels that can't be
    // decoded must leave the preview alone and a later arrival must replace it (#124).
    void arrivedThumbnailThatCannotBeDecodedKeepsPreviewAndRecovers() {
        UiHarness ui;
        const QString blue = ui.dir.filePath("blue.png"), red = ui.dir.filePath("red.png");
        const QString broken = ui.dir.filePath("broken.png"), repair = ui.dir.filePath("repair");
        const QString mock = ui.dir.filePath("broken-sync");
        QVERIFY(saveSolidPng(blue, QColor("#2050d0")));
        QVERIFY(saveSolidPng(red, QColor("#d02040")));
        QVERIFY(writeFile(broken, "broken thumbnail"));
        const QByteArray script = QByteArray(
            "#!/usr/bin/env python3\nimport json, os, shutil, sys, threading, time\nfrom pathlib import Path\n"
            "args=sys.argv[1:]\ncache=Path(args[args.index('--cache-dir')+1])\n"
            "red, broken, repair = ") + QStringLiteral("'%1', '%2', '%3'\n").arg(red, broken, repair).toUtf8() + QByteArray(
            "def send(aid, pixels):\n"
            "    rel='thumbs/test/'+aid+'.png'\n"
            "    target=cache/rel\n"
            "    target.parent.mkdir(parents=True,exist_ok=True)\n"
            "    shutil.copy(pixels,str(target)+'.tmp')\n"
            "    os.replace(str(target)+'.tmp',target)\n"
            "    print(json.dumps({'event':'asset_ready','asset_id':aid,'tier':'thumb','rel_path':rel,'cache_key':'t-'+aid}),flush=True)\n"
            // Keeps reading while it waits: tiles ask one by one, in any order.
            "lock, unrepaired = threading.Lock(), []\n"
            "def mend():\n"
            "    while not os.path.exists(repair): time.sleep(0.01)\n"
            "    with lock:\n"
            "        for aid in unrepaired: send(aid, red)\n"
            "threading.Thread(target=mend, daemon=True).start()\n"
            "for line in sys.stdin:\n"
            "    msg=json.loads(line)\n"
            "    if msg.get('cmd')=='auth_resume':\n"
            "        print(json.dumps({'event':'auth_state','state':'authenticated'}),flush=True)\n"
            "    elif msg.get('cmd')=='fetch_assets' and msg.get('tier')=='thumb':\n"
            "        with lock:\n"
            "            for aid in msg.get('asset_ids',[]):\n"
            "                repaired=os.path.exists(repair)\n"
            "                send(aid, red if repaired else broken)\n"
            "                if not repaired: unrepaired.append(aid)\n"
            "    elif msg.get('cmd')=='shutdown': break\n");
        QVERIFY(writeFile(mock, script));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto seed = [&blue](const QString &data, const QString &root) {
            if (!seedCappedICloud(data, root))
                return false;
            QSettings settings(QDir(data).filePath("settings.ini"), QSettings::IniFormat);
            settings.remove("cache/limit_gb"); // the cap would remove the repaired file again
            settings.sync();
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            return !cache.ensurePreview("t-old-0", blue).isEmpty();
        };
        QVERIFY(ui.init("preview-broken-arrival", "en", false, seed, mock, true));
        auto *tile = ui.visibleTile("icloud|old-0");
        QVERIFY(tile);
        auto *image = named(tile, "tileThumbnail");
        QVERIFY(image);
        QTRY_COMPARE(image->property("status").toInt(), 3);
        ui.verifyTileRenderedColor("icloud|old-0", isBluePixel, "preview remains after a broken thumbnail arrives");
        QVERIFY(writeFile(repair, "ready"));
        QTRY_COMPARE(image->property("status").toInt(), 1);
        QTRY_COMPARE(image->opacity(), 1.0);
        ui.verifyTileRenderedColor("icloud|old-0", isRedPixel, "the next arrival replaces the preview");
    }

    void compressedYearKeepsPreviewOffline() {
        UiHarness ui;
        QVERIFY(ui.init("preview-years-offline", "en", false, seedCappedICloud));
        click(ui.window, named(ui.root, "granularity_years"));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("years"));
        auto *card = named(ui.root, "yearCard_2015");
        QTRY_VERIFY(card != nullptr);
        auto *hero = findItem(card, [](QQuickItem *item) {
            return item->property("compositeKey").toString().startsWith("icloud|old-");
        });
        QVERIFY(hero);
        QTRY_VERIFY(named(hero, "heroPreview"));
        auto *preview = named(hero, "heroPreview");
        QTRY_VERIFY(preview->property("hasPreview").toBool());
        ui.window->update();
        QTest::qWait(50);
        const QImage frame = grabScene(ui.window);
        const QPointF point = hero->mapToScene(QPointF(hero->width() / 2, hero->height() / 2));
        const QPoint pixel = (point * frame.devicePixelRatio()).toPoint();
        QVERIFY(frame.rect().contains(pixel));
        QVERIFY(isBluePixel(frame.pixelColor(pixel)));
    }

    // Offline: an evicted thumbnail retains its known preview pixels, with no retry loop.
    void thumbnailCapOfflineKeepsPreviewWithoutRetrying() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("thumbnail-cap-offline", "en", false, seedCappedICloud));
        ui.verifyTileRenderedColor("icloud|new-0", isGreenPixel, "kept 2026 thumbnail, offline");

        auto failures = [&] {
            int n = 0;
            for (const QString &line : ui.backend->debugLogs())
                n += line.contains("Download failed (icloud|old-") ? 1 : 0;
            return n;
        };
        for (int i = 0; i < 4; ++i) {
            const QString key = QString("icloud|old-%1").arg(i);
            QTRY_VERIFY(ui.visibleTile(key) != nullptr);
            auto *tile = ui.visibleTile(key);
            auto *image = named(tile, "tileThumbnail");
            QVERIFY(image);
            QTRY_COMPARE(image->property("status").toInt(), 3); // sharp image is unavailable
            ui.verifyTileRenderedColor(key, isBluePixel, "retained preview survives offline thumbnail miss");
            QVERIFY(!named(tile, "tilePhotoPlaceholder"));
        }
        // Each tile asks while the initial layout settles (on offscreen at most twice as
        // sourceSize settles once; on a live tiling compositor the window may animate across
        // several configure widths on map), then never again.
        QTRY_VERIFY(failures() >= 4);
        QTest::qWait(500);
        const int settled = failures();
        const int maxInitialSettled = isOffscreenPlatform() ? 8 : 40;
        QVERIFY2(settled <= maxInitialSettled, qPrintable(QString::number(settled)));
        const int warningsAfter = ui.warnings.size();
        QTest::qWait(1500);
        QCOMPARE(failures(), settled); // no retry loop
        QCOMPARE(ui.warnings.size(), warningsAfter);
        for (const QString &warning : std::as_const(ui.warnings))
            QVERIFY2(warning.contains("Photo not cached while offline."), qPrintable(warning));
    }

    // 7. Large-library scale fixture (release / CHITRA_QA_SCALE=1):
    //    25,000 items across 120 uneven months (~5,000+ mixed-height ListView rows).
    //    Verifies scrubber accuracy across distant months and Favorites view without drift.
    void largeLibraryScrubberScale() {
        if (qEnvironmentVariable("CHITRA_QA_MATRIX") != QLatin1String("full")
            && qEnvironmentVariable("CHITRA_QA_SCALE") != QLatin1String("1")) {
            QSKIP("Large-library scale UI fixture runs in release profile (CHITRA_QA_MATRIX=full or CHITRA_QA_SCALE=1)");
        }

        auto seedLargeCatalog = [](const QString &dataDir, const QString &rootDir) {
            const QString greenPath = QDir(rootDir).filePath("green.png");
            const QString redPath = QDir(rootDir).filePath("red.png");
            const QString bluePath = QDir(rootDir).filePath("blue.png");
            const QString yellowPath = QDir(rootDir).filePath("yellow.png");
            if (!saveSolidPng(greenPath, QColor("#208050"))
                || !saveSolidPng(redPath, QColor("#d02040"))
                || !saveSolidPng(bluePath, QColor("#2050d0"))
                || !saveSolidPng(yellowPath, QColor("#e0c020")))
                return false;

            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::SourceInfo source;
            source.sourceId = "icloud";
            source.kind = "icloud";
            source.label = "Scale 25k";
            source.configJson = "{}";
            if (!db.upsertSource(source))
                return false;

            // 25,000 uneven items spanning 2017-01 through 2026-12 (120 months):
            // mix of dense trip bursts (60-90 items on one day) and sparse 1-3 item days.
            QVector<chitra::LightAsset> assets;
            assets.reserve(25000);
            int remaining = 25000;
            QDate month(2017, 1, 1);
            for (int m = 0; m < 120 && remaining > 0; ++m, month = month.addMonths(1)) {
                const int monthsLeft = 120 - m;
                const int baseTarget = (m % 5 == 0) ? 310 : ((m % 3 == 0) ? 140 : 195);
                const int countForMonth = (monthsLeft == 1) ? remaining : qMin(remaining - (monthsLeft - 1) * 10, baseTarget);
                QString path = greenPath;
                if (month.year() == 2019 && month.month() == 3)
                    path = redPath;
                else if (month.year() == 2022 && month.month() == 8)
                    path = bluePath;
                else if (month.year() == 2017 && month.month() == 11)
                    path = yellowPath;

                const QString prefix = month.toString("yyyy-MM");
                for (int i = 0; i < countForMonth; ++i) {
                    // Uneven day distribution: first 40% burst on day 22, rest spread across days 1..20.
                    const int day = (i < countForMonth * 2 / 5) ? 22 : (1 + (i % 20));
                    const QDate d(month.year(), month.month(), day);
                    chitra::LightAsset a;
                    a.sourceId = source.sourceId;
                    a.assetId = prefix + "-" + QString::number(i);
                    a.filename = a.assetId + ".png";
                    a.thumbChecksum = QFileInfo(path).completeBaseName(); // one cached thumbnail per color
                    a.localDay = d.year() * 10000 + d.month() * 100 + d.day();
                    a.captureEpochMs = QDateTime(d, QTime(18, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000LL;
                    a.flags = (i % 10 == 0) ? chitra::FlagFavorite : chitra::FlagNone;
                    a.width = 96;
                    a.height = 72;
                    assets.push_back(a);
                }
                remaining -= countForMonth;
            }
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            for (const QString &path : {greenPath, redPath, bluePath, yellowPath})
                if (cache.storeBytes(QFileInfo(path).completeBaseName(), chitra::CacheTier::Thumb, "png", fixtures::readFile(path)).isEmpty())
                    return false;
            return fixtures::seedAssets(db, source.sourceId, assets);
        };

        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("scale-25k", "en", false, seedLargeCatalog));
        QCOMPARE(ui.backend->totalCount(), 25000);
        QVERIFY2(ui.backend->rowModel()->rowCount() > 4000,
                 qPrintable(QStringLiteral("Expected >4000 mixed-height rows, got %1").arg(ui.backend->rowModel()->rowCount())));

        struct Target {
            int year;
            int month;
            const char *assetId;
            std::function<bool(const QColor &)> colorCheck;
            const char *label;
        };
        const QList<Target> targets = {
            {2019, 3, "icloud|2019-03-0", isRedPixel, "2019-03 red"},
            {2022, 8, "icloud|2022-08-0", isBluePixel, "2022-08 blue"},
            {2017, 11, "icloud|2017-11-0", isYellowPixel, "2017-11 yellow"},
        };

        for (const auto &t : targets) {
            auto *monthItem = ui.scrollScrubberToMonth(t.year, t.month);
            QVERIFY2(monthItem != nullptr, qPrintable(QStringLiteral("Scrubber missing %1").arg(t.label)));
            QElapsedTimer jumpTimer;
            jumpTimer.start();
            click(ui.window, monthItem);
            ui.verifyTileRenderedColor(QString::fromLatin1(t.assetId), t.colorCheck, QString::fromLatin1(t.label));
            QVERIFY2(jumpTimer.elapsed() < 4000,
                     qPrintable(QStringLiteral("Jump to %1 took %2ms").arg(t.label).arg(jumpTimer.elapsed())));
        }
        QVERIFY(ui.snapshot("2017-11"));

        // Switch to Favorites (~2,500 items) and verify March 2019 scrubber jump still hits red tile.
        click(ui.window, named(ui.root, "navFavorites"));
        // The grid keeps the old view until the new one has loaded, which drops a jump made before then.
        QVERIFY(ui.backend->favoritesCount() >= 2400);
        QTRY_COMPARE(ui.backend->totalCount(), ui.backend->favoritesCount());
        auto *favMarch = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(favMarch);
        click(ui.window, favMarch);
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "Scale Favorites March 2019 red");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Found during F0.7 QA: when a view switch moved the month count across 1, the scrubber's
    // width changed the column count, setColumns re-emitted the buckets (they carry rows), and
    // the timeline's visibility, which read them, re-triggered the width: QML logged a binding
    // loop. Opening a one-month album does the same. Visibility now reads the bucket counts,
    // which a column change never touches.
    void scrubberHasNoBindingLoopWhenMonthCountCrossesOne() {
        UiHarness ui;
        QVERIFY(ui.init("scrubber-loop", "en", false, [](const QString &dataDir, const QString &) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::SourceInfo icloud;
            icloud.sourceId = "icloud";
            icloud.kind = "icloud";
            icloud.label = "iCloud Photos";
            if (!db.upsertSource(icloud))
                return false;
            QVector<chitra::LightAsset> assets;
            for (int i = 0; i < 6; ++i) {
                chitra::LightAsset a;
                a.sourceId = icloud.sourceId;
                a.assetId = QString("loop-%1").arg(i);
                a.filename = a.assetId + ".HEIC";
                const QDate day = i < 3 ? QDate(2026, 12, 5) : QDate(2026, 11, 5);
                a.localDay = day.year() * 10000 + day.month() * 100 + day.day();
                a.captureEpochMs = QDateTime(day, QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000;
                a.flags = (i == 0) ? chitra::FlagFavorite : chitra::FlagNone;
                a.width = 96;
                a.height = 72;
                assets.push_back(a);
            }
            return fixtures::seedAssets(db, icloud.sourceId, assets);
        }));
        QCOMPARE(ui.backend->rowModel()->dateBuckets().size(), 2);

        click(ui.window, named(ui.root, "navFavorites"));
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QCOMPARE(ui.backend->rowModel()->dateBuckets().size(), 1);
        click(ui.window, named(ui.root, "navAll"));
        QTRY_COMPARE(ui.backend->totalCount(), 6);

        // The photos have no cached thumbnails and sync is off: those image errors are expected.
        for (const QString &warning : std::as_const(ui.warnings))
            QVERIFY2(warning.contains("Photo not cached while offline."), qPrintable(warning));
    }

    // 7. In-app video & Live Photo playback: lazy Loader, play/pause/mute/frame-step, offline fallback,
    //    Live Photo button + Shift+Space + auto-return on end-of-clip + press-and-hold.
    void videoStreamsBeforeCompleteDownloadAndShowsBuffering() {
        UiHarness ui;
        const QString clip = ui.dir.filePath("medium.mp4");
        QProcess encode;
        encode.start(QStandardPaths::findExecutable("ffmpeg"), {"-y", "-loglevel", "error", "-f", "lavfi",
                     "-i", "color=c=0x20d040:s=160x120:r=15:d=10", "-c:v", "mpeg4", "-movflags", "+faststart", clip});
        QVERIFY(encode.waitForFinished(15000));
        QCOMPARE(encode.exitCode(), 0);
        {
            QFile file(clip);
            QVERIFY(file.open(QIODevice::Append));
            // A valid free box makes the resource large while keeping known pixels cheap.
            QVERIFY(file.write(QByteArray::fromHex("0100000866726565")) == 8);
            QCOMPARE(file.write(QByteArray(16 * 1024 * 1024, '\0')), 16 * 1024 * 1024);
        }
        const QString start = ui.dir.filePath("start");
        const QString finish = ui.dir.filePath("finish");
        const QString counter = ui.dir.filePath("bytes");
        const QString mock = ui.dir.filePath("stream-sync");
        const QString helper = QFINDTESTDATA("../tests/stream_sidecar.py");
        QVERIFY(!helper.isEmpty());
        const QByteArray script = QStringLiteral(
            "#!/usr/bin/env python3\nimport runpy, sys\n"
            "sys.argv += ['--clip', '%1', '--counter', '%2', '--start', '%3', '--finish', '%4']\n"
            "runpy.run_path('%5', run_name='__main__')\n").arg(clip, counter, start, finish, helper).toUtf8();
        QVERIFY(writeFile(mock, script));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY(ui.init("streamed-video", "en", false, [&](const QString &data, const QString &root) {
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud", "{}", 0, 0}))
                return false;
            chitra::LightAsset asset;
            asset.sourceId = "icloud"; asset.assetId = "stream"; asset.filename = "SYNTHETIC.MOV";
            asset.captureEpochMs = 1796800004000LL; asset.localDay = 20261209;
            asset.width = 160; asset.height = 120; asset.flags = chitra::FlagVideo; asset.thumbChecksum = "poster";
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            QImage poster(160, 120, QImage::Format_RGB32); poster.fill(QColor("#2060c8"));
            QByteArray bytes; QBuffer buffer(&bytes); buffer.open(QIODevice::WriteOnly); poster.save(&buffer, "PNG");
            return fixtures::seedAssets(db, "icloud", {asset})
                && !cache.storeBytes("poster", chitra::CacheTier::Thumb, "png", bytes).isEmpty()
                && !cache.storeBytes("icloud|stream", chitra::CacheTier::Display, "png", bytes).isEmpty();
        }, mock, true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(ui.visibleTile("icloud|stream"));
        doubleClick(ui.window, ui.visibleTile("icloud|stream"));
        QTRY_VERIFY(ui.backend->viewerMediaUrl().startsWith("http://127.0.0.1:"));
        QQuickItem *player = nullptr;
        QTRY_VERIFY((player = named(ui.root, "videoPlayerView")));
        // Buffering uses the single unified corner status pill above video controls, not a duplicate pill.
        QVERIFY(!named(player, "videoBufferingStatus"));
        auto *canvas = named(ui.root, "viewerCanvas");
        auto *pill = named(ui.root, "viewerMediaStatusPill");
        auto *label = named(ui.root, "viewerMediaStatusLabel");
        auto *controlsBar = named(player, "videoControlsBar");
        QVERIFY(canvas && pill && label && controlsBar);
        QTRY_VERIFY(pill->isVisible());
        QTRY_VERIFY(label->property("text").toString().contains(QStringLiteral("Buffering")));
        settle(ui.window);
        const QRectF canvasRect = canvas->mapRectToScene(canvas->boundingRect());
        const QRectF pillRect = pill->mapRectToScene(pill->boundingRect());
        const QRectF controlsRect = controlsBar->mapRectToScene(controlsBar->boundingRect());
        QVERIFY2(pillRect.left() > canvasRect.center().x() && pillRect.bottom() <= controlsRect.top(),
                 qPrintable(QString("pill %1,%2 %3x%4 vs controls top %5")
                                .arg(pillRect.x()).arg(pillRect.y()).arg(pillRect.width())
                                .arg(pillRect.height()).arg(controlsRect.top())));
        QVERIFY(!pillRect.intersects(controlsRect));
        QVERIFY(!pillRect.contains(canvasRect.center()));
        QVERIFY(!player->property("showingFrame").toBool());
        QVERIFY(writeFile(start, "ready"));
        QTRY_VERIFY_WITH_TIMEOUT(player->property("positionMs").toInt() > 0, 10000);
        QTRY_VERIFY(player->property("showingFrame").toBool());
        QTRY_VERIFY(!pill->isVisible());
        QFile bytesFile(counter); QVERIFY(bytesFile.open(QIODevice::ReadOnly));
        qint64 transferred = 0;
        for (const auto &line : bytesFile.readAll().split('\n')) transferred += line.toLongLong();
        QVERIFY(transferred > 0 && transferred < QFileInfo(clip).size());
        auto showsGreen = [&](QQuickItem *view) {
            auto *output = named(view, "videoOutput");
            if (!output)
                return false;
            const QPointF center = output->mapToScene(QPointF(output->width() / 2, output->height() / 2));
            const QImage frame = grabScene(ui.window);
            return isGreenPixel(frame.pixelColor((center * frame.devicePixelRatio()).toPoint()));
        };
        if (!isOffscreenPlatform()) {
            QTRY_VERIFY_WITH_TIMEOUT(showsGreen(player), 5000);
            QVERIFY(ui.snapshot("first-frame"));
        }

        // Closing before the download is complete leaves nothing in the cache. The sidecar marks
        // close_video as handled with a later event on the same pipe.
        const QString videos = ui.dir.filePath("cache/videos");
        auto cachedFiles = [&] {
            QStringList found;
            QDirIterator it(videos, QDir::Files | QDir::Hidden | QDir::NoDotAndDotDot, QDirIterator::Subdirectories);
            while (it.hasNext())
                found << it.next();
            return found;
        };
        QTest::keyClick(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QTRY_COMPARE(ui.backend->syncSynced(), 50);
        QVERIFY2(cachedFiles().isEmpty(), qPrintable(cachedFiles().join(", ")));

        // Reopen: it streams again. Seek ahead, then let the download finish while it plays.
        doubleClick(ui.window, ui.visibleTile("icloud|stream"));
        QTRY_VERIFY(ui.backend->viewerMediaUrl().startsWith("http://127.0.0.1:"));
        const QString streamUrl = ui.backend->viewerMediaUrl();
        QTRY_VERIFY((player = named(ui.root, "videoPlayerView")));
        QTRY_VERIFY_WITH_TIMEOUT(player->property("positionMs").toInt() > 0, 10000);
        QVERIFY(QMetaObject::invokeMethod(player, "seekBy", Q_ARG(QVariant, QVariant(3000))));
        QTRY_VERIFY(player->property("positionMs").toInt() >= 3000);
        QVERIFY(!QFileInfo::exists(ui.dir.filePath("cache/videos/stream.mp4")));
        QVERIFY(writeFile(finish, "ready"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->syncSynced(), 77, 15000); // after the app handled asset_ready
        QCOMPARE(QFileInfo(ui.dir.filePath("cache/videos/stream.mp4")).size(), QFileInfo(clip).size());
        // Playback was neither restarted nor swapped to the file.
        QCOMPARE(ui.backend->viewerMediaUrl(), streamUrl);
        QCOMPARE(named(ui.root, "videoPlayerView"), player);
        QCOMPARE(player->property("mediaSource").toUrl().toString(), streamUrl);
        QVERIFY(player->property("positionMs").toInt() >= 3000);

        // The next open plays the cached file and asks the sidecar for nothing.
        QTest::keyClick(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        doubleClick(ui.window, ui.visibleTile("icloud|stream"));
        QTRY_VERIFY(ui.backend->viewerMediaUrl().startsWith("file:"));
        QVERIFY(ui.backend->viewerMediaUrl().endsWith("/cache/videos/stream.mp4"));
        QTRY_VERIFY((player = named(ui.root, "videoPlayerView")));
        QTRY_VERIFY_WITH_TIMEOUT(player->property("positionMs").toInt() > 0, 10000);
        QTRY_VERIFY(player->property("showingFrame").toBool());
        if (!isOffscreenPlatform())
            QTRY_VERIFY_WITH_TIMEOUT(showsGreen(player), 5000);
        // sync_start is answered with 100 + the open_video commands received so far (two).
        ui.backend->refreshNow();
        QTRY_COMPARE(ui.backend->syncSynced(), 102);
    }

    void videoAndLivePhotoViewerPlayback() {
        const QString ffmpegBin = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
        QVERIFY2(!ffmpegBin.isEmpty(), "ffmpeg is required (dependency of qt6-multimedia-ffmpeg)");

        auto makeTestMp4 = [&](const QString &outPath, const QString &colorHex, const QString &durationSec,
                               const QString &size) {
            QProcess p;
            p.start(ffmpegBin, {
                QStringLiteral("-y"),
                QStringLiteral("-loglevel"), QStringLiteral("error"),
                QStringLiteral("-f"), QStringLiteral("lavfi"),
                QStringLiteral("-i"), QStringLiteral("color=c=%1:s=%2:r=15:d=%3").arg(colorHex, size, durationSec),
                QStringLiteral("-c:v"), QStringLiteral("mpeg4"),
                QStringLiteral("-pix_fmt"), QStringLiteral("yuv420p"),
                QStringLiteral("-movflags"), QStringLiteral("+faststart"),
                outPath,
            });
            return p.waitForFinished(15000) && p.exitStatus() == QProcess::NormalExit && p.exitCode() == 0
                && QFileInfo(outPath).size() > 0;
        };

        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });

        const QString vidMp4Path = ui.dir.filePath("sample_video.mp4");
        const QString liveMp4Path = ui.dir.filePath("sample_live.mp4");
        QVERIFY(makeTestMp4(vidMp4Path, QStringLiteral("0x1e88e5"), QStringLiteral("3.0"), QStringLiteral("160x120")));
        // Real motion clips are often cropped differently from their still: square clip, 4:3 still.
        QVERIFY(makeTestMp4(liveMp4Path, QStringLiteral("0xd81b60"), QStringLiteral("2.0"), QStringLiteral("120x120")));

        QFile vidFile(vidMp4Path);
        QVERIFY(vidFile.open(QIODevice::ReadOnly));
        const QByteArray vidBytes = vidFile.readAll();
        QFile liveFile(liveMp4Path);
        QVERIFY(liveFile.open(QIODevice::ReadOnly));
        const QByteArray liveBytes = liveFile.readAll();

        QVERIFY(ui.init("video-live-playback", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            chitra::SourceInfo icloud{"icloud", "icloud", "iCloud Photos", "{}", 0, 0};
            if (!db.upsertSource(icloud))
                return false;

            auto solidPngBytes = [](const QColor &c) {
                QImage img(160, 120, QImage::Format_RGB32);
                img.fill(c);
                QByteArray bytes;
                QBuffer buf(&bytes);
                buf.open(QIODevice::WriteOnly);
                img.save(&buf, "PNG");
                return bytes;
            };
            const QByteArray posterBlue = solidPngBytes(QColor("#2060c8"));
            const QByteArray posterRed = solidPngBytes(QColor("#c83030"));
            const QByteArray liveGreen = solidPngBytes(QColor("#2e8b57"));
            const QByteArray stillAmber = solidPngBytes(QColor("#c88a20"));

            QVector<chitra::LightAsset> assets;
            auto addCloud = [&](const QString &id, const QString &name, qint64 ts, quint8 flags,
                                const QByteArray &imgBytes, const QByteArray *videoClip) -> bool {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = id;
                a.filename = name;
                a.captureEpochMs = ts;
                a.localDay = 20261209;
                a.width = 160;
                a.height = 120;
                a.flags = flags;
                a.thumbChecksum = "th_" + id;
                assets.push_back(a);
                if (cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", imgBytes).isEmpty())
                    return false;
                if (cache.storeBytes(a.compositeKey(), chitra::CacheTier::Display, "png", imgBytes).isEmpty())
                    return false;
                if (videoClip && cache.storeBytes(a.compositeKey(), chitra::CacheTier::Video, "mp4", *videoClip).isEmpty())
                    return false;
                return true;
            };

            if (!addCloud("vid-cached", "CLIP_01.MP4", 1796800004000LL, chitra::FlagVideo, posterBlue, &vidBytes))
                return false;
            if (!addCloud("vid-offline", "OFFLINE_02.MOV", 1796800003000LL, chitra::FlagVideo, posterRed, nullptr))
                return false;
            if (!addCloud("live-cached", "LIVE_03.HEIC", 1796800002000LL, chitra::FlagLivePhoto, liveGreen, &liveBytes))
                return false;
            if (!addCloud("still-04", "STILL_04.JPG", 1796800001000LL, chitra::FlagNone, stillAmber, nullptr))
                return false;
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;

            sqlite3 *raw = nullptr;
            if (sqlite3_open(QDir(dataDir).filePath("catalog.db").toUtf8().constData(), &raw) != SQLITE_OK)
                return false;
            const int rc = sqlite3_exec(raw, "UPDATE assets SET is_live_photo = 1 WHERE asset_id = 'live-cached';",
                                        nullptr, nullptr, nullptr);
            sqlite3_close(raw);
            return rc == SQLITE_OK;
        }));

        // Before opening any video/Live Photo, the QtMultimedia Loader MUST stay inactive (zero startup cost).
        auto *loader = named(ui.root, "videoPlayerLoader");
        QVERIFY(loader);
        QVERIFY(!loader->property("active").toBool());

        // 1. Open cached video (index 0) via real double-click on the grid tile.
        QTRY_VERIFY(ui.visibleTile("icloud|vid-cached") != nullptr);
        doubleClick(ui.window, ui.visibleTile("icloud|vid-cached"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("vid-cached"));
        QTRY_VERIFY(loader->property("active").toBool());

        QQuickItem *playerView = nullptr;
        QTRY_VERIFY((playerView = named(ui.root, "videoPlayerView")) != nullptr);
        QTRY_VERIFY_WITH_TIMEOUT(playerView->property("playing").toBool(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(playerView->property("durationMs").toInt() > 0, 5000);
        QTRY_VERIFY_WITH_TIMEOUT(playerView->property("frameReady").toBool(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(playerView->property("positionMs").toInt() > 0, 5000);

        auto *controlsBar = named(playerView, "videoControlsBar");
        auto *playPauseBtn = named(playerView, "videoPlayPauseButton");
        auto *seekSlider = named(playerView, "videoSeekSlider");
        auto *muteBtn = named(playerView, "videoMuteButton");
        QVERIFY(controlsBar && controlsBar->isVisible() && inViewport(controlsBar, ui.root));
        QVERIFY(playPauseBtn && playPauseBtn->isVisible() && inViewport(playPauseBtn, ui.root));
        QVERIFY(seekSlider && seekSlider->isVisible() && inViewport(seekSlider, ui.root));
        QVERIFY(muteBtn && muteBtn->isVisible() && inViewport(muteBtn, ui.root));
        QVERIFY(ui.snapshot("video-viewer"));

        // Space pauses and resumes video playback (does NOT close the viewer!).
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(playerView->property("paused").toBool());
        QVERIFY(ui.backend->viewerOpen());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(playerView->property("playing").toBool());

        // M mutes, clicking Mute button unmutes.
        QVERIFY(!playerView->property("muted").toBool());
        pressChar(ui.window, 'M');
        QTRY_VERIFY(playerView->property("muted").toBool());
        click(ui.window, muteBtn);
        QTRY_VERIFY(!playerView->property("muted").toBool());

        // '.' pauses and steps a frame forward.
        const int beforeStep = playerView->property("positionMs").toInt();
        pressChar(ui.window, '.');
        QTRY_VERIFY(playerView->property("paused").toBool());
        QVERIFY(playerView->property("positionMs").toInt() >= beforeStep);

        // 2. Step to offline uncached video (index 1): Loader unloads, non-blocking status pill + Retry appear.
        click(ui.window, named(ui.root, "viewerNextButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("vid-offline"));
        QTRY_VERIFY(!loader->property("active").toBool());
        auto *statusPill = named(ui.root, "viewerMediaStatusPill");
        auto *retryBtn = named(ui.root, "viewerMediaRetryButton");
        QVERIFY(statusPill && statusPill->isVisible() && inViewport(statusPill, ui.root));
        QVERIFY(retryBtn && retryBtn->isVisible() && inViewport(retryBtn, ui.root));
        auto *viewerImg = named(ui.root, "viewerImage");
        QVERIFY(viewerImg);
        QTRY_COMPARE(viewerImg->property("status").toInt(), 1);

        // 3. Step to cached Live Photo (index 2): Loader stays inactive until user triggers playback.
        click(ui.window, named(ui.root, "viewerNextButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("live-cached"));
        QVERIFY(!loader->property("active").toBool());
        QVERIFY(!ui.backend->viewerLivePlaying());
        auto *liveBtn = named(ui.root, "viewerLiveButton");
        QVERIFY(liveBtn && liveBtn->isVisible() && inViewport(liveBtn, ui.root));
        QTRY_COMPARE(viewerImg->property("status").toInt(), 1);
        QVERIFY(ui.snapshot("live-photo-still"));

        // Click LIVE button -> plays the 2 s Live Photo clip, then automatically returns to still on end.
        click(ui.window, liveBtn);
        QTRY_VERIFY(ui.backend->viewerLivePlaying());
        QTRY_VERIFY(loader->property("active").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->viewerLivePlaying(), 5000);
        QTRY_VERIFY(!loader->property("active").toBool());

        // Shift+Space triggers Live Photo playback as well.
        QTest::keyClick(ui.window, Qt::Key_Space, Qt::ShiftModifier);
        QTRY_VERIFY(ui.backend->viewerLivePlaying());
        QTRY_VERIFY(loader->property("active").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->viewerLivePlaying(), 5000);

        // Press-and-hold on viewerLiveHoldArea starts Live Photo playback and stops on release.
        auto *holdArea = named(ui.root, "viewerLiveHoldArea");
        QVERIFY(holdArea);
        const QPoint center = holdArea->mapToScene(QPointF(holdArea->width() / 2.0, holdArea->height() / 2.0)).toPoint();
        // A point inside the still but left of the square clip once both are fitted to the viewer.
        auto *zoom = named(ui.root, "viewerZoom");
        QVERIFY(zoom);
        const qreal fit = zoom->property("zoomScale").toReal();
        const QPoint stillEdge = zoom->mapToScene(QPointF(zoom->property("originX").toReal() + 8 * fit,
                                                          zoom->property("originY").toReal() + 30 * fit)).toPoint();
        auto pixel = [&](const QPoint &at) {
            const QImage frame = grabScene(ui.window);
            return frame.pixelColor(at * frame.devicePixelRatio());
        };
        auto isStill = [](const QColor &c) { return c.green() > 110 && c.red() < 80 && c.blue() < 120; };
        QTRY_VERIFY(isStill(pixel(stillEdge)));

        QTest::mousePress(ui.window, Qt::LeftButton, Qt::NoModifier, center);
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->viewerLivePlaying(), 1500);
        // While the clip plays, nothing of the still may frame it. (The offscreen renderer draws
        // no video frames, so the oracle is that the still's pixels are gone.)
        QTRY_VERIFY_WITH_TIMEOUT(!isStill(pixel(stillEdge)), 1500);
        QVERIFY(ui.snapshot("live-photo-playing"));
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, center);
        QTRY_VERIFY(!ui.backend->viewerLivePlaying());
        QTRY_VERIFY(!loader->property("active").toBool());
        QTRY_VERIFY(isStill(pixel(stillEdge)));

        // 4. Step to plain still photo (index 3) and close viewer with Space (still quick-look close works!).
        click(ui.window, named(ui.root, "viewerNextButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("still-04"));
        QVERIFY(!liveBtn->isVisible());
        QVERIFY(!loader->property("active").toBool());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QVERIFY(!loader->property("active").toBool());

        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #50: the media player must not outlive the viewer. After a video or a Live Photo clip,
    // closing the viewer or stepping to a still leaves no player object and no decoder threads,
    // and playback still works on the next open. (Memory is not asserted; see the loop.)
    void videoPlayerIsReleasedAfterViewer() {
        const QString ffmpegBin = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
        QVERIFY2(!ffmpegBin.isEmpty(), "ffmpeg is required (dependency of qt6-multimedia-ffmpeg)");

        UiHarness ui;
        const QString mp4Path = ui.dir.filePath("clip.mp4");
        {
            QProcess p;
            p.start(ffmpegBin, {"-y", "-loglevel", "error", "-f", "lavfi", "-i",
                                "color=c=0x1e88e5:s=160x120:r=15:d=2.0", "-c:v", "mpeg4",
                                "-pix_fmt", "yuv420p", "-movflags", "+faststart", mp4Path});
            QVERIFY(p.waitForFinished(15000) && p.exitCode() == 0);
        }
        QFile clip(mp4Path);
        QVERIFY(clip.open(QIODevice::ReadOnly));
        const QByteArray clipBytes = clip.readAll();

        QVERIFY(ui.init("video-released", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            if (!db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            QImage img(160, 120, QImage::Format_RGB32);
            img.fill(QColor("#2060c8"));
            QByteArray png;
            QBuffer buf(&png);
            buf.open(QIODevice::WriteOnly);
            img.save(&buf, "PNG");

            QVector<chitra::LightAsset> assets;
            const struct { const char *id; quint8 flags; bool clipCached; } rows[] = {
                {"vid", chitra::FlagVideo, true},
                {"live", chitra::FlagLivePhoto, true},
                {"still", chitra::FlagNone, false},
            };
            qint64 ts = 1796800004000LL;
            for (const auto &r : rows) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = r.id;
                a.filename = QString("%1.X").arg(r.id);
                a.captureEpochMs = ts -= 1000;
                a.localDay = 20261209;
                a.width = 160;
                a.height = 120;
                a.flags = r.flags;
                a.thumbChecksum = QString("th_") + r.id;
                assets.push_back(a);
                if (cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", png).isEmpty()
                    || cache.storeBytes(a.compositeKey(), chitra::CacheTier::Display, "png", png).isEmpty()
                    || (r.clipCached
                        && cache.storeBytes(a.compositeKey(), chitra::CacheTier::Video, "mp4", clipBytes).isEmpty()))
                    return false;
            }
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            sqlite3 *raw = nullptr;
            if (sqlite3_open(QDir(dataDir).filePath("catalog.db").toUtf8().constData(), &raw) != SQLITE_OK)
                return false;
            const int rc = sqlite3_exec(raw, "UPDATE assets SET is_live_photo = 1 WHERE asset_id = 'live';",
                                        nullptr, nullptr, nullptr);
            sqlite3_close(raw);
            return rc == SQLITE_OK;
        }));

        // Threads of the Qt FFmpeg media backend: QFFmpeg::Demuxe/Stream/VideoR and the codec's
        // "av:<codec>:..." workers. libcuda's own event thread ("cuda0000...") and PipeWire's are
        // not counted: the driver and audio libraries start them on first use and keep them for
        // the life of the process, whatever Chitra does.
        auto mediaThreads = [] {
            QStringList names;
            const auto tasks = QDir("/proc/self/task").entryList(QDir::Dirs | QDir::NoDotAndDotDot);
            for (const QString &t : tasks) {
                QFile f("/proc/self/task/" + t + "/comm");
                if (f.open(QIODevice::ReadOnly)) {
                    const QString n = QString::fromUtf8(f.readAll()).trimmed();
                    if (n.startsWith("QFFmpeg") || n.startsWith("av:"))
                        names << n;
                }
            }
            return names;
        };
        // named() sees only visual items, so the MediaPlayer is tracked by pointer instead.
        QPointer<QObject> player;
        auto released = [&] {
            return player.isNull() && !named(ui.root, "videoPlayerView")
                && !named(ui.root, "videoPlayerLoader")->property("item").value<QObject *>()
                && !named(ui.root, "videoPlayerLoader")->property("active").toBool();
        };
        QTRY_VERIFY(ui.visibleTile("icloud|vid") != nullptr);
        auto *loader = named(ui.root, "videoPlayerLoader");
        QVERIFY(loader && released());

        auto play = [&](int index, bool live) {
            ui.backend->openViewer(index);
            QTRY_VERIFY(ui.backend->viewerOpen());
            if (live) {
                ui.backend->startLivePhotoPlayback();
                QTRY_VERIFY(ui.backend->viewerLivePlaying());
            }
            QTRY_VERIFY(loader->property("active").toBool());
            QQuickItem *view = nullptr;
            QTRY_VERIFY((view = named(ui.root, "videoPlayerView")) != nullptr);
            player = view->findChild<QObject *>("mediaPlayer");
            QVERIFY(player);
            QTRY_VERIFY_WITH_TIMEOUT(view->property("playing").toBool(), 5000);
            QTRY_VERIFY_WITH_TIMEOUT(view->property("positionMs").toInt() > 0, 5000);
        };

        // Video -> close; Live Photo -> close; video -> step to a still. Repeated: a leak
        // would show as a player or threads left behind. (Memory is not asserted: the allocator
        // keeps freed pages for a while, which a leak check can't tell from a leak.)
        for (int i = 0; i < 3; ++i) {
            play(0, false);
            if (i == 0)
                QVERIFY(!mediaThreads().isEmpty()); // the probe really sees playback threads
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!ui.backend->viewerOpen());
            QTRY_VERIFY_WITH_TIMEOUT(released(), 5000);
            QTRY_VERIFY_WITH_TIMEOUT(mediaThreads().isEmpty(), 5000);

            play(1, true);
            ui.backend->closeViewer();
            QTRY_VERIFY(!ui.backend->viewerOpen());
            QTRY_VERIFY_WITH_TIMEOUT(released(), 5000);
            QTRY_VERIFY_WITH_TIMEOUT(mediaThreads().isEmpty(), 5000);

            play(0, false);
            ui.backend->openViewer(2); // step from the video to a still
            QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("still"));
            QTRY_VERIFY_WITH_TIMEOUT(released(), 5000);
            QTRY_VERIFY_WITH_TIMEOUT(mediaThreads().isEmpty(), 5000);
            ui.backend->closeViewer();
            QTRY_VERIFY(!ui.backend->viewerOpen());
            QTRY_VERIFY_WITH_TIMEOUT(mediaThreads().isEmpty(), 5000); // demuxer and decoders are gone
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Videos start muted (#281): the player's AudioOutput, for a video and a Live Photo, with
    // the setting at its default, in config.toml, in the environment and changed live. The
    // viewer's own mute choice outlasts the setting.
    void videosStartMutedSetting_data() {
        QTest::addColumn<QByteArray>("config");
        QTest::addColumn<QByteArray>("env");
        QTest::addColumn<bool>("startsMuted");
        QTest::newRow("default") << QByteArray() << QByteArray() << false;
        QTest::newRow("config") << QByteArray("[viewer]\nvideos_start_muted = true\n") << QByteArray() << true;
        QTest::newRow("env") << QByteArray() << QByteArray("1") << true;
        QTest::newRow("env-locks-config-off") << QByteArray("[viewer]\nvideos_start_muted = true\n")
                                              << QByteArray("0") << false;
    }

    void videosStartMutedSetting() {
        QFETCH(QByteArray, config);
        QFETCH(QByteArray, env);
        QFETCH(bool, startsMuted);
        const QString ffmpegBin = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
        QVERIFY2(!ffmpegBin.isEmpty(), "ffmpeg is required (dependency of qt6-multimedia-ffmpeg)");
        // The row decides the environment, whatever the caller exported; put it back afterwards.
        const bool hadEnv = qEnvironmentVariableIsSet("CHITRA_VIDEOS_START_MUTED");
        const QByteArray oldEnv = qgetenv("CHITRA_VIDEOS_START_MUTED");
        if (env.isEmpty())
            qunsetenv("CHITRA_VIDEOS_START_MUTED");
        else
            qputenv("CHITRA_VIDEOS_START_MUTED", env);
        const auto restoreEnv = qScopeGuard([&] {
            if (hadEnv)
                qputenv("CHITRA_VIDEOS_START_MUTED", oldEnv);
            else
                qunsetenv("CHITRA_VIDEOS_START_MUTED");
        });

        UiHarness ui;
        ui.configText = config;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        const QString mp4Path = ui.dir.filePath("clip.mp4");
        {
            QProcess p;
            p.start(ffmpegBin, {"-y", "-loglevel", "error", "-f", "lavfi", "-i",
                                "color=c=0x1e88e5:s=160x120:r=15:d=30", "-c:v", "mpeg4", "-pix_fmt", "yuv420p",
                                "-movflags", "+faststart", mp4Path});
            QVERIFY(p.waitForFinished(15000) && p.exitCode() == 0);
        }
        QFile clip(mp4Path);
        QVERIFY(clip.open(QIODevice::ReadOnly));
        const QByteArray clipBytes = clip.readAll();
        QVERIFY(ui.init("videos-start-muted", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            if (!db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            QImage img(160, 120, QImage::Format_RGB32);
            img.fill(QColor("#2060c8"));
            QByteArray png;
            QBuffer buf(&png);
            buf.open(QIODevice::WriteOnly);
            img.save(&buf, "PNG");
            QVector<chitra::LightAsset> assets;
            const struct { const char *id; qint64 ts; quint8 flags; } rows[] = {
                {"vid", 1796800002000LL, chitra::FlagVideo}, {"live", 1796800001000LL, chitra::FlagLivePhoto}};
            for (const auto &row : rows) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = row.id;
                a.filename = QString("%1.MOV").arg(row.id);
                a.captureEpochMs = row.ts;
                a.localDay = 20261209;
                a.width = 160;
                a.height = 120;
                a.flags = row.flags;
                a.thumbChecksum = QString("th_") + row.id;
                assets.push_back(a);
                if (cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", png).isEmpty()
                    || cache.storeBytes(a.compositeKey(), chitra::CacheTier::Display, "png", png).isEmpty()
                    || cache.storeBytes(a.compositeKey(), chitra::CacheTier::Video, "mp4", clipBytes).isEmpty())
                    return false;
            }
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            sqlite3 *raw = nullptr;
            if (sqlite3_open(QDir(dataDir).filePath("catalog.db").toUtf8().constData(), &raw) != SQLITE_OK)
                return false;
            const int rc = sqlite3_exec(raw, "UPDATE assets SET is_live_photo = 1 WHERE asset_id = 'live';",
                                        nullptr, nullptr, nullptr);
            sqlite3_close(raw);
            return rc == SQLITE_OK;
        }));

        const auto audioMuted = [&]() -> int {
            auto *view = named(ui.root, "videoPlayerView");
            auto *audio = view ? view->findChild<QObject *>("videoAudioOutput") : nullptr;
            return audio ? int(audio->property("muted").toBool()) : -1;
        };
        const auto openAndPlay = [&](const QString &key, const QString &id) {
            QTRY_VERIFY(ui.visibleTile(key) != nullptr);
            doubleClick(ui.window, ui.visibleTile(key));
            QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), id);
            if (id == "live") {
                QTRY_VERIFY(named(ui.root, "viewerLiveButton") != nullptr);
                click(ui.window, named(ui.root, "viewerLiveButton"));
            }
            QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "videoPlayerView") != nullptr, 5000);
        };
        const auto close = [&] {
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!ui.backend->viewerOpen());
        };

        QCOMPARE(ui.backend->videosStartMuted(), startsMuted);
        openAndPlay("icloud|vid", "vid");
        QTRY_COMPARE(audioMuted(), int(startsMuted));
        close();
        openAndPlay("icloud|live", "live");
        QTRY_COMPARE(audioMuted(), int(startsMuted));
        close();

        const bool locked = !env.isEmpty();
        if (locked)
            return; // the environment decides; the sheet can't change it
        // Changed live: the next video follows the setting.
        ui.backend->setSetting("viewer.videos_start_muted", !startsMuted);
        openAndPlay("icloud|vid", "vid");
        QTRY_COMPARE(audioMuted(), int(!startsMuted));
        // Changing the setting while a clip plays leaves that clip alone.
        ui.backend->setSetting("viewer.videos_start_muted", startsMuted);
        QTest::qWait(100);
        QCOMPARE(audioMuted(), int(!startsMuted));
        ui.backend->setSetting("viewer.videos_start_muted", !startsMuted);
        // Signals that fire while a clip plays (download progress, copying it) don't re-sample.
        ui.backend->setSetting("viewer.videos_start_muted", startsMuted);
        emit ui.backend->viewerMediaChanged();
        emit ui.backend->viewerChanged();
        QTest::qWait(100);
        QCOMPARE(audioMuted(), int(!startsMuted));
        ui.backend->setSetting("viewer.videos_start_muted", !startsMuted);
        // The viewer's choice wins over the setting, and carries to the next video.
        pressChar(ui.window, 'M');
        QTRY_COMPARE(audioMuted(), int(startsMuted));
        close();
        openAndPlay("icloud|live", "live");
        QTRY_COMPARE(audioMuted(), int(startsMuted));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void albumsSidebarFolderToggleAndAlbumFiltering() {
        UiHarness ui;
        QString kyotoImgPath;
        QString sharedImgPath;
        QVERIFY(ui.init("albums", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            const QString cacheDir = QDir(rootDir).filePath("cache");
            QDir().mkpath(cacheDir);
            kyotoImgPath = QDir(cacheDir).filePath("thumbs/ky/ot/kyoto.png");
            sharedImgPath = QDir(cacheDir).filePath("thumbs/sh/ar/shared.png");
            QDir().mkpath(QFileInfo(kyotoImgPath).absolutePath());
            QDir().mkpath(QFileInfo(sharedImgPath).absolutePath());
            if (!saveSolidPng(kyotoImgPath, QColor("#d9480f"), 120, 90))
                return false;
            if (!saveSolidPng(sharedImgPath, QColor("#2b8a3e"), 120, 90))
                return false;

            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0});
            db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0});

            auto mk = [](const QString &sid, const QString &aid, const QString &cs, int day, qint64 ts) {
                chitra::LightAsset a;
                a.sourceId = sid;
                a.assetId = aid;
                a.filename = aid + ".jpg";
                a.thumbChecksum = cs;
                a.editedChecksum = cs;
                a.localDay = day;
                a.captureEpochMs = ts;
                a.width = 120;
                a.height = 90;
                return a;
            };
            fixtures::seedAssets(db, "icloud", {
                mk("icloud", "all-only", "cs-all", 20260701, 1782864000000LL),
                mk("icloud", "kyoto-1", "cs-kyoto", 20260702, 1782950400000LL),
            });
            fixtures::seedAssets(db, "icloud_shared", {
                mk("icloud_shared", "hike-1", "cs-shared", 20260703, 1783036800000LL),
            });
            db.recordCacheEntry("cs-all", chitra::CacheTier::Thumb, "thumbs/ky/ot/kyoto.png", 1024, 1000);
            db.recordCacheEntry("cs-kyoto", chitra::CacheTier::Thumb, "thumbs/ky/ot/kyoto.png", 1024, 1000);
            db.recordCacheEntry("cs-shared", chitra::CacheTier::Thumb, "thumbs/sh/ar/shared.png", 1024, 1000);

            db.upsertAlbum({"icloud", "folder-travel", "PrimarySync", "folder", "Travel", "", 0, true, "", 0});
            db.upsertAlbum({"icloud", "alb-kyoto", "PrimarySync", "album", "Kyoto Trip", "folder-travel", 1, true, "kyoto-1", 1});
            db.replaceAlbumAssets("icloud", "alb-kyoto", {"kyoto-1"});
            db.upsertAlbum({"icloud_shared", "sh-hike", "SharedStream:sh-hike", "shared", "Weekend Hike", "", 0, true, "hike-1", 1});
            db.replaceAlbumAssets("icloud_shared", "sh-hike", {"hike-1"});
            return true;
        }));

        // All Photos shows only the 2 library items (never the shared album item)
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        QCOMPARE(ui.backend->allCount(), 2);
        QTRY_VERIFY(inViewport(named(ui.root, "userAlbum_0"), ui.root));
        QTRY_VERIFY(inViewport(named(ui.root, "userAlbum_1"), ui.root));
        QTRY_VERIFY(inViewport(named(ui.root, "sharedAlbum_0"), ui.root));

        // Click folder row -> collapses child album; click again -> expands
        click(ui.window, named(ui.root, "userAlbum_0"));
        QTRY_COMPARE(ui.backend->userAlbums().size(), 1);
        QTRY_VERIFY(inViewport(named(ui.root, "userAlbum_0"), ui.root));
        click(ui.window, named(ui.root, "userAlbum_0"));
        QTRY_COMPARE(ui.backend->userAlbums().size(), 2);

        // Click Kyoto Trip album in sidebar -> heading updates and only kyoto-1 is in grid
        QTRY_VERIFY(inViewport(named(ui.root, "userAlbum_1"), ui.root));
        click(ui.window, named(ui.root, "userAlbum_1"));
        QTRY_COMPARE(ui.backend->activeView(), QString("album"));
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QCOMPARE(named(ui.root, "viewHeading")->property("text").toString(), QString("Kyoto Trip"));
        QTRY_VERIFY(ui.visibleTile("icloud|kyoto-1") != nullptr);
        QVERIFY(ui.visibleTile("icloud|all-only") == nullptr);
        QVERIFY(ui.snapshot("album-kyoto"));

        // Click Shared Album -> switches to Weekend Hike and renders hike-1
        click(ui.window, named(ui.root, "sharedAlbum_0"));
        QTRY_COMPARE(ui.backend->activeAlbumTitle(), QString("Weekend Hike"));
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QTRY_VERIFY(ui.visibleTile("icloud_shared|hike-1") != nullptr);

        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Album titles and filenames can come from other people (Shared Albums). Qt's default
    // text format renders HTML-looking strings and fetches their <img> over the network,
    // so anything from iCloud, a file or an error has to be plain text.
    void untrustedNamesStayPlainText() {
        QTcpServer server;
        QVERIFY(server.listen(QHostAddress::LocalHost));
        int requests = 0;
        connect(&server, &QTcpServer::newConnection, &server, [&] {
            ++requests;
            while (QTcpSocket *socket = server.nextPendingConnection())
                socket->abort();
        });
        const auto hostile = [&](const QString &name) {
            return QStringLiteral("<img src=\"http://127.0.0.1:%1/%2.png\"><b>%2</b>").arg(server.serverPort()).arg(name);
        };

        UiHarness ui;
        QVERIFY(ui.init("untrusted-names", "en", false, [&](const QString &dataDir, const QString &) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0});
            db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0});
            chitra::LightAsset a;
            a.sourceId = "icloud_shared";
            a.assetId = "shared-1";
            a.filename = hostile("file") + ".jpg";
            a.localDay = 20260703;
            a.captureEpochMs = 1783036800000LL;
            a.width = 120;
            a.height = 90;
            fixtures::seedAssets(db, "icloud_shared", {a});
            db.upsertAlbum({"icloud", "mine", "PrimarySync", "album", hostile("mine"), "", 0, true, "", 0});
            db.upsertAlbum({"icloud_shared", "theirs", "SharedStream:theirs", "shared", hostile("theirs"), "", 0, true, "shared-1", 1});
            return db.replaceAlbumAssets("icloud_shared", "theirs", {"shared-1"});
        }));

        // Every Text on screen that shows a hostile name, and whether it is plain.
        QStringList shown;
        QStringList rich;
        const std::function<void(QQuickItem *)> visit = [&](QQuickItem *item) {
            if (item->inherits("QQuickText")) {
                const QString text = item->property("text").toString();
                if (text.contains(QLatin1String("<img"))) {
                    shown << text;
                    if (item->property("textFormat").toInt() != Qt::PlainText && !rich.contains(text))
                        rich << text;
                }
            }
            for (QQuickItem *child : item->childItems())
                visit(child);
        };
        const auto scan = [&] {
            shown.clear();
            visit(ui.root);
            return shown.join('\n');
        };

        QTRY_VERIFY(inViewport(named(ui.root, "sharedAlbum_0"), ui.root));
        QVERIFY(scan().contains("/mine.png"));
        click(ui.window, named(ui.root, "sharedAlbum_0"));
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QTRY_VERIFY(scan().count("/theirs.png") >= 2); // sidebar and heading

        QTest::keyClick(ui.window, Qt::Key_I);
        QTRY_VERIFY(scan().contains("/file.png"));
        QTRY_VERIFY(scan().count("/theirs.png") >= 3); // and the photo's albums
        QTest::keyClick(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QTRY_VERIFY(scan().count("/theirs.png") >= 4); // and the back button
        auto *statusLabel = named(ui.root, "viewerMediaStatusLabel");
        QVERIFY(statusLabel);
        QCOMPARE(statusLabel->property("textFormat").toInt(), int(Qt::PlainText));

        QTest::qWait(200); // long enough for a stray image request to reach the server
        QVERIFY2(rich.isEmpty(), qPrintable("rendered as HTML:\n" + rich.join('\n')));
        QCOMPARE(requests, 0);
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

    // A touchpad pinch zooms the map around the fingers, both ways, without the zoom of
    // the scroll libinput reports just before it. The map had no pinch handler, so
    // pinching on a Wayland touchpad did nothing.
    void mapTouchpadPinchZoomsAroundFingers() {
        UiHarness ui;
        QVERIFY(ui.init("map-pinch", "en", false, seedInfoCatalog));
        click(ui.window, named(ui.root, "navMap"));
        auto *map = ui.backend->mapController();
        QTRY_VERIFY(!map->loading());
        auto *surface = named(ui.root, "mapPanArea");
        QVERIFY(surface);
        settle(ui.window);
        InputClock clock;
        QVERIFY(clock.drive(surface));
        map->setCenterAndZoom(10, 20, 4);
        const QPointF local(surface->width() * 0.7, surface->height() * 0.35);
        const auto lonLatAt = [&] {
            const double worldPx = 256.0 * std::pow(2.0, map->zoom());
            const double wx = (map->centerLon() + 180.0) / 360.0 + (local.x() - map->viewportWidth() / 2) / worldPx;
            const double latRad = map->centerLat() * M_PI / 180.0;
            const double wy = (1.0 - std::log(std::tan(latRad) + 1.0 / std::cos(latRad)) / M_PI) / 2.0
                              + (local.y() - map->viewportHeight() / 2) / worldPx;
            return QPointF(wx, wy);
        };
        const QPointF before = lonLatAt();

        // Spread the fingers to x1.5 in 10 steps: about 0.6 zoom levels in.
        touchpadPinch(ui.window, surface->mapToScene(local), QList<qreal>(10, 0.05));
        const double zoomedIn = map->zoom();
        QVERIFY2(zoomedIn > 4.5 && zoomedIn < 4.9, qPrintable(QString::number(zoomedIn)));
        const QPointF after = lonLatAt();
        const double driftPx = QLineF(before, after).length() * 256.0 * std::pow(2.0, zoomedIn);
        QVERIFY2(driftPx < 1.0, qPrintable(QStringLiteral("point under fingers moved %1 px").arg(driftPx)));

        // Pinch closed zooms back out.
        touchpadPinch(ui.window, surface->mapToScene(local), QList<qreal>(10, -0.05));
        QVERIFY2(map->zoom() < zoomedIn - 0.5, qPrintable(QString::number(map->zoom())));

        // libinput often starts a pinch as a short two-finger scroll, which zooms the map
        // the other way first. The pinch takes that back: only the pinch's zoom remains.
        map->setCenterAndZoom(10, 20, 4);
        touchpadScroll(ui.window, surface->mapToScene(local), -40, 10);
        QVERIFY2(map->zoom() < 3.5, qPrintable(QString::number(map->zoom())));
        touchpadPinch(ui.window, surface->mapToScene(local), QList<qreal>(10, 0.05));
        const double expected = 4 + std::log2(1.5);
        QVERIFY2(std::abs(map->zoom() - expected) < 0.02,
                 qPrintable(QStringLiteral("zoom %1, expected %2").arg(map->zoom()).arg(expected)));

        // A deliberate scroll zoom long before a pinch is kept.
        map->setCenterAndZoom(10, 20, 4);
        touchpadScroll(ui.window, surface->mapToScene(local), -40, 10);
        const double scrolled = map->zoom();
        clock.advance(150);
        touchpadPinch(ui.window, surface->mapToScene(local), QList<qreal>(10, 0.05));
        QVERIFY2(std::abs(map->zoom() - (scrolled + expected - 4)) < 0.02, qPrintable(QString::number(map->zoom())));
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
        // Off the centre column: an odd-width map centres a tile edge exactly on x = width / 2, where
        // adjacent tiles round apart and leave a one-pixel seam (#298) that this test is not about.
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

    void mapFilmstripTouchpadScroll_data() { scrubberViewportAndReflow_data(); }

    // The previous Places fixture had only two photos: the filmstrip never needed
    // to scroll, so the default Flickable's tiny rounded Wayland deltas escaped.
    void mapFilmstripTouchpadScroll() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = 0.4;
        QVERIFY(ui.init("map-filmstrip-" + QString::fromLatin1(QTest::currentDataTag()), language, light,
                        [](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            QImage image(160, 120, QImage::Format_RGB32);
            image.fill(QColor("#208050"));
            QByteArray bytes;
            QBuffer buffer(&bytes);
            buffer.open(QIODevice::WriteOnly);
            if (!image.save(&buffer, "PNG"))
                return false;
            const QString path = cache.storeBytes("filmstrip-green", chitra::CacheTier::Thumb, "png", bytes);
            if (path.isEmpty())
                return false;
            QVector<chitra::LightAsset> assets;
            for (int i = 0; i < 96; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString("strip-%1").arg(i);
                a.filename = a.assetId + ".JPG";
                a.thumbChecksum = "filmstrip-green";
                a.width = 160;
                a.height = 120;
                a.localDay = 20260710;
                a.captureEpochMs = 1783641600000LL - i * 1000;
                assets.push_back(a);
                if (!db.recordCacheEntry(a.compositeKey(), chitra::CacheTier::Display,
                                         QDir(cache.cacheRoot()).relativeFilePath(path), bytes.size(), 1000))
                    return false;
            }
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            for (const auto &a : assets) {
                if (!db.setAssetLocation("icloud", a.assetId, 38.7139, -9.1334))
                    return false;
            }
            return true;
        }));
        click(ui.window, named(ui.root, "navMap"));
        auto *map = ui.backend->mapController();
        QTRY_VERIFY(!map->loading());
        QTRY_VERIFY(named(ui.root, "mapPin_0"));
        clickNamed(ui.window, ui.root, "mapPin_0");
        QTRY_VERIFY(map->drawerOpen());
        QTRY_COMPARE(map->drawerPhotos().size(), 96);
        auto *strip = named(ui.root, "mapDrawerList");
        QVERIFY(strip);
        settle(ui.window);
        auto *scroller = strip->findChild<QObject *>("mapDrawerWheelScroller");
        InputClock clock;
        QVERIFY(clock.drive(scroller));
        strip->setProperty("contentX", strip->property("originX"));
        const qreal zoom = map->zoom();
        const auto x = [&] { return strip->property("contentX").toReal(); };
        const auto at = [&] { return strip->mapToScene(QPointF(strip->width() / 2, strip->height() / 2)); };
        const qreal start = x();
        // A slow 0.25-pixel/event gesture must move smoothly, even though pixelDelta
        // rounds every event to zero. This is a distance assertion, not a timing one.
        touchpadScroll(ui.window, at(), -3, 20, 8, Qt::Horizontal);
        const qreal precise = x() - start;
        QVERIFY2(precise > 10 && precise < 30, qPrintable(QString("small swipe moved %1 px").arg(precise)));

        const qreal beforeFlick = x();
        touchpadScroll(ui.window, at(), -180, 10, 8, Qt::Horizontal);
        QVERIFY(x() - beforeFlick > 400);
        const qreal released = x();
        QTRY_VERIFY(x() > released + 20); // coast after the fingers lift
        // Touching slowly in the other direction interrupts the coast immediately.
        const qreal beforeReverse = x();
        touchpadScroll(ui.window, at(), 3, 20, 8, Qt::Horizontal);
        QVERIFY(x() < beforeReverse);

        QTRY_VERIFY(!scroller->property("coasting").toBool());
        const qreal beforeWheel = x();
        waylandWheel(ui.window, strip, -1);
        QTRY_VERIFY(x() > beforeWheel + 50); // a vertical mouse notch also traverses the strip
        QTRY_VERIFY(!scroller->property("easing").toBool());
        const qreal minimum = strip->property("originX").toReal();
        const qreal maximum = minimum + strip->property("contentWidth").toReal() - strip->width();
        for (int i = 0; i < 8; ++i)
            touchpadScroll(ui.window, at(), -12000, 1, 0, Qt::Horizontal);
        QTRY_VERIFY(!scroller->property("coasting").toBool());
        QVERIFY(x() >= minimum && x() <= maximum + 0.5);
        touchpadScroll(ui.window, at(), 3, 20, 8, Qt::Horizontal);
        QTRY_VERIFY(x() < maximum - 10); // recover from the end of the strip
        QTRY_VERIFY(!scroller->property("coasting").toBool());
        QCOMPARE(map->zoom(), zoom);

        // A visible thumbnail still opens that exact asset and its actual pixels.
        QQuickItem *tile = findItem(strip, [&](QQuickItem *i) {
            return i->objectName().startsWith("mapDrawerTile_") && inViewport(i, strip);
        });
        QVERIFY(tile);
        const QString key = mapProperty(tile, "modelData").value("compositeKey").toString();
        QVERIFY(!key.isEmpty());
        click(ui.window, tile);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), key);
        auto *viewer = named(ui.root, "viewerImage");
        QVERIFY(viewer);
        QTRY_COMPARE(viewer->property("status").toInt(), 1);
        const auto green = [&] {
            const QImage frame = grabScene(ui.window);
            const QPoint point = (viewer->mapToScene(QPointF(viewer->width() / 2, viewer->height() / 2))
                                  * frame.devicePixelRatio()).toPoint();
            return frame.rect().contains(point) && isGreenPixel(frame.pixelColor(point));
        };
        QTRY_VERIFY(green());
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
        QTRY_COMPARE(ui.backend->mapController()->clusters().size(), 2);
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
            if (pin && mapProperty(pin, "modelData").value("count").toInt() == 2)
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
        QQuickItem *results = named(ui.root, "mapSearchResults");
        const QRectF resultsRect = results->mapRectToScene(results->boundingRect());
        QVERIFY(qAbs(rtl ? resultsRect.left() - boxRect.left() : resultsRect.right() - boxRect.right()) <= 1.0);
        QVERIFY(qAbs(resultsRect.top() - boxRect.bottom() - 6.0) <= 1.0);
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

    // 13. Mouse-wheel scrolling behaves like a web page. A notch as Wayland delivers it
    //     (angleDelta 120 plus a ~15 px pixelDelta, no phase, from the seat's "touchpad"
    //     device) must scroll a full notch, not the 33 px of the touchpad path; it eases over
    //     several frames instead of jumping; fast spins go further per notch than slow ones;
    //     reversing turns straight around; and the top bound holds.
    void wheelScrollsLikeAWebPage() {
        UiHarness ui;
        QVERIFY(ui.init("wheel-scroll", "en", false, seedMultiYearCatalog));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        QTRY_VERIFY(grid->property("count").toInt() > 50);
        InputClock clock;
        auto *scroller = grid->findChild<QObject *>("gridWheelScroller");
        QVERIFY(clock.drive(scroller));
        auto y = [grid] { return grid->property("contentY").toReal(); };
        auto settle = [&] {
            QTRY_VERIFY_WITH_TIMEOUT(scrollStopped(scroller), 30000);
            clock.advance(300); // the next wheel event starts a new, separate spin
        };

        // One slow notch: a full step, reached through intermediate frames.
        const qreal y0 = y();
        waylandWheel(ui.window, grid, -1);
        QSet<int> intermediate;
        for (int i = 0; i < 40; ++i) {
            QTest::qWait(8);
            intermediate.insert(int(y()));
        }
        settle();
        const qreal notch = y() - y0;
        QVERIFY2(notch >= 100.0, qPrintable(QStringLiteral("Wayland wheel notch moved only %1 px").arg(notch)));
        intermediate.remove(int(y0));
        intermediate.remove(int(y()));
        QVERIFY2(intermediate.size() >= 3,
                 qPrintable(QStringLiteral("Wheel step jumped instead of easing (%1 intermediate positions)")
                                .arg(intermediate.size())));

        // An X11-style notch (angleDelta only) scrolls the same way.
        const qreal y1 = y();
        wheel(ui.window, grid, -120);
        settle();
        QVERIFY2(qAbs((y() - y1) - notch) < 1.0,
                 qPrintable(QStringLiteral("angle-only notch %1 px vs Wayland notch %2 px").arg(y() - y1).arg(notch)));

        // Six slow notches vs six fast ones: spin speed sets scroll speed.
        const qreal slowStart = y();
        for (int i = 0; i < 6; ++i) {
            waylandWheel(ui.window, grid, -1, 300);
            QTest::qWait(300);
        }
        settle();
        const qreal slow = y() - slowStart;
        const qreal fastStart = y();
        for (int i = 0; i < 6; ++i) {
            waylandWheel(ui.window, grid, -1, 15);
            QTest::qWait(15);
        }
        settle();
        const qreal fast = y() - fastStart;
        QVERIFY2(slow >= 5 * notch, qPrintable(QStringLiteral("slow spin moved %1 px").arg(slow)));
        QVERIFY2(fast >= 2 * slow,
                 qPrintable(QStringLiteral("fast spin %1 px should go much further than slow %2 px").arg(fast).arg(slow)));

        // Reversing mid-ease turns around at once instead of finishing the downward ease.
        for (int i = 0; i < 4; ++i) {
            waylandWheel(ui.window, grid, -1, 15);
            QTest::qWait(15);
        }
        const qreal beforeReverse = y();
        waylandWheel(ui.window, grid, 1, 15);
        settle();
        QVERIFY2(y() < beforeReverse,
                 qPrintable(QStringLiteral("reverse notch ended at %1, below %2").arg(y()).arg(beforeReverse)));

        // Spinning back up stops exactly at the top, never past it.
        for (int i = 0; i < 80; ++i) {
            waylandWheel(ui.window, grid, 1, 15);
            QTest::qWait(15);
            const qreal cy = y();
            const qreal oy = grid->property("originY").toReal();
            QVERIFY2(cy >= oy - 0.5,
                     qPrintable(QStringLiteral("wheel top bound overshot: contentY=%1 originY=%2 atYBeginning=%3")
                                    .arg(cy).arg(oy).arg(grid->property("atYBeginning").toBool())));
        }
        QTRY_VERIFY(grid->property("atYBeginning").toBool());
        QCOMPARE(y(), grid->property("originY").toReal());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 13b. Two-finger touchpad scrolling is as quick as the wheel. Recorded on a MacBook
    //      trackpad under Hyprland (Omarchy's 0.4 scroll_factor), a fast flick is ~10
    //      events of ~15 px and moved the grid only ~330 px: a couple of rows. Now a slow
    //      swipe tracks the unrounded finger distance, a flick goes several screens by
    //      coasting after the fingers lift, landing the fingers stops the coast, and the
    //      top bound holds.
    void touchpadScrollIsPreciseAndCoasts() {
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = 0.4;
        QVERIFY(ui.init("touchpad-scroll", "en", false, seedMultiYearCatalog));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        QTRY_VERIFY(grid->property("count").toInt() > 50);
        auto *scroller = grid->findChild<QObject *>("gridWheelScroller");
        InputClock clock;
        QVERIFY(clock.drive(scroller));
        settle(ui.window);
        const QPointF at = grid->mapToScene(QPointF(grid->width() / 2, grid->height() / 2));
        auto y = [grid] { return grid->property("contentY").toReal(); };
        // A slow swipe of quarter-pixel steps: pixelDelta rounds those to 0, so only the
        // unrounded angleDelta moves the view. Too slow to coast even if the events bunch up.
        const qreal y0 = y();
        touchpadScroll(ui.window, at, -3, 20, 8);
        const qreal slowEnd = y();
        QVERIFY2(qAbs((slowEnd - y0) - 15.0) <= 2.0,
                 qPrintable(QStringLiteral("20 quarter-pixel steps moved %1 px, expected 15").arg(slowEnd - y0)));
        QTRY_VERIFY_WITH_TIMEOUT(scrollStopped(scroller), 30000);
        QCOMPARE(y(), slowEnd);

        // A fast flick keeps going after the fingers lift, then comes to rest.
        const qreal flickStart = y();
        touchpadScroll(ui.window, at, -180, 10, 8);
        const qreal atLift = y();
        QTRY_VERIFY2(y() > atLift + 1.0, "the view stopped dead when the fingers lifted");
        QTRY_VERIFY_WITH_TIMEOUT(scrollStopped(scroller), 30000);
        const qreal flick = y() - flickStart;
        QVERIFY2(flick >= 3 * grid->height(),
                 qPrintable(QStringLiteral("a fast flick moved only %1 px (%2 px viewport)")
                                .arg(flick).arg(grid->height())));

        // Fingers landing mid-coast stop it where they land. Resting fingers send nothing
        // (Qt Wayland passes on no hold gesture), so landing shows up as a few tiny moves,
        // often in the coast's own direction: those must not relaunch it.
        touchpadScroll(ui.window, at, -180, 10, 8);
        QTest::qWait(40);
        touchpadScroll(ui.window, at, -6, 4, 8);
        const qreal caught = y();
        QTest::qWait(150);
        QVERIFY2(qAbs(y() - caught) < 0.5, qPrintable(QStringLiteral("coast went on %1 px").arg(y() - caught)));

        // Flicking again mid-coast in the same direction does build up speed.
        touchpadScroll(ui.window, at, -180, 10, 8);
        QTest::qWait(40);
        const qreal second = y();
        touchpadScroll(ui.window, at, -180, 10, 8);
        // Without the carry the two flicks differ only by a frame's rounding; with it the
        // second goes about a quarter further.
        QTRY_VERIFY_WITH_TIMEOUT(scrollStopped(scroller), 30000);
        QVERIFY2(y() - second > 1.1 * flick,
                 qPrintable(QStringLiteral("a repeated flick moved %1 px, a single one %2 px").arg(y() - second).arg(flick)));

        // Flicking back up stops exactly at the top, never past it.
        for (int i = 0; i < 40 && !grid->property("atYBeginning").toBool(); ++i) {
            touchpadScroll(ui.window, at, 240, 10, 8);
            for (int f = 0; f < 10; ++f) {
                QTest::qWait(16);
                const qreal cy = y();
                const qreal oy = grid->property("originY").toReal();
                QVERIFY2(cy >= oy - 0.5,
                         qPrintable(QStringLiteral("touchpad top bound overshot: contentY=%1 originY=%2 coasting=%3 atYBeginning=%4")
                                        .arg(cy).arg(oy)
                                        .arg(scroller->property("coasting").toBool())
                                        .arg(grid->property("atYBeginning").toBool())));
            }
        }
        QTRY_VERIFY_WITH_TIMEOUT(scrollStopped(scroller), 30000);
        QCOMPARE(y(), grid->property("originY").toReal());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 13b'. The touchpad gain undoes a Hyprland scroll_factor below 1 (Omarchy sets 0.4)
    //       and nothing else: on stock Hyprland and other desktops touchpad deltas arrive
    //       unscaled, and a 3x gain made them scroll ~3x too fast (#182). The mouse wheel
    //       moves the same distance everywhere.
    void touchpadGainFollowsHyprlandScrollFactor_data() {
        QTest::addColumn<qreal>("factor");
        QTest::addColumn<qreal>("expected");
        // 20 events of a quarter compositor pixel each.
        QTest::newRow("omarchy-0.4") << 0.4 << 15.0;
        QTest::newRow("hyprland-0.5") << 0.5 << 12.0;
        QTest::newRow("hyprland-1.5") << 1.5 << 5.0;
        QTest::newRow("no-hyprland") << 0.0 << 5.0;
    }

    void touchpadGainFollowsHyprlandScrollFactor() {
        QFETCH(qreal, factor);
        QFETCH(qreal, expected);
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = factor;
        QVERIFY(ui.init("touchpad-gain", "en", false, seedMultiYearCatalog));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        auto *scroller = grid->findChild<QObject *>("gridWheelScroller");
        QVERIFY(scroller);
        QTRY_VERIFY(grid->property("count").toInt() > 50);
        settle(ui.window);
        const QPointF at = grid->mapToScene(QPointF(grid->width() / 2, grid->height() / 2));
        auto y = [grid] { return grid->property("contentY").toReal(); };

        // Slow enough that the speed boost never starts and nothing coasts.
        const qreal y0 = y();
        touchpadScroll(ui.window, at, -3, 20, 8);
        QVERIFY2(qAbs((y() - y0) - expected) <= 1.0,
                 qPrintable(QStringLiteral("20 quarter-pixel steps moved %1 px, expected %2").arg(y() - y0).arg(expected)));
        QVERIFY(!scroller->property("coasting").toBool());

        // One slow notch eases exactly pixelsPerNotch, whatever the touchpad factor.
        const qreal y1 = y();
        waylandWheel(ui.window, grid, -1);
        QTRY_VERIFY(!scroller->property("easing").toBool());
        QVERIFY2(qAbs((y() - y1) - 140.0) <= 0.5,
                 qPrintable(QStringLiteral("a wheel notch moved %1 px, expected 140").arg(y() - y1)));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 13c. Regression for #179: scrolling up to the top of a variable-height ListView
    //      when originY is still a negative estimate (before row 0 is built). Clamping
    //      once before writing contentY writes the stale negative originY; when Qt
    //      refills row 0 during that write, originY rebases to 0 while contentY can stay
    //      negative, leaving a blank gap above the newest photos.
    void scrollUpToTopClampsWhenOriginRebases() {
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = 0.4;
        QVERIFY(ui.init("top-bound-origin-rebase", "en", false, seedMultiYearCatalog));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        auto *scroller = grid->findChild<QObject *>("gridWheelScroller");
        InputClock clock;
        QVERIFY(clock.drive(scroller));
        QTRY_VERIFY(grid->property("count").toInt() > 50);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        settle(ui.window);

        auto *initialTile = ui.visibleTile("icloud|2026-12-0");
        QVERIFY(initialTile);
        const qreal expectedTopTileY = initialTile->mapToItem(grid, QPointF(0, 0)).y();
        const QPointF at = grid->mapToScene(QPointF(grid->width() / 2, grid->height() / 2));
        auto y = [grid] { return grid->property("contentY").toReal(); };
        auto origin = [grid] { return grid->property("originY").toReal(); };

        // Scroll down through heterogeneous rows, then scroll back up to a position near
        // the top where row 0 is not yet instantiated and originY is a negative estimate.
        auto positionWithNegativeOrigin = [&]() -> bool {
            QMetaObject::invokeMethod(grid, "positionViewAtBeginning");
            QTest::qWait(20);
            for (qreal py = 200.0; py <= 2000.0; py += 200.0) {
                grid->setProperty("contentY", py);
                QTest::qWait(8);
            }
            for (qreal py = 2000.0; py > 310.0; py -= 180.0) {
                grid->setProperty("contentY", py);
                QTest::qWait(8);
            }
            grid->setProperty("contentY", 310.0);
            return origin() < -10.0;
        };

        // 1. Direct touchpad swipe crossing the top bound in one step.
        QVERIFY2(positionWithNegativeOrigin(),
                 qPrintable(QStringLiteral("expected negative estimated originY, got %1").arg(origin())));
        const qreal estimatedBeforeTouch = origin();
        touchpadScroll(ui.window, at, 1800, 1, 0);
        for (int f = 0; f < 6; ++f) {
            QVERIFY2(y() >= origin() - 0.5,
                     qPrintable(QStringLiteral("touchpad swipe left contentY=%1 above rebased originY=%2 (was %3)")
                                    .arg(y()).arg(origin()).arg(estimatedBeforeTouch)));
            QTest::qWait(16);
        }
        QCOMPARE(y(), origin());
        QVERIFY(grid->property("atYBeginning").toBool());
        QVERIFY(!scroller->property("coasting").toBool());
        auto *tileAfterTouch = ui.visibleTile("icloud|2026-12-0");
        QVERIFY(tileAfterTouch);
        QVERIFY2(qAbs(tileAfterTouch->mapToItem(grid, QPointF(0, 0)).y() - expectedTopTileY) <= 1.0,
                 qPrintable(QStringLiteral("top tile shifted from y=%1 to y=%2")
                                .arg(expectedTopTileY)
                                .arg(tileAfterTouch->mapToItem(grid, QPointF(0, 0)).y())));
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "newest asset after touchpad top clamp");

        // 2. Mouse-wheel ease crossing the top bound when originY rebases.
        QVERIFY2(positionWithNegativeOrigin(),
                 qPrintable(QStringLiteral("expected negative estimated originY, got %1").arg(origin())));
        const qreal estimatedBeforeWheel = origin();
        for (int i = 0; i < 6; ++i)
            waylandWheel(ui.window, grid, 1, 10);
        for (int f = 0; f < 25; ++f) {
            QTest::qWait(16);
            QVERIFY2(y() >= origin() - 0.5,
                     qPrintable(QStringLiteral("wheel ease left contentY=%1 above rebased originY=%2 (was %3)")
                                    .arg(y()).arg(origin()).arg(estimatedBeforeWheel)));
        }
        QTRY_VERIFY(!scroller->property("easing").toBool());
        QCOMPARE(y(), origin());
        QVERIFY(grid->property("atYBeginning").toBool());
        auto *tileAfterWheel = ui.visibleTile("icloud|2026-12-0");
        QVERIFY(tileAfterWheel);
        QVERIFY2(qAbs(tileAfterWheel->mapToItem(grid, QPointF(0, 0)).y() - expectedTopTileY) <= 1.0,
                 qPrintable(QStringLiteral("top tile shifted after wheel from y=%1 to y=%2")
                                .arg(expectedTopTileY)
                                .arg(tileAfterWheel->mapToItem(grid, QPointF(0, 0)).y())));
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "newest asset after wheel top clamp");

        // 3. Touchpad coast crossing the top bound after a fast upward flick.
        QVERIFY2(positionWithNegativeOrigin(),
                 qPrintable(QStringLiteral("expected negative estimated originY, got %1").arg(origin())));
        grid->setProperty("contentY", 520.0);
        touchpadScroll(ui.window, at, 140, 4, 8);
        for (int f = 0; f < 40; ++f) {
            QTest::qWait(16);
            QVERIFY2(y() >= origin() - 0.5,
                     qPrintable(QStringLiteral("touchpad coast left contentY=%1 above rebased originY=%2 coasting=%3")
                                    .arg(y()).arg(origin()).arg(scroller->property("coasting").toBool())));
        }
        QTRY_VERIFY(!scroller->property("coasting").toBool());
        QCOMPARE(y(), origin());
        QVERIFY(grid->property("atYBeginning").toBool());
        auto *tileAfterCoast = ui.visibleTile("icloud|2026-12-0");
        QVERIFY(tileAfterCoast);
        QVERIFY2(qAbs(tileAfterCoast->mapToItem(grid, QPointF(0, 0)).y() - expectedTopTileY) <= 1.0,
                 qPrintable(QStringLiteral("top tile shifted after coast from y=%1 to y=%2")
                                .arg(expectedTopTileY)
                                .arg(tileAfterCoast->mapToItem(grid, QPointF(0, 0)).y())));
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "newest asset after coast top clamp");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 13d. Two-finger touchpad and mouse-wheel scrolling in the left sidebar must match
    //      the main grid's responsiveness: unrounded sub-pixel steps, acceleration, coasting
    //      after lift, slow-touch stop, clean bounds clamping, and clickable scrolled albums.
    void sidebarTouchpadAndWheelScroll() {
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = 0.4;
        QVERIFY(ui.init("sidebar-scroll", "en", false, [](const QString &dataDir, const QString &rootDir) {
            const QString cacheDir = QDir(rootDir).filePath("cache");
            QDir().mkpath(cacheDir);
            const QString bluePath = QDir(cacheDir).filePath("thumbs/bl/ue/blue.png");
            const QString redPath = QDir(cacheDir).filePath("thumbs/re/dd/red.png");
            QDir().mkpath(QFileInfo(bluePath).absolutePath());
            QDir().mkpath(QFileInfo(redPath).absolutePath());
            if (!saveSolidPng(bluePath, QColor("#1971c2"), 120, 90)
                || !saveSolidPng(redPath, QColor("#d9480f"), 120, 90)) {
                return false;
            }

            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0});
            db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0});

            QVector<chitra::LightAsset> assets;
            // Seed enough library photos that gridList itself overflows vertically, so
            // asserting gridList.contentY stays put during sidebar scroll is meaningful.
            for (int i = 0; i < 80; ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString("lib-%1").arg(i, 3, 10, QChar('0'));
                a.filename = a.assetId + ".jpg";
                a.thumbChecksum = (i == 35) ? "cs-red" : "cs-blue";
                a.editedChecksum = a.thumbChecksum;
                a.localDay = 20260701 - (i / 10);
                a.captureEpochMs = 1782864000000LL - i * 60000LL;
                a.width = 120;
                a.height = 90;
                assets.push_back(a);
            }
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            db.recordCacheEntry("cs-blue", chitra::CacheTier::Thumb, "thumbs/bl/ue/blue.png", 1024, 1000);
            db.recordCacheEntry("cs-red", chitra::CacheTier::Thumb, "thumbs/re/dd/red.png", 1024, 1000);

            // Seed 45 user albums so sidebarScroll has several screens of content.
            for (int i = 0; i < 45; ++i) {
                const QString albumId = QString("alb-%1").arg(i, 2, 10, QChar('0'));
                const QString assetId = QString("lib-%1").arg(i, 3, 10, QChar('0'));
                const qint64 updatedMs = 1782864000000LL - i * 3600000LL;
                db.upsertAlbum({"icloud", albumId, "PrimarySync", "album",
                                QString("Album %1").arg(i, 2, 10, QChar('0')),
                                "", i, true, assetId, 1, updatedMs});
                db.replaceAlbumAssets("icloud", albumId, {assetId});
            }
            return true;
        }));

        useDefaultWindowSize(ui.window);
        auto *scroll = named(ui.root, "sidebarScroll");
        auto *grid = named(ui.root, "gridList");
        QVERIFY(scroll && grid);
        QTRY_VERIFY(ui.backend->userAlbums().size() == 45);
        QTRY_VERIFY(scroll->property("contentHeight").toReal() > scroll->height() * 2.0);
        QTRY_VERIFY(grid->property("contentHeight").toReal() > grid->height());
        auto *firstAlbum = named(ui.root, "userAlbum_0");
        QVERIFY(firstAlbum);
        QTRY_VERIFY(inViewport(firstAlbum, scroll));
        settle(ui.window);

        auto *scroller = scroll->findChild<QObject *>("sidebarWheelScroller");
        InputClock clock;
        QVERIFY(clock.drive(scroller));

        const qreal initialGridY = grid->property("contentY").toReal();
        const auto y = [scroll] { return scroll->property("contentY").toReal(); };
        const auto maxY = [scroll] {
            return qMax<qreal>(0.0, scroll->property("contentHeight").toReal() - scroll->height());
        };
        // Send events directly over an album row inside userAlbumsList.
        const QPointF atAlbum = firstAlbum->mapToScene(QPointF(firstAlbum->width() / 2, firstAlbum->height() / 2));

        // 1. Slow quarter-pixel steps: pixelDelta rounds to 0, so only unrounded angleDelta
        //    moves the sidebar smoothly without coasting.
        const qreal y0 = y();
        touchpadScroll(ui.window, atAlbum, -3, 20, 8);
        const qreal slowEnd = y();
        QVERIFY2(qAbs((slowEnd - y0) - 15.0) <= 2.0,
                 qPrintable(QStringLiteral("sidebar 20 quarter-pixel steps moved %1 px, expected 15")
                                .arg(slowEnd - y0)));
        QTRY_VERIFY_WITH_TIMEOUT(scrollStopped(scroller), 30000);
        QCOMPARE(y(), slowEnd);

        // 2. Fast flick accelerates and keeps coasting after fingers lift, then settles.
        const qreal flickStart = y();
        touchpadScroll(ui.window, atAlbum, -180, 10, 8);
        const qreal atLift = y();
        QVERIFY2(atLift - flickStart > 350.0,
                 qPrintable(QStringLiteral("sidebar fast flick moved only %1 px at lift").arg(atLift - flickStart)));
        QTRY_VERIFY2(y() > atLift + 1.0, "sidebar stopped dead when the fingers lifted");
        QTRY_VERIFY_WITH_TIMEOUT(scrollStopped(scroller), 30000);
        const qreal flickEnd = y();
        QVERIFY2(flickEnd <= maxY() + 0.5 && flickEnd >= 0.0,
                 qPrintable(QStringLiteral("sidebar settled out of bounds: %1 (max %2)").arg(flickEnd).arg(maxY())));

        // 3. Slow same-direction touch mid-coast stops it immediately without relaunching.
        scroll->setProperty("contentY", 0);
        touchpadScroll(ui.window, atAlbum, -180, 10, 8);
        QTest::qWait(40);
        touchpadScroll(ui.window, atAlbum, -6, 4, 8);
        const qreal caught = y();
        QTest::qWait(150);
        QVERIFY2(qAbs(y() - caught) < 0.5,
                 qPrintable(QStringLiteral("sidebar coast continued %1 px after slow touch").arg(y() - caught)));

        // 4. Mouse-wheel notch eases smoothly without changing touchpad behavior.
        scroll->setProperty("contentY", 0);
        waylandWheel(ui.window, firstAlbum, -1);
        QTRY_VERIFY(y() > 50.0);
        QTRY_VERIFY(!scroller->property("easing").toBool());
        QVERIFY2(y() >= 100.0 && y() <= 180.0,
                 qPrintable(QStringLiteral("sidebar wheel notch settled at %1 px").arg(y())));

        // 5. Bottom and top bounds clamp cleanly and recover on reversal.
        for (int i = 0; i < 6; ++i)
            touchpadScroll(ui.window, atAlbum, -12000, 1, 0);
        QTRY_VERIFY(!scroller->property("coasting").toBool());
        QVERIFY2(qAbs(y() - maxY()) <= 0.5,
                 qPrintable(QStringLiteral("sidebar bottom clamp %1 != max %2").arg(y()).arg(maxY())));
        touchpadScroll(ui.window, atAlbum, 3, 20, 8);
        QVERIFY2(y() < maxY() - 10.0, "sidebar failed to scroll up from bottom bound");

        for (int i = 0; i < 6; ++i)
            touchpadScroll(ui.window, atAlbum, 12000, 1, 0);
        QTRY_VERIFY(!scroller->property("coasting").toBool());
        QVERIFY2(qAbs(y()) <= 0.5,
                 qPrintable(QStringLiteral("sidebar top clamp left contentY=%1").arg(y())));

        // 6. Scrolling the sidebar never moves the photo grid.
        QCOMPARE(grid->property("contentY").toReal(), initialGridY);

        // 7. Scrolling down to a deep album and clicking it opens that exact album and pixels.
        auto *targetAlbum = named(ui.root, "userAlbum_35");
        QVERIFY(targetAlbum);
        QVERIFY(!inViewport(targetAlbum, scroll));
        for (int i = 0; i < 6 && !inViewport(targetAlbum, scroll); ++i) {
            touchpadScroll(ui.window, atAlbum, -120, 8, 8);
            QTRY_VERIFY_WITH_TIMEOUT(scrollStopped(scroller), 30000);
        }
        QVERIFY2(inViewport(targetAlbum, scroll), "scrolled album row never entered sidebar viewport");
        click(ui.window, targetAlbum);
        QTRY_COMPARE(ui.backend->activeView(), QString("album"));
        QTRY_COMPARE(ui.backend->activeAlbumId(), QString("alb-35"));
        ui.verifyTileRenderedColor("icloud|lib-035", isRedPixel, "scrolled album photo rendered red");

        // 8. Scrolling over the album sort ComboBox scrolls the sidebar without changing sort order.
        scroll->setProperty("contentY", 0);
        auto *sortCombo = named(ui.root, "albumSortCombo");
        QVERIFY(sortCombo && inViewport(sortCombo, scroll));
        const QString sortBefore = ui.backend->albumSortOrder();
        const QPointF atCombo = sortCombo->mapToScene(QPointF(sortCombo->width() / 2, sortCombo->height() / 2));
        touchpadScroll(ui.window, atCombo, -3, 20, 8);
        QVERIFY2(qAbs(y() - 15.0) <= 2.0,
                 qPrintable(QStringLiteral("scrolling over albumSortCombo moved %1 px, expected 15").arg(y())));
        QCOMPARE(ui.backend->albumSortOrder(), sortBefore);

        // 9. Collapsing the sidebar mid-coast stops coasting and keeps contentY put.
        scroll->setProperty("contentY", 0);
        touchpadScroll(ui.window, atAlbum, -180, 10, 8);
        QVERIFY(scroller->property("coasting").toBool());
        pressKey(ui.window, Qt::Key_S);
        QTRY_VERIFY(!scroll->isVisible());
        QTRY_VERIFY(!scroller->property("coasting").toBool());
        const qreal hiddenY = y();
        QTest::qWait(150);
        QVERIFY2(qAbs(y() - hiddenY) < 0.5, "sidebar moved while collapsed");
        pressKey(ui.window, Qt::Key_S);
        QTRY_VERIFY(scroll->isVisible());

        // 10. Keyboard focus reveal (revealSidebarItem) cancels any active scrolling,
        //     both when the focused row is already visible and when it is off-screen.
        auto *recentRow = named(ui.root, "navRecent");
        QVERIFY(recentRow);

        // 10a. Already-visible row focused mid-ease must stop the ease immediately.
        grid->forceActiveFocus();
        scroll->setProperty("contentY", 0);
        settle(ui.window);
        QVERIFY(inViewport(recentRow, scroll));
        for (int i = 0; i < 4; ++i)
            waylandWheel(ui.window, firstAlbum, -1);
        QVERIFY2(scroller->property("easing").toBool(),
                 qPrintable(QStringLiteral("easing=false enabled=%1 scrollVis=%2 y=%3 maxY=%4 firstAlbumScene=(%5,%6)")
                                .arg(scroller->property("enabled").toBool())
                                .arg(scroll->isVisible())
                                .arg(y())
                                .arg(maxY())
                                .arg(firstAlbum->mapToScene(QPointF(firstAlbum->width() / 2, firstAlbum->height() / 2)).x())
                                .arg(firstAlbum->mapToScene(QPointF(firstAlbum->width() / 2, firstAlbum->height() / 2)).y())));
        QVERIFY(inViewport(recentRow, scroll));
        recentRow->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY2(!scroller->property("easing").toBool(),
                 "focusing an already-visible sidebar row left wheel ease running");
        const qreal stoppedEaseY = y();
        QTest::qWait(150);
        QVERIFY2(qAbs(y() - stoppedEaseY) < 0.5,
                 qPrintable(QStringLiteral("sidebar drifted %1 px after focusing visible row mid-ease")
                                .arg(y() - stoppedEaseY)));
        QVERIFY(inViewport(recentRow, scroll));

        // 10b. Already-visible row focused mid-coast must stop the coast before it scrolls away.
        grid->forceActiveFocus();
        scroll->setProperty("contentY", 0);
        touchpadScroll(ui.window, atAlbum, -60, 4, 8);
        QVERIFY(scroller->property("coasting").toBool());
        QVERIFY2(inViewport(recentRow, scroll), "navRecent should still be visible at coast start");
        recentRow->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY2(!scroller->property("coasting").toBool(),
                 "focusing an already-visible sidebar row left touchpad coast running");
        const qreal stoppedCoastY = y();
        QTest::qWait(150);
        QVERIFY2(qAbs(y() - stoppedCoastY) < 0.5,
                 qPrintable(QStringLiteral("sidebar drifted %1 px after focusing visible row mid-coast")
                                .arg(y() - stoppedCoastY)));
        QVERIFY(inViewport(recentRow, scroll));

        // 10c. Off-screen row focused mid-coast stops coasting and scrolls into view.
        grid->forceActiveFocus();
        scroll->setProperty("contentY", 0);
        touchpadScroll(ui.window, atAlbum, -180, 10, 8);
        QVERIFY(scroller->property("coasting").toBool());
        QVERIFY(!inViewport(recentRow, scroll));
        recentRow->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(!scroller->property("coasting").toBool());
        QTRY_VERIFY(inViewport(recentRow, scroll));

        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 13e. Sibling scrollable pane (InfoPanel) uses the same WheelScroller so touchpad
    //      swipes track sub-pixel steps and coast smoothly there too.
    void infoPanelTouchpadScroll() {
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = 0.4;
        QVERIFY(ui.init("info-scroll", "en", false, [](const QString &dataDir, const QString &rootDir) {
            if (!seedInfoCatalog(dataDir, rootDir))
                return false;
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            // Put info-0 into many albums so the Albums row wraps and overflows a short drawer.
            for (int i = 0; i < 12; ++i) {
                const QString id = QString("info-alb-%1").arg(i, 2, 10, QChar('0'));
                db.upsertAlbum({"icloud", id, "PrimarySync", "album",
                                QString("Long Vacation Album Name %1").arg(i, 2, 10, QChar('0')),
                                "", i, true, "info-0", 1, 1782864000000LL - i * 1000});
                db.replaceAlbumAssets("icloud", id, {"info-0"});
            }
            return true;
        }));
        ui.window->resize(QSize(900, 480));
        QTRY_COMPARE(ui.window->size(), QSize(900, 480));
        ui.backend->info()->setPeekHoldMs(60 * 60 * 1000);

        auto *first = ui.visibleTile("icloud|info-0");
        QVERIFY(first);
        click(ui.window, first);
        QTRY_COMPARE(ui.backend->focusedIndex(), 0);
        QTest::keyClick(ui.window, Qt::Key_I);
        QTRY_VERIFY(named(ui.root, "infoPanel") && named(ui.root, "infoPanel")->isVisible());
        auto *drawer = named(ui.root, "infoPanel");
        QTRY_COMPARE(named(drawer, "infoTitle")->property("text").toString(), QString("Lisbon"));
        auto *scroll = named(drawer, "infoPanelScroll");
        QVERIFY(scroll);
        QTRY_VERIFY(scroll->property("contentHeight").toReal() > scroll->height() + 40.0);
        settle(ui.window);

        const QPointF at = scroll->mapToScene(QPointF(scroll->width() / 2, scroll->height() / 2));
        const auto y = [scroll] { return scroll->property("contentY").toReal(); };
        const qreal y0 = y();
        touchpadScroll(ui.window, at, -3, 20, 8);
        const qreal slowEnd = y();
        QVERIFY2(qAbs((slowEnd - y0) - 15.0) <= 2.0,
                 qPrintable(QStringLiteral("info panel 20 quarter-pixel steps moved %1 px, expected 15")
                                .arg(slowEnd - y0)));

        auto *scroller = scroll->findChild<QObject *>("infoPanelWheelScroller");
        QVERIFY(scroller);
        waylandWheel(ui.window, scroll, -1);
        QTRY_VERIFY(y() > slowEnd + 30.0);
        QTRY_VERIFY(!scroller->property("easing").toBool());
        const qreal maxY = qMax<qreal>(0.0, scroll->property("contentHeight").toReal() - scroll->height());
        QVERIFY(y() >= 0.0 && y() <= maxY + 0.5);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 13f. Keyboard shortcuts overlay (?) also uses WheelScroller inside its Popup:
    //      touchpad sub-pixel swipes and mouse-wheel notches scroll it smoothly, leave
    //      the photo grid behind it untouched, and stop active motion when closed.
    void helpOverlayQuestionMarkShowsAndHides() {
        UiHarness ui;
        QVERIFY(ui.init("help-toggle", "en", false, seedMultiYearCatalog));
        auto *help = ui.window->findChild<QObject *>("help");
        QVERIFY(help);
        for (int round = 0; round < 2; ++round) {
            pressChar(ui.window, '?');
            QTRY_VERIFY(help->property("opened").toBool());
            pressChar(ui.window, '?');
            QTRY_VERIFY(!help->property("visible").toBool());
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void helpOverlayTouchpadAndWheelScroll() {
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = 0.4;
        QVERIFY(ui.init("help-scroll", "en", false, seedMultiYearCatalog));
        ui.window->resize(QSize(900, 400));
        QTRY_COMPARE(ui.window->size(), QSize(900, 400));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        QTRY_VERIFY(grid->property("contentHeight").toReal() > grid->height());
        settle(ui.window);
        const qreal initialGridY = grid->property("contentY").toReal();

        pressChar(ui.window, '?');
        auto *help = ui.window->findChild<QObject *>("help");
        QVERIFY(help);
        QTRY_VERIFY(help->property("opened").toBool());
        auto *scroll = ui.window->findChild<QQuickItem *>("helpScroll");
        QVERIFY(scroll);
        QTRY_VERIFY(scroll->property("contentHeight").toReal() > scroll->height() + 80.0);
        auto *scroller = scroll->findChild<QObject *>("helpWheelScroller");
        InputClock clock;
        QVERIFY(clock.drive(scroller));
        settle(ui.window);

        const QPointF at = scroll->mapToScene(QPointF(scroll->width() / 2, scroll->height() / 2));
        const auto y = [scroll] { return scroll->property("contentY").toReal(); };
        const qreal maxY = qMax<qreal>(0.0, scroll->property("contentHeight").toReal() - scroll->height());

        // Slow quarter-pixel touchpad swipe tracks unrounded angleDelta smoothly.
        const qreal y0 = y();
        touchpadScroll(ui.window, at, -3, 20, 8);
        const qreal slowEnd = y();
        QVERIFY2(qAbs((slowEnd - y0) - 15.0) <= 2.0,
                 qPrintable(QStringLiteral("help popup 20 quarter-pixel steps moved %1 px, expected 15")
                                .arg(slowEnd - y0)));

        // Mouse-wheel notch eases smoothly within bounds.
        waylandWheel(ui.window, scroll, -1);
        QTRY_VERIFY(y() > slowEnd + 30.0);
        QTRY_VERIFY(!scroller->property("easing").toBool());
        QVERIFY(y() >= 0.0 && y() <= maxY + 0.5);

        // Closing the popup mid-coast cancels coasting and keeps contentY put.
        scroll->setProperty("contentY", 0);
        touchpadScroll(ui.window, at, -120, 6, 8);
        QVERIFY(scroller->property("coasting").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!help->property("visible").toBool());
        QTRY_VERIFY(!scroller->property("coasting").toBool());
        const qreal closedY = y();
        QTest::qWait(150);
        QVERIFY2(qAbs(y() - closedY) < 0.5, "help popup scrolled after closing");

        // Scrolling the popup never moves the photo grid behind it.
        QCOMPARE(grid->property("contentY").toReal(), initialGridY);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void wheelAfterNavigationKeepsJump_data() {
        QTest::addColumn<bool>("railJump");
        QTest::newRow("end-key") << false;
        QTest::newRow("timeline-rail") << true;
    }

    void wheelAfterNavigationKeepsJump() {
        QFETCH(bool, railJump);
        UiHarness ui;
        QVERIFY(ui.init("wheel-navigation", "en", false, seedMultiYearCatalog));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        auto *march = railJump ? ui.scrollScrubberToMonth(2019, 3) : nullptr;
        QVERIFY(!railJump || march);
        const qreal start = grid->property("contentY").toReal();
        waylandWheel(ui.window, grid, -1);

        // Use QtTest's synchronous window-input primitives: its click helpers
        // process queued events, which could run a frame and hide this race.
        if (railJump) {
            const QPointF pos = march->mapToScene(QPointF(march->width() / 2, march->height() / 2));
            const QPointF global = ui.window->mapToGlobal(pos);
            qt_handleMouseEvent(ui.window, pos, global, Qt::LeftButton, Qt::LeftButton,
                                QEvent::MouseButtonPress, Qt::NoModifier, QTest::lastMouseTimestamp += 10);
            qt_handleMouseEvent(ui.window, pos, global, Qt::NoButton, Qt::LeftButton,
                                QEvent::MouseButtonRelease, Qt::NoModifier, QTest::lastMouseTimestamp += 10);
        } else {
            qt_handleKeyEvent(ui.window, QEvent::KeyPress, Qt::Key_End, Qt::NoModifier);
            qt_handleKeyEvent(ui.window, QEvent::KeyRelease, Qt::Key_End, Qt::NoModifier);
        }
        const qreal jumpedY = grid->property("contentY").toReal();
        QVERIFY(jumpedY > start + 10000);
        waylandWheel(ui.window, grid, -1);
        QTest::qWait(650);
        QVERIFY2(grid->property("contentY").toReal() >= jumpedY - 0.5,
                 qPrintable(QStringLiteral("Pending ease undid jump from %1 to %2")
                                .arg(jumpedY).arg(grid->property("contentY").toReal())));
        if (!railJump)
            ui.verifyTileRenderedColor("icloud|2018-01-5", isGreenPixel, "oldest asset after End");

        // Navigation still works after cancelling the old target.
        pressKey(ui.window, Qt::Key_Home);
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "newest asset after Home");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void openingViewerCancelsWheelEase() {
        UiHarness ui;
        QVERIFY(ui.init("wheel-viewer", "en", false, seedMultiYearCatalog));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        pressKey(ui.window, Qt::Key_Home);
        const qreal start = grid->property("contentY").toReal();
        for (int i = 0; i < 6; ++i)
            waylandWheel(ui.window, grid, -1);
        QTRY_VERIFY(grid->property("contentY").toReal() > start);
        auto *scroller = grid->findChild<QObject *>("gridWheelScroller");
        QVERIFY(scroller);
        QVERIFY2(scroller->property("easing").toBool(), "the viewer must open mid-ease for this test to mean anything");
        pressKey(ui.window, Qt::Key_Return);
        QVERIFY(ui.backend->viewerOpen());
        QVERIFY(!grid->isVisible());
        QCOMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("2026-12-0.png"));
        // The hidden grid may round contentY to a whole pixel once (#66); a continued
        // ease moves it by many pixels in 650 ms.
        const qreal openedY = grid->property("contentY").toReal();
        QTest::qWait(650);
        QVERIFY2(qAbs(grid->property("contentY").toReal() - openedY) < 1.0,
                 qPrintable(QStringLiteral("grid moved from %1 to %2 behind the viewer")
                                .arg(openedY).arg(grid->property("contentY").toReal())));

        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(grid->isVisible());
        QVERIFY2(qAbs(grid->property("contentY").toReal() - openedY) < 1.0,
                 qPrintable(QStringLiteral("grid moved from %1 to %2 while the viewer was open")
                                .arg(openedY).arg(grid->property("contentY").toReal())));
        waylandWheel(ui.window, grid, -1);
        QTRY_VERIFY(grid->property("contentY").toReal() > openedY);
        pressKey(ui.window, Qt::Key_Home);
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "newest asset after returning");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #49: a sustained wheel spin through photos with no thumbnail on disk asks for the rows
    // on screen at viewport priority as it goes, not only once the wheel stops (the 120 ms
    // timer used to restart on every frame of the ease). Requests stay throttled and cover
    // one screen each, the view at rest gets its own, and nothing runs once it is idle.
    void wheelSpinPrioritizesVisibleThumbnails() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        const QString sidecar = recordingSidecar(ui.dir.path());
        QVERIFY(!sidecar.isEmpty());
        QVERIFY(ui.init("wheel-spin-priority", "en", false, seedUncachedICloudYears, sidecar, true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        auto *scroller = grid->findChild<QObject *>("gridWheelScroller");
        auto *timer = ui.window->findChild<QObject *>("viewportPrioTimer");
        QVERIFY(scroller && timer);
        QTRY_VERIFY(ui.visibleTile("icloud|2025-12-0"));
        const auto highFetches = [&](const QList<QJsonObject> &cmds) {
            return int(std::count_if(cmds.cbegin(), cmds.cend(), [](const QJsonObject &c) { return isThumbFetch(c, "high"); }));
        };
        QTRY_VERIFY(highFetches(recordedCommands(sidecar)) > 0); // the first screen
        QTRY_VERIFY(!timer->property("running").toBool());
        const int columns = ui.backend->rowModel()->columns();
        const qreal tile = ui.visibleTile("icloud|2025-12-0")->height();
        const int perScreen = (qCeil(grid->height() / tile) + 2) * columns;

        const int before = int(recordedCommands(sidecar).size());
        const qreal startY = grid->property("contentY").toReal();
        QElapsedTimer spin;
        spin.start();
        for (int i = 0; i < 40; ++i) {
            waylandWheel(ui.window, grid, -1, 40);
            QTest::qWait(40);
        }
        const qint64 spinMs = spin.elapsed();
        QVERIFY2(scroller->property("easing").toBool(), "the view must still be moving when the spin is measured");
        QVERIFY2(grid->property("contentY").toReal() - startY > 5 * grid->height(),
                 "the spin must cover several screens of uncached photos");
        const int duringEnd = int(recordedCommands(sidecar).size());
        QTRY_VERIFY(!scroller->property("easing").toBool());
        QTRY_VERIFY(!timer->property("running").toBool());
        QTRY_VERIFY(!ui.backend->viewportLookupPending()); // the last viewport's lookup has been applied
        // The view at rest is prioritized.
        QTRY_VERIFY(highFetches(recordedCommands(sidecar).mid(duringEnd)) > 0);
        QList<QJsonObject> all = caughtUpCommands(ui.backend.get(), sidecar, "2025-12-0");
        QVERIFY(!all.isEmpty());
        const int settled = int(all.size());
        all.removeLast(); // the marker
        struct Counts { int high = 0, highIds = 0, maxHighIds = 0, normal = 0, cancels = 0, cancelIds = 0; };
        const auto count = [&](int from, int to) {
            Counts n;
            for (const QJsonObject &c : all.mid(from, to - from)) {
                const int ids = int(c.value("asset_ids").toArray().size());
                if (isThumbFetch(c, "high")) {
                    ++n.high;
                    n.highIds += ids;
                    n.maxHighIds = qMax(n.maxHighIds, ids);
                } else if (isThumbFetch(c, "normal")) {
                    ++n.normal;
                } else if (isThumbCancel(c)) {
                    ++n.cancels;
                    n.cancelIds += ids;
                }
            }
            return n;
        };
        const Counts during = count(before, duringEnd);
        const Counts total = count(before, int(all.size()));
        for (const auto &[label, n] : {std::pair{"while spinning", during}, std::pair{"spin to rest", total}})
            qInfo("%s (%lld ms spin): %d viewport requests (%d ids, at most %d), %d background requests, "
                  "%d cancels (%d ids)", label, spinMs, n.high, n.highIds, n.maxHighIds, n.normal, n.cancels, n.cancelIds);
        // Healthy: one every ~120 ms (about 13 here). Broken: none until the wheel stops, or
        // one per frame (~100).
        QVERIFY2(during.high >= 3, qPrintable(QStringLiteral("only %1 viewport requests during a %2 ms spin")
                                                  .arg(during.high).arg(spinMs)));
        QVERIFY2(during.high <= spinMs / 60 + 2, qPrintable(QStringLiteral("%1 viewport requests during a %2 ms spin")
                                                                .arg(during.high).arg(spinMs)));
        QVERIFY2(total.maxHighIds <= perScreen, qPrintable(QStringLiteral("a viewport request asked for %1 photos; "
                                                                          "a screen holds at most %2")
                                                               .arg(total.maxHighIds).arg(perScreen)));

        // The photos on screen at rest are what was asked for last.
        const auto last = std::find_if(all.crbegin(), all.crend(), [](const QJsonObject &c) { return isThumbFetch(c, "high"); });
        QSet<QString> asked;
        for (const QJsonValue &id : last->value("asset_ids").toArray())
            asked.insert(id.toString());
        int onScreen = 0;
        QStringList missed;
        findItem(grid, [&](QQuickItem *i) {
            const QString key = i->property("compositeKey").toString();
            if (key.startsWith("icloud|") && inViewport(i, grid)) {
                ++onScreen;
                if (!asked.contains(key.mid(7)))
                    missed << key;
            }
            return false;
        });
        QVERIFY2(missed.isEmpty(), qPrintable("on screen but not prioritized: " + missed.join(", ")));
        QVERIFY(onScreen >= columns);

        // Idle: no timer, no more commands.
        QTest::qWait(500);
        QStringList late;
        for (const QJsonObject &c : recordedCommands(sidecar).mid(settled))
            late << QString::fromUtf8(QJsonDocument(c).toJson(QJsonDocument::Compact));
        QVERIFY2(late.isEmpty(), qPrintable("commands sent while idle: " + late.join(", ")));
        QVERIFY(!timer->property("running").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The viewport request covers the rows on screen even when the top or bottom probe of the
    // view falls in the gap between two rows. A top probe in the gap used to fall back to row
    // 0 and ask for every photo above the view at viewport priority; a bottom one, for 12 rows.
    void viewportPriorityLooksPastRowGaps() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        const QString sidecar = recordingSidecar(ui.dir.path());
        QVERIFY(!sidecar.isEmpty());
        QVERIFY(ui.init("viewport-priority-gaps", "en", false, seedUncachedICloudYears, sidecar, true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        auto *grid = named(ui.root, "gridList");
        auto *timer = ui.window->findChild<QObject *>("viewportPrioTimer");
        QVERIFY(grid && timer);
        auto *content = qvariant_cast<QQuickItem *>(grid->property("contentItem"));
        QVERIFY(content);
        QTRY_VERIFY(ui.visibleTile("icloud|2025-12-0"));
        const qreal spacing = grid->property("spacing").toReal();
        const int columns = ui.backend->rowModel()->columns();
        const int perScreen = (qCeil(grid->height() / ui.visibleTile("icloud|2025-12-0")->height()) + 2) * columns;
        const auto lastHighIds = [&](int from) {
            QSet<QString> ids;
            const QList<QJsonObject> cmds = recordedCommands(sidecar).mid(from);
            for (auto it = cmds.crbegin(); it != cmds.crend(); ++it) {
                if (isThumbFetch(*it, "high")) {
                    for (const QJsonValue &id : it->value("asset_ids").toArray())
                        ids.insert(id.toString());
                    break;
                }
            }
            return ids;
        };
        QTRY_VERIFY(!lastHighIds(0).isEmpty());
        grid->setProperty("contentY", 20 * grid->height()); // a few years down
        QTRY_VERIFY(!timer->property("running").toBool());

        for (const bool top : {true, false}) {
            // A row in the middle of the view; rest the probe 2 px below its bottom edge.
            QQuickItem *row = nullptr;
            const qreal mid = grid->property("contentY").toReal() + grid->height() / 2;
            for (QQuickItem *child : content->childItems()) {
                if (child->isVisible() && child->y() <= mid && child->y() + child->height() > mid)
                    row = child;
            }
            QVERIFY(row);
            const qreal gapY = row->y() + row->height() + 2;
            QVERIFY(spacing > 2);
            const int from = int(caughtUpCommands(ui.backend.get(), sidecar, "2025-12-0").size());
            QVERIFY(from > 0);
            grid->setProperty("contentY", top ? gapY - 8 : gapY + 8 - grid->height());
            QTRY_VERIFY(!timer->property("running").toBool());
            // The lookup for the previous position may still be under way, and its request can
            // land after the marker: wait for the one that covers what is on screen now.
            QStringList missed;
            (void)QTest::qWaitFor([&] {
                const QSet<QString> ids = lastHighIds(from);
                missed.clear();
                findItem(grid, [&](QQuickItem *i) {
                    const QString key = i->property("compositeKey").toString();
                    if (key.startsWith("icloud|") && inViewport(i, grid) && !ids.contains(key.mid(7)))
                        missed << key;
                    return false;
                });
                return missed.isEmpty();
            });
            QVERIFY2(missed.isEmpty(), qPrintable("on screen but not prioritized: " + missed.join(", ")));
            const QSet<QString> asked = lastHighIds(from);
            QVERIFY2(asked.size() <= perScreen, qPrintable(QStringLiteral("%1 probe in a gap: asked for %2 photos, a "
                                                                          "screen holds at most %3")
                                                               .arg(top ? "top" : "bottom").arg(asked.size()).arg(perScreen)));
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 13b. Scrolling down never flashes the newest year on the timeline rail. The rail
    //      follows the row at the top of the viewport; when that probe fell in the gap
    //      between two rows it used to fall back to row 0 (the newest year).
    void scrollingDownNeverFlashesNewestYear() {
        UiHarness ui;
        QVERIFY(ui.init("wheel-rail-flicker", "en", false, seedMultiYearCatalog));
        useDefaultWindowSize(ui.window);
        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(rail);
        const struct { const char *list; const char *button; } views[] = {
            {"gridList", nullptr}, {"yearsList", "granularity_years"}, {"monthsList", "granularity_months"}};
        for (const auto &view : views) {
            if (view.button) {
                click(ui.window, named(ui.root, view.button));
                QTRY_VERIFY(named(ui.root, view.list) && named(ui.root, view.list)->isVisible());
            }
            auto *list = named(ui.root, view.list);
            QTRY_VERIFY(list->property("count").toInt() > 3);
            const qreal origin = list->property("originY").toReal();
            const qreal maxY = origin + list->property("contentHeight").toReal() - list->height();
            QVERIFY2(maxY - origin > 700, view.list);
            // A long jump lands on rows the view has not built yet; once it has, the rail
            // must show the year actually at the top (not keep the old one).
            list->setProperty("contentY", origin);
            QTRY_COMPARE(rail->property("activeYear").toInt(), 2026);
            int lastYear = rail->property("activeYear").toInt();
            for (int dy = 1; dy < 700; ++dy) {
                list->setProperty("contentY", origin + dy);
                const int year = rail->property("activeYear").toInt();
                QVERIFY2(year <= lastYear,
                         qPrintable(QStringLiteral("%1 at contentY %2: rail jumped from %3 back to %4")
                                        .arg(view.list).arg(origin + dy).arg(lastYear).arg(year)));
                lastYear = year;
            }
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Sparse tail years share one viewport: selecting its last tiles must update the
    // rail even when ListView.Contain cannot move their rows to the viewport top.
    void timelineFollowsSelectedTailPhoto_data() {
        QTest::addColumn<QString>("granularity");
        QTest::addColumn<QString>("view");
        for (const QString &view : {QString("all"), QString("album"), QString("videos"), QString("favorites")}) {
            for (const QString &granularity : {QString("days"), QString("all")})
                QTest::newRow(qPrintable(view + "-" + granularity)) << granularity << view;
        }
    }

    void timelineFollowsSelectedTailPhoto() {
        QFETCH(QString, granularity);
        QFETCH(QString, view);
        UiHarness ui;
        auto seed = [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "DELETE FROM assets WHERE local_day < 20210101 "
                                        "AND asset_id NOT IN ('2020-01-0', '2019-03-0', '2018-01-0');"
                                        "UPDATE assets SET is_favorite = 1, media_kinds = "
                                            + QByteArray::number(chitra::MediaVideo) + ";"
                                        "UPDATE masters SET item_type = 'video';" // cached posters stay available
                                        "INSERT INTO albums (source_id, album_id, kind, title, sort_ascending, item_count) "
                                        "VALUES ('icloud', 'tail', 'album', 'Sparse years', 0, (SELECT COUNT(*) FROM assets));"
                                        "INSERT INTO album_assets (source_id, album_id, asset_id) "
                                        "SELECT source_id, 'tail', asset_id FROM assets;");
        };
        QVERIFY(ui.init("timeline-tail-selection-" + view + "-" + granularity, "en", false, seed));
        // Every view here holds the same photos, and the view's name changes before its photos
        // arrive: wait for them, or they land after End and take the grid back to the top.
        QSignalSpy loaded(ui.backend->rowModel(), &QAbstractItemModel::modelReset);
        if (view == "album") {
            ui.backend->openAlbum("icloud", "tail");
            QTRY_COMPARE(ui.backend->activeAlbumId(), QString("tail"));
        } else {
            ui.backend->setView(view);
        }
        QTRY_COMPARE(ui.backend->activeView(), view);
        if (view != "all") // the view at startup, already loaded
            QTRY_VERIFY(!loaded.isEmpty());
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        pressChar(ui.window, granularity == "days" ? '3' : '4');
        QTRY_COMPARE(ui.backend->gridGranularity(), granularity);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        settle(ui.window);
        auto *grid = named(ui.root, "gridList");
        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(grid && rail);
        pressKey(ui.window, Qt::Key_End);
        QTRY_VERIFY(ui.visibleTile("icloud|2018-01-0"));
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0"));
        for (const auto &key : {QString("icloud|2019-03-0"), QString("icloud|2018-01-0")}) {
            click(ui.window, ui.visibleTile(key));
            QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), key);
            ui.verifyTileRenderedColor(key, key.contains("2019") ? isRedPixel : isGreenPixel,
                                       "selected sparse tail photo");
            QTRY_COMPARE(rail->property("activeYear").toInt(), key.mid(7, 4).toInt());
            QTRY_COMPARE(rail->property("activeMonth").toInt(), key.mid(12, 2).toInt());
        }
        // Keyboard focus can change without scrolling at the bottom as well.
        pressKey(ui.window, Qt::Key_Left);
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2019-03-0"));
        QTRY_COMPARE(rail->property("activeYear").toInt(), 2019);
        QTRY_COMPARE(rail->property("activeMonth").toInt(), 3);
        auto *area = named(ui.root, "gridArea");
        auto *scroller = ui.window->findChild<QObject *>("gridWheelScroller");
        QVERIFY(scroller);
        for (const bool keyboardSelection : {true, false}) {
            const qreal before = grid->property("contentY").toReal();
            // Short high-resolution steps leave the last dense row hit-testable.
            wheel(ui.window, grid, 12);
            QTRY_VERIFY(grid->property("contentY").toReal() < before);
            // WheelScroller animates contentY itself: ListView.moving stays false.
            QTRY_VERIFY(!scroller->property("easing").toBool());
            QTRY_VERIFY(!scroller->property("coasting").toBool());
            QTRY_VERIFY(!grid->property("moving").toBool());
            QTRY_VERIFY(rail->property("activeYear").toInt() > 2019);
            QVERIFY(ui.visibleTile("icloud|2019-03-0"));
            // Neither path changes focus, so no focusChanged signal is emitted.
            if (keyboardSelection)
                pressChar(ui.window, 'X');
            else
                click(ui.window, ui.visibleTile("icloud|2019-03-0"), Qt::ControlModifier);
            QTRY_COMPARE(rail->property("activeYear").toInt(), 2019);
            QVERIFY(ui.backend->isSelected(ui.backend->focusedIndex()));
            if (keyboardSelection)
                pressChar(ui.window, 'X'); // clear the selection for the mouse path
        }
        // Go to date lands on 2018 in the same final screen: the rail shows 2018 too.
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        typeText(ui.window, "2018-01-01");
        pressKey(ui.window, Qt::Key_Return);
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2018-01-0"));
        QTRY_COMPARE(rail->property("activeYear").toInt(), 2018);
        QCOMPARE(rail->property("activeMonth").toInt(), 1);
        pressKey(ui.window, Qt::Key_Home);
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "newest photo after selection and scroll");
        QTRY_COMPARE(area->property("activeYear").toInt(), 2026);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineKeepsViewportYearAcrossFocusIndexRemap() {
        UiHarness ui;
        QVERIFY(ui.init("timeline-index-remap", "en", false, seedMultiYearCatalog,
                        catalogBatchSidecar(ui.dir.path()), true));
        QTRY_COMPARE(ui.backend->rowModel()->loadedCount(), 648);
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        auto *grid = named(ui.root, "gridList");
        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(grid && rail);
        auto *march = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(march);
        click(ui.window, march);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0"));
        click(ui.window, ui.visibleTile("icloud|2019-03-0"));
        const int focused = ui.backend->focusedIndex();
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(focused), QString("icloud|2019-03-0"));

        // Set up a newer viewport without changing the selected photo, then scroll it.
        const int row = ui.backend->rowModel()->firstRowForYearMonth(2024, 3);
        QVERIFY(QMetaObject::invokeMethod(grid, "positionViewAtIndex", Q_ARG(int, row), Q_ARG(int, 0)));
        QTRY_VERIFY(ui.visibleTile("icloud|2024-03-0"));
        wheel(ui.window, grid, 12);
        auto *scroller = ui.window->findChild<QObject *>("gridWheelScroller");
        QVERIFY(scroller);
        QTRY_VERIFY(!scroller->property("easing").toBool());
        QTRY_COMPARE(rail->property("activeYear").toInt(), 2024);
        QVERIFY(!ui.visibleTile("icloud|2019-03-0"));
        ui.verifyTileRenderedColor("icloud|2024-03-0", isGreenPixel, "viewport before index remap");

        const QString dataDir = ui.dir.filePath("data");
        QVERIFY(addNewestPhoto(dataDir, "inserted", 16, 3000));
        QVERIFY(execCatalog(dataDir, "UPDATE assets SET local_day = 20200616, capture_epoch_ms = 1592308800000 "
                                    "WHERE asset_id = 'inserted';"));
        QVector<int> yearsDuringRemap;
        QObject observer;
        connect(ui.backend.get(), &chitra::Backend::focusChanged, &observer, [&] {
            yearsDuringRemap.push_back(rail->property("activeYear").toInt());
        });
        QSignalSpy remapped(ui.backend.get(), &chitra::Backend::focusChanged);
        ui.backend->refreshNow();
        QTRY_COMPARE(ui.backend->rowModel()->loadedCount(), 649);
        QTRY_COMPARE(ui.backend->focusedIndex(), focused + 1);
        QVERIFY(!remapped.isEmpty());
        for (const int year : yearsDuringRemap)
            QCOMPARE(year, 2024);
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2019-03-0"));
        ui.verifyTileRenderedColor("icloud|2024-03-0", isGreenPixel, "viewport after index remap");
        QTRY_COMPARE(rail->property("activeYear").toInt(), 2024);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 14. All-in-one-page timeline: Fisheye fits all years without scrolling, toggling to
    //     2D Heatmap gives direct 1-click access to March 2019 (verified by red pixels),
    //     Auto-Peek shrinks resting width, and the style persists in settings.ini.
    void timelineToggleHeatmapAndPersistence() {
        UiHarness ui;
        QVERIFY(ui.init("timeline-heatmap", "en", false, seedMultiYearCatalog));
        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(rail && rail->isVisible());

        // Every year from 2026 down to 2018 is already visible on one page with zero rail scroll.
        QVERIFY(inViewport(named(rail, "timelineYear_2026"), rail));
        QVERIFY(inViewport(named(rail, "timelineYear_2018"), rail));
        QCOMPARE(ui.backend->timelineStyle(), QString("fisheye"));

        // Click the inline toggle button to switch to 2D Heatmap Matrix.
        click(ui.window, named(rail, "timelineStyleToggle"));
        QTRY_COMPARE(ui.backend->timelineStyle(), QString("heatmap"));
        QTRY_VERIFY(named(rail, "heatmapMonth_2019_3") != nullptr);
        QTRY_VERIFY(inViewport(named(rail, "heatmapMonth_2019_3"), rail));

        // Direct 1-click on March 2019 cell jumps straight to March 2019 and paints red tile pixels.
        click(ui.window, named(rail, "heatmapMonth_2019_3"));
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "Heatmap 1-click March 2019 red");
        QVERIFY(ui.snapshot("heatmap-2019-03"));

        // Toggle Auto-Peek shrinks the resting rail width without warnings.
        click(ui.window, named(rail, "heatmapPinToggle"));
        QTRY_VERIFY(!ui.backend->heatmapPinned());
        QTRY_VERIFY(rail->width() < 70);

        // Keyboard shortcut T toggles back to Fisheye and back to Heatmap.
        pressChar(ui.window, 'T');
        QTRY_COMPARE(ui.backend->timelineStyle(), QString("fisheye"));
        pressChar(ui.window, 'T');
        QTRY_COMPARE(ui.backend->timelineStyle(), QString("heatmap"));

        // Verify persistence in settings.ini.
        QSettings saved(QDir(ui.dir.filePath("data")).filePath("settings.ini"), QSettings::IniFormat);
        QCOMPARE(saved.value("ui/timeline_style").toString(), QString("heatmap"));
        QCOMPARE(saved.value("ui/heatmap_pinned").toBool(), false);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 14b. Hovering the fisheye rail of a library that spans only a few years must not
    //      flicker. Each year's band was taller than the expanded height, so expanding the
    //      hovered year shrank it out from under a still cursor; the neighbour then expanded,
    //      which moved the first year back under the cursor, and so on every frame.
    void fisheyeHoverIsStableWithFewYears() {
        UiHarness ui;
        QVERIFY(ui.init("fisheye-few-years", "en", false, seedFewYearsCatalog));
        ui.window->resize(QSize(1120, 1300));
        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(rail && rail->isVisible());
        QCOMPARE(ui.backend->timelineStyle(), QString("fisheye"));
        const int years[] = {2025, 2024, 2023};
        for (int year : years)
            QTRY_VERIFY(named(rail, QStringLiteral("timelineYear_%1").arg(year)));
        auto *top = named(rail, "timelineYear_2025");
        QTRY_VERIFY(top->height() > 300); // the regime the bug needs: bands taller than 204 px

        auto bandRect = [&](int year) {
            auto *band = named(rail, QStringLiteral("timelineYear_%1").arg(year));
            return QRectF(band->mapToScene(QPointF(0, 0)), QSizeF(band->width(), band->height()));
        };
        // Probe the top, middle and bottom of every year band as laid out at rest, letting the
        // cursor rest at each: the expanded year must be the one under the cursor, and must
        // stay put while the cursor does not move.
        QList<QPoint> probes;
        for (int year : years) {
            const QRectF band = bandRect(year);
            for (qreal f : {0.05, 0.5, 0.95})
                probes << QPoint(qRound(band.center().x()), qRound(band.top() + f * band.height()));
        }
        for (const QPoint &pos : probes) {
            QTest::mouseMove(ui.window, pos);
            QTRY_VERIFY(rail->property("expandedYear").toInt() > 0);
            QTest::qWait(30);
            const int expanded = rail->property("expandedYear").toInt();
            QSignalSpy changes(rail, SIGNAL(expandedYearChanged()));
            QTest::qWait(120);
            QVERIFY2(changes.isEmpty(),
                     qPrintable(QStringLiteral("cursor at y=%1: expanded year flipped %2 times (from %3)")
                                    .arg(pos.y()).arg(changes.count()).arg(expanded)));
            for (int year : years) {
                if (year != expanded && bandRect(year).contains(QPointF(pos)))
                    QFAIL(qPrintable(QStringLiteral("cursor at y=%1 is over %2 but %3 is expanded")
                                         .arg(pos.y()).arg(year).arg(expanded)));
            }
        }
        QVERIFY(ui.snapshot("expanded"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 14c. Smart Hybrid decade collapse: when many populated years (1972..2026) compete for
    //      rail height, the active decade stays unpacked for direct year/month access while
    //      inactive decades collapse into compact decade bands. Clicking a collapsed decade
    //      jumps there and unpacks it in both Ribbon and Heatmap modes, with zero overflow
    //      even when expanded or resized to a short tiled window.
    void timelineCollapsesToDecadesWhenManyYears() {
        UiHarness ui;
        QVERIFY(ui.init("timeline-many-years", "en", false, seedManyYearsCatalog));
        if (isOffscreenPlatform())
            ui.window->resize(QSize(1120, 740));
        settle(ui.window);

        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(rail && rail->isVisible());
        QTRY_VERIFY(rail->property("decadeCollapsed").toBool());
        QCOMPARE(rail->property("activeDecade").toInt(), 2020);
        settle(ui.window);

        auto verifyFitsInsideRail = [&](QQuickItem *item, const char *desc) {
            QVERIFY2(item != nullptr && inViewport(item, rail), desc);
            const QPointF topLeft = item->mapToItem(rail, QPointF(0, 0));
            const QPointF bottomRight = item->mapToItem(rail, QPointF(item->width(), item->height()));
            QVERIFY2(topLeft.y() >= -0.5 && bottomRight.y() <= rail->height() + 0.5,
                     qPrintable(QStringLiteral("%1 clipped outside rail [%2..%3] vs rail height %4")
                                    .arg(desc).arg(topLeft.y()).arg(bottomRight.y()).arg(rail->height())));
        };

        auto verifyBalancedCollapsedDecades = [&](const QString &prefix, std::initializer_list<int> decades) {
            qreal minH = 1e9, maxH = 0;
            for (int dec : decades) {
                auto *item = named(rail, prefix + QString::number(dec));
                QVERIFY2(item, qPrintable(prefix + QString::number(dec)));
                verifyFitsInsideRail(item, qPrintable(prefix + QString::number(dec)));
                minH = std::min(minH, item->height());
                maxH = std::max(maxH, item->height());
            }
            QVERIFY2(maxH - minH <= 4.0,
                     qPrintable(QStringLiteral("%1 collapsed decade heights unbalanced: min=%2 max=%3")
                                    .arg(prefix).arg(minH).arg(maxH)));
        };

        // Recent decade (2020s) is immediately unpacked; older decades are collapsed pills.
        verifyFitsInsideRail(named(rail, "timelineYear_2026"), "2026 unpacked");
        verifyFitsInsideRail(named(rail, "timelineYear_2025"), "2025 unpacked");
        verifyFitsInsideRail(named(rail, "timelineYear_2020"), "2020 unpacked");
        verifyBalancedCollapsedDecades("timelineDecade_", {2010, 2000, 1990, 1980, 1970, 1960, 1950});
        QVERIFY(ui.snapshot("many-years-ribbon-2020s"));

        // Direct hover/jump into a recent year's month (July 2025 -> blue pixels) without
        // clipping the bottom-most collapsed decade.
        auto *july2025 = ui.scrollScrubberToMonth(2025, 7);
        QVERIFY(july2025 != nullptr);
        settle(ui.window);
        verifyFitsInsideRail(named(rail, "timelineDecade_1950"), "1950s still inside rail with 2025 expanded");
        click(ui.window, july2025);
        ui.verifyTileRenderedColor("icloud|2025-07-0", isBluePixel, "Ribbon July 2025 blue");

        // Clicking a sparse oldest decade (1950s, only 1 photo -> shorter than 1 viewport)
        // must keep 1950s unpacked even when the grid clamps at the bottom, until user scrolls.
        auto *dec1950 = named(rail, "timelineDecade_1950");
        QVERIFY(dec1950 && inViewport(dec1950, rail));
        click(ui.window, dec1950);
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1950);
        QTRY_VERIFY(named(rail, "timelineYear_1954") && inViewport(named(rail, "timelineYear_1954"), rail));
        QTest::qWait(50);
        settle(ui.window);
        QCOMPARE(rail->property("activeDecade").toInt(), 1950);
        QVERIFY(inViewport(named(rail, "timelineYear_1954"), rail));

        // Subsequent user wheel scroll up moves away from the clamped bottom and follows the grid again.
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        for (int i = 0; i < 6 && rail->property("activeDecade").toInt() == 1950; ++i) {
            wheel(ui.window, grid, 360);
            QTest::qWait(30);
        }
        QTRY_VERIFY(rail->property("activeDecade").toInt() != 1950);

        // Clicking a collapsed decade (1990s) jumps to the 1990s, collapses 2020s, and unpacks 1990s.
        auto *dec1990 = named(rail, "timelineDecade_1990");
        QVERIFY(dec1990 && inViewport(dec1990, rail));
        click(ui.window, dec1990);
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1990);
        QTRY_VERIFY(named(rail, "timelineDecade_2020") && inViewport(named(rail, "timelineDecade_2020"), rail));
        QTRY_VERIFY(named(rail, "timelineYear_1994") && inViewport(named(rail, "timelineYear_1994"), rail));
        settle(ui.window);
        verifyBalancedCollapsedDecades("timelineDecade_", {2020, 2010, 2000, 1980, 1970, 1960, 1950});
        QVERIFY(ui.snapshot("many-years-ribbon-1990s"));

        // Hovering unpacked 1994 and clicking June 1994 paints red pixels.
        auto *june1994 = ui.scrollScrubberToMonth(1994, 6);
        QVERIFY(june1994 != nullptr);
        click(ui.window, june1994);
        ui.verifyTileRenderedColor("icloud|1994-06-0", isRedPixel, "Ribbon June 1994 red");

        // Keyboard activation on a collapsed Ribbon decade unpacks it and transfers focus inside.
        auto *dec1980 = named(rail, "timelineDecade_1980");
        QVERIFY(dec1980 && dec1980->property("activeFocusOnTab").toBool());
        dec1980->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(dec1980->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1980);
        QTRY_VERIFY(named(rail, "timelineDecadeHeader_1980") && named(rail, "timelineDecadeHeader_1980")->hasActiveFocus());

        // Switch to 2D Heatmap (T): active 1980s stays unpacked, other decades collapse to heatmapDecade_*.
        pressChar(ui.window, 'T');
        QTRY_COMPARE(ui.backend->timelineStyle(), QString("heatmap"));
        QTRY_VERIFY(named(rail, "heatmapDecade_1970") && inViewport(named(rail, "heatmapDecade_1970"), rail));
        QTRY_VERIFY(named(rail, "heatmapDecade_2020") && inViewport(named(rail, "heatmapDecade_2020"), rail));

        // Keyboard Space activation on a collapsed Heatmap decade unpacks it and transfers focus inside.
        auto *hmDec2000 = named(rail, "heatmapDecade_2000");
        QVERIFY(hmDec2000 && hmDec2000->property("activeFocusOnTab").toBool());
        hmDec2000->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(hmDec2000->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Space);
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 2000);
        QTRY_VERIFY(named(rail, "heatmapDecadeHeader_2000") && named(rail, "heatmapDecadeHeader_2000")->hasActiveFocus());

        // Click 1970s in Heatmap -> unpacks 1970s -> 1-click Sept 1975 paints purple pixels.
        click(ui.window, named(rail, "heatmapDecade_1970"));
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1970);
        QTRY_VERIFY(named(rail, "heatmapMonth_1975_9") && inViewport(named(rail, "heatmapMonth_1975_9"), rail));
        click(ui.window, named(rail, "heatmapMonth_1975_9"));
        auto isPurplePixel = [](const QColor &c) { return c.red() > 110 && c.blue() > 150 && c.green() < 80; };
        ui.verifyTileRenderedColor("icloud|1975-09-0", isPurplePixel, "Heatmap Sept 1975 purple");
        settle(ui.window);
        verifyBalancedCollapsedDecades("heatmapDecade_", {2020, 2010, 2000, 1990, 1980, 1960, 1950});
        QVERIFY(ui.snapshot("many-years-heatmap-1970s"));

        // Switch back to Ribbon, focus 1990s (10 active years + 7 collapsed decades), shrink to
        // a short tiled window (900x480): keep year navigation when readable months cannot fit.
        // A slightly taller window exposes first/last months without clipping surrounding decades.
        pressChar(ui.window, 'T');
        QTRY_COMPARE(ui.backend->timelineStyle(), QString("fisheye"));
        click(ui.window, named(rail, "timelineDecade_1990"));
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1990);
        if (isOffscreenPlatform()) {
            ui.window->resize(QSize(900, 480));
            QTRY_COMPARE(ui.root->width(), qreal(900));
            QTRY_COMPARE(ui.root->height(), qreal(480));
            settle(ui.window);
            auto *shortYear = named(rail, "timelineYear_1994");
            QVERIFY(shortYear);
            click(ui.window, shortYear);
            ui.verifyTileRenderedColor("icloud|1994-12-0", isGreenPixel, "Short rail retains year navigation");
            // The pinned font needs 190 px for months; the host needs 166. Give the
            // positive expansion case room for either instead of assuming 520 px fits.
            const int expandedWindowHeight = 480 + qCeil(rail->property("minimumExpandedYearHeight").toReal());
            ui.window->resize(QSize(900, expandedWindowHeight));
            QTRY_COMPARE(ui.root->height(), qreal(expandedWindowHeight));
            auto *dec1994 = ui.scrollScrubberToMonth(1994, 12);
            QVERIFY(dec1994 != nullptr);
            settle(ui.window);
            auto *jan1994 = named(rail, "timelineMonth_1994_1");
            auto *band1994 = named(rail, "timelineYear_1994");
            QVERIFY(jan1994 && band1994);
            verifyFitsInsideRail(dec1994, "Dec 1994 fits in the taller window");
            verifyFitsInsideRail(jan1994, "Jan 1994 fits in the taller window");
            QVERIFY(inViewport(dec1994, band1994));
            QVERIFY(inViewport(jan1994, band1994));
            verifyFitsInsideRail(named(rail, "timelineDecade_2020"), "2020s fits in the taller window with 1994 expanded");
            verifyFitsInsideRail(named(rail, "timelineDecade_1950"), "1950s fits in the taller window with 1994 expanded");
            click(ui.window, dec1994);
            QTRY_COMPARE(rail->property("activeMonth").toInt(), 12);
            ui.verifyTileRenderedColor("icloud|1994-12-0", isGreenPixel, "Short rail December 1994");
            click(ui.window, jan1994);
            QTRY_COMPARE(rail->property("activeMonth").toInt(), 1);
            ui.verifyTileRenderedColor("icloud|1994-01-0", isGreenPixel, "Short rail January 1994");
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineDecadeFocusFollowsVisibleControls_data() {
        QTest::addColumn<bool>("heatmap");
        QTest::addColumn<bool>("accessible");
        QTest::newRow("ribbon-scroll") << false << false;
        QTest::newRow("heatmap-scroll") << true << false;
        QTest::newRow("ribbon-accessible") << false << true;
        QTest::newRow("heatmap-accessible") << true << true;
    }

    void timelineDecadeFocusFollowsVisibleControls() {
        QFETCH(bool, heatmap);
        QFETCH(bool, accessible);
        UiHarness ui;
        QVERIFY(ui.init("decade-focus", "en", false, seedManyYearsCatalog));
        if (heatmap)
            pressChar(ui.window, 'T');
        const QString prefix = heatmap ? "heatmap" : "timeline";
        auto *rail = named(ui.root, "scrubberRail");
        auto *band = named(rail, prefix + "Decade_1990");
        QVERIFY(band && inViewport(band, rail));
        if (accessible) {
            QVERIFY(!band->hasActiveFocus());
            auto *iface = QAccessible::queryAccessibleInterface(band);
            QVERIFY(iface && iface->actionInterface());
            iface->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
        } else {
            band->forceActiveFocus(Qt::TabFocusReason);
            pressKey(ui.window, Qt::Key_Return);
        }
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1990);
        auto *header = named(rail, prefix + "DecadeHeader_1990");
        QVERIFY(header);
        QTRY_VERIFY(header->hasActiveFocus());
        QVERIFY(!ui.backend->viewerOpen());
        if (!accessible) {
            auto *grid = named(ui.root, "gridList");
            QVERIFY(grid);
            for (int i = 0; i < 24 && rail->property("activeDecade").toInt() == 1990; ++i) {
                wheel(ui.window, grid, 360);
                QTest::qWait(30);
            }
            QTRY_VERIFY(rail->property("activeDecade").toInt() != 1990);
            settle(ui.window);
            QVERIFY(band->isVisible());
            // Focus handoff uses Qt.callLater; polish alone does not drain that queue.
            QTRY_VERIFY(band->hasActiveFocus());
            QVERIFY(!header->hasActiveFocus());
            pressKey(ui.window, Qt::Key_Return);
            QTRY_COMPARE(rail->property("activeDecade").toInt(), 1990);
            QTRY_VERIFY(header->hasActiveFocus());
            // Switching styles destroys the header: return focus to the grid so Return works.
            pressChar(ui.window, 'T');
            QTRY_VERIFY(ui.hasVisibleLibraryFocus());
            pressKey(ui.window, Qt::Key_Return);
            QTRY_VERIFY(ui.backend->viewerOpen());
            ui.backend->closeViewer();

        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineSelectionLifecycle_data() {
        QTest::addColumn<bool>("heatmap");
        QTest::addColumn<QString>("transition");
        for (bool heatmap : {false, true}) {
            for (const char *transition : {"key-year", "key-month", "history-year", "history-month",
                                          "count", "wheel", "boundary-month", "boundary-direct", "bracket-clamp", "bracket-pending",
                                          "key-pending", "insert-year", "insert-month",
                                          "wheel-years", "wheel-months",
                                          "drag-years", "drag-months", "mouse-focus", "scroll-focus", "view"}) {
                const QByteArray name = QByteArray(heatmap ? "heatmap-" : "ribbon-") + transition;
                QTest::newRow(name.constData()) << heatmap << QString::fromLatin1(transition);
            }
        }
    }

    void timelineSelectionLifecycle() {
        QFETCH(bool, heatmap);
        QFETCH(QString, transition);
        UiHarness ui;
        if (transition.startsWith("insert-")) {
            // A connected sidecar lets a refresh pick up the row inserted below.
            QVERIFY(ui.init("timeline-selection-lifecycle", "en", false, seedManyYearsCatalog,
                            catalogBatchSidecar(ui.dir.path()), true));
            QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        } else {
            QVERIFY(ui.init("timeline-selection-lifecycle", "en", false, seedManyYearsCatalog));
        }
        const QString view = transition.endsWith("-years") ? "years"
                           : transition.endsWith("-months") ? "months" : "days";
        if (view != "days") {
            click(ui.window, named(ui.root, "granularity_" + view));
            QTRY_VERIFY(named(ui.root, view + "List") && named(ui.root, view + "List")->isVisible());
        }
        if (heatmap)
            pressChar(ui.window, 'T');
        auto *rail = named(ui.root, "scrubberRail");
        auto *gridArea = named(ui.root, "gridArea");
        auto *grid = named(ui.root, "gridList");
        QVERIFY(rail && gridArea && grid);
        const QString prefix = heatmap ? "heatmap" : "timeline";
        if (transition.startsWith("insert-")) {
            // A real insertion changes the row count before catalogUpdated arrives.
            if (transition == "insert-month") {
                QVERIFY(QMetaObject::invokeMethod(rail, "selectDecadeForJump", Q_ARG(QVariant, 1950)));
                QVERIFY(QMetaObject::invokeMethod(gridArea, "jumpGridToYearMonth", Q_ARG(QVariant, 1954),
                                                  Q_ARG(QVariant, 5), Q_ARG(QVariant, QString())));
            } else {
                click(ui.window, named(rail, prefix + "Decade_1950"));
            }
            QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
            QCOMPARE(rail->property("selectedDecade").toInt(), 1950);
            const int loaded = ui.backend->rowModel()->loadedCount();
            QVERIFY(addNewestPhoto(ui.dir.filePath("data"), "inserted", 16, 3000));
            ui.backend->refreshNow();
            QTRY_COMPARE(ui.backend->rowModel()->loadedCount(), loaded + 1);
            settle(ui.window);
            QCoreApplication::processEvents();
            QCOMPARE(rail->property("selectedDecade").toInt(), 1950);
            QCOMPARE(rail->property("activeDecade").toInt(), 1950);
            ui.verifyTileRenderedColor("icloud|1954-05-0", isGreenPixel, "Insertion retains sparse target");
        } else if (transition == "key-pending") {
            ui.window->resize(QSize(900, 480));
            QTRY_COMPARE(ui.root->height(), qreal(480));
            auto *band = named(rail, prefix + "Decade_1950");
            QVERIFY(band);
            auto *iface = QAccessible::queryAccessibleInterface(band);
            QVERIFY(iface && iface->actionInterface());
            iface->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
            QCOMPARE(rail->property("pendingFocusDecade").toInt(), 1950);
            pressKey(ui.window, Qt::Key_Right);
            QCOMPARE(rail->property("pendingFocusDecade").toInt(), -1);
            // The superseded handoff must not move focus to the header afterwards.
            settle(ui.window);
            QCoreApplication::processEvents();
            QVERIFY(!rail->hasActiveFocus());
        } else if (transition.startsWith("bracket-")) {
            ui.window->resize(QSize(900, 480));
            QTRY_COMPARE(ui.root->height(), qreal(480));
            auto *band = named(rail, prefix + "Decade_1950");
            QVERIFY(band);
            if (transition == "bracket-pending") {
                auto *iface = QAccessible::queryAccessibleInterface(band);
                QVERIFY(iface && iface->actionInterface());
                iface->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
                QCOMPARE(rail->property("pendingFocusDecade").toInt(), 1950);
                QVERIFY(QMetaObject::invokeMethod(ui.window, "jumpToAdjacentMonth", Q_ARG(QVariant, -1)));
                QCOMPARE(rail->property("pendingFocusDecade").toInt(), -1);
            } else {
                click(ui.window, band);
                QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
                QCOMPARE(gridArea->property("activeYear").toInt(), 1960);
                pressKey(ui.window, Qt::Key_BracketLeft);
            }
            QTRY_COMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|1960-04-0"));
            QCOMPARE(rail->property("selectedDecade").toInt(), -1);
            QTRY_COMPARE(rail->property("activeDecade").toInt(), 1960);
            ui.verifyTileRenderedColor("icloud|1960-04-0", isGreenPixel, "Bracket navigation leaves sparse decade");
            if (transition == "bracket-pending") {
                QVERIFY(QMetaObject::invokeMethod(gridArea, "jumpGridToYearMonth", Q_ARG(QVariant, 1954),
                                                  Q_ARG(QVariant, 5), Q_ARG(QVariant, QString())));
                ui.verifyTileRenderedColor("icloud|1954-05-0", isGreenPixel, "Direct sparse month after cancellation");
                // The cancelled handoff must not move focus to the header once its decade unpacks again.
                settle(ui.window);
                QCoreApplication::processEvents();
                QCOMPARE(rail->property("activeDecade").toInt(), 1950);
                QVERIFY(!rail->hasActiveFocus());
            }
        } else if (transition.startsWith("boundary-")) {
            if (transition == "boundary-direct") {
                QVERIFY(QMetaObject::invokeMethod(gridArea, "jumpGridToYearMonth", Q_ARG(QVariant, 1954),
                                                  Q_ARG(QVariant, 5), Q_ARG(QVariant, QString())));
            } else {
                QVERIFY(QMetaObject::invokeMethod(rail, "selectDecadeForJump", Q_ARG(QVariant, 1950)));
                QVERIFY(QMetaObject::invokeMethod(rail, "jumpToYearMonthRequested", Q_ARG(int, 1954),
                                                  Q_ARG(int, 5), Q_ARG(QString, QString())));
            }
            QCoreApplication::processEvents();
            settle(ui.window);
            QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
            const qreal before = grid->property("contentY").toReal();
            int row = -1;
            QVERIFY(QMetaObject::invokeMethod(grid, "indexAt", Q_RETURN_ARG(int, row),
                                              Q_ARG(qreal, 16), Q_ARG(qreal, before + 8)));
            if (row < 0)
                QVERIFY(QMetaObject::invokeMethod(grid, "indexAt", Q_RETURN_ARG(int, row),
                                                  Q_ARG(qreal, 16), Q_ARG(qreal, before + 13)));
            QVERIFY(row >= 0);
            const int actualYear = ui.backend->rowModel()->yearForRow(row);
            QVERIFY(actualYear > 1954);
            wheel(ui.window, grid, -120); // already at the oldest boundary: no content movement
            QCOMPARE(grid->property("contentY").toReal(), before);
            QTRY_COMPARE(rail->property("selectedDecade").toInt(), -1);
            QCOMPARE(rail->property("activeDecade").toInt(), actualYear / 10 * 10);
        } else if (transition.endsWith("focus")) {
            auto *band = named(rail, prefix + "Decade_1990");
            QVERIFY(band && band->isVisible());
            band->forceActiveFocus(Qt::TabFocusReason);
            QVERIFY(band->hasActiveFocus());
            if (transition == "mouse-focus") {
                click(ui.window, band);
            } else {
                QVERIFY(QMetaObject::invokeMethod(gridArea, "jumpGridToYear", Q_ARG(QVariant, 1995)));
            }
            QTRY_COMPARE(rail->property("activeDecade").toInt(), 1990);
            QTRY_VERIFY(!band->isVisible());
            auto *header = named(rail, prefix + "DecadeHeader_1990");
            QVERIFY(header);
            QTRY_VERIFY(header->hasActiveFocus());
            pressKey(ui.window, Qt::Key_Return);
            QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|1999-10-0"));
        } else if (transition.startsWith("key-") || transition.startsWith("history-")) {
            // Deliver both actions synchronously, before Qt.callLater repositions the rail jump.
            QVERIFY(QMetaObject::invokeMethod(rail, "selectDecadeForJump", Q_ARG(QVariant, 1950)));
            if (transition.endsWith("month")) {
                QVERIFY(QMetaObject::invokeMethod(rail, "jumpToYearMonthRequested", Q_ARG(int, 1954),
                                                  Q_ARG(int, 5), Q_ARG(QString, QString())));
            } else {
                QVERIFY(QMetaObject::invokeMethod(rail, "jumpToYearRequested", Q_ARG(int, 1954)));
            }
            QVERIFY(rail->property("jumpInFlight").toBool());
            if (transition.startsWith("key-"))
                ui.backend->moveFocusHome();
            else
                ui.backend->goBack();
            QVERIFY(!rail->property("jumpInFlight").toBool());
            QCOMPARE(rail->property("selectedDecade").toInt(), -1);
            QCoreApplication::processEvents();
            QTRY_VERIFY(ui.visibleTile("icloud|2026-10-0"));
            QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2026-10-0"));
            // Observe between two queued positionings: the obsolete callback must not
            // settle the newer jump, even when both target the very same row.
            QQmlComponent observerComponent(&ui.engine);
            observerComponent.setData("import QtQuick\nQtObject { property var rail; property bool latched: false; "
                                      "function queue() { Qt.callLater(() => latched = rail.jumpInFlight) } }", QUrl());
            std::unique_ptr<QObject> observer(observerComponent.create());
            QVERIFY(observer);
            observer->setProperty("rail", QVariant::fromValue<QObject *>(rail));
            QVERIFY(QMetaObject::invokeMethod(rail, "selectDecadeForJump", Q_ARG(QVariant, 1950)));
            QVERIFY(QMetaObject::invokeMethod(rail, "jumpToYearRequested", Q_ARG(int, 1954)));
            QVERIFY(QMetaObject::invokeMethod(observer.get(), "queue"));
            QVERIFY(QMetaObject::invokeMethod(rail, "selectDecadeForJump", Q_ARG(QVariant, 1950)));
            QVERIFY(QMetaObject::invokeMethod(rail, "jumpToYearRequested", Q_ARG(int, 1954)));
            QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
            QVERIFY(observer->property("latched").toBool());
            QCOMPARE(rail->property("selectedDecade").toInt(), 1950);
        } else {
            click(ui.window, named(rail, prefix + "Decade_1950"));
            QTRY_COMPARE(rail->property("activeDecade").toInt(), 1950);
            QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
            if (transition == "count") {
                QVERIFY(QMetaObject::invokeMethod(rail, "selectDecadeForJump", Q_ARG(QVariant, 1950)));
                QVERIFY(QMetaObject::invokeMethod(rail, "jumpToYearMonthRequested", Q_ARG(int, 1954),
                                                  Q_ARG(int, 5), Q_ARG(QString, QString())));
                QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
                QCOMPARE(gridArea->property("activeYear").toInt(), 1954);
            }
            if (view == "days") {
                ui.verifyTileRenderedColor("icloud|1954-05-0", isGreenPixel, "Sparse oldest photo");
            } else {
                const QString cardName = view == "years" ? "yearCard_1954" : "monthCard_1954_5";
                QTRY_VERIFY(named(ui.root, cardName));
                QTRY_VERIFY(([&] {
                    QPointer<QQuickItem> hero = findItem(named(ui.root, cardName), [](QQuickItem *item) {
                        return item->property("compositeKey").toString() == "icloud|1954-05-0";
                    });
                    if (!hero)
                        return false;
                    ui.window->update();
                    const QImage frame = grabScene(ui.window);
                    if (!hero || frame.isNull())
                        return false;
                    const QPointF center = hero->mapToScene(QPointF(hero->width() / 2, hero->height() / 4));
                    const QPoint pixel = (center * frame.devicePixelRatio()).toPoint();
                    return frame.rect().contains(pixel) && isGreenPixel(frame.pixelColor(pixel));
                })());
            }
            if (transition == "count") {
                QVariantList buckets = rail->property("yearBuckets").toList();
                QVERIFY(!buckets.isEmpty());
                auto first = buckets.first().toMap();
                first["count"] = first.value("count").toInt() + 1;
                buckets[0] = first;
                QVERIFY(rail->setProperty("yearBuckets", buckets));
                QVERIFY(QMetaObject::invokeMethod(ui.backend.get(), "catalogUpdated"));
                settle(ui.window);
                QCOMPARE(rail->property("activeDecade").toInt(), 1950);
                ui.verifyTileRenderedColor("icloud|1954-05-0", isGreenPixel, "Catalog refresh retains sparse target");
                QVariantList remaining;
                for (const QVariant &bucket : buckets) {
                    if (bucket.toMap().value("year").toInt() != 1954)
                        remaining.append(bucket);
                }
                QVERIFY(rail->setProperty("yearBuckets", remaining));
                QTRY_COMPARE(rail->property("selectedDecade").toInt(), -1);
            } else if (transition.startsWith("wheel") || transition.startsWith("drag")) {
                auto *list = view == "days" ? grid : named(ui.root, view + "List");
                QVERIFY(list);
                const int year = gridArea->property("activeYear").toInt();
                const qreal before = list->property("contentY").toReal();
                const auto verifyRecovery = [&] {
                    QTRY_VERIFY(list->property("contentY").toReal() < before - 1);
                    // Years and Months pack short rows: releasing the requested date's pin, or
                    // the wheel ease still running, can carry the active year past a boundary.
                    if (view == "days")
                        QCOMPARE(gridArea->property("activeYear").toInt(), year);
                    QTRY_COMPARE(rail->property("selectedDecade").toInt(), -1);
                    QCOMPARE(rail->property("activeDecade").toInt(), gridArea->property("activeYear").toInt() / 10 * 10);
                };
                if (transition.startsWith("drag")) {
                    QPointer<QQuickItem> dragList = list;
                    const QPoint end = pressAndDrag(ui.window, list, QPoint(0, 24));
                    const auto release = qScopeGuard([&] {
                        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, end);
                        if (dragList)
                            QMetaObject::invokeMethod(dragList.data(), "cancelFlick");
                    });
                    QTRY_VERIFY(list->property("dragging").toBool());
                    verifyRecovery(); // verify the held drag before any release momentum
                } else {
                    wheel(ui.window, list, 15);
                    verifyRecovery();
                }
            } else {
                ui.backend->setView("favorites");
                QTRY_COMPARE(rail->property("selectedDecade").toInt(), -1);
            }
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineRemovedControlsReleaseScope_data() {
        QTest::addColumn<bool>("heatmap");
        QTest::addColumn<QString>("transition");
        QTest::addColumn<QString>("view");
        for (const char *view : {"days", "years", "months"}) {
            for (bool heatmap : {false, true}) {
                for (const char *transition : {"resize", "year", "reset", "style", "hide", "pending-hide", "sidebar"}) {
                    const QByteArray name = QByteArray(view) + (heatmap ? "-heatmap-" : "-ribbon-") + transition;
                    QTest::newRow(name.constData()) << heatmap << QString::fromLatin1(transition)
                                                  << QString::fromLatin1(view);
                }
            }
        }
    }

    void timelineRemovedControlsReleaseScope() {
        QFETCH(bool, heatmap);
        QFETCH(QString, transition);
        QFETCH(QString, view);
        if (transition == "resize" && !isOffscreenPlatform())
            QSKIP("Deterministic resize requires offscreen");
        UiHarness ui;
        QVERIFY(ui.init("rail-focus-removal", "en", false,
                        transition == "resize" ? seedOutlierYearsCatalog : seedManyYearsCatalog));
        if (transition == "resize") {
            ui.window->resize(QSize(900, 480));
            QTRY_COMPARE(ui.root->height(), qreal(480));
        }
        if (view != "days") {
            click(ui.window, named(ui.root, "granularity_" + view));
            QTRY_COMPARE(ui.backend->gridGranularity(), view);
            QTRY_VERIFY(named(ui.root, view + "List") && named(ui.root, view + "List")->isVisible());
        }
        if (heatmap)
            pressChar(ui.window, 'T');
        auto *rail = named(ui.root, "scrubberRail");
        auto *grid = named(ui.root, "gridList");
        QVERIFY(rail && grid);
        const QString prefix = heatmap ? "heatmap" : "timeline";
        if (transition == "year") {
            click(ui.window, named(rail, prefix + "Decade_1990"));
            QTRY_COMPARE(rail->property("activeDecade").toInt(), 1990);
        }
        const QString decade = transition == "year" ? "1990" : "2020";
        auto *header = named(rail, prefix + "DecadeHeader_" + decade);
        QVERIFY(header);
        header->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(header->hasActiveFocus());
        if (transition == "resize") {
            ui.window->resize(QSize(1120, 740));
            QTRY_VERIFY(!rail->property("decadeCollapsed").toBool());
            QTRY_VERIFY(ui.hasVisibleLibraryFocus());
            auto *year = named(rail, heatmap ? "heatmapYear_2025" : "timelineYear_2025");
            QVERIFY(year);
            year->forceActiveFocus(Qt::TabFocusReason);
            QVERIFY(year->hasActiveFocus());
            ui.window->resize(QSize(900, 480));
            QTRY_VERIFY(rail->property("decadeCollapsed").toBool());
        } else if (transition == "year") {
            pressKey(ui.window, Qt::Key_Tab);
            auto *year = named(rail, heatmap ? "heatmapYear_1999" : "timelineYear_1999");
            QVERIFY(year);
            QTRY_VERIFY(year->hasActiveFocus());
            for (int i = 0; i < 24 && rail->property("activeDecade").toInt() == 1990; ++i) {
                wheel(ui.window, view == "days" ? grid : named(ui.root, view + "List"), 360);
                QTest::qWait(30);
            }
            QTRY_VERIFY(rail->property("activeDecade").toInt() != 1990);
        } else if (transition == "style") {
            pressChar(ui.window, 'T');
        } else if (transition == "hide" || transition == "pending-hide") {
            if (transition == "pending-hide") {
                auto *band = named(rail, prefix + "Decade_2010");
                QVERIFY(band);
                auto *iface = QAccessible::queryAccessibleInterface(band);
                QVERIFY(iface && iface->actionInterface());
                iface->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
                QCOMPARE(rail->property("pendingFocusDecade").toInt(), 2010);
            }
            ui.backend->openViewer(0);
            QTRY_VERIFY(ui.backend->viewerOpen());
            // Drain or cancel the requested handoff before checking the visible focus target.
            QTRY_COMPARE(rail->property("pendingFocusDecade").toInt(), -1);
            QTRY_VERIFY(!rail->hasActiveFocus());
            QTRY_VERIFY(ui.window->activeFocusItem() && ui.window->activeFocusItem()->isVisible());
            pressKey(ui.window, Qt::Key_Space);
            QTRY_VERIFY(!ui.backend->viewerOpen());
        } else if (transition == "sidebar") {
            auto *status = named(ui.root, "syncStatusButton");
            QVERIFY(status);
            status->forceActiveFocus(Qt::TabFocusReason);
            QTRY_VERIFY(status->hasActiveFocus());
            pressChar(ui.window, 'S');
            QTRY_VERIFY(!named(ui.root, "sidebar")->isVisible());
        } else {
            // Simulate an asynchronous bucket-model replacement without moving keyboard focus.
            auto wrapper = ui.engine.newQObject(rail);
            const auto buckets = wrapper.property("yearBuckets");
            QPointer<QQuickItem> removedHeader(header);
            auto replacement = ui.engine.newArray();
            quint32 count = 0;
            for (quint32 i = 0; i < buckets.property("length").toUInt(); ++i) {
                if (buckets.property(i).property("year").toInt() < 2020)
                    replacement.setProperty(count++, buckets.property(i));
            }
            wrapper.setProperty("yearBuckets", replacement);
            QTRY_VERIFY(!removedHeader);
        }
        if (transition != "hide" && transition != "pending-hide")
            QTRY_VERIFY(ui.hasVisibleLibraryFocus());
        QVERIFY(!rail->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineActiveGroupFollowsLibraryNavigation_data() {
        timelineExtremeSpanScrollsWithinRail_data();
    }

    void timelineActiveGroupFollowsLibraryNavigation() {
        QFETCH(bool, heatmap);
        if (!isOffscreenPlatform())
            QSKIP("Deterministic resize requires offscreen");
        UiHarness ui;
        QVERIFY(ui.init("active-group-visibility", "en", false,
                        [](const QString &data, const QString &root) {
                            return seedTimelineYearsCatalog(data, root, 1720);
                        }));
        ui.window->resize(QSize(900, 480));
        if (heatmap)
            pressChar(ui.window, 'T');
        const QString prefix = heatmap ? "heatmap" : "timeline";
        auto *rail = named(ui.root, "scrubberRail");
        auto *viewport = named(rail, prefix + "DecadesViewport");
        QVERIFY(viewport);
        QVERIFY(ui.backend->goToDate("1725-10-15"));
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1720);
        const QString target = heatmap ? "heatmapYear_1725" : "timelineYear_1725";
        QTRY_VERIFY(named(rail, target) && inViewport(named(rail, target), viewport));
        ui.verifyTileRenderedColor("icloud|1725-10-0", isGreenPixel, "Oldest decade navigation");
        const qreal before = viewport->property("contentY").toReal();
        QVERIFY(before > 0);
        waylandWheel(ui.window, viewport, 3);
        QTRY_VERIFY(viewport->property("contentY").toReal() < before - 1);
        auto *scroller = viewport->findChild<QObject *>("decadeWheelScroller");
        if (scroller)
            QTRY_VERIFY(!scroller->property("easing").toBool());
        QCoreApplication::processEvents();
        QCOMPARE(rail->property("activeDecade").toInt(), 1720);
        QVERIFY(viewport->property("contentY").toReal() < before - 1);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineExtremeSpanScrollsWithinRail_data() {
        QTest::addColumn<bool>("heatmap");
        QTest::newRow("ribbon") << false;
        QTest::newRow("heatmap") << true;
    }

    void timelineExtremeSpanScrollsWithinRail() {
        QFETCH(bool, heatmap);
        if (!isOffscreenPlatform())
            QSKIP("Deterministic resize requires offscreen");
        UiHarness ui;
        QVERIFY(ui.init("extreme-decades", "en", false,
                        [](const QString &data, const QString &root) {
                            return seedTimelineYearsCatalog(data, root, 1820);
                        }));
        ui.window->resize(QSize(900, 480));
        QTRY_COMPARE(ui.root->width(), qreal(900));
        if (heatmap)
            pressChar(ui.window, 'T');
        settle(ui.window);
        const QString prefix = heatmap ? "heatmap" : "timeline";
        auto *rail = named(ui.root, "scrubberRail");
        click(ui.window, named(rail, prefix + "Decade_1990"));
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1990);
        settle(ui.window);
        auto *bottom = named(rail, prefix + "Decade_1820");
        QVERIFY(bottom);
        auto *viewport = named(rail, prefix + "DecadesViewport");
        QVERIFY2(viewport || bottom->mapToItem(rail, QPointF(0, bottom->height())).y() <= rail->height(),
                 "Resting decade bands overflow without a scrollable fallback");
        QVERIFY(viewport);
        QVERIFY(viewport->property("contentHeight").toReal() > viewport->height());
        auto *grid = named(ui.root, "gridList");
        QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
        const qreal gridY = grid->property("contentY").toReal();
        const auto fits = [viewport](QQuickItem *item) {
            const QRectF bounds = item->mapRectToItem(viewport, item->boundingRect());
            return viewport->boundingRect().adjusted(-0.5, -0.5, 0.5, 0.5).contains(bounds);
        };
        for (int decade : {1820, 2020}) {
            auto *band = named(rail, prefix + "Decade_" + QString::number(decade));
            QVERIFY(band);
            band->forceActiveFocus(Qt::TabFocusReason);
            QTRY_VERIFY(band->hasActiveFocus() && fits(band));
            QCOMPARE(grid->property("contentY").toReal(), gridY);
        }
        waylandWheel(ui.window, viewport, -3);
        QTRY_VERIFY(viewport->property("contentY").toReal() > 0);
        QCOMPARE(grid->property("contentY").toReal(), gridY);
        waylandWheel(ui.window, viewport, 3);
        // WheelScroller finishes within half a pixel of its target.
        QTRY_VERIFY(qAbs(viewport->property("contentY").toReal()) < 0.5);
        touchpadScroll(ui.window, viewport->mapToScene(QPointF(viewport->width() / 2, viewport->height() / 2)), -120, 3, 8);
        QTRY_VERIFY(viewport->property("contentY").toReal() > 0);
        QTRY_VERIFY(bottom->mapToItem(rail, QPointF(0, bottom->height())).y() <= rail->height() + 0.5);
        QCOMPARE(grid->property("contentY").toReal(), gridY);
        click(ui.window, bottom);
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1820);
        const QString target = heatmap ? "heatmapMonth_1825_10" : "timelineYear_1825";
        click(ui.window, named(rail, target));
        ui.verifyTileRenderedColor("icloud|1825-10-0", isGreenPixel, "Extreme archive October 1825");
        ui.window->resize(QSize(1120, 740));
        QTRY_COMPARE(ui.root->height(), qreal(740));
        QTRY_COMPARE(viewport->property("contentHeight").toReal(), viewport->height());
        QTRY_COMPARE(viewport->property("contentY").toReal(), qreal(0));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineFocusStopsRailMotion_data() {
        QTest::addColumn<bool>("heatmap");
        QTest::addColumn<bool>("coast");
        for (bool heatmap : {false, true}) {
            for (bool coast : {false, true})
                QTest::newRow(qPrintable(QString(heatmap ? "heatmap-" : "ribbon-") + (coast ? "coast" : "wheel"))) << heatmap << coast;
        }
    }

    void timelineFocusStopsRailMotion() {
        QFETCH(bool, heatmap);
        QFETCH(bool, coast);
        if (!isOffscreenPlatform())
            QSKIP("Deterministic resize requires offscreen");
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = 1.0;
        QVERIFY(ui.init("focus-stops-rail", "en", false, [](const QString &data, const QString &root) {
            return seedTimelineYearsCatalog(data, root, 1720);
        }));
        QTRY_COMPARE(ui.theme->property("touchpadScrollFactor").toDouble(), 1.0);
        ui.window->resize(QSize(900, 480));
        QTRY_COMPARE(ui.root->height(), qreal(480));
        if (heatmap)
            pressChar(ui.window, 'T');
        const QString prefix = heatmap ? "heatmap" : "timeline";
        auto *rail = named(ui.root, "scrubberRail");
        click(ui.window, named(rail, prefix + "Decade_1990"));
        QTRY_VERIFY(!rail->property("jumpInFlight").toBool());
        auto *viewport = named(rail, prefix + "DecadesViewport");
        auto *target = named(rail, heatmap ? "heatmapYear_1995" : "timelineYear_1995");
        auto *grid = named(ui.root, "gridList");
        QVERIFY(viewport && target && grid);
        QTRY_VERIFY(target->height() > 0);
        auto *scroller = viewport->findChild<QObject *>("decadeWheelScroller");
        InputClock clock;
        QVERIFY(clock.drive(scroller));
        const qreal gridY = grid->property("contentY").toReal();
        if (coast)
            touchpadScroll(ui.window, viewport->mapToScene(QPointF(viewport->width() / 2, viewport->height() / 2)), -48, 10, 8);
        else
            waylandWheel(ui.window, viewport, -1);
        QVERIFY(scroller->property(coast ? "coasting" : "easing").toBool());
        QVERIFY(viewport->boundingRect().contains(target->mapRectToItem(viewport, target->boundingRect())));
        target->forceActiveFocus(Qt::TabFocusReason);
        QVERIFY(target->hasActiveFocus());
        QVERIFY(!scroller->property("easing").toBool() && !scroller->property("coasting").toBool());
        QCoreApplication::processEvents();
        QVERIFY(viewport->boundingRect().contains(target->mapRectToItem(viewport, target->boundingRect())));
        QCOMPARE(grid->property("contentY").toReal(), gridY);
        ui.verifyTileRenderedColor("icloud|1999-10-0", isGreenPixel, "Rail keyboard focus does not move library");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineFlatShortRailKeepsYearsReachable() {
        UiHarness ui;
        QVERIFY(ui.init("flat-short-rail", "en", false, seedManyYearsCatalog));
        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(rail);
        auto buckets = rail->property("yearBuckets").toList();
        QVERIFY(buckets.size() >= 10);
        buckets = buckets.mid(0, 10);
        QVERIFY(rail->setProperty("yearBuckets", buckets));
        // Isolate the rail's layout contract from native window/header dimensions.
        QVERIFY(QQmlProperty(rail, "anchors.bottom", &ui.engine).reset());
        settle(ui.window);
        const qreal required = rail->property("minimumExpandedYearHeight").toReal() + 9 * 16;
        rail->setHeight(required - 8 + 38);
        settle(ui.window);
        QTRY_VERIFY(!rail->property("decadeCollapsed").toBool());
        QVERIFY(rail->property("usableRailHeight").toReal() < required);
        auto *year = named(rail, "timelineYear_2026");
        QVERIFY(year);
        click(ui.window, year);
        QVERIFY(!year->property("isExpanded").toBool());
        for (int value : {2026, 2017}) {
            auto *item = named(rail, "timelineYear_" + QString::number(value));
            QVERIFY(item);
            const QRectF bounds = item->mapRectToItem(rail, item->boundingRect());
            QVERIFY(bounds.top() >= -0.5 && bounds.bottom() <= rail->height() + 0.5);
        }
        click(ui.window, named(rail, "timelineYear_2017"));
        ui.verifyTileRenderedColor("icloud|2017-10-0", isGreenPixel, "Flat year-only navigation");
        rail->setHeight(required + 60 + 38);
        QTRY_VERIFY(year->property("allowInlineExpand").toBool());
        auto *october = ui.scrollScrubberToMonth(2026, 10);
        QVERIFY(october);
        click(ui.window, october);
        ui.verifyTileRenderedColor("icloud|2026-10-0", isGreenPixel, "Flat month expansion recovers");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Dense decades may allow inline months or retain year-only navigation depending on
    // available height. Check both budgets using actual target bounds and fixture pixels.
    void timelineCrowdedDecadesKeepYearsInsideRail() {
        if (!isOffscreenPlatform())
            QSKIP("Deterministic resize requires offscreen");
        UiHarness ui;
        QVERIFY(ui.init("timeline-crowded", "en", false,
                        [](const QString &data, const QString &root) {
                            return seedTimelineYearsCatalog(data, root, 1900);
                        }));
        ui.window->resize(QSize(900, 480));
        QTRY_COMPARE(ui.root->width(), qreal(900));
        QTRY_COMPARE(ui.root->height(), qreal(480));
        settle(ui.window);
        auto *rail = named(ui.root, "scrubberRail");
        QVERIFY(rail);
        QTRY_VERIFY(rail->property("decadeCollapsed").toBool());
        click(ui.window, named(rail, "timelineDecade_1990"));
        QTRY_COMPARE(rail->property("activeDecade").toInt(), 1990);
        for (int height : {480, 520, 700}) {
            ui.window->resize(QSize(900, height));
            QTRY_COMPARE(ui.root->height(), qreal(height));
            settle(ui.window);
            auto *year = named(rail, "timelineYear_1994");
            QVERIFY(year);
            QTest::mouseMove(ui.window, QPoint(2, 2));
            QTest::mouseMove(ui.window, year->mapToScene(QPointF(year->width() / 2, year->height() / 2)).toPoint());
            QTRY_VERIFY(!year->property("allowInlineExpand").toBool() || year->property("isExpanded").toBool());
            if (height == 700)
                QTRY_VERIFY(year->property("isExpanded").toBool());
            settle(ui.window);
            if (year->property("isExpanded").toBool()) {
                for (int month : {12, 1}) {
                    auto *target = named(rail, "timelineMonth_1994_" + QString::number(month));
                    QVERIFY(target && inViewport(target, year) && inViewport(target, rail));
                    auto *caption = named(target, "timelineMonthCaption");
                    if (!caption) {
                        const auto labels = target->findChildren<QQuickItem *>();
                        for (auto *item : labels) {
                            if (item->property("text").isValid()) {
                                caption = item;
                                break;
                            }
                        }
                    }
                    QVERIFY(caption);
                    QVERIFY2(caption->property("paintedHeight").toReal() <= target->height() + 0.5,
                             "Month caption overlaps its neighboring row");
                    QVERIFY(target->mapToItem(year, QPointF(0, target->height())).y() <= year->height() + 0.5);
                    QVERIFY(target->mapToItem(rail, QPointF(0, target->height())).y() <= rail->height() + 0.5);
                    click(ui.window, target);
                    const QString id = month == 12 ? "icloud|1994-12-0" : "icloud|1994-01-0";
                    ui.verifyTileRenderedColor(id, isGreenPixel, "Crowded Ribbon month target");
                }
            }
            for (int value = 1900; value <= 2020; value += 10) {
                auto *band = named(rail, value == 1990 ? "timelineDecadeHeader_1990"
                                                      : "timelineDecade_" + QString::number(value));
                QVERIFY(band && inViewport(band, rail));
                QVERIFY(band->mapToItem(rail, QPointF(0, band->height())).y() <= rail->height() + 0.5);
            }
            click(ui.window, year);
            QTRY_COMPARE(rail->property("activeYear").toInt(), 1994);
        }
        pressChar(ui.window, 'T');
        QTRY_COMPARE(ui.backend->timelineStyle(), QString("heatmap"));
        auto *june = named(rail, "heatmapMonth_1994_6");
        QVERIFY(june && inViewport(june, rail));
        click(ui.window, june);
        ui.verifyTileRenderedColor("icloud|1994-06-0", isRedPixel, "Crowded Heatmap June 1994");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void timelineTranslatedDecadeLabelsFit_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("heatmap");
        for (const char *language : {"fr", "hi", "da", "ar"}) {
            for (bool heatmap : {false, true}) {
                const QByteArray name = QByteArray(language) + (heatmap ? "-heatmap" : "-ribbon");
                QTest::newRow(name.constData()) << QString::fromLatin1(language) << heatmap;
            }
        }
    }

    void timelineTranslatedDecadeLabelsFit() {
        QFETCH(QString, language);
        QFETCH(bool, heatmap);
        UiHarness ui;
        QVERIFY(ui.init("translated-decade-fit", language, false, seedManyYearsCatalog));
        if (heatmap)
            pressChar(ui.window, 'T');
        auto *rail = named(ui.root, "scrubberRail");
        auto *band = named(rail, heatmap ? "heatmapDecade_2010" : "timelineDecade_2010");
        QVERIFY(band && band->isVisible());
        const auto labelForBand = [&]() -> QQuickItem * {
            for (auto *item : band->findChildren<QQuickItem *>())
                if (item->property("text").toString().contains("2010"))
                    return item;
            return nullptr;
        };
        for (int state = 0; state < (heatmap ? 2 : 1); ++state) {
            if (state == 1) {
                click(ui.window, named(rail, "heatmapPinToggle"));
                QTest::mouseMove(ui.window, QPoint(2, 2));
                QTRY_VERIFY(!ui.backend->heatmapPinned());
                QTRY_VERIFY(!named(rail, "heatmapTimeline")->property("expanded").toBool());
            }
            auto *label = labelForBand();
            QVERIFY(label && label->isVisible());
            settle(ui.window);
            QTRY_VERIFY2(label->property("paintedWidth").toReal() <= label->width() + 0.5,
                         qPrintable(label->property("text").toString()));
            auto *panel = named(rail, heatmap ? "heatmapTimeline" : "fisheyeTimeline");
            QVERIFY(panel);
            const QRectF bounds = label->mapRectToItem(panel, label->boundingRect());
            QVERIFY(bounds.left() >= -0.5 && bounds.right() <= panel->width() + 0.5);
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // 14d. Adaptive collapse keys off populated year count vs rail height (not calendar span),
    //      so stray EXIF outliers (1904, 1970) in a 12-year library stay flat at normal height,
    //      collapse when shrunk so hovering never overflows, and recover on resize; also checks Danish & RTL.
    void timelineAdaptivelyCollapsesByCountAndHeight() {
        if (isOffscreenPlatform()) {
            UiHarness ui;
            QVERIFY(ui.init("timeline-outliers", "en", false, seedOutlierYearsCatalog));
            ui.window->resize(QSize(1120, 740));
            settle(ui.window);

            auto *rail = named(ui.root, "scrubberRail");
            QVERIFY(rail && rail->isVisible());
            // 14 populated years spanning 122 calendar years (1904..2026) fit flat at 740px.
            QTRY_VERIFY(!rail->property("decadeCollapsed").toBool());
            QVERIFY(inViewport(named(rail, "timelineYear_2026"), rail));
            QVERIFY(inViewport(named(rail, "timelineYear_1970"), rail));
            QVERIFY(inViewport(named(rail, "timelineYear_1904"), rail));

            // At 900x480, expanding a flat year to ~156 px would overflow 14 rows; collapse kicks in
            // so hovering an unpacked year keeps all months and the bottom decade inside the rail.
            ui.window->resize(QSize(900, 480));
            QTRY_VERIFY(rail->property("decadeCollapsed").toBool());
            settle(ui.window);
            auto *may2025 = ui.scrollScrubberToMonth(2025, 5);
            QVERIFY(may2025 != nullptr);
            settle(ui.window);
            QVERIFY(inViewport(may2025, rail));
            auto *dec1900 = named(rail, "timelineDecade_1900");
            QVERIFY(dec1900 && inViewport(dec1900, rail));
            const QPointF bottomRight = dec1900->mapToItem(rail, QPointF(dec1900->width(), dec1900->height()));
            QVERIFY(bottomRight.y() <= rail->height() + 0.5);

            // Restoring height returns smoothly to flat years.
            ui.window->resize(QSize(1120, 740));
            QTRY_VERIFY(!rail->property("decadeCollapsed").toBool());
            QTRY_VERIFY(named(rail, "timelineYear_1970") && inViewport(named(rail, "timelineYear_1970"), rail));
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }

        // Localized Danish (light) and Arabic RTL (dark) render collapsed decades cleanly.
        for (const auto &cfg : {std::pair<QString, bool>{"da", true}, std::pair<QString, bool>{"ar", false}}) {
            UiHarness ui;
            QVERIFY(ui.init("timeline-many-" + cfg.first, cfg.first, cfg.second, seedManyYearsCatalog));
            if (isOffscreenPlatform())
                ui.window->resize(QSize(1120, 740));
            settle(ui.window);
            auto *rail = named(ui.root, "scrubberRail");
            QTRY_VERIFY(rail && rail->property("decadeCollapsed").toBool());
            QVERIFY(inViewport(named(rail, "timelineDecade_1990"), rail));
            QVERIFY(ui.snapshot("decades-" + cfg.first));
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }
    }

    // 15. Apple Photos-style compressed views: Years -> click 2019 -> Months -> click March 2019
    //     -> Days (verified by rendered red pixels), plus dense All Photos mode & shortcuts 1-4.
    void compressedViewsYearsMonthsAllPhotosDrilldown() {
        UiHarness ui;
        QVERIFY(ui.init("compressed-views", "en", false, seedMultiYearCatalog));
        QCOMPARE(ui.backend->gridGranularity(), QString("days"));
        QVERIFY(ui.backend->yearSummaries().isEmpty());

        // Switch to Years via the segmented toolbar button.
        click(ui.window, named(ui.root, "granularity_years"));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("years"));
        QTRY_VERIFY(named(ui.root, "yearsList") != nullptr && named(ui.root, "yearsList")->isVisible());
        QVERIFY(ui.snapshot("years-view"));

        // Jump to 2019 via the timeline rail and click the 2019 Year card to drill into Months!
        auto *yearStop = named(ui.root, "timelineYear_2019");
        QVERIFY(yearStop);
        click(ui.window, yearStop);
        QTRY_VERIFY(named(ui.root, "yearCard_2019") != nullptr
                    && inViewport(named(ui.root, "yearCard_2019"), named(ui.root, "yearsList")));
        click(ui.window, named(ui.root, "yearCard_2019"));

        // Drilling into 2019 opens Months view scrolled to 2019 with monthCard_2019_3 visible.
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("months"));
        QTRY_VERIFY(named(ui.root, "monthsList") != nullptr && named(ui.root, "monthsList")->isVisible());
        QTRY_VERIFY(named(ui.root, "monthCard_2019_3") != nullptr
                    && inViewport(named(ui.root, "monthCard_2019_3"), named(ui.root, "monthsList")));
        QVERIFY(ui.snapshot("months-2019"));

        // Clicking March 2019 card drills into Days view right at March 2019 (red tile pixels rendered!).
        click(ui.window, named(ui.root, "monthCard_2019_3"));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "Drilldown March 2019 red");

        // Switch to dense All Photos mode via keyboard shortcut '4' -> sticky pill visible & model valid.
        pressChar(ui.window, '4');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("all"));
        QTRY_VERIFY(ui.backend->rowModel()->denseMode());
        QTRY_VERIFY(named(ui.root, "denseDatePill") != nullptr && named(ui.root, "denseDatePill")->isVisible());

        // Keyboard shortcut '3' returns to Days and frees summary lists.
        pressChar(ui.window, '3');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));
        QVERIFY(!ui.backend->rowModel()->denseMode());
        QVERIFY(ui.backend->yearSummaries().isEmpty());
        QVERIFY(ui.backend->monthSummaries().isEmpty());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #282: grid.default_view picks the view the first frame opens in. The window is exposed
    // already in that view (no switch, which a changed signal would show), with the newest
    // photos (green fixture tiles) or the newest year and month cards in it.
    void defaultGridViewOpensDirectlyInTheChosenView_data() {
        QTest::addColumn<QByteArray>("config");
        QTest::addColumn<QString>("expected");
        QTest::newRow("unset") << QByteArray() << QString("days");
        QTest::newRow("years") << QByteArray("[grid]\ndefault_view = \"years\"\n") << QString("years");
        QTest::newRow("months") << QByteArray("[grid]\ndefault_view = \"months\"\n") << QString("months");
        QTest::newRow("days") << QByteArray("[grid]\ndefault_view = \"days\"\n") << QString("days");
        QTest::newRow("all") << QByteArray("[grid]\ndefault_view = \"all\"\n") << QString("all");
        QTest::newRow("bad-value") << QByteArray("[grid]\ndefault_view = \"weeks\"\n") << QString("days");
    }
    void defaultGridViewOpensDirectlyInTheChosenView() {
        QFETCH(QByteArray, config);
        QFETCH(QString, expected);
        UiHarness ui;
        ui.configText = config;
        QVERIFY(ui.init(QStringLiteral("default-grid-view-") + QString::fromLatin1(QTest::currentDataTag()), "en", false,
                        seedMultiYearCatalog));
        QSignalSpy switches(ui.backend.get(), &chitra::Backend::gridGranularityChanged);
        QCOMPARE(ui.backend->gridGranularity(), expected);
        QCOMPARE(ui.backend->rowModel()->denseMode(), expected == "all");
        QTRY_COMPARE(ui.backend->totalCount(), 108 * 6);
        if (expected == "years") {
            QTRY_VERIFY(named(ui.root, "yearsList") && named(ui.root, "yearsList")->isVisible());
            QTRY_VERIFY(named(ui.root, "yearCard_2026"));
        } else if (expected == "months") {
            QTRY_VERIFY(named(ui.root, "monthsList") && named(ui.root, "monthsList")->isVisible());
            QTRY_VERIFY(named(ui.root, "monthCard_2026_12"));
        } else {
            // The newest photo, by identity and by rendered pixels.
            ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "newest photo, green");
        }
        auto *active = named(ui.root, "granularity_" + expected);
        QVERIFY(active && active->property("isActive").toBool());
        QTest::qWait(150);
        QVERIFY2(switches.isEmpty(), "the view switched after the first frame");
        // Switching in the window is for the session only.
        pressChar(ui.window, expected == "years" ? '3' : '1');
        QTRY_VERIFY(ui.backend->gridGranularity() != expected);
        QFile saved(ui.dir.filePath("config/chitra/config.toml"));
        QCOMPARE(saved.open(QIODevice::ReadOnly) ? saved.readAll() : QByteArray(), config);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void albumsSortDropdownAndCoverThumbRefresh_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << QString("en") << false;
        QTest::newRow("light-da") << QString("da") << true;
        QTest::newRow("light-ar-rtl") << QString("ar") << true;
    }

    void albumsSortDropdownAndCoverThumbRefresh() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        QString lateCoverPath;
        QString dbPath;
        QVERIFY(ui.init("albums-sort-" + language, language, light, [&](const QString &dataDir, const QString &rootDir) {
            const QString cacheDir = QDir(rootDir).filePath("cache");
            QDir().mkpath(cacheDir);
            const QString img1 = QDir(cacheDir).filePath("thumbs/a1/00/a1.png");
            const QString img2 = QDir(cacheDir).filePath("thumbs/a2/00/a2.png");
            lateCoverPath = QDir(cacheDir).filePath("thumbs/sh/00/late.png");
            QDir().mkpath(QFileInfo(img1).absolutePath());
            QDir().mkpath(QFileInfo(img2).absolutePath());
            QDir().mkpath(QFileInfo(lateCoverPath).absolutePath());
            if (!saveSolidPng(img1, QColor("#d9480f"), 80, 80)
                || !saveSolidPng(img2, QColor("#1971c2"), 80, 80)) {
                return false;
            }
            // A corrupt cached cover decodes to a Ready placeholder. A repaired
            // download must replace those pixels even though Image.status is Ready.
            if (!writeFile(lateCoverPath, "corrupt thumbnail"))
                return false;

            dbPath = QDir(dataDir).filePath("catalog.db");
            chitra::CatalogDb db(dbPath);
            if (!db.open())
                return false;
            db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0});
            db.upsertSource({"icloud_shared", "icloud_shared", "Shared Albums", "{}", 0, 0});

            auto mk = [](const QString &sid, const QString &aid, const QString &cs, int day, qint64 ts) {
                chitra::LightAsset a;
                a.sourceId = sid;
                a.assetId = aid;
                a.filename = aid + ".jpg";
                a.thumbChecksum = cs;
                a.editedChecksum = cs;
                a.localDay = day;
                a.captureEpochMs = ts;
                a.width = 80;
                a.height = 80;
                return a;
            };
            fixtures::seedAssets(db, "icloud", {
                mk("icloud", "u-old1", "cs-a1", 20240101, 1704067200000LL),
                mk("icloud", "u-old2", "cs-a1", 20240102, 1704153600000LL),
                mk("icloud", "u-new1", "cs-a2", 20261110, 1794268800000LL),
            });
            fixtures::seedAssets(db, "icloud_shared", {
                mk("icloud_shared", "s-old1", "cs-a1", 20240201, 1706745600000LL),
                mk("icloud_shared", "s-old2", "cs-a1", 20240202, 1706832000000LL),
                mk("icloud_shared", "s-new1", "cs-late", 20261205, 1796428800000LL),
            });
            db.recordCacheEntry("cs-a1", chitra::CacheTier::Thumb, "thumbs/a1/00/a1.png", 512, 1000);
            db.recordCacheEntry("cs-a2", chitra::CacheTier::Thumb, "thumbs/a2/00/a2.png", 512, 1000);
            db.recordCacheEntry("cs-late", chitra::CacheTier::Thumb, "thumbs/sh/00/late.png", 17, 1000);

            // "Zebra Big" (older, 2 photos) vs "Alpha Fresh" (newer, 1 photo)
            db.upsertAlbum({"icloud", "alb-zebra", "PrimarySync", "album", "Zebra Big", "", 0, true, "u-old2", 2});
            db.replaceAlbumAssets("icloud", "alb-zebra", {"u-old1", "u-old2"});
            db.upsertAlbum({"icloud", "alb-alpha", "PrimarySync", "album", "Alpha Fresh", "", 1, true, "u-new1", 1});
            db.replaceAlbumAssets("icloud", "alb-alpha", {"u-new1"});

            // Shared: "Old Crowd" (2 photos) vs "Latest Shared" (1 photo, cover arrives late)
            db.upsertAlbum({"icloud_shared", "sh-crowd", "SharedStream:sh-crowd", "shared", "Old Crowd", "", 0, true, "s-old2", 2});
            db.replaceAlbumAssets("icloud_shared", "sh-crowd", {"s-old1", "s-old2"});
            db.upsertAlbum({"icloud_shared", "sh-latest", "SharedStream:sh-latest", "shared", "Latest Shared", "", 1, true, "s-new1", 1});
            db.replaceAlbumAssets("icloud_shared", "sh-latest", {"s-new1"});
            return true;
        }));

        // Default sort is "recent" -> newest album is at index 0 in both sections
        auto *sortCombo = named(ui.root, "albumSortCombo");
        QVERIFY(sortCombo != nullptr);
        auto *popup = sortCombo->property("popup").value<QObject *>();
        QVERIFY(popup != nullptr);
        QTRY_VERIFY(inViewport(sortCombo, ui.root));
        QCOMPARE(ui.backend->albumSortOrder(), QString("recent"));
        QTRY_COMPARE(ui.backend->userAlbums().at(0).toMap().value("albumId").toString(), QString("alb-alpha"));
        QTRY_COMPARE(ui.backend->sharedAlbums().at(0).toMap().value("albumId").toString(), QString("sh-latest"));

        auto coverImage = [&](const QString &rowName) {
            return findItem(named(ui.root, rowName), [](QQuickItem *i) {
                return i->property("source").isValid() && i->property("status").isValid();
            });
        };
        QTRY_VERIFY(coverImage("sharedAlbum_0") != nullptr);
        QTRY_COMPARE(coverImage("sharedAlbum_0")->property("status").toInt(), 1);

        // Click the sort ComboBox via real window mouse input and choose "Most Photos"
        click(ui.window, sortCombo);
        QTRY_VERIFY(popup->property("opened").toBool());
        QTRY_VERIFY(named(ui.root, "albumSortOption_count") != nullptr
                    && named(ui.root, "albumSortOption_count")->isVisible());
        auto *optionAccessible = QAccessible::queryAccessibleInterface(named(ui.root, "albumSortOption_count"));
        QVERIFY(optionAccessible != nullptr);
        QVERIFY(!optionAccessible->text(QAccessible::Name).isEmpty());
        click(ui.window, named(ui.root, "albumSortOption_count"));
        QTRY_VERIFY(!popup->property("visible").toBool());
        QTRY_COMPARE(ui.backend->albumSortOrder(), QString("count"));
        QTRY_COMPARE(ui.backend->userAlbums().at(0).toMap().value("albumId").toString(), QString("alb-zebra"));
        QTRY_COMPARE(ui.backend->sharedAlbums().at(0).toMap().value("albumId").toString(), QString("sh-crowd"));

        // Switch back to "Last Updated" via dropdown
        click(ui.window, sortCombo);
        QTRY_VERIFY(popup->property("opened").toBool());
        QTRY_VERIFY(named(ui.root, "albumSortOption_recent") != nullptr
                    && named(ui.root, "albumSortOption_recent")->isVisible());
        click(ui.window, named(ui.root, "albumSortOption_recent"));
        QTRY_VERIFY(!popup->property("visible").toBool());
        QTRY_COMPARE(ui.backend->albumSortOrder(), QString("recent"));
        QTRY_COMPARE(ui.backend->sharedAlbums().at(0).toMap().value("albumId").toString(), QString("sh-latest"));
        QTRY_COMPARE(mapProperty(named(ui.root, "sharedAlbum_0"), "modelData").value("albumId").toString(), QString("sh-latest"));
        QTRY_VERIFY(coverImage("sharedAlbum_0") != nullptr);
        QTRY_COMPARE(coverImage("sharedAlbum_0")->property("status").toInt(), 1);

        // Now deliver the late cover thumbnail for "Latest Shared" (sh-latest -> icloud_shared|s-new1)
        // and verify actual green pixels replace the corrupt cover placeholder.
        QVERIFY(saveSolidPng(lateCoverPath, QColor("#2f9e44"), 80, 80));
        {
            chitra::CatalogDb db(dbPath);
            QVERIFY(db.open());
            QVERIFY(db.recordCacheEntry("cs-late", chitra::CacheTier::Thumb, "thumbs/sh/00/late.png", 512, 2000));
        }
        emit ui.backend->assetThumbReady(QStringLiteral("icloud_shared|s-new1"));

        auto *sharedRow0 = named(ui.root, "sharedAlbum_0");
        QVERIFY(sharedRow0 != nullptr);
        auto *image = coverImage("sharedAlbum_0");
        QVERIFY(image != nullptr);
        auto coverPixel = [&] {
            const QImage frame = grabScene(ui.window);
            const QPoint sample = (image->mapToScene(QPointF(image->width() / 2, image->height() / 2))
                                   * frame.devicePixelRatio()).toPoint();
            return frame.rect().contains(sample) ? frame.pixelColor(sample) : QColor();
        };
        QTRY_COMPARE(coverPixel(), QColor("#2f9e44"));

        // Keyboard input must select a sort option without triggering grid shortcuts.
        click(ui.window, sortCombo);
        QTRY_VERIFY(popup->property("opened").toBool());
        QTest::keyClick(ui.window, Qt::Key_Home);
        QTest::keyClick(ui.window, Qt::Key_Down);
        QTest::keyClick(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!popup->property("visible").toBool());
        QTRY_COMPARE(ui.backend->albumSortOrder(), QString("count"));
        QTRY_COMPARE(mapProperty(named(ui.root, "userAlbum_0"), "modelData").value("albumId").toString(), QString("alb-zebra"));
        QTRY_COMPARE(mapProperty(named(ui.root, "sharedAlbum_0"), "modelData").value("albumId").toString(), QString("sh-crowd"));
        // Reached with Tab, Space and Return open the dropdown, not the focused photo.
        for (const Qt::Key open : {Qt::Key_Space, Qt::Key_Return}) {
            sortCombo->forceActiveFocus(Qt::TabFocusReason);
            pressKey(ui.window, open);
            QTRY_VERIFY(popup->property("opened").toBool());
            QVERIFY(!ui.backend->viewerOpen());
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!popup->property("visible").toBool());
        }
        if (isOffscreenPlatform()) {
            QSignalSpy rendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->resize(QSize(760, 680));
            ui.window->update();
            QVERIFY(rendered.wait(2000));
            QTRY_COMPARE(ui.root->width(), qreal(760));
        }
        QTRY_VERIFY(inViewport(sortCombo, ui.root));
        click(ui.window, sortCombo);
        QTRY_VERIFY(named(ui.root, "albumSortOption_count") != nullptr
                    && inViewport(named(ui.root, "albumSortOption_count"), ui.root));
        QTRY_VERIFY(popup->property("opened").toBool());
        QSignalSpy popupRendered(ui.window, &QQuickWindow::frameSwapped);
        ui.window->update();
        QVERIFY(popupRendered.wait(2000));
        QVERIFY(ui.snapshot("albums-sorted-sidebar"));
        QTest::keyClick(ui.window, Qt::Key_Escape);

        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #22: the library switcher on the sidebar's Library heading, by mouse and keyboard. What it
    // shows is checked on the tiles; the header names the library while it isn't both.
    void librarySwitcherFiltersTheGrid_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("en-dark") << "en" << false;
        QTest::newRow("ar-light") << "ar" << true;
    }
    void librarySwitcherFiltersTheGrid() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        const auto seed = [](bool withShared) {
            return [withShared](const QString &dataDir, const QString &rootDir) {
                chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
                if (!db.open())
                    return false;
                QVector<chitra::LightAsset> assets;
                QHash<QString, QString> files;
                for (int i = 0; i < 4; ++i) {
                    chitra::LightAsset a;
                    a.sourceId = "icloud";
                    const bool shared = withShared && i % 2;
                    a.assetId = QStringLiteral("%1-%2").arg(shared ? "shared" : "mine").arg(i);
                    a.zoneName = shared ? "SharedSync-1" : "PrimarySync";
                    a.filename = a.assetId + ".jpg";
                    a.localDay = 20261101; // one day, so every tile is on screen
                    a.captureEpochMs = 1793491200000LL + i * 60000LL;
                    a.width = a.height = 80;
                    a.thumbChecksum = a.originalChecksum = "cs-" + a.assetId;
                    files[a.assetId] = QDir(rootDir).filePath(a.assetId + ".png");
                    if (!saveSolidPng(files[a.assetId], QColor(shared ? "#d9480f" : "#1971c2"), 80, 80))
                        return false;
                    assets << a;
                }
                return fixtures::seedAssets(db, "icloud", assets, files)
                    && db.upsertAlbum({"icloud", "alb", "PrimarySync", "album", "Mine", "", 0, true, "mine-0", 1})
                    && db.replaceAlbumAssets("icloud", "alb", {"mine-0"});
            };
        };
        QVERIFY(ui.init("library-switcher-" + language, language, light, seed(true)));
        auto *grid = named(ui.root, "gridArea");
        auto *label = named(ui.root, "viewLibraryLabel");
        QTRY_VERIFY(named(ui.root, "librarySwitcher"));
        auto *combo = named(ui.root, "librarySwitcher");
        auto *popup = combo->property("popup").value<QObject *>();
        QVERIFY(grid && label && popup);
        QTRY_VERIFY(inViewport(combo, ui.root));
        QVERIFY(!label->isVisible());
        QTRY_VERIFY(ui.visibleTile("icloud|mine-0") && ui.visibleTile("icloud|shared-1"));
        auto *accessible = QAccessible::queryAccessibleInterface(combo);
        QVERIFY(accessible && !accessible->text(QAccessible::Name).isEmpty());

        // Mouse: each entry does what it says.
        const auto choose = [&](const char *key) {
            click(ui.window, combo);
            QTRY_VERIFY(popup->property("opened").toBool());
            QTRY_VERIFY(named(ui.root, QString("library_") + key) && named(ui.root, QString("library_") + key)->isVisible());
            click(ui.window, named(ui.root, QString("library_") + key));
            QTRY_VERIFY(!popup->property("visible").toBool());
            QCOMPARE(ui.backend->library(), QString(key));
        };
        choose("shared");
        QTRY_VERIFY(!ui.visibleTile("icloud|mine-0") && ui.visibleTile("icloud|shared-1") && ui.visibleTile("icloud|shared-3"));
        QTRY_VERIFY(label->isVisible() && inViewport(label, ui.root));
        QCOMPARE(label->property("text").toString(), combo->property("displayText").toString());
        QVERIFY(label->property("implicitWidth").toReal() <= label->width() + 0.5);
        QVERIFY(ui.snapshot("shared"));
        choose("personal");
        QTRY_VERIFY(ui.visibleTile("icloud|mine-0") && ui.visibleTile("icloud|mine-2") && !ui.visibleTile("icloud|shared-1"));

        // The keys belong to the photos again: Return opens the focused one, not the dropdown.
        QTRY_VERIFY(grid->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QVERIFY(!popup->property("visible").toBool());
        ui.backend->closeViewer();
        QTRY_VERIFY(grid->isVisible());

        // Keyboard: Tab focus opens it with Space or Return, arrows and Return choose, Esc leaves it.
        for (const Qt::Key open : {Qt::Key_Space, Qt::Key_Return}) {
            combo->forceActiveFocus(Qt::TabFocusReason);
            pressKey(ui.window, open);
            QTRY_VERIFY(popup->property("opened").toBool());
            QVERIFY(!ui.backend->viewerOpen());
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!popup->property("visible").toBool());
            QCOMPARE(ui.backend->library(), QString("personal"));
        }
        combo->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Space);
        QTRY_VERIFY(popup->property("opened").toBool());
        pressKey(ui.window, Qt::Key_Down);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(ui.backend->library(), QString("shared"));
        QTRY_VERIFY(!popup->property("visible").toBool()); // and the same Return doesn't open it again
        QTRY_VERIFY(grid->hasActiveFocus());

        // An album with nothing in this library offers the way back.
        ui.backend->openAlbum("icloud", "alb");
        auto *both = named(ui.root, "emptyShowBothButton");
        QTRY_VERIFY(both && both->isVisible());
        QVERIFY(ui.snapshot("empty"));
        click(ui.window, both);
        QTRY_COMPARE(ui.backend->library(), QString("both"));
        QTRY_VERIFY(ui.visibleTile("icloud|mine-0"));
        QVERIFY(!both->isVisible() && !label->isVisible());

        // Shift+L goes round, with the sidebar closed too.
        ui.backend->setView("all");
        QVERIFY(QMetaObject::invokeMethod(ui.window, "focusVisibleContent"));
        ui.window->setProperty("sidebarOpen", false);
        for (const char *key : {"personal", "shared", "both"}) {
            pressKey(ui.window, Qt::Key_L, Qt::ShiftModifier);
            QTRY_COMPARE(ui.backend->library(), QString(key));
            QTRY_COMPARE(label->isVisible(), key != std::string_view("both"));
            QTRY_COMPARE(ui.visibleTile("icloud|mine-0") != nullptr, key != std::string_view("shared"));
            QTRY_COMPARE(ui.visibleTile("icloud|shared-1") != nullptr, key != std::string_view("personal"));
        }
        QVERIFY(ui.backend->noticeMessage().isEmpty());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));

        // Without a Shared Library there is no control and no shortcut.
        UiHarness plain;
        QVERIFY(plain.init("library-switcher-none-" + language, language, light, seed(false)));
        QTRY_VERIFY(plain.visibleTile("icloud|mine-0"));
        QVERIFY(!named(plain.root, "librarySwitcher"));
        pressKey(plain.window, Qt::Key_L, Qt::ShiftModifier);
        QCOMPARE(plain.backend->library(), QString("both"));
        QVERIFY2(plain.warnings.isEmpty(), qPrintable(plain.warnings.join('\n')));
    }

    // #10: wheel zooms at the cursor, keys and double-click fit/100%, zoomed drag pans
    // without drag-out, arrows pan, and a settled zoom decodes the fixture's real pixels.
    // Info drawer (F1.4): I opens it beside the grid (right of the timeline rail), it follows
    // focus, stays open into the viewer, the viewer header shows where and when, and a held I peeks.
    void infoDrawerBesideGridAndViewer_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << QString("en") << false;
        if (qEnvironmentVariable("CHITRA_QA_MATRIX") == "full") {
            QTest::newRow("light-en") << QString("en") << true;
            QTest::newRow("dark-da") << QString("da") << false;
            QTest::newRow("light-ar-rtl") << QString("ar") << true;
        }
    }

    void infoDrawerBesideGridAndViewer() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init(QStringLiteral("info-drawer-%1").arg(QTest::currentDataTag()), language, light,
                        seedInfoCatalog));
        chitra::InfoPanel *info = ui.backend->info();
        info->setPeekHoldMs(60 * 60 * 1000); // key clicks below are taps, however slow the machine

        // The drawer is built only while shown: nothing at startup.
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        QVERIFY(!named(ui.root, "infoPanel"));
        auto *first = ui.visibleTile("icloud|info-0");
        QVERIFY(first);
        click(ui.window, first);
        QTRY_COMPARE(ui.backend->focusedIndex(), 0);
        const qreal gridWidth = gridArea->width();

        QTest::keyClick(ui.window, Qt::Key_I);
        QTRY_VERIFY(named(ui.root, "infoPanel"));
        auto *drawer = named(ui.root, "infoPanel");
        QTRY_VERIFY(drawer->isVisible() && drawer->width() > 200);
        QTRY_VERIFY(gridArea->width() < gridWidth - 200); // the grid shrinks; nothing is covered
        const QRectF drawerRect = drawer->mapRectToScene(QRectF(0, 0, drawer->width(), drawer->height()));
        const QRectF gridRect = gridArea->mapRectToScene(QRectF(0, 0, gridArea->width(), gridArea->height()));
        // On the grid's far side from the sidebar (left of it in RTL), never over it or its rail.
        const bool rtl = QGuiApplication::layoutDirection() == Qt::RightToLeft;
        QVERIFY2(rtl ? drawerRect.right() <= gridRect.left() + 1 : drawerRect.left() >= gridRect.right() - 1,
                 "drawer overlaps the grid or its timeline rail");
        auto *title = named(drawer, "infoTitle");
        QVERIFY(title);
        QTRY_COMPARE(title->property("text").toString(), QString("Lisbon"));
        auto *camera = named(drawer, "infoCamera");
        QTRY_VERIFY(camera && camera->isVisible());
        QVERIFY(named(drawer, "infoMap")->isVisible());
        QCOMPARE(named(drawer, "infoFilename")->property("text").toString(), QString("IMG_4821.HEIC"));
        QVERIFY(ui.snapshot("grid"));

        // Focus moves, the drawer follows; a photo without camera tags hides that section.
        QTest::keyClick(ui.window, Qt::Key_Right);
        QTRY_COMPARE(named(drawer, "infoFilename")->property("text").toString(), QString("IMG_4822.HEIC"));
        QTRY_VERIFY(!camera->isVisible());
        QVERIFY(!named(drawer, "infoMap")->isVisible());

        // Into the viewer: the drawer stays, the header says where and when.
        QTest::keyClick(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QVERIFY(drawer->isVisible());
        QTest::keyClick(ui.window, Qt::Key_Left);
        QTRY_COMPARE(ui.backend->viewerIndex(), 0);
        auto *viewerTitle = named(ui.root, "viewerTitle");
        auto *viewerSubtitle = named(ui.root, "viewerSubtitle");
        QVERIFY(viewerTitle && viewerSubtitle);
        QTRY_COMPARE(viewerTitle->property("text").toString(), QString("Lisbon"));
        const QString taken = QLocale().toString(QTime(10, 42), QLocale::ShortFormat);
        QVERIFY2(viewerSubtitle->property("text").toString().endsWith(taken),
                 qPrintable(viewerSubtitle->property("text").toString()));
        auto *when = named(drawer, "infoWhen");
        QVERIFY(when);
        const QString whenText = when->property("text").toString();
        QVERIFY2(whenText.contains(taken + QString::fromUtf8(" GMT\u22128")), qPrintable(whenText));
        QVERIFY(ui.snapshot("viewer"));

        // Tap I closes; a held I peeks (shown while down) and puts it back on release.
        QTest::keyClick(ui.window, Qt::Key_I);
        QTRY_VERIFY(!named(ui.root, "infoPanel"));
        QVERIFY(viewerTitle->property("text").toString() == QStringLiteral("Lisbon")); // header needs no drawer
        info->setPeekHoldMs(0);
        QTest::keyPress(ui.window, Qt::Key_I);
        QTRY_VERIFY(named(ui.root, "infoPanel") && named(ui.root, "infoPanel")->isVisible());
        QTest::keyRelease(ui.window, Qt::Key_I);
        QTRY_VERIFY(!named(ui.root, "infoPanel"));
        QVERIFY(!info->isOpen());
    }

    // Browser-style history: from a photo's info to Places and back (Alt+←, the mouse's side
    // buttons, the chip on the map), and Esc leaving the viewer as a step Forward can undo.
    void backForwardReturnsFromPlacesToThePhoto_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<bool>("light");
        QTest::newRow("dark-en") << QString("en") << false;
        if (qEnvironmentVariable("CHITRA_QA_MATRIX") == "full") {
            QTest::newRow("light-da") << QString("da") << true;
            QTest::newRow("dark-ar-rtl") << QString("ar") << false;
        }
    }

    void backForwardReturnsFromPlacesToThePhoto() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init(QStringLiteral("nav-history-%1").arg(QTest::currentDataTag()), language, light,
                        seedInfoCatalog));
        ui.backend->info()->setPeekHoldMs(60 * 60 * 1000); // I below is a tap, however slow the machine
        const auto viewerKey = [&] { return ui.backend->viewerAsset().value("compositeKey").toString(); };
        const auto clickMouseButton = [&](Qt::MouseButton button) {
            const QPoint centre(ui.window->width() / 2, ui.window->height() / 2);
            QTest::mouseMove(ui.window, centre);
            QTest::mouseClick(ui.window, button, Qt::NoModifier, centre);
        };

        // Open the second photo and step to the geotagged first one.
        click(ui.window, ui.visibleTile("icloud|info-1"));
        QTest::keyClick(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QTest::keyClick(ui.window, Qt::Key_Left);
        QTRY_COMPARE(viewerKey(), QString("icloud|info-0"));
        auto *viewerBack = named(ui.root, "viewerBackButton");
        QVERIFY(viewerBack);
        QCOMPARE(viewerBack->property("text").toString(),
                 QCoreApplication::translate("Main", "Back to All Photos"));

        // Its map in the info drawer goes to Places, which offers the way back to the photo.
        QTest::keyClick(ui.window, Qt::Key_I);
        QTRY_VERIFY(named(ui.root, "infoMap") && named(ui.root, "infoMap")->isVisible());
        click(ui.window, named(ui.root, "infoMap"));
        QTRY_COMPARE(ui.backend->activeView(), QString("map"));
        QVERIFY(!ui.backend->viewerOpen());
        QQuickItem *chip = nullptr;
        QTRY_VERIFY((chip = named(ui.root, "mapBackChip")) && chip->isVisible());
        QCOMPARE(chip->property("text").toString(),
                 QCoreApplication::translate("Main", "Back to photo"));
        // Starts the top bar, before the heading: on the left, or the right in right-to-left.
        auto *heading = named(ui.root, "mapHeading");
        waitForPlaced(ui.window, chip); // only just visible: the row may not have made room yet
        waitForPlaced(ui.window, heading);
        const QRectF chipRect = chip->mapRectToScene(QRectF(0, 0, chip->width(), chip->height()));
        const QRectF headingRect = heading->mapRectToScene(QRectF(0, 0, heading->width(), heading->height()));
        const bool rtl = QGuiApplication::layoutDirection() == Qt::RightToLeft;
        QVERIFY(rtl ? chipRect.left() >= headingRect.right() : chipRect.right() <= headingRect.left());
        QTRY_COMPARE(named(chip, "mapBackChipThumb")->property("status").toInt(), 1); // Image.Ready: the photo it goes back to
        QVERIFY(ui.snapshot("places-back-chip"));

        // Alt+← returns to the photo; the mouse's forward button goes to Places again.
        QTest::keyClick(ui.window, Qt::Key_Left, Qt::AltModifier);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QCOMPARE(viewerKey(), QString("icloud|info-0"));
        clickMouseButton(Qt::ForwardButton);
        QTRY_COMPARE(ui.backend->activeView(), QString("map"));
        QTRY_VERIFY((chip = named(ui.root, "mapBackChip")) && chip->isVisible());

        // The chip goes back too.
        waitForPlaced(ui.window, chip); // only just visible again, as above
        click(ui.window, chip);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(viewerKey(), QString("icloud|info-0"));

        // Esc leaves the viewer, as a step back: the grid on that photo, and Forward reopens it.
        QTest::keyClick(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QCOMPARE(ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|info-0"));
        QVERIFY(ui.backend->canGoForward());
        QTest::keyClick(ui.window, Qt::Key_Right, Qt::AltModifier);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(viewerKey(), QString("icloud|info-0"));
        clickMouseButton(Qt::BackButton);
        QTRY_VERIFY(!ui.backend->viewerOpen());
    }

    // Leaving the grid deep in the library and coming back lands where you were: P twice, and
    // Back past a timeline jump.
    void backForwardRestoresTheGridPosition() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("nav-grid", "en", false, seedMultiYearCatalog));
        auto *grid = named(ui.root, "gridList");
        QVERIFY(grid);
        chitra::PhotoRowModel *model = ui.backend->rowModel();
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);

        auto *march = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(march);
        click(ui.window, march);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0") != nullptr);
        QTRY_VERIFY(!grid->property("moving").toBool());
        click(ui.window, ui.visibleTile("icloud|2019-03-2"));
        QCOMPARE(model->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2019-03-2"));
        // The row at the top of the grid (contentY isn't comparable across a model reset).
        const auto topRow = [&] {
            int row = -1;
            QMetaObject::invokeMethod(grid, "indexAt", Q_RETURN_ARG(int, row), Q_ARG(qreal, 16),
                                      Q_ARG(qreal, grid->property("contentY").toReal() + 8));
            return row;
        };
        const int marchRow = topRow();
        QVERIFY(marchRow > 0);

        // P opens Places; P again goes back to March 2019, not to the top.
        pressChar(ui.window, 'P');
        QTRY_COMPARE(ui.backend->activeView(), QString("map"));
        pressChar(ui.window, 'P');
        QTRY_COMPARE(ui.backend->activeView(), QString("all"));
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0") != nullptr);
        QTRY_COMPARE(model->compositeKeyAt(ui.backend->focusedIndex()), QString("icloud|2019-03-2"));
        QTRY_VERIFY2(qAbs(topRow() - marchRow) <= 1,
                     qPrintable(QStringLiteral("top row %1, was %2").arg(topRow()).arg(marchRow)));
        QVERIFY(ui.backend->canGoForward()); // P went back rather than adding a step
        QVERIFY(ui.snapshot("back-to-march-2019"));

        // Back past the timeline jump: the top of the library. Forward: March 2019 again.
        QTest::keyClick(ui.window, Qt::Key_Left, Qt::AltModifier);
        QTRY_VERIFY(grid->property("atYBeginning").toBool());
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);
        QTest::keyClick(ui.window, Qt::Key_Right, Qt::AltModifier);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0") != nullptr);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Switching photos swaps the drawer in one step: the map never collapses or blanks on the way.
    void infoDrawerSwitchesPhotosWithoutFlicker() {
        UiHarness ui;
        QVERIFY(ui.init("info-switch", "en", false, [](const QString &dataDir, const QString &rootDir) {
            if (!seedInfoCatalog(dataDir, rootDir))
                return false;
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            return db.open() && db.setAssetLocation("icloud", "info-2", 35.6762, 139.6503);
        }));
        auto *first = ui.visibleTile("icloud|info-0");
        QVERIFY(first);
        click(ui.window, first);
        ui.backend->info()->toggle();
        QTRY_VERIFY(named(ui.root, "infoPanel"));
        auto *drawer = named(ui.root, "infoPanel");
        auto *title = named(drawer, "infoTitle");
        auto *map = named(drawer, "infoMap");
        QVERIFY(title && map);
        QTRY_COMPARE(title->property("text").toString(), QString("Lisbon"));
        QTRY_VERIFY(map->isVisible() && map->width() > 200);

        // Share of the map that is bare placeholder, i.e. has no tile drawn over it.
        const QColor placeholder(ui.theme->colors().value("selection").toString());
        const auto blankShare = [&] {
            const QImage frame = grabScene(ui.window);
            const QRectF r = map->mapRectToScene(QRectF(0, 0, map->width(), map->height()));
            int blank = 0, total = 0;
            for (qreal x = r.left() + 8; x < r.right() - 8; x += 12) {
                for (qreal y = r.top() + 8; y < r.bottom() - 8; y += 12) {
                    const QColor c = frame.pixelColor((QPointF(x, y) * frame.devicePixelRatio()).toPoint());
                    blank += c == placeholder ? 1 : 0;
                    ++total;
                }
            }
            return double(blank) / total;
        };
        QTRY_VERIFY(blankShare() < 0.5);
        const QImage lisbon = cropScene(grabScene(ui.window), map->mapRectToScene(map->boundingRect()).toRect());

        // Two photos away, so its details were not read ahead.
        QVERIFY(!ui.backend->info()->isCached("icloud|info-2"));
        auto *third = ui.visibleTile("icloud|info-2");
        QVERIFY(third);
        QSignalSpy mapVisibility(map, &QQuickItem::visibleChanged);
        click(ui.window, third);
        QElapsedTimer timer;
        timer.start();
        bool arrived = false;
        while (!arrived && timer.elapsed() < 5000) {
            QVERIFY2(mapVisibility.isEmpty(), "the map collapsed between two photos that both have a location");
            QVERIFY2(blankShare() < 0.5, "the map went blank between two photos");
            const QImage now = cropScene(grabScene(ui.window), map->mapRectToScene(map->boundingRect()).toRect());
            arrived = title->property("text").toString() != QStringLiteral("Lisbon") && now != lisbon;
            QCoreApplication::processEvents();
        }
        QVERIFY(arrived);
        QCOMPARE(named(drawer, "infoFilename")->property("text").toString(), QString("IMG_4823.HEIC"));
        QCOMPARE(title->property("text").toString(), QString("Inokashira"));
        QVERIFY(ui.snapshot("switched"));
    }

    // F1.2: the next photo is read ahead under the very key the viewer's Image asks for,
    // so it comes from memory: its file on disk turned black after it was read ahead, and
    // the step still shows its own color.
    void viewerStepsOntoNeighboursReadAhead() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        const QList<QColor> colors = {QColor("#c02030"), QColor("#208050")};
        QString cacheRoot;
        QVERIFY(ui.init("viewer-read-ahead", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            cacheRoot = QDir(rootDir).filePath("cache");
            QVector<chitra::LightAsset> assets;
            QHash<QString, QString> files;
            for (int i = 0; i < colors.size(); ++i) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QString("n%1").arg(i);
                a.filename = a.assetId + ".png";
                a.thumbChecksum = QString("thumb+/=%1").arg(i); // the URL's revision needs escaping
                a.localDay = 20240615;
                a.captureEpochMs = QDateTime(QDate(2024, 6, 15), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000;
                a.width = 400;
                a.height = 300;
                const QString png = QDir(rootDir).filePath(a.assetId + ".png");
                if (!saveSolidPng(png, colors.at(i), 400, 300))
                    return false;
                files.insert(a.assetId, png);
                assets.push_back(a);
            }
            return fixtures::seedAssets(db, "icloud", assets, files);
        }));
        auto *provider = static_cast<chitra::ThumbImageProvider *>(ui.engine.imageProvider("chitra"));
        QVERIFY(provider);
        QTRY_VERIFY(ui.visibleTile("icloud|n0"));
        doubleClick(ui.window, ui.visibleTile("icloud|n0"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        auto *zoom = named(ui.root, "viewerZoom");
        auto *img = named(ui.root, "viewerImage");
        QVERIFY(zoom && img);
        QTRY_VERIFY(img->property("showingCurrent").toBool());
        // n0 on screen and n1 read ahead, both at full size (and whatever the viewer
        // asked for before it was laid out).
        QTRY_VERIFY(provider->displayCacheBytes() >= qint64(2 * 400 * 300 * 4));
        QVERIFY(saveSolidPng(QDir(cacheRoot).filePath(chitra::CacheManager::shardedRelPath(
                                 chitra::CacheTier::Display, QStringLiteral("icloud|n1"), "png")),
                             Qt::black, 400, 300));
        const auto centreColor = [&] {
            const QPointF p = zoom->mapToScene(QPointF(zoom->width() / 2, zoom->height() / 2));
            const QImage frame = grabScene(ui.window);
            return frame.pixelColor((p * frame.devicePixelRatio()).toPoint());
        };
        QTest::keyClick(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("n1"));
        QTRY_VERIFY(img->property("showingCurrent").toBool());
        settle(ui.window);
        QCOMPARE(centreColor().rgb(), colors.at(1).rgb());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The drawer's map asks only for the tiles around the photo's real position: never a tile for a
    // position that is half old, half new while a switch updates the origin one axis at a time.
    void infoDrawerMapRequestsOnlyTilesAroundThePhoto() {
        UiHarness ui;
        QVERIFY(ui.init("info-map-tiles", "en", false, [](const QString &dataDir, const QString &rootDir) {
            if (!seedInfoCatalog(dataDir, rootDir))
                return false;
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            return db.open() && db.setAssetLocation("icloud", "info-2", 35.6762, 139.6503);
        }));
        ui.backend->detachMapTileProvider();
        ui.engine.removeImageProvider("maptile");
        auto *tiles = new RecordingMapTiles;
        ui.engine.addImageProvider("maptile", tiles);

        click(ui.window, ui.visibleTile("icloud|info-0"));
        ui.backend->info()->toggle();
        QTRY_VERIFY(named(ui.root, "infoPanel"));
        auto *drawer = named(ui.root, "infoPanel");
        auto *gps = named(drawer, "infoGps");
        auto *map = named(drawer, "infoMap");
        QVERIFY(gps && map);
        const auto gpsText = [&] { return gps->property("text").toString(); };
        QTRY_VERIFY(map->isVisible());
        const QString lisbonGps = gpsText();
        QTRY_VERIFY(map->isVisible() && map->width() > 200);

        // Where a spot sits on the zoom 11 world, relative to the map item's top left.
        const int n = 2048;
        const auto originOf = [&](double lat, double lon) {
            const double rad = lat * M_PI / 180;
            return QPointF((lon + 180) / 360 * n * 256 - map->width() / 2,
                           (1 - std::log(std::tan(rad) + 1 / std::cos(rad)) / M_PI) / 2 * n * 256 - map->height() / 2);
        };
        // The tiles the drawer draws for a spot: 3 x 2 around it, those in view.
        const auto expectedAround = [&](double lat, double lon) {
            const QPointF o = originOf(lat, lon);
            QSet<QString> ids;
            for (int i = 0; i < 6; ++i) {
                const int tx = int(std::floor(o.x() / 256)) + i % 3;
                const int ty = int(std::floor(o.y() / 256)) + i / 3;
                if (ty >= 0 && ty < n && tx * 256 - o.x() < map->width())
                    ids.insert(QStringLiteral("dark/11/%1/%2").arg(((tx % n) + n) % n).arg(ty));
            }
            return ids;
        };
        // The colour drawn a little off the photo's own spot, clear of the marker dot.
        const auto colorNear = [&](double lat, double lon) {
            const QPointF world = originOf(lat, lon) + QPointF(map->width() / 2 + 40, map->height() / 2 + 20);
            return RecordingMapTiles::colorOf(int(std::floor(world.x() / 256)) % n, int(std::floor(world.y() / 256)));
        };
        const auto drawnColor = [&] {
            const QImage frame = grabScene(ui.window);
            const QPointF at = map->mapToScene(QPointF(map->width() / 2 + 40, map->height() / 2 + 20));
            return frame.pixelColor((at * frame.devicePixelRatio()).toPoint());
        };
        const QSet<QString> lisbon = expectedAround(38.7139, -9.1334);
        const QSet<QString> tokyo = expectedAround(35.6762, 139.6503);
        QCOMPARE(lisbon.size(), 4);
        QCOMPARE(tokyo.size(), 4);
        const auto requestedSet = [&] {
            const QStringList all = tiles->requests();
            return QSet<QString>(all.begin(), all.end());
        };
        // Every tile image has finished loading, so every request this switch makes has been made.
        const std::function<int(QQuickItem *)> loadingTiles = [&](QQuickItem *item) {
            int loading = 0;
            for (auto *child : item->childItems()) {
                if (child->inherits("QQuickImage") && child->property("status").toInt() == 2) // Image.Loading
                    ++loading;
                loading += loadingTiles(child);
            }
            return loading;
        };
        const auto tilesLoaded = [&] {
            return loadingTiles(map) == 0 && !tiles->requests().isEmpty();
        };

        // Opening the map requests the 4 tiles around Lisbon, each once.
        QTRY_VERIFY(tilesLoaded());
        QCOMPARE(requestedSet(), lisbon);
        QCOMPARE(tiles->requests().size(), lisbon.size());
        QTRY_COMPARE(drawnColor(), colorNear(38.7139, -9.1334));

        // One switch to Tokyo: exactly the 4 tiles around Tokyo, none for a half-moved position.
        tiles->clear();
        click(ui.window, ui.visibleTile("icloud|info-2"));
        QTRY_VERIFY(gpsText() != lisbonGps);
        QTRY_VERIFY(tilesLoaded());
        QCOMPARE(requestedSet(), tokyo);
        QCOMPARE(tiles->requests().size(), tokyo.size());
        QTRY_COMPARE(drawnColor(), colorNear(35.6762, 139.6503));

        // Quick switches through a photo without a location and back: only ever tiles around a
        // real position, and the last map drawn is the right one.
        tiles->clear();
        click(ui.window, ui.visibleTile("icloud|info-1"));
        click(ui.window, ui.visibleTile("icloud|info-0"));
        click(ui.window, ui.visibleTile("icloud|info-2"));
        click(ui.window, ui.visibleTile("icloud|info-1"));
        QTRY_VERIFY(!map->isVisible());
        click(ui.window, ui.visibleTile("icloud|info-0"));
        QTRY_COMPARE(gpsText(), lisbonGps);
        QTRY_VERIFY(map->isVisible());
        QTRY_VERIFY(tilesLoaded());
        QTRY_COMPARE(drawnColor(), colorNear(38.7139, -9.1334));
        // The log is not cleared here: a request still being dispatched by the image-reader thread
        // for an earlier switch could land after a clear. Over the whole run, every request is for
        // a tile around Lisbon or Tokyo, and Lisbon's tiles were all asked for.
        const QSet<QString> allowed = QSet<QString>(lisbon).unite(tokyo);
        QVERIFY2(allowed.contains(requestedSet()),
                 qPrintable("unexpected tiles: " + QSet<QString>(requestedSet()).subtract(allowed).values().join(' ')));
        QVERIFY(requestedSet().contains(lisbon));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void viewerRefitsAfterContentSizeProbe_data() {
        QTest::addColumn<int>("catalogWidth");
        QTest::addColumn<int>("catalogHeight");
        QTest::newRow("larger-portrait") << 3000 << 4000;
        QTest::newRow("larger-landscape") << 5712 << 4284;
        QTest::newRow("smaller-landscape") << 96 << 72;
    }

    void viewerRefitsAfterContentSizeProbe() {
        QFETCH(int, catalogWidth);
        QFETCH(int, catalogHeight);
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("viewer-refit-" + QString::fromLatin1(QTest::currentDataTag()), "en", false,
                        [&](const QString &dataDir, const QString &rootDir) {
            if (!seedZoomCatalog(dataDir, rootDir))
                return false;
            // An edited portrait derivative can differ in both size and orientation
            // from the catalog's original dimensions, discovered on the I/O worker.
            QImage portrait(600, 800, QImage::Format_RGB32);
            portrait.fill(QColor("#208050"));
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open())
                return false;
            // The downloaded files are the truth; the probe reads them, original first.
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            for (const chitra::CacheTier tier : {chitra::CacheTier::Display, chitra::CacheTier::Original}) {
                const QString cached = cache.lookupPath("icloud|other-0", tier, false);
                if (cached.isEmpty() || !portrait.save(cached, "PNG"))
                    return false;
            }
            sqlite3 *raw = nullptr;
            if (sqlite3_open(QDir(dataDir).filePath("catalog.db").toUtf8().constData(), &raw) != SQLITE_OK)
                return false;
            const QByteArray sql = QString("UPDATE masters SET width = %1, height = %2 WHERE master_id = 'other-0'")
                                       .arg(catalogWidth).arg(catalogHeight).toUtf8();
            const int rc = sqlite3_exec(raw, sql.constData(), nullptr, nullptr, nullptr);
            sqlite3_close(raw);
            return rc == SQLITE_OK;
        }));
        QTRY_VERIFY(ui.visibleTile("icloud|zoom-0"));
        doubleClick(ui.window, ui.visibleTile("icloud|zoom-0"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        auto *zoom = named(ui.root, "viewerZoom");
        auto *img = named(ui.root, "viewerImage");
        QVERIFY(zoom && img);
        QTRY_COMPARE(img->property("status").toInt(), 1);
        QTest::keyClick(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("other-0"));
        QTRY_COMPARE(ui.backend->viewerContentWidth(), 600);
        QTRY_COMPARE(ui.backend->viewerContentHeight(), 800);
        QTRY_COMPARE(img->property("status").toInt(), 1);
        QTRY_VERIFY2(std::abs(zoom->property("zoomScale").toReal()
                             - zoom->property("fitScale").toReal()) < 0.001,
                     qPrintable(QString("scale %1, fit %2").arg(zoom->property("zoomScale").toReal())
                                    .arg(zoom->property("fitScale").toReal())));
        // Assert actual fixture pixels near both ends of the fitted portrait.
        const auto verifyPixels = [&] {
            settle(ui.window);
            for (const qreal y : {12.0, 788.0}) {
                QTRY_VERIFY(([&] {
                    const qreal fit = std::min(zoom->width() / 600, zoom->height() / 800);
                    const qreal left = (zoom->width() - 600 * fit) / 2;
                    const qreal top = (zoom->height() - 800 * fit) / 2;
                    const QPointF p = zoom->mapToScene(QPointF(left + 300 * fit, top + y * fit));
                    const QImage frame = grabScene(ui.window);
                    // Offscreen grabs contain physical pixels but can carry a DPR tag of 1.
                    const QPoint pixel = (p * frame.devicePixelRatio()).toPoint();
                    return frame.rect().contains(pixel) && isGreenPixel(frame.pixelColor(pixel));
                })());
            }
        };
        verifyPixels();
        QVERIFY(ui.snapshot("portrait"));
        if (isOffscreenPlatform()) {
            ui.window->resize(760, 540);
            waitForPlaced(ui.window, zoom);
            verifyPixels();
        }
        QTest::keyClick(ui.window, Qt::Key_Left);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("zoom-0"));
        QTRY_COMPARE(img->property("status").toInt(), 1);
        QTRY_VERIFY(std::abs(zoom->property("zoomScale").toReal()
                            - zoom->property("fitScale").toReal()) < 0.001);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Zooming in fast at a corner and straight back out: the photo glides between notches,
    // never shows a gap past an edge it overflows, never leaves the viewport, and drifts back
    // to centre in step with the scale instead of snapping there at fit.
    void viewerFastZoomStaysInBoundsAndGlidesHome() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("viewer-zoom-glide", "en", false, seedZoomCatalog));
        doubleClick(ui.window, ui.visibleTile("icloud|zoom-0"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        auto *zoom = named(ui.root, "viewerZoom");
        QVERIFY(zoom);
        QTRY_COMPARE(named(ui.root, "viewerImage")->property("status").toInt(), 1);
        QTRY_COMPARE(ui.backend->viewerContentWidth(), 2400);
        QTRY_VERIFY(!zoom->property("userZoomed").toBool());

        const auto num = [&](const char *p) { return zoom->property(p).toReal(); };
        const qreal fit = num("fitScale");
        const qreal W = zoom->width();
        const qreal H = zoom->height();
        // Photo centre's distance from the viewport centre, per axis.
        const auto offset = [&] {
            const qreal s = num("zoomScale");
            return QPointF(num("originX") + 2400 * s / 2 - W / 2, num("originY") + 1600 * s / 2 - H / 2);
        };
        QStringList violations;
        bool zoomingOut = false;
        QPointF startOffset;
        qreal startScale = 0;
        const auto check = [&] {
            const qreal s = num("zoomScale");
            const qreal ox = num("originX");
            const qreal oy = num("originY");
            const qreal sw = 2400 * s;
            const qreal sh = 1600 * s;
            const qreal eps = 0.5;
            const bool xOk = sw > W ? (ox <= eps && ox >= W - sw - eps) : (ox >= -eps && ox <= W - sw + eps);
            const bool yOk = sh > H ? (oy <= eps && oy >= H - sh - eps) : (oy >= -eps && oy <= H - sh + eps);
            if (!xOk || !yOk)
                violations << QStringLiteral("out of bounds: scale %1 origin %2,%3").arg(s).arg(ox).arg(oy);
            if (zoomingOut && startScale > fit) {
                const qreal t = std::max(0.0, (s - fit) / (startScale - fit));
                const QPointF o = offset();
                if (std::abs(o.x()) > std::abs(startOffset.x()) * t + 1
                    || std::abs(o.y()) > std::abs(startOffset.y()) * t + 1)
                    violations << QStringLiteral("off centre: scale %1 offset %2,%3 allowed %4,%5")
                                      .arg(s).arg(o.x()).arg(o.y())
                                      .arg(std::abs(startOffset.x()) * t).arg(std::abs(startOffset.y()) * t);
            }
        };
        const auto frames = QObject::connect(ui.window, &QQuickWindow::afterAnimating, ui.window, check);
        const auto disconnect = qScopeGuard([&] { QObject::disconnect(frames); });

        // Near the photo's top-left corner, where an anchored zoom-out used to open gaps.
        const auto sceneFor = [&](qreal cx, qreal cy) {
            const qreal s = num("zoomScale");
            return zoom->mapToScene(QPointF(num("originX") + cx * s, num("originY") + cy * s)).toPoint();
        };
        const QPoint corner = sceneFor(120, 120);
        for (int i = 0; i < 4; ++i) {
            wheelAt(ui.window, corner, 120);
            check();
        }
        // Notches glide instead of jumping, and add up while in flight.
        QVERIFY(zoom->property("zoomAnimating").toBool());
        QVERIFY(num("zoomScale") < fit * std::pow(1.25, 4) * 0.999);
        QTRY_VERIFY(!zoom->property("zoomAnimating").toBool());
        QVERIFY2(std::abs(num("zoomScale") - fit * std::pow(1.25, 4)) < 1e-3 * fit,
                 qPrintable(QStringLiteral("scale %1, fit %2").arg(num("zoomScale")).arg(fit)));
        check();

        // Flick straight back out.
        startScale = num("zoomScale");
        startOffset = offset();
        QVERIFY2(std::abs(startOffset.x()) > 5 || std::abs(startOffset.y()) > 5, "zoom stayed centred");
        zoomingOut = true;
        for (int i = 0; i < 6; ++i) {
            wheelAt(ui.window, corner, -120);
            check();
        }
        QTRY_VERIFY(!zoom->property("zoomAnimating").toBool());
        check();
        QVERIFY(!zoom->property("userZoomed").toBool());
        QVERIFY(std::abs(num("zoomScale") - fit) < 1e-6);
        QVERIFY2(violations.isEmpty(), qPrintable(violations.mid(0, 5).join('\n')));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void viewerZoomsAtCursorAndPans() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("viewer-zoom", "en", false, seedZoomCatalog));
        int launches = 0;
        ui.backend->setDragLauncher([&](const QList<QUrl> &, const QImage &) { ++launches; });

        auto *tile = ui.visibleTile("icloud|zoom-0");
        QVERIFY(tile);
        doubleClick(ui.window, tile);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("zoom.png"));
        auto *zoom = named(ui.root, "viewerZoom");
        auto *viewerImg = named(ui.root, "viewerImage");
        QVERIFY(zoom && viewerImg);
        QTRY_COMPARE(viewerImg->property("status").toInt(), 1);
        QTRY_VERIFY(zoom->width() > 200 && zoom->height() > 200);
        QTRY_COMPARE(ui.backend->viewerContentWidth(), 2400);
        QTRY_COMPARE(ui.backend->viewerContentHeight(), 1600);
        QTRY_VERIFY(!zoom->property("userZoomed").toBool());

        const auto sceneFor = [&](qreal cx, qreal cy) {
            const qreal s = zoom->property("zoomScale").toReal();
            const qreal ox = zoom->property("originX").toReal();
            const qreal oy = zoom->property("originY").toReal();
            return zoom->mapToScene(QPointF(ox + cx * s, oy + cy * s)).toPoint();
        };
        // Unrounded: whole scene points are a whole texel off the centre once a texel is ~1 DIP.
        const auto exactSceneFor = [&](qreal cx, qreal cy) {
            const qreal s = zoom->property("zoomScale").toReal();
            return zoom->mapToScene(QPointF(zoom->property("originX").toReal() + cx * s,
                                            zoom->property("originY").toReal() + cy * s));
        };
        const auto contentAt = [&](const QPoint &scene) {
            const QPointF local = zoom->mapFromScene(scene);
            const qreal s = zoom->property("zoomScale").toReal();
            const qreal ox = zoom->property("originX").toReal();
            const qreal oy = zoom->property("originY").toReal();
            return QPointF((local.x() - ox) / s, (local.y() - oy) / s);
        };
        const auto pixelAt = [&](const QPointF &scene) {
            ui.window->update();
            const QImage frame = grabScene(ui.window);
            // The pixel that contains the point; rounding can pick its neighbour, a whole pixel off.
            const QPointF at = scene * frame.devicePixelRatio();
            const QPoint px(qFloor(at.x()), qFloor(at.y()));
            return frame.rect().contains(px) ? frame.pixelColor(px) : QColor();
        };

        // Vertically centred, so keeping the photo's edges clamped never moves this point.
        const QPoint anchor = sceneFor(600, 800);
        const QPointF contentBefore = contentAt(anchor);
        const qreal scaleBefore = zoom->property("zoomScale").toReal();
        const QColor before = pixelAt(anchor);
        QVERIFY2(before.red() > 140 && before.green() < 80 && before.blue() < 80, qPrintable(before.name()));

        wheelAt(ui.window, anchor, 120);
        QTRY_VERIFY(zoom->property("zoomScale").toReal() > scaleBefore * 1.2);
        QVERIFY(zoom->property("userZoomed").toBool());
        const QPointF contentAfter = contentAt(anchor);
        QVERIFY2(std::abs(contentAfter.x() - contentBefore.x()) < 1.5
                     && std::abs(contentAfter.y() - contentBefore.y()) < 1.5,
                 qPrintable(QStringLiteral("%1,%2 vs %3,%4")
                                .arg(contentAfter.x()).arg(contentAfter.y())
                                .arg(contentBefore.x()).arg(contentBefore.y())));
        const QColor after = pixelAt(anchor);
        QVERIFY2(after.red() > 140 && after.green() < 80 && after.blue() < 80, qPrintable(after.name()));

        const qreal fit = zoom->property("fitScale").toReal();
        for (int i = 0; i < 8; ++i)
            wheelAt(ui.window, anchor, -240);
        QTRY_VERIFY(!zoom->property("zoomAnimating").toBool());
        QVERIFY(zoom->property("zoomScale").toReal() >= fit * 0.99);
        QVERIFY(!zoom->property("userZoomed").toBool());

        // A real mouse notch on Wayland also carries a 15 px pixelDelta; it must still zoom a
        // full step, not the ~3% a touchpad's 15 px would.
        waylandWheel(ui.window, zoom, 1);
        QTRY_VERIFY(zoom->property("zoomScale").toReal() > fit * 1.2);
        for (int i = 0; i < 4; ++i)
            wheelAt(ui.window, anchor, -240);
        QTRY_VERIFY(!zoom->property("userZoomed").toBool());

        pressChar(ui.window, '+');
        QTRY_VERIFY(zoom->property("userZoomed").toBool());
        const qreal plus = zoom->property("zoomScale").toReal();
        pressChar(ui.window, '-');
        QTRY_VERIFY(zoom->property("zoomScale").toReal() < plus - 0.01);
        pressKey(ui.window, Qt::Key_1);
        const qreal one = zoom->property("oneToOne").toReal();
        QTRY_VERIFY(std::abs(zoom->property("zoomScale").toReal() - one) < 0.05);
        pressKey(ui.window, Qt::Key_0);
        QTRY_VERIFY(!zoom->property("userZoomed").toBool());
        QVERIFY(std::abs(zoom->property("zoomScale").toReal() - zoom->property("fitScale").toReal()) < 0.02);

        const QPoint dbl = sceneFor(300, 300);
        QTest::mouseDClick(ui.window, Qt::LeftButton, Qt::NoModifier, dbl);
        QTRY_VERIFY(zoom->property("userZoomed").toBool());
        QTest::mouseDClick(ui.window, Qt::LeftButton, Qt::NoModifier, dbl);
        QTRY_VERIFY(!zoom->property("userZoomed").toBool());

        pressKey(ui.window, Qt::Key_1);
        QTRY_VERIFY(zoom->property("userZoomed").toBool());
        // userZoomed turns true when the glide starts; pan from the settled 1:1 view, not mid-glide.
        QTRY_VERIFY(!zoom->property("zoomAnimating").toBool());
        const qreal ox = zoom->property("originX").toReal();
        const QPoint dragEnd = pressAndDrag(ui.window, zoom, QPoint(60, -30));
        QVERIFY(!ui.backend->dragOutPreparing());
        QCOMPARE(launches, 0);
        QVERIFY2(std::abs(zoom->property("originX").toReal() - ox) > 20,
                 qPrintable(QStringLiteral("originX %1 -> %2 userZoomed %3")
                                .arg(ox)
                                .arg(zoom->property("originX").toReal())
                                .arg(zoom->property("userZoomed").toBool())));
        QTest::mouseRelease(ui.window, Qt::LeftButton, Qt::NoModifier, dragEnd);
        QCOMPARE(launches, 0);

        const int index = ui.backend->viewerIndex();
        const qreal panned = zoom->property("originX").toReal();
        pressKey(ui.window, Qt::Key_Right);
        QCOMPARE(ui.backend->viewerIndex(), index);
        QVERIFY2(std::abs(zoom->property("originX").toReal() - panned) > 10,
                 qPrintable(QStringLiteral("originX %1 -> %2").arg(panned).arg(zoom->property("originX").toReal())));
        const qreal oy = zoom->property("originY").toReal();
        pressKey(ui.window, Qt::Key_J);
        QVERIFY2(std::abs(zoom->property("originY").toReal() - oy) > 10,
                 qPrintable(QStringLiteral("originY %1 -> %2").arg(oy).arg(zoom->property("originY").toReal())));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!zoom->property("userZoomed").toBool());
        QVERIFY(ui.backend->viewerOpen());
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("other.png"));
        QVERIFY(!zoom->property("userZoomed").toBool());
        // A photo smaller than the viewport: 1 is 100%, not the upscaled fit.
        pressKey(ui.window, Qt::Key_1);
        QTRY_VERIFY(std::abs(zoom->property("zoomScale").toReal() - zoom->property("oneToOne").toReal()) < 0.05);
        QVERIFY(zoom->property("zoomScale").toReal() < zoom->property("fitScale").toReal() * 0.5);
        QVERIFY(!zoom->property("userZoomed").toBool());
        pressKey(ui.window, Qt::Key_0);

        click(ui.window, named(ui.root, "viewerPrevButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("filename").toString(), QString("zoom.png"));
        const qreal oneToOne = zoom->property("oneToOne").toReal();
        QPoint checker = sceneFor(1000.5, 800.5);
        for (int i = 0; i < 14 && zoom->property("zoomScale").toReal() < oneToOne * 3.0; ++i) {
            wheelAt(ui.window, checker, 240);
            QTRY_VERIFY(!zoom->property("zoomAnimating").toBool());
            checker = sceneFor(1000.5, 800.5);
        }
        QVERIFY2(zoom->property("zoomScale").toReal() >= oneToOne * 2.5, "zoom did not reach the checker");
        QTRY_VERIFY_WITH_TIMEOUT(zoom->property("detailReady").toBool(), 5000);
        {
            QSignalSpy rendered(ui.window, &QQuickWindow::frameSwapped);
            ui.window->update();
            QVERIFY(rendered.wait(2000));
        }
        // The detail is filtered smoothly (nearest-neighbour turned a zoom into blocks), so a
        // one-pixel checker blends a little at a screen pixel off the texel centre. A detail
        // misplaced by a source pixel would swap dark and light outright.
        const QColor dark = pixelAt(exactSceneFor(1000.5, 800.5));
        const QColor light = pixelAt(exactSceneFor(1001.5, 800.5));
        QVERIFY2(dark.red() < 70 && light.red() > 170,
                 qPrintable(QStringLiteral("detail pixels %1 / %2").arg(dark.name(), light.name())));
        {
            // The decoded region sits on whole pixels of the file, which is what the provider
            // decodes; a fractional rect would be stretched over it and shift the detail.
            auto *detail = named(ui.root, zoom->property("detailSlot").toInt() == 0 ? "viewerDetailA" : "viewerDetailB");
            QVERIFY(detail);
            for (const char *p : {"cx", "cy", "cw", "ch"}) {
                const qreal v = detail->property(p).toReal();
                QVERIFY2(std::abs(v - std::round(v)) < 1e-6, qPrintable(QStringLiteral("%1 = %2").arg(p).arg(v)));
            }
        }
        QVERIFY(ui.snapshot("zoomed"));

        // A pan loads the new region in the hidden slot and then frees the one it replaces,
        // so only one screen-sized detail image stays decoded.
        const int slotBefore = zoom->property("detailSlot").toInt();
        pressKey(ui.window, Qt::Key_Right);
        QTRY_VERIFY_WITH_TIMEOUT(zoom->property("detailSlot").toInt() != slotBefore
                                     && zoom->property("detailReady").toBool(), 5000);
        auto *stale = named(ui.root, slotBefore == 0 ? "viewerDetailA" : "viewerDetailB");
        auto *shown = named(ui.root, slotBefore == 0 ? "viewerDetailB" : "viewerDetailA");
        QVERIFY(stale && shown);
        QCOMPARE(stale->property("source").toUrl(), QUrl());
        QCOMPARE(shown->property("status").toInt(), 1);

        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!zoom->property("userZoomed").toBool());
        QVERIFY(ui.backend->viewerOpen());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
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

    // #177 / Q25: fast cached opens stay quiet; slow photos keep the center clear, preserve the
    // current item's preview fitted and centered, and show one compact bottom-trailing corner status.
    // F1.18: Shift+S plays the view fullscreen from the focused photo, in the grid's order, and
    // Esc puts the window, focus and grid back, on the last photo shown. Each photo appears
    // only once decoded, crossfading from the one before; a photo that can't load is
    // skipped; a video and a Live Photo show their still without playing; Left/Right step,
    // Space pauses, the end wraps round, and the window's other shortcuts wait. Time is the
    // test's: it fires the interval itself.
    void slideshowPlaysTheViewAndRestoresTheWindow() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        QVERIFY(ui.init("slideshow", "en", false, seedSlideshowCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 6);
        QTRY_VERIFY(ui.visibleTile("icloud|s1"));
        click(ui.window, ui.visibleTile("icloud|s1"));
        QTRY_COMPARE(ui.backend->focusedIndex(), 1);
        QPointer<QQuickItem> focusBefore = ui.window->activeFocusItem();
        QVERIFY(focusBefore);
        const QWindow::Visibility visibilityBefore = ui.window->visibility();
        QVERIFY(visibilityBefore != QWindow::FullScreen);
        const bool sidebarBefore = ui.window->property("sidebarOpen").toBool();
        QVERIFY(!slideshowPopup(ui.root)); // nothing loaded until asked

        auto centre = [&] {
            const QImage frame = ui.window->grabWindow();
            return frame.pixelColor(frame.width() / 2, frame.height() / 2);
        };
        auto shownKey = [&] { return slideshowPopup(ui.root)->property("shownKey").toString(); };
        auto settled = [&](const QString &key, const QColor &color) {
            QObject *show = slideshowPopup(ui.root);
            return show && show->property("shownKey").toString() == key && !show->property("fading").toBool()
                && ui.backend->viewerAsset().value("compositeKey").toString() == key && sameColor(centre(), color);
        };
        auto fireInterval = [&] {
            QObject *timer = slideshowPopup(ui.root)->property("timer").value<QObject *>();
            QVERIFY(timer);
            QVERIFY(QMetaObject::invokeMethod(timer, "triggered"));
        };

        pressKey(ui.window, Qt::Key_S, Qt::ShiftModifier);
        QTRY_VERIFY(slideshowPopup(ui.root));
        QObject *show = slideshowPopup(ui.root);
        QVERIFY(ui.backend->slideshowRunning());
        QCOMPARE(ui.window->visibility(), QWindow::FullScreen);
        QCOMPARE(ui.window->property("sidebarOpen").toBool(), sidebarBefore); // S didn't fire too
        auto *content = show->property("contentItem").value<QQuickItem *>();
        QVERIFY(content);
        auto *accessible = QAccessible::queryAccessibleInterface(content);
        QVERIFY(accessible);
        QCOMPARE(accessible->text(QAccessible::Name), QString("Slideshow"));
        QVERIFY(!accessible->text(QAccessible::Description).isEmpty());
        QTRY_VERIFY2(settled("icloud|s1", kSlideGreen), qPrintable(centre().name()));
        // The viewer under it decodes nothing: the slideshow draws the photo.
        QCOMPARE(named(ui.root, "viewerImage")->property("source").toUrl(), QUrl());
        QVERIFY(ui.snapshot("green"));

        // The interval passes: s2 can't load, so the video s3's still crossfades in. Every
        // frame on the way is green, blue or a blend of the two.
        show->setProperty("fadeMs", 1500);
        fireInterval();
        int blends = 0;
        QElapsedTimer guard;
        guard.start();
        while (!settled("icloud|s3", kSlideBlue) && guard.elapsed() < 10000) {
            const QColor c = centre();
            QVERIFY2(isBlendOf(c, kSlideGreen, kSlideBlue), qPrintable(c.name()));
            if (!sameColor(c, kSlideGreen) && !sameColor(c, kSlideBlue))
                ++blends;
            QTest::qWait(16);
        }
        QVERIFY2(settled("icloud|s3", kSlideBlue), qPrintable(shownKey() + " " + centre().name()));
        QVERIFY(blends > 0);
        QCOMPARE(ui.backend->viewerIndex(), 3);
        QVERIFY(ui.backend->viewerMediaUrl().isEmpty());
        QVERIFY(!named(ui.root, "videoPlayerLoader")->property("item").value<QObject *>());

        // Right steps to the Live Photo s4, without playing its clip. It is portrait: beside it
        // the blue photo fades to black with the rest of it, rather than staying until the end.
        pressKey(ui.window, Qt::Key_Right);
        int sideBlends = 0;
        guard.restart();
        while (!settled("icloud|s4", kSlideAmber) && guard.elapsed() < 10000) {
            const QImage frame = ui.window->grabWindow();
            const QColor side = frame.pixelColor(frame.width() / 10, frame.height() / 2);
            QVERIFY2(isBlendOf(side, kSlideBlue, Qt::black), qPrintable(side.name()));
            if (!sameColor(side, kSlideBlue) && !sameColor(side, Qt::black))
                ++sideBlends;
            QTest::qWait(16);
        }
        QVERIFY2(settled("icloud|s4", kSlideAmber), qPrintable(shownKey() + " " + centre().name()));
        QVERIFY(sideBlends > 0);
        // The software renderer draws a fading layer's empty areas dark anyway, so it can't
        // tell whether each photo has its matte; check that directly.
        for (const char *name : {"slideshowLayerA", "slideshowLayerB"})
            QCOMPARE(named(ui.root, name)->property("color").value<QColor>(), QColor(Qt::black));
        {
            const QImage frame = ui.window->grabWindow();
            QVERIFY(sameColor(frame.pixelColor(frame.width() / 10, frame.height() / 2), Qt::black));
        }
        show->setProperty("fadeMs", 0);
        QVERIFY(ui.backend->viewerMediaUrl().isEmpty());
        QVERIFY(!ui.backend->viewerLivePlaying());
        pressKey(ui.window, Qt::Key_Left);
        QTRY_VERIFY2(settled("icloud|s3", kSlideBlue), qPrintable(centre().name()));
        pressKey(ui.window, Qt::Key_Left); // skips s2 on the way back too
        QTRY_VERIFY2(settled("icloud|s1", kSlideGreen), qPrintable(centre().name()));
        pressKey(ui.window, Qt::Key_Right);
        QTRY_VERIFY2(settled("icloud|s3", kSlideBlue), qPrintable(centre().name()));

        // Space pauses and resumes the interval.
        auto *timer = show->property("timer").value<QObject *>();
        QVERIFY(timer->property("running").toBool());
        pressKey(ui.window, Qt::Key_Space);
        QVERIFY(show->property("paused").toBool());
        QVERIFY(!timer->property("running").toBool());
        auto *pausedPill = named(content, "slideshowPaused");
        QVERIFY(pausedPill && pausedPill->isVisible());
        pressKey(ui.window, Qt::Key_Space);
        QVERIFY(!show->property("paused").toBool());
        QVERIFY(timer->property("running").toBool());

        // The window's own shortcuts wait while it runs, the grid's jumps, selection and
        // Go to Date included.
        const int viewerBefore = ui.backend->viewerIndex();
        pressKey(ui.window, Qt::Key_S);
        pressKey(ui.window, Qt::Key_I);
        pressKey(ui.window, Qt::Key_G);
        pressKey(ui.window, Qt::Key_G);
        pressKey(ui.window, Qt::Key_G, Qt::ShiftModifier);
        pressKey(ui.window, Qt::Key_BracketLeft);
        pressKey(ui.window, Qt::Key_BracketRight);
        pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
        pressKey(ui.window, Qt::Key_G, Qt::ControlModifier);
        QCOMPARE(ui.window->property("sidebarOpen").toBool(), sidebarBefore);
        QVERIFY(ui.backend->slideshowRunning());
        QCOMPARE(shownKey(), QString("icloud|s3"));
        QCOMPARE(ui.backend->viewerIndex(), viewerBefore);
        QCOMPARE(ui.backend->focusedIndex(), viewerBefore);
        QCOMPARE(ui.backend->selectedCount(), 0);
        QVERIFY(!ui.window->property("goToDateSheet").value<QObject *>()
                || !ui.window->property("goToDateSheet").value<QObject *>()->property("visible").toBool());

        // On to the end, and round to the start.
        fireInterval();
        QTRY_VERIFY2(settled("icloud|s4", kSlideAmber), qPrintable(centre().name()));
        fireInterval();
        QTRY_VERIFY2(settled("icloud|s5", kSlidePurple), qPrintable(centre().name()));
        fireInterval();
        QTRY_VERIFY2(settled("icloud|s0", kSlideRed), qPrintable(centre().name()));

        // Esc: the window as it was, focus back, and the grid on the last photo shown.
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!slideshowPopup(ui.root));
        QVERIFY(!ui.backend->slideshowRunning());
        QVERIFY(!ui.backend->viewerOpen());
        QCOMPARE(ui.window->visibility(), visibilityBefore);
        QCOMPARE(ui.backend->focusedIndex(), 0);
        QTRY_COMPARE(ui.window->activeFocusItem(), focusBefore.data());
        ui.verifyTileRenderedColor("icloud|s0", isRedPixel, "red s0 tile");
        // The grid's keys work again.
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->focusedIndex(), 1);

        // Years and Months show summaries, not the photos a slideshow would play: it stays off.
        for (const auto &[key, granularity] : {std::pair{Qt::Key_1, "years"}, std::pair{Qt::Key_2, "months"}}) {
            pressKey(ui.window, key);
            QTRY_COMPARE(ui.backend->gridGranularity(), QString(granularity));
            pressKey(ui.window, Qt::Key_S, Qt::ShiftModifier);
            QTest::qWait(50);
            QVERIFY(!ui.backend->slideshowRunning());
        }
        pressKey(ui.window, Qt::Key_3);
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));
        pressKey(ui.window, Qt::Key_S, Qt::ShiftModifier);
        QTRY_VERIFY(ui.backend->slideshowRunning());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->slideshowRunning());
    }

    // F1.18: a slideshow where nothing can be shown ends at once and says why, rather than
    // trying the same photos forever. Preferences offers its interval.
    void slideshowOfNothingShowableEndsAndSaysWhy() {
        UiHarness ui;
        QVERIFY(ui.init("slideshow-empty", "en", false, [](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0})
                || !writeSlideshowConfig(rootDir))
                return false;
            const QString broken = QDir(rootDir).filePath("broken.png");
            // Two photos whose display image is corrupt, one not downloaded while offline.
            return writeFile(broken, "not an image")
                && fixtures::seedAssets(db, "icloud", {slideshowAsset(0), slideshowAsset(1), slideshowAsset(2)},
                                        {{"s0", broken}, {"s1", broken}});
        }));
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        const QWindow::Visibility visibilityBefore = ui.window->visibility();
        pressKey(ui.window, Qt::Key_S, Qt::ShiftModifier);
        QTRY_VERIFY(!ui.backend->slideshowRunning());
        QTRY_VERIFY(!slideshowPopup(ui.root));
        QVERIFY(!ui.backend->viewerOpen());
        QCOMPARE(ui.backend->noticeMessage(), QString("None of these photos can be shown right now."));
        QCOMPARE(ui.window->visibility(), visibilityBefore);

        const QVariantList settings = ui.backend->settings();
        const auto interval = std::find_if(settings.cbegin(), settings.cend(), [](const QVariant &v) {
            return v.toMap().value("id").toString() == "slideshow.interval_s";
        });
        QVERIFY(interval != settings.cend());
        QCOMPARE(interval->toMap().value("value").toDouble(), 600.0);
        QCOMPARE(ui.backend->slideshowIntervalMs(), 600000);
    }

    // F1.18 (#325 review): when every other photo fails, the one on screen stays, and the
    // slideshow looks again each interval, so a photo that becomes readable is shown.
    void slideshowFindsAPhotoThatComesBack() {
        UiHarness ui;
        QString broken;
        QVERIFY(ui.init("slideshow-retry", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0})
                || !writeSlideshowConfig(rootDir))
                return false;
            const QString red = QDir(rootDir).filePath("red.png");
            const QString source = QDir(rootDir).filePath("s1.png");
            broken = QDir(rootDir).filePath("cache/" + chitra::CacheManager::shardedRelPath(
                                                 chitra::CacheTier::Display, "icloud|s1", "png"));
            return writeFile(red, solidPngBytes(kSlideRed)) && writeFile(source, "not an image")
                && fixtures::seedAssets(db, "icloud", {slideshowAsset(0), slideshowAsset(1)},
                                        {{"s0", red}, {"s1", source}});
        }));
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        ui.backend->setFocusedIndex(0);
        auto centre = [&] {
            const QImage frame = ui.window->grabWindow();
            return frame.pixelColor(frame.width() / 2, frame.height() / 2);
        };
        pressKey(ui.window, Qt::Key_S, Qt::ShiftModifier);
        QTRY_VERIFY(slideshowPopup(ui.root));
        QObject *show = slideshowPopup(ui.root);
        QTRY_VERIFY2(show->property("shownKey").toString() == "icloud|s0" && sameColor(centre(), kSlideRed),
                     qPrintable(centre().name()));
        // s1 failed: s0 stays, and nothing is loading.
        QTRY_VERIFY(!show->property("fading").toBool() && show->property("candidateIndex").toInt() == -1);
        QVERIFY(ui.backend->slideshowRunning());
        auto *timer = show->property("timer").value<QObject *>();
        QVERIFY(timer->property("running").toBool());

        QVERIFY(QFile::exists(broken));
        QVERIFY(writeFile(broken, solidPngBytes(kSlideGreen))); // its display image is repaired
        QVERIFY(QMetaObject::invokeMethod(timer, "triggered"));
        QTRY_VERIFY2(show->property("shownKey").toString() == "icloud|s1" && !show->property("fading").toBool()
                         && sameColor(centre(), kSlideGreen),
                     qPrintable(centre().name()));
        QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), QString("icloud|s1"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!slideshowPopup(ui.root));
    }

    // F1.18: the slideshow never shows a half-loaded photo. While the next one downloads, the
    // interval passing leaves the one on screen (no thumbnail, no blank); it moves on once the
    // download lands.
    void slideshowHoldsThePhotoUntilTheNextIsReady() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });
        const QString gate = ui.dir.filePath("release-s1.flag");
        const QString asked = ui.dir.filePath("asked-s1.flag");
        const QString greenPath = ui.dir.filePath("green.png");
        QVERIFY(writeFile(greenPath, solidPngBytes(kSlideGreen)));
        const auto js = [](const QString &s) {
            return QString::fromUtf8(QJsonDocument(QJsonArray{s}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
        };
        // Answers display requests for s1 only once the test creates the gate file.
        const QString mock = ui.dir.filePath("mock-held-display.py");
        QVERIFY(writeFile(mock, QStringLiteral(
            "#!/usr/bin/env python3\n"
            "import json, pathlib, shutil, sys, threading, time\n"
            "cache_dir = pathlib.Path(sys.argv[sys.argv.index('--cache-dir') + 1])\n"
            "gate, asked, green = pathlib.Path(%1), pathlib.Path(%2), pathlib.Path(%3)\n"
            "lock = threading.Lock()\n"
            "def emit(o):\n"
            "    with lock:\n"
            "        sys.stdout.write(json.dumps(o) + '\\n')\n"
            "        sys.stdout.flush()\n"
            "def deliver():\n"
            "    asked.touch()\n"
            "    for _ in range(1500):\n"
            "        if gate.exists():\n"
            "            break\n"
            "        time.sleep(0.02)\n"
            "    rel = 'display/00/00/s1.png'\n"
            "    (cache_dir / rel).parent.mkdir(parents=True, exist_ok=True)\n"
            "    shutil.copyfile(green, cache_dir / rel)\n"
            "    emit({'event': 'asset_ready', 'source_id': 'icloud', 'asset_id': 's1', 'tier': 'display',\n"
            "          'cache_key': 'icloud|s1', 'rel_path': rel})\n"
            "for raw in sys.stdin:\n"
            "    msg = json.loads(raw.strip() or '{}')\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'protocol': 6})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated'})\n"
            "    elif cmd == 'sync_start':\n"
            "        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 3, 'total': 3})\n"
            "    elif cmd == 'fetch_assets' and msg.get('tier') == 'display' and 's1' in msg.get('asset_ids', []):\n"
            "        threading.Thread(target=deliver, daemon=True).start()\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n").arg(js(gate), js(asked), js(greenPath)).toUtf8()));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        QVERIFY(ui.init("slideshow-hold", "en", false, [](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0})
                || !writeSlideshowConfig(rootDir))
                return false;
            const QString red = QDir(rootDir).filePath("red.png");
            const QString blue = QDir(rootDir).filePath("blue.png");
            // s1 isn't downloaded yet; its thumbnail is amber, so a frame showing it is caught.
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            return writeFile(red, solidPngBytes(kSlideRed)) && writeFile(blue, solidPngBytes(kSlideBlue))
                && fixtures::seedAssets(db, "icloud", {slideshowAsset(0), slideshowAsset(1), slideshowAsset(2)},
                                        {{"s0", red}, {"s2", blue}})
                && !cache.storeBytes("icloud|s1", chitra::CacheTier::Thumb, "png", solidPngBytes(kSlideAmber)).isEmpty();
        }, mock, true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        ui.backend->setFocusedIndex(0);

        auto centre = [&] {
            const QImage frame = ui.window->grabWindow();
            return frame.pixelColor(frame.width() / 2, frame.height() / 2);
        };
        auto shown = [&] { return slideshowPopup(ui.root)->property("shownKey").toString(); };
        pressKey(ui.window, Qt::Key_S, Qt::ShiftModifier);
        QTRY_VERIFY(slideshowPopup(ui.root));
        QTRY_VERIFY2(shown() == "icloud|s0" && sameColor(centre(), kSlideRed), qPrintable(centre().name()));
        QTRY_VERIFY(QFile::exists(asked)); // s1 is on its way

        QVERIFY(QMetaObject::invokeMethod(slideshowPopup(ui.root)->property("timer").value<QObject *>(), "triggered"));
        for (int frame = 0; frame < 10; ++frame) {
            QTest::qWait(20);
            QVERIFY2(sameColor(centre(), kSlideRed), qPrintable(centre().name()));
            QCOMPARE(shown(), QString("icloud|s0"));
            QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), QString("icloud|s0"));
        }

        // Paused while s1 loads: it doesn't appear when it lands, only after the interval
        // that runs again on resuming.
        QObject *show = slideshowPopup(ui.root);
        pressKey(ui.window, Qt::Key_Space);
        QVERIFY(show->property("paused").toBool());
        QVERIFY(writeFile(gate, "go"));
        const auto s1Ready = [&] {
            for (const char *name : {"slideshowLayerA", "slideshowLayerB"}) {
                QQuickItem *layer = named(ui.root, name);
                if (layer && layer->property("assetKey").toString() == "icloud|s1"
                    && layer->property("status").toInt() == 1 /* Image.Ready */)
                    return true;
            }
            return false;
        };
        QTRY_VERIFY(s1Ready());
        for (int frame = 0; frame < 5; ++frame) {
            QTest::qWait(20);
            QVERIFY2(sameColor(centre(), kSlideRed), qPrintable(centre().name()));
            QCOMPARE(shown(), QString("icloud|s0"));
        }
        pressKey(ui.window, Qt::Key_Space);
        QVERIFY(!show->property("paused").toBool());
        QCOMPARE(shown(), QString("icloud|s0"));
        QVERIFY(QMetaObject::invokeMethod(show->property("timer").value<QObject *>(), "triggered"));
        QTRY_VERIFY2(shown() == "icloud|s1" && !slideshowPopup(ui.root)->property("fading").toBool()
                         && sameColor(centre(), kSlideGreen),
                     qPrintable(centre().name()));
        QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), QString("icloud|s1"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!slideshowPopup(ui.root));
        QCOMPARE(ui.backend->focusedIndex(), 1);
    }

    void viewerCornerStatusQuietFastAndSlowPhotos() {
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });

        const QString gateWithPreview = ui.dir.filePath("release_preview_photo.flag");
        const QString gateNoPreview = ui.dir.filePath("release_nopreview_photo.flag");
        const QString mock = ui.dir.filePath("mock-slow-photo-sync.py");

        // Build PNG bytes for the mock sidecar to write on release:
        // slow-with-preview has catalog dims 200x150 (landscape) but actual display is 150x200 (portrait red).
        const QString redPortraitPath = ui.dir.filePath("red_portrait.png");
        const QString amberPath = ui.dir.filePath("amber_photo.png");
        QVERIFY(saveSolidPng(redPortraitPath, QColor("#d02040"), 150, 200));
        QVERIFY(saveSolidPng(amberPath, QColor("#c88a20"), 160, 120));

        const auto js = [](const QString &s) {
            return QString::fromUtf8(QJsonDocument(QJsonArray{s}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
        };
        const QByteArray script = QStringLiteral(
            "#!/usr/bin/env python3\n"
            "import json, os, pathlib, shutil, sys, threading, time\n"
            "cache_dir = pathlib.Path(sys.argv[sys.argv.index('--cache-dir') + 1])\n"
            "gates = {'slow-prev': pathlib.Path(%1), 'slow-none': pathlib.Path(%2)}\n"
            "files = {'slow-prev': pathlib.Path(%3), 'slow-none': pathlib.Path(%4)}\n"
            "lock = threading.Lock()\n"
            "def emit(o):\n"
            "    with lock:\n"
            "        sys.stdout.write(json.dumps(o) + '\\n')\n"
            "        sys.stdout.flush()\n"
            "def deliver(aid, tier):\n"
            "    if tier != 'display' or aid not in gates:\n"
            "        return\n"
            "    gate = gates[aid]\n"
            "    for _ in range(400):\n"
            "        if gate.exists():\n"
            "            break\n"
            "        time.sleep(0.02)\n"
            "    if not gate.exists():\n"
            "        return\n"
            "    rel = f'display/00/00/{aid}.png'\n"
            "    dst = cache_dir / rel\n"
            "    dst.parent.mkdir(parents=True, exist_ok=True)\n"
            // Atomically, as the sidecar does: the viewer's read-ahead and its own request each
            // deliver the photo, and the second copy mustn't truncate a file being decoded.
            "    tmp = dst.with_name(f'{dst.name}.{threading.get_ident()}.tmp')\n"
            "    shutil.copyfile(files[aid], tmp)\n"
            "    os.replace(tmp, dst)\n"
            "    emit({'event': 'asset_ready', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'display',\n"
            "          'cache_key': f'icloud|{aid}', 'rel_path': rel})\n"
            "for raw in sys.stdin:\n"
            "    raw = raw.strip()\n"
            "    if not raw: continue\n"
            "    msg = json.loads(raw)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'protocol': 6})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated'})\n"
            "    elif cmd == 'sync_start':\n"
            "        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 3, 'total': 3})\n"
            "    elif cmd == 'fetch_assets':\n"
            "        tier = msg.get('tier', 'thumb')\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            threading.Thread(target=deliver, args=(aid, tier), daemon=True).start()\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n").arg(js(gateWithPreview), js(gateNoPreview), js(redPortraitPath), js(amberPath)).toUtf8();
        QVERIFY(writeFile(mock, script));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        QVERIFY(ui.init("corner-photos", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            auto solidBytes = [](const QColor &c, int w, int h) {
                QImage img(w, h, QImage::Format_RGB32);
                img.fill(c);
                QByteArray out;
                QBuffer buf(&out);
                buf.open(QIODevice::WriteOnly);
                img.save(&buf, "PNG");
                return out;
            };
            QVector<chitra::LightAsset> assets;
            auto make = [](const QString &id, const QString &name, qint64 ts, int w, int h) {
                chitra::LightAsset a;
                a.sourceId = "icloud"; a.assetId = id; a.filename = name;
                a.captureEpochMs = ts; a.localDay = 20261210; a.width = w; a.height = h;
                a.thumbChecksum = "th_" + id;
                return a;
            };
            assets << make("fast-cached", "FAST.PNG", 1796800003000LL, 200, 150);
            assets << make("slow-prev", "SLOW_PREV.PNG", 1796800002000LL, 200, 150);
            assets << make("slow-none", "SLOW_NONE.PNG", 1796800001000LL, 160, 120);
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            const QByteArray green = solidBytes(QColor("#208050"), 200, 150);
            const QByteArray blue = solidBytes(QColor("#2060c8"), 150, 200);
            return !cache.storeBytes("th_fast-cached", chitra::CacheTier::Thumb, "png", green).isEmpty()
                && !cache.storeBytes("icloud|fast-cached", chitra::CacheTier::Display, "png", green).isEmpty()
                && !cache.storeBytes("th_slow-prev", chitra::CacheTier::Thumb, "png", blue).isEmpty();
        }, mock, true));

        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(ui.visibleTile("icloud|fast-cached"));

        auto *canvas = named(ui.root, "viewerCanvas");
        auto *zoom = named(ui.root, "viewerZoom");
        auto *viewerImg = named(ui.root, "viewerImage");
        auto *viewerThumb = named(ui.root, "viewerThumb");
        auto *pill = named(ui.root, "viewerMediaStatusPill");
        auto *label = named(ui.root, "viewerMediaStatusLabel");
        auto *spinner = named(ui.root, "viewerMediaSpinner");
        auto *retryBtn = named(ui.root, "viewerMediaRetryButton");
        auto *graceTimer = pill ? pill->findChild<QObject *>("viewerStatusGraceTimer") : nullptr;
        QVERIFY(canvas && zoom && viewerImg && viewerThumb && pill && label && spinner && retryBtn && graceTimer);

        // No legacy centered original status pill exists anywhere in the viewer.
        QVERIFY(!named(ui.root, "viewerOriginalStatus"));

        auto pixelAtScene = [&](const QPointF &pt) {
            const QImage frame = grabScene(ui.window);
            return frame.pixelColor((pt * frame.devicePixelRatio()).toPoint());
        };
        auto assertNoCenteredSpinner = [&] {
            const QRectF cRect = canvas->mapRectToScene(canvas->boundingRect());
            QQuickItem *centered = findItem(canvas, [&](QQuickItem *it) {
                if (!it->isVisible() || !QString::fromLatin1(it->metaObject()->className()).contains("BusyIndicator"))
                    return false;
                const QRectF r = it->mapRectToScene(it->boundingRect());
                return r.contains(cRect.center()) || std::abs(r.center().x() - cRect.center().x()) < 40;
            });
            QVERIFY2(!centered, "Found a centered BusyIndicator inside viewerCanvas");
        };

        // 1. Fast cached open stays quiet: green photo loads without showing any corner status.
        int shownCount = 0;
        QObject::connect(pill, &QQuickItem::visibleChanged, pill, [&] {
            if (pill->isVisible())
                ++shownCount;
        });
        doubleClick(ui.window, ui.visibleTile("icloud|fast-cached"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("fast-cached"));
        QTRY_COMPARE(viewerImg->property("status").toInt(), 1);
        settle(ui.window);
        QCOMPARE(shownCount, 0);
        QVERIFY(!pill->isVisible());
        assertNoCenteredSpinner();
        const QPointF zoomCenter = zoom->mapToScene(QPointF(zoom->width() / 2, zoom->height() / 2));
        QTRY_VERIFY(isGreenPixel(pixelAtScene(zoomCenter)));

        // 2. Step to slow-prev (cached blue thumb, held red portrait display):
        //    blue preview renders fitted & centered, green pixels from fast-cached never leak,
        //    and after grace period a single compact bottom-trailing corner status appears.
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("slow-prev"));
        QTRY_VERIFY(viewerThumb->isVisible());
        QTRY_VERIFY(isBluePixel(pixelAtScene(zoomCenter)));
        QVERIFY(!isGreenPixel(pixelAtScene(zoomCenter)));

        // Record fitted geometry before corner status appears.
        settle(ui.window);
        const qreal beforeScale = zoom->property("zoomScale").toReal();
        const qreal beforeOriginX = zoom->property("originX").toReal();
        const qreal beforeOriginY = zoom->property("originY").toReal();

        QTRY_VERIFY_WITH_TIMEOUT(pill->isVisible(), 2000);
        settle(ui.window);
        assertNoCenteredSpinner();
        QVERIFY(spinner->isVisible() && spinner->property("running").toBool());
        QVERIFY(!retryBtn->isVisible());
        QCOMPARE(label->property("text").toString(), QString("Loading photo…"));

        // Verify bottom-trailing corner geometry (right/bottom in LTR) and clear center.
        const QRectF canvasRect = canvas->mapRectToScene(canvas->boundingRect());
        const QRectF pillRect = pill->mapRectToScene(pill->boundingRect());
        QVERIFY2(pillRect.left() > canvasRect.center().x(),
                 qPrintable(QString("pill not in trailing half: pill.left=%1 center.x=%2")
                                .arg(pillRect.left()).arg(canvasRect.center().x())));
        QVERIFY2(pillRect.top() > canvasRect.center().y(),
                 qPrintable(QString("pill not in bottom half: pill.top=%1 center.y=%2")
                                .arg(pillRect.top()).arg(canvasRect.center().y())));
        QVERIFY(canvasRect.contains(pillRect));
        QVERIFY(!pillRect.contains(canvasRect.center()));

        // Preview remains fitted, centered, and blue while corner status is visible.
        QCOMPARE(zoom->property("zoomScale").toReal(), beforeScale);
        QCOMPARE(zoom->property("originX").toReal(), beforeOriginX);
        QCOMPARE(zoom->property("originY").toReal(), beforeOriginY);
        QVERIFY(isBluePixel(pixelAtScene(zoomCenter)));
        QVERIFY(ui.snapshot("slow-photo-corner"));

        // Release display image: corner status clears, red portrait pixels replace blue preview,
        // and viewerZoom refits to the decoded 150x200 portrait dimensions.
        QVERIFY(writeFile(gateWithPreview, "go"));
        QTRY_COMPARE_WITH_TIMEOUT(viewerImg->property("status").toInt(), 1, 5000);
        QTRY_VERIFY(!pill->isVisible());
        QVERIFY(!spinner->property("running").toBool());
        QTRY_COMPARE(ui.backend->viewerContentWidth(), 150);
        QTRY_COMPARE(ui.backend->viewerContentHeight(), 200);
        QTRY_VERIFY(isRedPixel(pixelAtScene(zoomCenter)));

        // 3. Step to slow-none (no cached thumb, held amber display):
        //    previous red pixels must NOT leak; corner status appears and clears on delivery.
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("slow-none"));
        settle(ui.window);
        QVERIFY(!isRedPixel(pixelAtScene(zoomCenter)));
        QTRY_VERIFY_WITH_TIMEOUT(pill->isVisible(), 2000);
        QCOMPARE(label->property("text").toString(), QString("Loading photo…"));
        QVERIFY(writeFile(gateNoPreview, "go"));
        QTRY_COMPARE_WITH_TIMEOUT(viewerImg->property("status").toInt(), 1, 5000);
        QTRY_VERIFY(!pill->isVisible());
        QTRY_VERIFY(([&] {
            const QColor c = pixelAtScene(zoomCenter);
            return c.red() > 150 && c.green() > 100 && c.blue() < 80;
        })());

        // Closing viewer leaves zero timers/status over the grid.
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QVERIFY(!pill->isVisible());
        QVERIFY(!graceTimer->property("running").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #177 / Q25: video download (unknown & known MB progress), Live Photo clip load, and zoomed
    // full-resolution original requests all share the single quiet corner status clear of controls.
    void viewerCornerStatusVideoLiveAndOriginal() {
        const QString ffmpegBin = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
        QVERIFY2(!ffmpegBin.isEmpty(), "ffmpeg is required");
        UiHarness ui;
        const auto failureShot = qScopeGuard([&] {
            if (QTest::currentTestFailed())
                ui.snapshot("failure");
        });

        const QString mp4Path = ui.dir.filePath("clip.mp4");
        {
            QProcess p;
            p.start(ffmpegBin, {
                "-y", "-loglevel", "error", "-f", "lavfi",
                "-i", "color=c=0x1e88e5:s=160x120:r=15:d=2.0",
                "-c:v", "mpeg4", "-pix_fmt", "yuv420p", "-movflags", "+faststart", mp4Path,
            });
            QVERIFY(p.waitForFinished(15000) && p.exitCode() == 0);
        }
        const QString origPngPath = ui.dir.filePath("orig_2400.png");
        QVERIFY(saveSolidPng(origPngPath, QColor("#208050"), 2400, 1800));

        const QString stepFile = ui.dir.filePath("progress_step.txt");
        const QString releaseVideo = ui.dir.filePath("release_video.flag");
        const QString releaseLive = ui.dir.filePath("release_live.flag");
        const QString releaseOrigOk = ui.dir.filePath("release_orig_ok.flag");
        const QString releaseOrigFail = ui.dir.filePath("release_orig_fail.flag");
        const QString mock = ui.dir.filePath("mock-media-corner.py");

        const auto js = [](const QString &s) {
            return QString::fromUtf8(QJsonDocument(QJsonArray{s}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
        };
        const QByteArray script = QStringLiteral(
            "#!/usr/bin/env python3\n"
            "import json, pathlib, shutil, sys, threading, time\n"
            "cache_dir = pathlib.Path(sys.argv[sys.argv.index('--cache-dir') + 1])\n"
            "step_file = pathlib.Path(%1)\n"
            "rel_vid = pathlib.Path(%2)\n"
            "rel_live = pathlib.Path(%3)\n"
            "rel_ok = pathlib.Path(%4)\n"
            "rel_fail = pathlib.Path(%5)\n"
            "mp4 = pathlib.Path(%6)\n"
            "orig_png = pathlib.Path(%7)\n"
            "lock = threading.Lock()\n"
            "def emit(o):\n"
            "    with lock:\n"
            "        sys.stdout.write(json.dumps(o) + '\\n')\n"
            "        sys.stdout.flush()\n"
            "def handle_fetch(aid, tier):\n"
            "    if tier == 'video' and aid == 'vid-slow':\n"
            "        last_step = ''\n"
            "        for _ in range(500):\n"
            "            if step_file.exists():\n"
            "                st = step_file.read_text().strip()\n"
            "                if st != last_step:\n"
            "                    last_step = st\n"
            "                    if st == 'unknown':\n"
            "                        emit({'event': 'asset_progress', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'video',\n"
            "                              'received': int(2.4 * 1024 * 1024), 'total': 0})\n"
            "                    elif st == 'known':\n"
            "                        emit({'event': 'asset_progress', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'video',\n"
            "                              'received': int(4.5 * 1024 * 1024), 'total': int(12.0 * 1024 * 1024)})\n"
            "            if rel_vid.exists():\n"
            "                rel = 'videos/00/00/vid-slow.mp4'\n"
            "                dst = cache_dir / rel\n"
            "                dst.parent.mkdir(parents=True, exist_ok=True)\n"
            "                shutil.copyfile(mp4, dst)\n"
            "                emit({'event': 'asset_ready', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'video',\n"
            "                      'cache_key': 'icloud|vid-slow', 'rel_path': rel})\n"
            "                return\n"
            "            time.sleep(0.02)\n"
            "    elif tier == 'video' and aid == 'live-slow':\n"
            "        for _ in range(400):\n"
            "            if rel_live.exists():\n"
            "                rel = 'videos/00/00/live-slow.mp4'\n"
            "                dst = cache_dir / rel\n"
            "                dst.parent.mkdir(parents=True, exist_ok=True)\n"
            "                shutil.copyfile(mp4, dst)\n"
            "                emit({'event': 'asset_ready', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'video',\n"
            "                      'cache_key': 'icloud|live-slow', 'rel_path': rel})\n"
            "                return\n"
            "            time.sleep(0.02)\n"
            "    elif tier == 'original' and aid == 'zoom-ok':\n"
            "        for _ in range(400):\n"
            "            if rel_ok.exists():\n"
            "                rel = 'originals/00/00/zoom-ok.png'\n"
            "                dst = cache_dir / rel\n"
            "                dst.parent.mkdir(parents=True, exist_ok=True)\n"
            "                shutil.copyfile(orig_png, dst)\n"
            "                emit({'event': 'asset_ready', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'original',\n"
            "                      'cache_key': 'orig_zoom-ok', 'rel_path': rel})\n"
            "                return\n"
            "            time.sleep(0.02)\n"
            "    elif tier == 'original' and aid == 'zoom-fail':\n"
            "        for _ in range(400):\n"
            "            if rel_fail.exists():\n"
            "                emit({'event': 'asset_failed', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'original',\n"
            "                      'reason': 'Original unavailable'})\n"
            "                return\n"
            "            time.sleep(0.02)\n"
            "for raw in sys.stdin:\n"
            "    raw = raw.strip()\n"
            "    if not raw: continue\n"
            "    msg = json.loads(raw)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello':\n"
            "        emit({'event': 'hello', 'protocol': 6})\n"
            "    elif cmd == 'auth_resume':\n"
            "        emit({'event': 'auth_state', 'state': 'authenticated'})\n"
            "    elif cmd == 'sync_start':\n"
            "        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 4, 'total': 4})\n"
            "    elif cmd == 'fetch_assets':\n"
            "        tier = msg.get('tier', 'thumb')\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            threading.Thread(target=handle_fetch, args=(aid, tier), daemon=True).start()\n"
            "    elif cmd == 'shutdown':\n"
            "        emit({'event': 'shutdown', 'ok': True})\n"
            "        break\n").arg(js(stepFile), js(releaseVideo), js(releaseLive), js(releaseOrigOk),
                             js(releaseOrigFail), js(mp4Path), js(origPngPath)).toUtf8();
        QVERIFY(writeFile(mock, script));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        QVERIFY(ui.init("corner-media", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            auto solidBytes = [](const QColor &c, int w, int h) {
                QImage img(w, h, QImage::Format_RGB32);
                img.fill(c);
                QByteArray out;
                QBuffer buf(&out);
                buf.open(QIODevice::WriteOnly);
                img.save(&buf, "PNG");
                return out;
            };
            const QByteArray blue = solidBytes(QColor("#2060c8"), 640, 480);
            const QByteArray green = solidBytes(QColor("#208050"), 640, 480);
            QVector<chitra::LightAsset> assets;
            auto add = [&](const QString &id, const QString &name, qint64 ts, int w, int h, quint8 flags,
                           const QByteArray &bytes) {
                chitra::LightAsset a;
                a.sourceId = "icloud"; a.assetId = id; a.filename = name;
                a.captureEpochMs = ts; a.localDay = 20261210; a.width = w; a.height = h;
                a.flags = flags; a.thumbChecksum = "th_" + id; a.originalChecksum = "orig_" + id;
                assets.push_back(a);
                return !cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", bytes).isEmpty()
                    && !cache.storeBytes(a.compositeKey(), chitra::CacheTier::Display, "png", bytes).isEmpty();
            };
            if (!add("vid-slow", "CLIP.MOV", 1796800004000LL, 640, 480, chitra::FlagVideo, blue)) return false;
            if (!add("live-slow", "LIVE.HEIC", 1796800003000LL, 640, 480, chitra::FlagLivePhoto, green)) return false;
            if (!add("zoom-ok", "ZOOM_OK.HEIC", 1796800002000LL, 2400, 1800, chitra::FlagNone, green)) return false;
            if (!add("zoom-fail", "ZOOM_FAIL.HEIC", 1796800001000LL, 2400, 1800, chitra::FlagNone, blue)) return false;
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            sqlite3 *raw = nullptr;
            if (sqlite3_open(QDir(dataDir).filePath("catalog.db").toUtf8().constData(), &raw) != SQLITE_OK)
                return false;
            const int rc = sqlite3_exec(raw, "UPDATE assets SET is_live_photo = 1 WHERE asset_id = 'live-slow';",
                                        nullptr, nullptr, nullptr);
            sqlite3_close(raw);
            return rc == SQLITE_OK;
        }, mock, true));

        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(ui.visibleTile("icloud|vid-slow"));

        auto *canvas = named(ui.root, "viewerCanvas");
        auto *zoom = named(ui.root, "viewerZoom");
        auto *pill = named(ui.root, "viewerMediaStatusPill");
        auto *label = named(ui.root, "viewerMediaStatusLabel");
        auto *spinner = named(ui.root, "viewerMediaSpinner");
        auto *liveBtn = named(ui.root, "viewerLiveButton");
        auto *zoomLabel = named(ui.root, "viewerZoomLabel");
        QVERIFY(canvas && zoom && pill && label && spinner && liveBtn && zoomLabel);

        auto pixelAtScene = [&](const QPointF &pt) {
            const QImage frame = grabScene(ui.window);
            return frame.pixelColor((pt * frame.devicePixelRatio()).toPoint());
        };

        // 1. Video download: retained blue still, bottom-trailing corner ABOVE controls band.
        doubleClick(ui.window, ui.visibleTile("icloud|vid-slow"));
        QTRY_VERIFY(ui.backend->viewerOpen());
        QTRY_VERIFY_WITH_TIMEOUT(pill->isVisible(), 2000);
        settle(ui.window);
        QCOMPARE(label->property("text").toString(), QString("Downloading video…"));
        const QPointF zoomCenter = zoom->mapToScene(QPointF(zoom->width() / 2, zoom->height() / 2));
        QTRY_VERIFY(isBluePixel(pixelAtScene(zoomCenter)));

        auto verifyAboveControlsBand = [&] {
            settle(ui.window);
            const QRectF cRect = canvas->mapRectToScene(canvas->boundingRect());
            const QRectF pRect = pill->mapRectToScene(pill->boundingRect());
            // Video controls bar occupies the bottom 78 px of viewerCanvas (16 loader margin + 16 bar margin + 46 height).
            QVERIFY2(pRect.bottom() <= cRect.bottom() - 80,
                     qPrintable(QString("video status too low: pill.bottom=%1 canvas.bottom=%2")
                                    .arg(pRect.bottom()).arg(cRect.bottom())));
            QVERIFY(pRect.left() > cRect.center().x() || cRect.width() < 560);
            QVERIFY(cRect.contains(pRect));
        };
        verifyAboveControlsBand();

        // Unknown-total progress: shows actual MB received, never invents a percentage.
        QVERIFY(writeFile(stepFile, "unknown"));
        QTRY_VERIFY(label->property("text").toString().contains("2.4 MB"));
        QVERIFY(!label->property("text").toString().contains('%'));
        // Accessible name stays static across progress ticks (no per-tick spam).
        QCOMPARE(pill->property("accessibleStateText").toString(), QString("Downloading video…"));

        // Known-total progress: shows received / total MB.
        QVERIFY(writeFile(stepFile, "known"));
        QTRY_VERIFY(label->property("text").toString().contains("4.5")
                    && label->property("text").toString().contains("12.0"));
        QCOMPARE(pill->property("accessibleStateText").toString(), QString("Downloading video…"));
        QVERIFY(ui.snapshot("slow-video-corner"));

        // Narrow window: still stays above controls band and inside canvas.
        ui.window->resize(520, 520);
        waitForPlaced(ui.window, pill);
        verifyAboveControlsBand();
        ui.window->resize(1024, 700);
        waitForPlaced(ui.window, canvas);

        // Release video: status clears and playback controls appear.
        QVERIFY(writeFile(releaseVideo, "go"));
        QTRY_VERIFY_WITH_TIMEOUT(!pill->isVisible(), 5000);
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "videoControlsBar") != nullptr, 5000);

        // 2. Live Photo: quiet until clicked; clicking LIVE shows one corner status (button stays "LIVE").
        click(ui.window, named(ui.root, "viewerNextButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("live-slow"));
        QVERIFY(liveBtn->isVisible());
        QVERIFY(!pill->isVisible());
        click(ui.window, liveBtn);
        QTRY_VERIFY(ui.backend->viewerMediaLoading());
        QTRY_VERIFY_WITH_TIMEOUT(pill->isVisible(), 2000);
        QCOMPARE(label->property("text").toString(), QString("Loading Live Photo…"));
        QVERIFY(writeFile(releaseLive, "go"));
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->viewerLivePlaying(), 5000);
        QTRY_VERIFY(!pill->isVisible());

        // 3. Zoomed full-resolution original: unobtrusive corner status, never overlaps zoom %.
        click(ui.window, named(ui.root, "viewerNextButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("zoom-ok"));
        QTRY_COMPARE(ui.backend->viewerDisplayWidth(), 640);
        // Zoom in past display derivative (1:1 exceeds 640px display width on 2400px photo).
        pressKey(ui.window, Qt::Key_1);
        QTRY_VERIFY(!zoom->property("zoomAnimating").toBool());
        QTRY_VERIFY(zoom->property("needsFullRes").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(pill->isVisible(), 2000);
        QCOMPARE(label->property("text").toString(), QString("Loading full resolution…"));
        QVERIFY(zoomLabel->isVisible());

        // Verify zero overlap with viewerZoomLabel even at narrow width.
        ui.window->resize(440, 520);
        waitForPlaced(ui.window, pill);
        {
            const QRectF pRect = pill->mapRectToScene(pill->boundingRect());
            const QRectF zRect = zoomLabel->mapRectToScene(zoomLabel->boundingRect());
            const QRectF cRect = canvas->mapRectToScene(canvas->boundingRect());
            QVERIFY2(!pRect.intersects(zRect), "corner status overlapped viewerZoomLabel on narrow window");
            QVERIFY(cRect.contains(pRect));
        }
        const qreal zoomBefore = zoom->property("zoomScale").toReal();
        QVERIFY(writeFile(releaseOrigOk, "go"));
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->viewerOriginalReady(), 5000);
        QTRY_VERIFY(!pill->isVisible());
        QCOMPARE(zoom->property("zoomScale").toReal(), zoomBefore);

        // 4. Failed original clears cleanly without blocking zoom.
        ui.window->resize(1024, 700);
        waitForPlaced(ui.window, canvas);
        click(ui.window, named(ui.root, "viewerNextButton"));
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("zoom-fail"));
        QTRY_COMPARE(ui.backend->viewerDisplayWidth(), 640);
        pressKey(ui.window, Qt::Key_1);
        QTRY_VERIFY(zoom->property("userZoomed").toBool());
        QTRY_VERIFY(!zoom->property("zoomAnimating").toBool());
        QTRY_VERIFY(zoom->property("needsFullRes").toBool());
        QTRY_VERIFY(ui.backend->viewerOriginalLoading());
        QTRY_VERIFY_WITH_TIMEOUT(pill->isVisible(), 2000);
        QVERIFY(writeFile(releaseOrigFail, "go"));
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->viewerOriginalFailed(), 5000);
        QTRY_VERIFY(!pill->isVisible());
        QVERIFY(zoom->property("userZoomed").toBool());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #177: errors (corrupt cached photo, hostile remote video error, uncached while signed out)
    // become static readable corner errors with stopped spinner, plain text, keyboard/click Retry, and
    // successful recovery, while cached offline media still opens without error.
    void viewerCornerStatusErrorsAndRecovery() {
        // Part A: a downloaded photo whose cached display image is corrupt + keyboard Retry + focus recovery.
        {
            UiHarness ui;
            QString corruptDisplay;
            QVERIFY(ui.init("corner-cache-errors", "en", false, [&](const QString &dataDir, const QString &rootDir) {
                chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
                if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                    return false;
                const QString corruptPath = QDir(rootDir).filePath("corrupt.png");
                if (!writeFile(corruptPath, "not a valid png file"))
                    return false;
                QImage blue(120, 90, QImage::Format_RGB32);
                blue.fill(QColor("#2060c8"));
                QByteArray blueBytes;
                QBuffer buf(&blueBytes);
                buf.open(QIODevice::WriteOnly);
                blue.save(&buf, "PNG");

                chitra::LightAsset a1;
                a1.sourceId = "icloud"; a1.assetId = "corrupt"; a1.filename = "corrupt.png";
                a1.captureEpochMs = 1796800002000LL; a1.localDay = 20261210;
                a1.width = 120; a1.height = 90; a1.thumbChecksum = "th_corrupt";
                if (!fixtures::seedAssets(db, "icloud", {a1}, {{a1.assetId, corruptPath}}))
                    return false;
                chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
                corruptDisplay = cache.lookupPath(a1.compositeKey(), chitra::CacheTier::Display, false);
                return !corruptDisplay.isEmpty()
                    && !cache.storeBytes("th_corrupt", chitra::CacheTier::Thumb, "png", blueBytes).isEmpty();
            }));

            auto *zoom = named(ui.root, "viewerZoom");
            auto *viewerImg = named(ui.root, "viewerImage");
            auto *pill = named(ui.root, "viewerMediaStatusPill");
            auto *label = named(ui.root, "viewerMediaStatusLabel");
            auto *spinner = named(ui.root, "viewerMediaSpinner");
            auto *retryBtn = named(ui.root, "viewerMediaRetryButton");
            QVERIFY(zoom && viewerImg && pill && label && spinner && retryBtn);

            auto pixelAtCenter = [&] {
                const QPointF center = zoom->mapToScene(QPointF(zoom->width() / 2, zoom->height() / 2));
                const QImage frame = grabScene(ui.window);
                return frame.pixelColor((center * frame.devicePixelRatio()).toPoint());
            };

            QTRY_VERIFY(ui.visibleTile("icloud|corrupt"));
            doubleClick(ui.window, ui.visibleTile("icloud|corrupt"));
            QTRY_VERIFY(ui.backend->viewerOpen());
            QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), QString("icloud|corrupt"));
            QTRY_COMPARE(viewerImg->property("status").toInt(), 3); // Image.Error
            QTRY_VERIFY(pill->isVisible());
            waitForPlaced(ui.window, pill);
            QVERIFY(!spinner->property("running").toBool());
            QTRY_VERIFY(retryBtn->isVisible() && inViewport(retryBtn, ui.root));
            QCOMPARE(label->property("text").toString(), QString("Could not load photo."));
            // Cached blue thumbnail stays visible underneath the error instead of a gray placeholder.
            QTRY_VERIFY(isBluePixel(pixelAtCenter()));

            // Repair the cached file on disk and recover via keyboard Tab + Return on Retry.
            QVERIFY(saveSolidPng(corruptDisplay, QColor("#208050"), 120, 90));
            for (int i = 0; i < 20 && !retryBtn->hasActiveFocus(); ++i)
                pressKey(ui.window, Qt::Key_Tab);
            QVERIFY2(retryBtn->hasActiveFocus(), "Tab did not reach viewerMediaRetryButton");
            pressKey(ui.window, Qt::Key_Return);
            QTRY_COMPARE_WITH_TIMEOUT(viewerImg->property("status").toInt(), 1, 5000);
            QTRY_VERIFY(!pill->isVisible());
            QVERIFY(!retryBtn->hasActiveFocus());
            QTRY_VERIFY(isGreenPixel(pixelAtCenter()));
        }

        // Part B: Remote hostile HTML error stays plain text + fits width + Retry recovers;
        //         uncached media fails while signed out (needs_login) while cached offline opens.
        {
            QTcpServer server;
            QVERIFY(server.listen(QHostAddress::LocalHost));
            int httpHits = 0;
            connect(&server, &QTcpServer::newConnection, &server, [&] {
                ++httpHits;
                while (QTcpSocket *s = server.nextPendingConnection())
                    s->abort();
            });

            UiHarness ui;
            const QString stateFile = ui.dir.filePath("auth_mode.txt");
            const QString attemptFile = ui.dir.filePath("video_attempt.txt");
            const QString mock = ui.dir.filePath("mock-errors-sync.py");
            const QString redPng = ui.dir.filePath("recovered.png");
            QVERIFY(saveSolidPng(redPng, QColor("#d02040"), 160, 120));
            const QString mp4Path = ui.dir.filePath("recovered.mp4");
            const QString ffmpegBin = QStandardPaths::findExecutable(QStringLiteral("ffmpeg"));
            QVERIFY(!ffmpegBin.isEmpty());
            {
                QProcess p;
                p.start(ffmpegBin, {"-y", "-loglevel", "error", "-f", "lavfi",
                                    "-i", "color=c=0x1e88e5:s=160x120:r=15:d=1.0",
                                    "-c:v", "mpeg4", "-pix_fmt", "yuv420p", mp4Path});
                QVERIFY(p.waitForFinished(15000) && p.exitCode() == 0);
            }
            QVERIFY(writeFile(stateFile, "needs_login"));

            const auto js = [](const QString &s) {
                return QString::fromUtf8(QJsonDocument(QJsonArray{s}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
            };
            const QString hostileErr = QStringLiteral(
                "<img src=\"http://127.0.0.1:%1/evil.png\"><b>Download failed with a very long diagnostic message "
                "that must stay bounded inside the corner status pill even on narrow windows.</b>")
                .arg(server.serverPort());
            const QByteArray script = QStringLiteral(
                "#!/usr/bin/env python3\n"
                "import json, pathlib, shutil, sys\n"
                "cache_dir = pathlib.Path(sys.argv[sys.argv.index('--cache-dir') + 1])\n"
                "state_file = pathlib.Path(%1)\n"
                "attempt_file = pathlib.Path(%2)\n"
                "red_png = pathlib.Path(%3)\n"
                "mp4 = pathlib.Path(%4)\n"
                "hostile = %5\n"
                "def emit(o): sys.stdout.write(json.dumps(o) + '\\n'); sys.stdout.flush()\n"
                "for raw in sys.stdin:\n"
                "    raw = raw.strip()\n"
                "    if not raw: continue\n"
                "    msg = json.loads(raw)\n"
                "    cmd = msg.get('cmd')\n"
                "    if cmd == 'hello':\n"
                "        emit({'event': 'hello', 'protocol': 6})\n"
                "    elif cmd == 'auth_resume':\n"
                "        emit({'event': 'auth_state', 'state': state_file.read_text().strip()})\n"
                "    elif cmd == 'sync_start':\n"
                "        emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 3, 'total': 3})\n"
                "    elif cmd == 'fetch_assets':\n"
                "        tier = msg.get('tier', 'thumb')\n"
                "        for aid in msg.get('asset_ids', []):\n"
                "            if tier == 'video' and aid == 'vid-err':\n"
                "                n = int(attempt_file.read_text().strip()) if attempt_file.exists() else 0\n"
                "                attempt_file.write_text(str(n + 1))\n"
                "                if n == 0:\n"
                "                    emit({'event': 'asset_failed', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'video', 'reason': hostile})\n"
                "                else:\n"
                "                    rel = 'videos/00/00/vid-err.mp4'\n"
                "                    dst = cache_dir / rel\n"
                "                    dst.parent.mkdir(parents=True, exist_ok=True)\n"
                "                    shutil.copyfile(mp4, dst)\n"
                "                    emit({'event': 'asset_ready', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'video',\n"
                "                          'cache_key': 'icloud|vid-err', 'rel_path': rel})\n"
                "            elif tier == 'display' and aid == 'photo-uncached':\n"
                "                rel = 'display/00/00/photo-uncached.png'\n"
                "                dst = cache_dir / rel\n"
                "                dst.parent.mkdir(parents=True, exist_ok=True)\n"
                "                shutil.copyfile(red_png, dst)\n"
                "                emit({'event': 'asset_ready', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'display',\n"
                "                      'cache_key': 'icloud|photo-uncached', 'rel_path': rel})\n"
                "    elif cmd == 'shutdown':\n"
                "        emit({'event': 'shutdown', 'ok': True})\n"
                "        break\n").arg(js(stateFile), js(attemptFile), js(redPng), js(mp4Path), js(hostileErr)).toUtf8();
            QVERIFY(writeFile(mock, script));
            QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

            QVERIFY(ui.init("corner-signedout", "en", false, [&](const QString &dataDir, const QString &rootDir) {
                chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
                if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                    return false;
                chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
                QImage green(160, 120, QImage::Format_RGB32); green.fill(QColor("#208050"));
                QByteArray greenBytes; QBuffer buf(&greenBytes); buf.open(QIODevice::WriteOnly); green.save(&buf, "PNG");

                QVector<chitra::LightAsset> assets;
                auto make = [](const QString &id, const QString &name, qint64 ts, quint8 flags) {
                    chitra::LightAsset a;
                    a.sourceId = "icloud"; a.assetId = id; a.filename = name;
                    a.captureEpochMs = ts; a.localDay = 20261210; a.width = 160; a.height = 120;
                    a.flags = flags; a.thumbChecksum = "th_" + id;
                    return a;
                };
                assets << make("photo-cached", "CACHED.PNG", 1796800003000LL, chitra::FlagNone);
                assets << make("photo-uncached", "UNCACHED.PNG", 1796800002000LL, chitra::FlagNone);
                assets << make("vid-err", "VID.MOV", 1796800001000LL, chitra::FlagVideo);
                if (!fixtures::seedAssets(db, "icloud", assets))
                    return false;
                return !cache.storeBytes("th_photo-cached", chitra::CacheTier::Thumb, "png", greenBytes).isEmpty()
                    && !cache.storeBytes("icloud|photo-cached", chitra::CacheTier::Display, "png", greenBytes).isEmpty()
                    && !cache.storeBytes("th_vid-err", chitra::CacheTier::Thumb, "png", greenBytes).isEmpty()
                    && !cache.storeBytes("icloud|vid-err", chitra::CacheTier::Display, "png", greenBytes).isEmpty();
            }, mock, true));

            QTRY_COMPARE(ui.backend->authState(), QString("needs_login"));
            auto *canvas = named(ui.root, "viewerCanvas");
            auto *viewerImg = named(ui.root, "viewerImage");
            auto *pill = named(ui.root, "viewerMediaStatusPill");
            auto *label = named(ui.root, "viewerMediaStatusLabel");
            auto *spinner = named(ui.root, "viewerMediaSpinner");
            auto *retryBtn = named(ui.root, "viewerMediaRetryButton");
            QVERIFY(canvas && viewerImg && pill && label && spinner && retryBtn);

            // Cached photo still opens while signed out with zero error.
            QTRY_VERIFY(ui.visibleTile("icloud|photo-cached"));
            doubleClick(ui.window, ui.visibleTile("icloud|photo-cached"));
            QTRY_COMPARE(viewerImg->property("status").toInt(), 1);
            QVERIFY(!pill->isVisible());

            // Uncached photo fails immediately while signed out (no endless busy).
            pressKey(ui.window, Qt::Key_Right);
            QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("photo-uncached"));
            QTRY_COMPARE(viewerImg->property("status").toInt(), 3);
            QTRY_VERIFY(pill->isVisible());
            QVERIFY(!spinner->property("running").toBool());
            QVERIFY(retryBtn->isVisible());

            // Uncached video fails immediately while signed out (no endless busy).
            pressKey(ui.window, Qt::Key_Right);
            QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("vid-err"));
            QTRY_VERIFY(pill->isVisible());
            QVERIFY(!spinner->property("running").toBool());
            QVERIFY(retryBtn->isVisible());

            // Sign back in -> Retry triggers hostile HTML error on attempt 1 -> plain text, bounded width,
            // zero HTTP hits -> second Retry succeeds and clears error!
            QVERIFY(writeFile(stateFile, "authenticated"));
            ui.backend->retryAuth();
            QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
            click(ui.window, retryBtn);
            QTRY_VERIFY(label->property("text").toString().contains("<img"));
            QCOMPARE(label->property("textFormat").toInt(), int(Qt::PlainText));
            settle(ui.window);
            QVERIFY(canvas->mapRectToScene(canvas->boundingRect()).contains(pill->mapRectToScene(pill->boundingRect())));
            QTest::qWait(150);
            QCOMPARE(httpHits, 0);
            QVERIFY(!spinner->property("running").toBool());

            // Second Retry recovers video cleanly.
            click(ui.window, retryBtn);
            QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->viewerMediaUrl().isEmpty(), 5000);
            QTRY_VERIFY(!pill->isVisible());

            // Step back to uncached photo and Retry -> recovers red image cleanly.
            click(ui.window, named(ui.root, "viewerPrevButton"));
            QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("photo-uncached"));
            QTRY_COMPARE_WITH_TIMEOUT(viewerImg->property("status").toInt(), 1, 5000);
            QTRY_VERIFY(!pill->isVisible());
        }
    }

    // #177: rapid navigation cancels/resets prior asset's timer and status; late completions never
    // leak old progress, old errors, or old pixels under the new asset's identity.
    void viewerCornerStatusRapidNavigationNoStaleState() {
        UiHarness ui;
        const QString releaseA = ui.dir.filePath("release_a.flag");
        const QString releaseC = ui.dir.filePath("release_c.flag");
        const QString failA = ui.dir.filePath("fail_a.flag");
        const QString mock = ui.dir.filePath("mock-rapid-nav.py");
        const QString redPng = ui.dir.filePath("red_a.png");
        const QString amberPng = ui.dir.filePath("amber_c.png");
        QVERIFY(saveSolidPng(redPng, QColor("#d02040"), 160, 120));
        QVERIFY(saveSolidPng(amberPng, QColor("#c88a20"), 160, 120));

        const auto js = [](const QString &s) {
            return QString::fromUtf8(QJsonDocument(QJsonArray{s}).toJson(QJsonDocument::Compact)).mid(1).chopped(1);
        };
        const QByteArray script = QStringLiteral(
            "#!/usr/bin/env python3\n"
            "import json, pathlib, shutil, sys, threading, time\n"
            "cache_dir = pathlib.Path(sys.argv[sys.argv.index('--cache-dir') + 1])\n"
            "rel_a, fail_a, rel_c = pathlib.Path(%1), pathlib.Path(%2), pathlib.Path(%3)\n"
            "red_png, amber_png = pathlib.Path(%4), pathlib.Path(%5)\n"
            "lock = threading.Lock()\n"
            "def emit(o):\n"
            "    with lock:\n"
            "        sys.stdout.write(json.dumps(o) + '\\n'); sys.stdout.flush()\n"
            "def deliver(aid, tier):\n"
            "    if tier != 'display': return\n"
            "    if aid == 'slow-a':\n"
            "        for _ in range(400):\n"
            "            if fail_a.exists():\n"
            "                emit({'event': 'asset_failed', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'display', 'reason': 'Late A error'})\n"
            "                return\n"
            "            if rel_a.exists():\n"
            "                rel = 'display/00/00/slow-a.png'\n"
            "                dst = cache_dir / rel; dst.parent.mkdir(parents=True, exist_ok=True)\n"
            "                shutil.copyfile(red_png, dst)\n"
            "                emit({'event': 'asset_ready', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'display', 'cache_key': 'icloud|slow-a', 'rel_path': rel})\n"
            "                return\n"
            "            time.sleep(0.02)\n"
            "    elif aid == 'slow-c':\n"
            "        for _ in range(400):\n"
            "            if rel_c.exists():\n"
            "                rel = 'display/00/00/slow-c.png'\n"
            "                dst = cache_dir / rel; dst.parent.mkdir(parents=True, exist_ok=True)\n"
            "                shutil.copyfile(amber_png, dst)\n"
            "                emit({'event': 'asset_ready', 'source_id': 'icloud', 'asset_id': aid, 'tier': 'display', 'cache_key': 'icloud|slow-c', 'rel_path': rel})\n"
            "                return\n"
            "            time.sleep(0.02)\n"
            "for raw in sys.stdin:\n"
            "    raw = raw.strip()\n"
            "    if not raw: continue\n"
            "    msg = json.loads(raw)\n"
            "    cmd = msg.get('cmd')\n"
            "    if cmd == 'hello': emit({'event': 'hello', 'protocol': 6})\n"
            "    elif cmd == 'auth_resume': emit({'event': 'auth_state', 'state': 'authenticated'})\n"
            "    elif cmd == 'sync_start': emit({'event': 'sync_progress', 'phase': 'idle', 'synced': 3, 'total': 3})\n"
            "    elif cmd == 'fetch_assets':\n"
            "        for aid in msg.get('asset_ids', []):\n"
            "            threading.Thread(target=deliver, args=(aid, msg.get('tier', 'thumb')), daemon=True).start()\n"
            "    elif cmd == 'shutdown': emit({'event': 'shutdown', 'ok': True}); break\n")
            .arg(js(releaseA), js(failA), js(releaseC), js(redPng), js(amberPng)).toUtf8();
        QVERIFY(writeFile(mock, script));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        QVERIFY(ui.init("corner-rapid", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
            auto solid = [](const QColor &c) {
                QImage img(160, 120, QImage::Format_RGB32); img.fill(c);
                QByteArray out; QBuffer buf(&out); buf.open(QIODevice::WriteOnly); img.save(&buf, "PNG");
                return out;
            };
            QVector<chitra::LightAsset> assets;
            auto make = [](const QString &id, qint64 ts) {
                chitra::LightAsset a;
                a.sourceId = "icloud"; a.assetId = id; a.filename = id + ".png";
                a.captureEpochMs = ts; a.localDay = 20261210; a.width = 160; a.height = 120;
                a.thumbChecksum = "th_" + id;
                return a;
            };
            assets << make("slow-a", 1796800003000LL) << make("cached-b", 1796800002000LL) << make("slow-c", 1796800001000LL);
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            return !cache.storeBytes("th_slow-a", chitra::CacheTier::Thumb, "png", solid(QColor("#d02040"))).isEmpty()
                && !cache.storeBytes("th_cached-b", chitra::CacheTier::Thumb, "png", solid(QColor("#208050"))).isEmpty()
                && !cache.storeBytes("icloud|cached-b", chitra::CacheTier::Display, "png", solid(QColor("#208050"))).isEmpty()
                && !cache.storeBytes("th_slow-c", chitra::CacheTier::Thumb, "png", solid(QColor("#2060c8"))).isEmpty();
        }, mock, true));

        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_VERIFY(ui.visibleTile("icloud|slow-a"));
        auto *zoom = named(ui.root, "viewerZoom");
        auto *pill = named(ui.root, "viewerMediaStatusPill");
        auto *graceTimer = pill ? pill->findChild<QObject *>("viewerStatusGraceTimer") : nullptr;
        QVERIFY(zoom && pill && graceTimer);

        auto pixelAtCenter = [&] {
            const QPointF center = zoom->mapToScene(QPointF(zoom->width() / 2, zoom->height() / 2));
            const QImage frame = grabScene(ui.window);
            return frame.pixelColor((center * frame.devicePixelRatio()).toPoint());
        };

        // Open slow-a -> wait until corner pill is shown -> step to cached-b.
        doubleClick(ui.window, ui.visibleTile("icloud|slow-a"));
        QTRY_VERIFY_WITH_TIMEOUT(pill->isVisible(), 2000);
        QTRY_VERIFY(isRedPixel(pixelAtCenter()));

        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("cached-b"));
        QVERIFY(!pill->isVisible());
        auto *viewerImg = named(ui.root, "viewerImage");
        QVERIFY(viewerImg);
        QTRY_COMPARE(viewerImg->property("status").toInt(), 1);
        QTRY_VERIFY(!graceTimer->property("running").toBool());
        QVERIFY(!pill->isVisible());
        QTRY_VERIFY(isGreenPixel(pixelAtCenter()));

        // Late failure for slow-a must NOT show an error or alter cached-b.
        QVERIFY(writeFile(failA, "fail"));
        QTest::qWait(150);
        QVERIFY(!pill->isVisible());
        QVERIFY(ui.backend->viewerImageError().isEmpty());
        QVERIFY(isGreenPixel(pixelAtCenter()));

        // Step to slow-c: blue preview shows (no stale green from cached-b), then close before ready.
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("slow-c"));
        QTRY_VERIFY(isBluePixel(pixelAtCenter()));
        QTRY_VERIFY_WITH_TIMEOUT(pill->isVisible(), 2000);

        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QVERIFY(!pill->isVisible());
        QVERIFY(!graceTimer->property("running").toBool());

        // Release slow-c while viewer is closed -> no status appears over grid.
        QVERIFY(writeFile(releaseC, "go"));
        QTest::qWait(150);
        QVERIFY(!pill->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #177: dark/light theme, narrow/wide, sidebar/info drawer, Danish translation, and Arabic RTL
    // logical trailing corner placement.
    void viewerCornerStatusLayoutRtlAndAccessibility() {
        struct Case {
            const char *name;
            const char *lang;
            bool light;
            bool rtl;
            const char *expectedError;
        };
        const Case cases[] = {
            {"dark-da-ltr", "da", false, false, "Video er ikke cachet i offlinetilstand."},
            {"light-ar-rtl", "ar", true, true, "الفيديو غير مخزن مؤقتًا أثناء عدم الاتصال."},
        };

        for (const Case &c : cases) {
            UiHarness ui;
            QVERIFY(ui.init(QString("corner-%1").arg(c.name), c.lang, c.light,
                            [&](const QString &dataDir, const QString &rootDir) {
                chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
                if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                    return false;
                chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
                QImage blue(200, 150, QImage::Format_RGB32); blue.fill(QColor("#2060c8"));
                QByteArray bytes; QBuffer buf(&bytes); buf.open(QIODevice::WriteOnly); blue.save(&buf, "PNG");
                chitra::LightAsset a;
                a.sourceId = "icloud"; a.assetId = "vid-off"; a.filename = "VID.MOV";
                a.captureEpochMs = 1796800001000LL; a.localDay = 20261210;
                a.width = 200; a.height = 150; a.flags = chitra::FlagVideo; a.thumbChecksum = "th_vid";
                return fixtures::seedAssets(db, "icloud", {a})
                    && !cache.storeBytes("th_vid", chitra::CacheTier::Thumb, "png", bytes).isEmpty()
                    && !cache.storeBytes("icloud|vid-off", chitra::CacheTier::Display, "png", bytes).isEmpty();
            }));

            QTRY_VERIFY(ui.visibleTile("icloud|vid-off"));
            doubleClick(ui.window, ui.visibleTile("icloud|vid-off"));
            QTRY_VERIFY(ui.backend->viewerOpen());

            auto *canvas = named(ui.root, "viewerCanvas");
            auto *pill = named(ui.root, "viewerMediaStatusPill");
            auto *label = named(ui.root, "viewerMediaStatusLabel");
            auto *retryBtn = named(ui.root, "viewerMediaRetryButton");
            QVERIFY(canvas && pill && label && retryBtn);
            QTRY_VERIFY(pill->isVisible());
            QCOMPARE(label->property("text").toString(), QString::fromUtf8(c.expectedError));
            QCOMPARE(pill->property("accessibleStateText").toString(), QString::fromUtf8(c.expectedError));

            auto checkBounds = [&](const char *where) {
                settle(ui.window);
                const QRectF cRect = canvas->mapRectToScene(canvas->boundingRect());
                const QRectF pRect = pill->mapRectToScene(pill->boundingRect());
                QVERIFY2(cRect.contains(pRect), qPrintable(QString("%1 %2: pill outside canvas").arg(c.name, where)));
                QVERIFY2(pRect.bottom() <= cRect.bottom() - 80,
                         qPrintable(QString("%1 %2: pill inside controls band").arg(c.name, where)));
                if (c.rtl) {
                    QVERIFY2(pRect.left() - cRect.left() <= 20 && pRect.left() - cRect.left() <= cRect.right() - pRect.right() + 1,
                             qPrintable(QString("%1 %2: RTL pill not on left trailing edge").arg(c.name, where)));
                } else {
                    QVERIFY2(cRect.right() - pRect.right() <= 20 && cRect.right() - pRect.right() <= pRect.left() - cRect.left() + 1,
                             qPrintable(QString("%1 %2: LTR pill not on right trailing edge").arg(c.name, where)));
                }
            };

            checkBounds("wide-default");
            // Open Info drawer + narrow window, verify pill still stays in trailing corner inside canvas.
            pressKey(ui.window, Qt::Key_I);
            QTRY_VERIFY(ui.backend->info()->isOpen());
            ui.window->resize(760, 560);
            waitForPlaced(ui.window, pill);
            checkBounds("narrow-info-open");
            if (c.rtl)
                QVERIFY(ui.snapshot("rtl-light-corner"));

            // Collapse sidebar and re-check.
            pressKey(ui.window, Qt::Key_S);
            waitForPlaced(ui.window, pill);
            checkBounds("sidebar-collapsed");
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }
    }

    void contextMenuInGalleryAndViewer_data() {
        scrubberViewportAndReflow_data();
    }

    void contextMenuInGalleryAndViewer() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        const QString script = ui.dir.filePath("favorite.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/favorite_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        auto seed = [](const QString &data, const QString &root) {
            if (!seedInfoCatalog(data, root))
                return false;
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            QImage red(1600, 1200, QImage::Format_RGB32);
            red.fill(QColor("#d04040"));
            QByteArray jpeg;
            QBuffer buf(&jpeg);
            buf.open(QIODevice::WriteOnly);
            if (!red.save(&buf, "JPEG"))
                return false;
            return !cache.storeBytes("icloud|info-0", chitra::CacheTier::Display, "jpg", jpeg).isEmpty()
                && !cache.storeBytes("icloud|info-0", chitra::CacheTier::Original, "jpg", jpeg).isEmpty();
        };
        QVERIFY(ui.init(QStringLiteral("workflow-context-menu-%1-%2").arg(language, light ? "light" : "dark"),
                        language, light, seed, script, true));
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        QTRY_VERIFY(ui.backend->canFavorite());
        QTRY_COMPARE(ui.backend->totalCount(), 3);

        auto menuPopup = [&]() -> QObject * { return ui.window->findChild<QObject *>("contextMenu"); };
        auto menuOpen = [&]() -> bool {
            auto *p = menuPopup();
            return p && p->property("opened").toBool();
        };
        auto checkMenuInWindow = [&](const char *where) {
            auto *popup = menuPopup();
            QVERIFY2(popup != nullptr, where);
            auto *content = popup->property("contentItem").value<QQuickItem *>();
            QVERIFY2(content != nullptr, where);
            settle(ui.window);
            const QRectF rect = content->mapRectToScene(content->boundingRect());
            QVERIFY2(rect.width() >= 160 && rect.height() >= 32, where);
            QVERIFY2(rect.left() >= 0 && rect.top() >= 0
                         && rect.right() <= ui.root->width() && rect.bottom() <= ui.root->height(),
                     qPrintable(QStringLiteral("%1: menu rect %2,%3..%4,%5 outside %6x%7")
                                    .arg(QLatin1String(where)).arg(rect.left()).arg(rect.top())
                                    .arg(rect.right()).arg(rect.bottom())
                                    .arg(ui.root->width()).arg(ui.root->height())));
        };

        // 1. Right-click unselected tile 1 in gallery -> focuses tile 1, opens menu with Get Info + Favorite.
        auto waitTile = [&](const QString &key) -> QQuickItem * {
            settle(ui.window);
            QQuickItem *found = nullptr;
            (void)QTest::qWaitFor([&]() {
                found = ui.visibleTile(key);
                return found != nullptr && found->isVisible() && found->width() > 0 && found->height() > 0;
            }, 3000);
            settle(ui.window);
            return ui.visibleTile(key);
        };
        QQuickItem *tile1 = waitTile("icloud|info-1");
        QVERIFY(tile1);

        rightClick(ui.window, tile1);
        QTRY_VERIFY(menuOpen());
        QCOMPARE(ui.backend->focusedIndex(), 1);
        checkMenuInWindow("gallery-single");
        auto *infoItem = named(ui.root, "contextMenuItem_info");
        auto *favItem = named(ui.root, "contextMenuItem_favorite");
        auto *openItem = named(ui.root, "contextMenuItem_open");
        auto *copyItem = named(ui.root, "contextMenuItem_copy");
        auto *exportItem = named(ui.root, "contextMenuItem_export");
        auto *selectItem = named(ui.root, "contextMenuItem_select");
        QVERIFY(infoItem && infoItem->isVisible());
        QVERIFY(favItem && favItem->isVisible());
        QVERIFY(openItem && openItem->isVisible());
        QVERIFY(copyItem && copyItem->isVisible());
        QVERIFY(exportItem && exportItem->isVisible());
        QVERIFY(selectItem && selectItem->isVisible());
        auto *accInfo = QAccessible::queryAccessibleInterface(infoItem);
        QVERIFY(accInfo && accInfo->role() == QAccessible::MenuItem && !accInfo->text(QAccessible::Name).isEmpty());
        QVERIFY(ui.snapshot("gallery-menu"));

        // Click Get Info -> closes menu and opens info drawer showing tile 1.
        click(ui.window, infoItem);
        QTRY_VERIFY(!menuOpen());
        QTRY_VERIFY(ui.backend->info()->isOpen());
        QTRY_COMPARE(ui.backend->info()->details().value("key").toString(), QString("icloud|info-1"));

        // 2. Right-click tile 0 (re-located after info drawer reflow) -> favorite via context menu.
        QQuickItem *tile0 = waitTile("icloud|info-0");
        QVERIFY(tile0);
        rightClick(ui.window, tile0);
        QTRY_VERIFY(menuOpen());
        QCOMPARE(ui.backend->focusedIndex(), 0);
        favItem = named(ui.root, "contextMenuItem_favorite");
        QVERIFY(favItem && favItem->isVisible() && favItem->isEnabled());
        click(ui.window, favItem);
        QTRY_VERIFY(!menuOpen());
        QTRY_COMPARE(ui.backend->favoritesCount(), 1);
        QVERIFY(ui.backend->database()->getAsset("icloud", "info-0")->isFavorite());
        QTRY_VERIFY(ui.backend->favoriteTarget().value("enabled").toBool());

        // 3. Copy and Export from gallery context menu.
        QGuiApplication::clipboard()->clear();
        tile0 = waitTile("icloud|info-0");
        QVERIFY(tile0);
        rightClick(ui.window, tile0);
        QTRY_VERIFY(menuOpen());
        click(ui.window, named(ui.root, "contextMenuItem_copy"));
        QTRY_VERIFY(!menuOpen());
        QTRY_VERIFY(!QGuiApplication::clipboard()->image().isNull());
        const QColor copiedPixel = QGuiApplication::clipboard()->image().pixelColor(10, 10);
        QVERIFY2(copiedPixel.red() > 150 && copiedPixel.green() < 100, "Copied wrong photo pixels");

        const QString singleExport = ui.dir.filePath("ctx-export-0.jpg");
        ui.picker.enqueueSaveFile(singleExport);
        tile0 = waitTile("icloud|info-0");
        QVERIFY(tile0);
        rightClick(ui.window, tile0);
        QTRY_VERIFY(menuOpen());
        click(ui.window, named(ui.root, "contextMenuItem_export"));
        QTRY_VERIFY(!menuOpen());
        QTRY_VERIFY(QFile::exists(singleExport));

        // 4. Multi-select right-click preserves selection when clicking inside, clears when clicking outside.
        tile0 = waitTile("icloud|info-0");
        tile1 = waitTile("icloud|info-1");
        QQuickItem *tile2 = waitTile("icloud|info-2");
        QVERIFY(tile0 && tile1 && tile2);
        rightClick(ui.window, tile0);
        QTRY_VERIFY(menuOpen());
        click(ui.window, named(ui.root, "contextMenuItem_select"));
        QTRY_COMPARE(ui.backend->selectedCount(), 1);
        click(ui.window, tile1, Qt::ControlModifier);
        QTRY_COMPARE(ui.backend->selectedCount(), 2);

        rightClick(ui.window, tile1);
        QTRY_VERIFY(menuOpen());
        QCOMPARE(ui.backend->selectedCount(), 2);
        QVERIFY(!named(ui.root, "contextMenuItem_open"));
        QVERIFY(!named(ui.root, "contextMenuItem_favorite"));
        QVERIFY(named(ui.root, "contextMenuItem_export"));
        auto *clearSelItem = named(ui.root, "contextMenuItem_clearSelection");
        QVERIFY(clearSelItem && clearSelItem->isVisible());
        click(ui.window, clearSelItem);
        QTRY_VERIFY(!menuOpen());
        QTRY_COMPARE(ui.backend->selectedCount(), 0);

        // Re-select 0 & 1, then right-click tile 2 (outside selection) -> clears selection and focuses tile 2.
        click(ui.window, tile0, Qt::ControlModifier);
        click(ui.window, tile1, Qt::ControlModifier);
        QTRY_COMPARE(ui.backend->selectedCount(), 2);
        rightClick(ui.window, tile2);
        QTRY_VERIFY(menuOpen());
        QCOMPARE(ui.backend->selectedCount(), 0);
        QCOMPARE(ui.backend->focusedIndex(), 2);
        QVERIFY(named(ui.root, "contextMenuItem_open"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!menuOpen());

        // 5. Keyboard open (Shift+F10), arrow navigation, Enter to Open viewer on tile 0.
        ui.backend->setFocusedIndex(0);
        pressKey(ui.window, Qt::Key_F10, Qt::ShiftModifier);
        QTRY_VERIFY(menuOpen());
        checkMenuInWindow("gallery-keyboard");
        auto *kbOpen = named(ui.root, "contextMenuItem_open");
        auto *kbInfo = named(ui.root, "contextMenuItem_info");
        QVERIFY(kbOpen && kbInfo);
        QTRY_VERIFY(kbOpen->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Down);
        QTRY_VERIFY(kbInfo->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Up);
        QTRY_VERIFY(kbOpen->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!menuOpen());
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-0"));

        // 6. Viewer right-click: Get Info/Hide Info, Show in Places, Favorite, Actual Size/Zoom to Fit, Copy, Export.
        QTRY_VERIFY(ui.backend->info()->details().value("key").toString() == QString("icloud|info-0")
                    && ui.backend->info()->details().contains("latitude"));
        auto *viewerCanvas = named(ui.root, "viewerCanvas");
        QVERIFY(viewerCanvas);
        // Right-click near bottom-right corner to also verify viewport edge clamping.
        rightClick(ui.window, viewerCanvas, QPointF(viewerCanvas->width() - 12, viewerCanvas->height() - 12));
        QTRY_VERIFY(menuOpen());
        checkMenuInWindow("viewer-corner-clamp");
        QVERIFY(!named(ui.root, "contextMenuItem_open"));
        QVERIFY(named(ui.root, "contextMenuItem_info"));
        QVERIFY(named(ui.root, "contextMenuItem_showOnMap"));
        QVERIFY(named(ui.root, "contextMenuItem_favorite"));
        QVERIFY(named(ui.root, "contextMenuItem_zoomToggle"));
        QVERIFY(named(ui.root, "contextMenuItem_copy"));
        QVERIFY(named(ui.root, "contextMenuItem_export"));
        QVERIFY(ui.snapshot("viewer-menu"));

        // Zoom to Actual Size via context menu, then back to Fit.
        auto *viewerZoom = named(ui.root, "viewerZoom");
        QVERIFY(viewerZoom && !viewerZoom->property("userZoomed").toBool());
        click(ui.window, named(ui.root, "contextMenuItem_zoomToggle"));
        QTRY_VERIFY(!menuOpen());
        QTRY_VERIFY(viewerZoom->property("userZoomed").toBool());

        // Keyboard Menu key in viewer opens menu; Escape closes only the menu (not zoom or viewer).
        pressKey(ui.window, Qt::Key_Menu);
        QTRY_VERIFY(menuOpen());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!menuOpen());
        QVERIFY(ui.backend->viewerOpen());
        QVERIFY(viewerZoom->property("userZoomed").toBool());

        rightClick(ui.window, viewerCanvas);
        QTRY_VERIFY(menuOpen());
        click(ui.window, named(ui.root, "contextMenuItem_zoomToggle"));
        QTRY_VERIFY(!viewerZoom->property("userZoomed").toBool());

        // Unfavorite from viewer context menu.
        rightClick(ui.window, viewerCanvas);
        QTRY_VERIFY(menuOpen());
        click(ui.window, named(ui.root, "contextMenuItem_favorite"));
        QTRY_COMPARE(ui.backend->favoritesCount(), 0);
        QVERIFY(!ui.backend->database()->getAsset("icloud", "info-0")->isFavorite());

        // Show in Places from viewer context menu.
        rightClick(ui.window, viewerCanvas);
        QTRY_VERIFY(menuOpen());
        click(ui.window, named(ui.root, "contextMenuItem_showOnMap"));
        QTRY_VERIFY(!menuOpen());
        QTRY_COMPARE(ui.backend->activeView(), QString("map"));
        QVERIFY(!ui.backend->viewerOpen());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void contextMenuHidesUnavailableWriteActions() {
        UiHarness ui;
        ui.icloudWrites = false;
        const QString script = ui.dir.filePath("favorite.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/favorite_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY(ui.init("context-menu-writes-off", "en", false, seedInfoCatalog, script, true));
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        QVERIFY(!ui.backend->canFavorite());

        auto menuPopup = [&]() -> QObject * { return ui.window->findChild<QObject *>("contextMenu"); };
        auto menuOpen = [&]() -> bool {
            auto *p = menuPopup();
            return p && p->property("opened").toBool();
        };

        QQuickItem *tile0 = nullptr;
        QTRY_VERIFY((tile0 = ui.visibleTile("icloud|info-0")) != nullptr);
        rightClick(ui.window, tile0);
        QTRY_VERIFY(menuOpen());
        QVERIFY(named(ui.root, "contextMenuItem_open"));
        QVERIFY(named(ui.root, "contextMenuItem_info"));
        QVERIFY(!named(ui.root, "contextMenuItem_favorite"));
        QVERIFY(!named(ui.root, "contextMenuItem_delete"));
        click(ui.window, named(ui.root, "contextMenuItem_open"));
        QTRY_VERIFY(ui.backend->viewerOpen());

        auto *viewerCanvas = named(ui.root, "viewerCanvas");
        QVERIFY(viewerCanvas);
        rightClick(ui.window, viewerCanvas);
        QTRY_VERIFY(menuOpen());
        QVERIFY(named(ui.root, "contextMenuItem_info"));
        QVERIFY(!named(ui.root, "contextMenuItem_favorite"));
        QVERIFY(!named(ui.root, "contextMenuItem_delete"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!menuOpen());
        QVERIFY(ui.backend->viewerOpen());

        // Del and Backspace do nothing when writes are off.
        pressKey(ui.window, Qt::Key_Delete);
        pressKey(ui.window, Qt::Key_Backspace);
        QTest::qWait(80);
        auto *delDlg = ui.window->findChild<QObject *>("deleteDialog");
        QVERIFY(delDlg && !delDlg->property("opened").toBool());
        QVERIFY(!QFile::exists(ui.dir.filePath("favorite.commands")));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void deletePhotoAndVideoFromContextMenuAndShortcut_data() {
        scrubberViewportAndReflow_data();
    }

    void deletePhotoAndVideoFromContextMenuAndShortcut() {
        QFETCH(QString, language);
        QFETCH(bool, light);
        UiHarness ui;
        const QString script = ui.dir.filePath("favorite.py");
        QVERIFY(QFile::copy(QFINDTESTDATA("../tests/favorite_sidecar.py"), script));
        QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        const auto mode = [&](const char *value) { return writeFile(ui.dir.filePath("favorite.mode"), value); };
        auto seed = [](const QString &data, const QString &root) {
            if (!seedInfoCatalog(data, root))
                return false;
            sqlite3 *db = nullptr;
            if (sqlite3_open(QDir(data).filePath("catalog.db").toUtf8().constData(), &db) != SQLITE_OK)
                return false;
            const int result = sqlite3_exec(db,
                "UPDATE masters SET item_type='video' WHERE master_id=(SELECT master_id FROM assets WHERE asset_id='info-1');",
                nullptr, nullptr, nullptr);
            sqlite3_close(db);
            return result == SQLITE_OK;
        };
        QVERIFY(ui.init(QStringLiteral("workflow-delete-%1-%2").arg(language, light ? "light" : "dark"),
                        language, light, seed, script, true));
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        QTRY_VERIFY(ui.backend->canDelete());
        QTRY_COMPARE(ui.backend->totalCount(), 3);

        auto menuPopup = [&]() -> QObject * { return ui.window->findChild<QObject *>("contextMenu"); };
        auto menuOpen = [&]() -> bool {
            auto *p = menuPopup();
            return p && p->property("opened").toBool();
        };
        auto deleteDialog = [&]() -> QObject * { return ui.window->findChild<QObject *>("deleteDialog"); };
        auto dialogOpen = [&]() -> bool {
            auto *d = deleteDialog();
            return d && d->property("opened").toBool();
        };
        auto isDeletedInDb = [&](const char *assetId) -> bool {
            sqlite3 *db = nullptr;
            if (sqlite3_open(ui.dir.filePath("data/catalog.db").toUtf8().constData(), &db) != SQLITE_OK)
                return false;
            sqlite3_stmt *stmt = nullptr;
            bool deleted = false;
            if (sqlite3_prepare_v2(db, "SELECT is_deleted FROM assets WHERE source_id='icloud' AND asset_id=?1;",
                                   -1, &stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(stmt, 1, assetId, -1, SQLITE_STATIC);
                if (sqlite3_step(stmt) == SQLITE_ROW)
                    deleted = sqlite3_column_int(stmt, 0) != 0;
                sqlite3_finalize(stmt);
            }
            sqlite3_close(db);
            return deleted;
        };
        auto waitTile = [&](const QString &key) -> QQuickItem * {
            settle(ui.window);
            QQuickItem *found = nullptr;
            (void)QTest::qWaitFor([&]() {
                found = ui.visibleTile(key);
                return found != nullptr && found->isVisible() && found->width() > 0 && found->height() > 0;
            }, 3000);
            settle(ui.window);
            return ui.visibleTile(key);
        };

        // 0. Ctrl+A selects all three, and nothing then offers a delete: Del does nothing and the
        //    menu for the selection has no Delete. Delete stays a one-photo, confirmed action.
        QQuickItem *tile0 = waitTile("icloud|info-0");
        QVERIFY(tile0);
        pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
        QTRY_COMPARE(ui.backend->selectedCount(), 3);
        pressKey(ui.window, Qt::Key_Delete);
        pressKey(ui.window, Qt::Key_Backspace);
        QTest::qWait(100);
        QVERIFY(!dialogOpen());
        pressKey(ui.window, Qt::Key_Menu);
        QTRY_VERIFY(menuOpen());
        QTRY_VERIFY(named(ui.root, "contextMenuItem_clearSelection")); // the menu for the selection
        QVERIFY(!named(ui.root, "contextMenuItem_delete") || !named(ui.root, "contextMenuItem_delete")->isVisible());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!menuOpen());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE(ui.backend->selectedCount(), 0);
        QCOMPARE(ui.backend->totalCount(), 3);

        // 1. Right-click tile 0 -> Delete… -> Cancel is default focused; pressing Return aborts safely.
        tile0 = waitTile("icloud|info-0");
        QVERIFY(tile0);
        rightClick(ui.window, tile0);
        QTRY_VERIFY(menuOpen());
        auto *delMenuItem = named(ui.root, "contextMenuItem_delete");
        QVERIFY(delMenuItem && delMenuItem->isVisible() && delMenuItem->isEnabled());
        click(ui.window, delMenuItem);
        QTRY_VERIFY(!menuOpen());
        QTRY_VERIFY(dialogOpen());
        auto *cancelBtn = named(ui.root, "deleteCancelButton");
        auto *confirmBtn = named(ui.root, "deleteConfirmButton");
        auto *dlgText = named(ui.root, "deleteDialogText");
        QVERIFY(cancelBtn && confirmBtn && dlgText);
        QCOMPARE(dlgText->property("textFormat").toInt(), int(Qt::PlainText));
        QVERIFY(dlgText->property("text").toString().contains("IMG_4821.HEIC"));
        QTRY_VERIFY(cancelBtn->hasActiveFocus());
        QVERIFY(ui.snapshot("delete-dialog"));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!dialogOpen());
        QCOMPARE(ui.backend->totalCount(), 3);
        QVERIFY(!isDeletedInDb("info-0"));
        QVERIFY(!QFile::exists(ui.dir.filePath("favorite.commands")));

        // 2. Held failure: disables concurrent writes while pending, preserves photo and DB on failure.
        QVERIFY(mode("hold-fail"));
        rightClick(ui.window, waitTile("icloud|info-0"));
        QTRY_VERIFY(menuOpen());
        click(ui.window, named(ui.root, "contextMenuItem_delete"));
        QTRY_VERIFY(dialogOpen());
        click(ui.window, named(ui.root, "deleteConfirmButton"));
        QTRY_VERIFY(!dialogOpen());
        QTRY_VERIFY(ui.backend->deleteTarget().value("pending").toBool());
        QVERIFY(!ui.backend->deleteTarget().value("enabled").toBool());
        QVERIFY(!ui.backend->favoriteTarget().value("enabled").toBool());
        QVERIFY(writeFile(ui.dir.filePath("favorite.release"), "release"));
        QTRY_VERIFY(!ui.backend->errorMessage().isEmpty());
        QTRY_VERIFY(ui.backend->deleteTarget().value("enabled").toBool());
        QCOMPARE(ui.backend->totalCount(), 3);
        QVERIFY(!isDeletedInDb("info-0"));
        ui.backend->clearNotice();

        // 3. Explicit retry succeeds and removes photo from grid and SQLite active set.
        QVERIFY(QFile::remove(ui.dir.filePath("favorite.release")));
        QVERIFY(mode("success"));
        rightClick(ui.window, waitTile("icloud|info-0"));
        QTRY_VERIFY(menuOpen());
        click(ui.window, named(ui.root, "contextMenuItem_delete"));
        QTRY_VERIFY(dialogOpen());
        click(ui.window, named(ui.root, "deleteConfirmButton"));
        QTRY_VERIFY(!dialogOpen());
        QTRY_COMPARE(ui.backend->totalCount(), 2);
        QVERIFY(isDeletedInDb("info-0"));
        QCOMPARE(ui.backend->rowModel()->indexForKey("icloud|info-0"), -1);
        QTRY_VERIFY(!ui.backend->noticeMessage().isEmpty());

        // 4. Open video (info-1) in viewer: right-click shows Delete…, Del key opens dialog, confirm advances to info-2.
        ui.backend->openViewer(0);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-1"));
        QVERIFY(ui.backend->viewerAsset().value("isVideo").toBool());
        auto *viewerCanvas = named(ui.root, "viewerCanvas");
        QVERIFY(viewerCanvas);
        rightClick(ui.window, viewerCanvas);
        QTRY_VERIFY(menuOpen());
        QVERIFY(named(ui.root, "contextMenuItem_delete"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!menuOpen());

        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(dialogOpen());
        click(ui.window, named(ui.root, "deleteConfirmButton"));
        QTRY_VERIFY(!dialogOpen());
        QTRY_COMPARE(ui.backend->totalCount(), 1);
        QVERIFY(isDeletedInDb("info-1"));
        QVERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-2"));

        // 5. Deleting the last item in the viewer closes the viewer cleanly.
        pressKey(ui.window, Qt::Key_Delete);
        QTRY_VERIFY(dialogOpen());
        click(ui.window, named(ui.root, "deleteConfirmButton"));
        QTRY_VERIFY(!dialogOpen());
        QTRY_COMPARE(ui.backend->totalCount(), 0);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QVERIFY(isDeletedInDb("info-2"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void contextMenuPreservesIdentityFocusAndViewerExport() {
        UiHarness ui;
        auto seed = [](const QString &data, const QString &root) {
            if (!seedInfoCatalog(data, root))
                return false;
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            const QList<QPair<QString, QColor>> items = {
                {"icloud|info-0", QColor("#d04040")},
                {"icloud|info-1", QColor("#40a060")},
                {"icloud|info-2", QColor("#4060d0")},
            };
            for (const auto &it : items) {
                QImage img(1600, 1200, QImage::Format_RGB32);
                img.fill(it.second);
                QByteArray jpeg;
                QBuffer buf(&jpeg);
                buf.open(QIODevice::WriteOnly);
                if (!img.save(&buf, "JPEG"))
                    return false;
                if (cache.storeBytes(it.first, chitra::CacheTier::Display, "jpg", jpeg).isEmpty()
                    || cache.storeBytes(it.first, chitra::CacheTier::Original, "jpg", jpeg).isEmpty())
                    return false;
            }
            return true;
        };
        const QString reloadSidecar = ui.dir.filePath("reload-sidecar.py");
        QVERIFY(writeFile(reloadSidecar,
            "#!/usr/bin/env python3\n"
            "import json, sys\n"
            "def emit(o): print(json.dumps(o), flush=True)\n"
            "for line in sys.stdin:\n"
            "    m = json.loads(line)\n"
            "    c = m.get('cmd')\n"
            "    if c == 'hello': emit({'event': 'hello', 'id': m['id'], 'protocol': 6, 'ok': True})\n"
            "    elif c == 'auth_resume': emit({'event': 'auth_state', 'state': 'authenticated'})\n"
            "    elif c == 'sync_start': emit({'event': 'catalog_batch', 'inserted': 1, 'updated': 0, 'deleted': 0})\n"
            "    elif c == 'shutdown': break\n"));
        QVERIFY(QFile::setPermissions(reloadSidecar, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
        QVERIFY(ui.init("context-menu-regressions", "en", false, seed, reloadSidecar, true));
        QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        QTRY_COMPARE(ui.backend->totalCount(), 3);

        auto menuPopup = [&]() -> QObject * { return ui.window->findChild<QObject *>("contextMenu"); };
        auto menuOpen = [&]() -> bool {
            auto *p = menuPopup();
            return p && p->property("opened").toBool();
        };

        // 1. Viewer Export Original… exports the displayed photo even when a grid multi-selection exists.
        ui.backend->toggleSelected(0);
        ui.backend->toggleSelected(1);
        QCOMPARE(ui.backend->selectedCount(), 2);
        ui.backend->openViewer(2);
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-2"));

        const QString viewerExport = ui.dir.filePath("viewer-only-export.jpg");
        const int dirBefore = ui.picker.directoryRequests;
        ui.picker.enqueueSaveFile(viewerExport);
        auto *viewerCanvas = named(ui.root, "viewerCanvas");
        QVERIFY(viewerCanvas);
        rightClick(ui.window, viewerCanvas);
        QTRY_VERIFY(menuOpen());
        click(ui.window, named(ui.root, "contextMenuItem_export"));
        QTRY_VERIFY(!menuOpen());
        QTRY_VERIFY(QFile::exists(viewerExport));
        QCOMPARE(ui.picker.directoryRequests, dirBefore);
        QImage exported(viewerExport);
        QVERIFY(!exported.isNull());
        const QColor exportedPixel = exported.pixelColor(10, 10);
        QVERIFY2(exportedPixel.blue() > 150 && exportedPixel.red() < 100,
                 "Viewer Export Original exported the retained grid selection instead of info-2");

        // 2. Async menu rebuild while open preserves keyboard focus by action ID.
        pressKey(ui.window, Qt::Key_Menu);
        QTRY_VERIFY(menuOpen());
        auto *infoItem = named(ui.root, "contextMenuItem_info");
        auto *zoomItem = named(ui.root, "contextMenuItem_zoomToggle");
        QVERIFY(infoItem && zoomItem);
        QTRY_VERIFY(infoItem->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Down);
        QTRY_VERIFY(zoomItem->hasActiveFocus());
        // Flipping info.open changes the "Get Info"/"Hide Info" text and rebuilds menu items.
        ui.backend->info()->toggle();
        QTRY_VERIFY(ui.backend->info()->isOpen());
        settle(ui.window);
        QTRY_VERIFY(named(ui.root, "contextMenuItem_zoomToggle")
                    && named(ui.root, "contextMenuItem_zoomToggle")->hasActiveFocus());
        auto *viewerZoom = named(ui.root, "viewerZoom");
        QVERIFY(viewerZoom && !viewerZoom->property("userZoomed").toBool());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(!menuOpen());
        QTRY_VERIFY(viewerZoom->property("userZoomed").toBool());
        ui.backend->closeViewer();
        QTRY_VERIFY(!ui.backend->viewerOpen());
        ui.backend->clearSelection();

        // 3. Inserting a newer photo while the grid context menu is open keeps targeting the original asset key.
        settle(ui.window);
        QQuickItem *tile1 = nullptr;
        QTRY_VERIFY((tile1 = ui.visibleTile("icloud|info-1")) != nullptr);
        settle(ui.window);
        tile1 = ui.visibleTile("icloud|info-1");
        QVERIFY(tile1);
        rightClick(ui.window, tile1);
        QTRY_VERIFY(menuOpen());
        QCOMPARE(ui.backend->focusedIndex(), 1);
        {
            chitra::CatalogDb db(ui.dir.filePath("data/catalog.db"));
            QVERIFY(db.open());
            chitra::LightAsset newer;
            newer.sourceId = "icloud";
            newer.assetId = "info-newer";
            newer.filename = "IMG_9999.HEIC";
            newer.localDay = 20250316;
            newer.captureEpochMs = QDateTime(QDate(2025, 3, 16), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch();
            newer.width = 1600;
            newer.height = 1200;
            QVector<chitra::LightAsset> all = db.loadLightAssets({});
            all.prepend(newer);
            QVERIFY(fixtures::seedAssets(db, "icloud", all));
        }
        ui.backend->refreshNow();
        QTRY_COMPARE(ui.backend->totalCount(), 4);
        QTRY_COMPARE(ui.backend->rowModel()->indexForKey("icloud|info-1"), 2);
        QVERIFY(menuOpen());
        click(ui.window, named(ui.root, "contextMenuItem_open"));
        QTRY_VERIFY(!menuOpen());
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("info-1"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #17: Open with… from the menu and Ctrl+O, in the grid and the viewer, hands over the
    // photo or video it was asked for, and leaves the keys where they were. It takes one item
    // at a time: with several selected neither is on offer.
    void openWithFromMenuAndKeyboard() {
        UiHarness ui;
        const auto seed = [](const QString &data, const QString &root) {
            if (!seedInfoCatalog(data, root))
                return false;
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open())
                return false;
            QVector<chitra::LightAsset> assets = db.loadLightAssets({});
            assets[2].flags |= chitra::FlagVideo;
            assets[2].filename = "IMG_4823.MOV";
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            QImage img(160, 120, QImage::Format_RGB32);
            img.fill(QColor("#d04040"));
            QByteArray jpeg;
            QBuffer buf(&jpeg);
            buf.open(QIODevice::WriteOnly);
            return img.save(&buf, "JPEG")
                && !cache.storeBytes("icloud|info-0", chitra::CacheTier::Display, "jpg", jpeg).isEmpty()
                && !cache.storeBytes("icloud|info-1", chitra::CacheTier::Display, "jpg", jpeg).isEmpty()
                && !cache.storeBytes("icloud|info-0", chitra::CacheTier::Original, "heic", "original-0").isEmpty()
                && !cache.storeBytes("icloud|info-1", chitra::CacheTier::Original, "heic", "original-1").isEmpty()
                && !cache.storeBytes("icloud|info-2", chitra::CacheTier::Original, "mov", "original-2").isEmpty();
        };
        QVERIFY(ui.init("open-with", "en", false, seed));
        const auto failureShot = qScopeGuard([&] { if (QTest::currentTestFailed()) ui.snapshot("failure"); });
        QTRY_COMPARE(ui.backend->totalCount(), 3);
        const auto opened = [&] {
            QStringList out;
            for (const QUrl &url : std::as_const(ui.openedUrls)) {
                QFile file(url.toLocalFile());
                out << url.fileName() + "=" + (file.open(QIODevice::ReadOnly) ? QString::fromUtf8(file.readAll()) : "unreadable");
            }
            return out;
        };
        auto *menu = ui.window->findChild<QObject *>("contextMenu");
        QVERIFY(menu);
        const auto menuOpen = [&] { return menu->property("opened").toBool(); };

        // Grid, by mouse: the photo under the pointer, not the focused one.
        QTRY_VERIFY(ui.visibleTile("icloud|info-1"));
        settle(ui.window);
        rightClick(ui.window, ui.visibleTile("icloud|info-1"));
        QTRY_VERIFY(menuOpen());
        auto *item = named(ui.root, "contextMenuItem_openWith");
        QVERIFY(item && item->isVisible());
        click(ui.window, item);
        QTRY_COMPARE(opened(), QStringList({"IMG_4822.HEIC=original-1"}));
        QTRY_VERIFY(!menuOpen());

        // The grid has the keys again: on to the video, and Ctrl+O.
        QTRY_VERIFY(ui.hasVisibleLibraryFocus());
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->focusedIndex(), 2);
        pressKey(ui.window, Qt::Key_O, Qt::ControlModifier);
        QTRY_COMPARE(opened().size(), 2);
        QCOMPARE(opened().last(), QString("IMG_4823.MOV=original-2"));
        QVERIFY(ui.hasVisibleLibraryFocus());

        // Several selected: not in the menu, and the shortcut does nothing.
        ui.backend->toggleSelected(0);
        ui.backend->toggleSelected(1);
        pressKey(ui.window, Qt::Key_O, Qt::ControlModifier);
        rightClick(ui.window, ui.visibleTile("icloud|info-1"));
        QTRY_VERIFY(menuOpen());
        QVERIFY(named(ui.root, "contextMenuItem_export"));
        QVERIFY(!named(ui.root, "contextMenuItem_openWith"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!menuOpen());
        ui.backend->clearSelection();

        // Viewer: Ctrl+O, then the menu by keyboard alone.
        ui.backend->openViewer(0);
        QTRY_VERIFY(ui.backend->viewerOpen());
        pressKey(ui.window, Qt::Key_O, Qt::ControlModifier);
        QTRY_COMPARE(opened().size(), 3); // so the one with a selection opened nothing
        QCOMPARE(opened().last(), QString("IMG_4821.HEIC=original-0"));
        pressKey(ui.window, Qt::Key_Menu);
        QTRY_VERIFY(menuOpen());
        for (int i = 0; i < 12 && menu->property("focusedActionId").toString() != "openWith"; ++i)
            pressKey(ui.window, Qt::Key_Down);
        QCOMPARE(menu->property("focusedActionId").toString(), QString("openWith"));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(opened().size(), 4);
        QCOMPARE(opened().last(), QString("IMG_4821.HEIC=original-0"));
        QTRY_VERIFY(!menuOpen());
        // The viewer still has the keys: step on, open that one, close.
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE(ui.backend->viewerIndex(), 1);
        pressKey(ui.window, Qt::Key_O, Qt::ControlModifier);
        QTRY_COMPARE(opened().size(), 5);
        QCOMPARE(opened().last(), QString("IMG_4822.HEIC=original-1"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void deleteFailurePlacesAndNavigationRegressions() {
        auto seedGeo = [](const QString &data, const QString &root) {
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open() || !db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0}))
                return false;
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            struct Spec { const char *id; int w; int h; QColor color; int min; };
            const Spec specs[] = {
                {"geo-0", 1600, 1200, QColor("#d04040"), 30},
                {"geo-1", 800, 600, QColor("#40a060"), 20},
                {"geo-2", 1200, 900, QColor("#4060d0"), 10},
            };
            QVector<chitra::LightAsset> assets;
            for (const Spec &s : specs) {
                chitra::LightAsset a;
                a.sourceId = "icloud";
                a.assetId = QLatin1String(s.id);
                a.filename = QString("%1.JPG").arg(QLatin1String(s.id));
                a.thumbChecksum = QString("t-%1").arg(QLatin1String(s.id));
                a.localDay = 20250315;
                a.captureEpochMs = QDateTime(QDate(2025, 3, 15), QTime(12, s.min), QTimeZone::UTC).toMSecsSinceEpoch();
                a.width = s.w;
                a.height = s.h;
                assets.push_back(a);

                QImage img(s.w, s.h, QImage::Format_RGB32);
                img.fill(s.color);
                QByteArray jpeg;
                QBuffer buf(&jpeg);
                buf.open(QIODevice::WriteOnly);
                if (!img.save(&buf, "JPEG"))
                    return false;
                if (cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "jpg", jpeg).isEmpty()
                    || cache.storeBytes(a.compositeKey(), chitra::CacheTier::Display, "jpg", jpeg).isEmpty())
                    return false;
            }
            if (!fixtures::seedAssets(db, "icloud", assets))
                return false;
            for (const Spec &s : specs) {
                if (!db.setAssetLocation("icloud", QLatin1String(s.id), 38.7139, -9.1334))
                    return false;
            }
            return true;
        };
        auto isDeletedInDb = [](const QString &dbPath, const char *assetId) -> bool {
            sqlite3 *db = nullptr;
            if (sqlite3_open(dbPath.toUtf8().constData(), &db) != SQLITE_OK)
                return false;
            sqlite3_stmt *stmt = nullptr;
            bool deleted = false;
            if (sqlite3_prepare_v2(db, "SELECT is_deleted FROM assets WHERE source_id='icloud' AND asset_id=?1;",
                                   -1, &stmt, nullptr) == SQLITE_OK) {
                sqlite3_bind_text(stmt, 1, assetId, -1, SQLITE_STATIC);
                if (sqlite3_step(stmt) == SQLITE_ROW)
                    deleted = sqlite3_column_int(stmt, 0) != 0;
                sqlite3_finalize(stmt);
            }
            sqlite3_close(db);
            return deleted;
        };

        // Part A: Del blocked in Years & multi-select; Places viewer index/dimensions/drawer & history pruning.
        {
            UiHarness ui;
            const QString script = ui.dir.filePath("favorite.py");
            QVERIFY(QFile::copy(QFINDTESTDATA("../tests/favorite_sidecar.py"), script));
            QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
            const auto mode = [&](const char *v) { return writeFile(ui.dir.filePath("favorite.mode"), v); };
            QVERIFY(ui.init("delete-places-regressions", "en", false, seedGeo, script, true));
            QTRY_VERIFY(ui.backend->canDelete());
            QTRY_COMPARE(ui.backend->totalCount(), 3);

            auto dialogOpen = [&]() -> bool {
                auto *d = ui.window->findChild<QObject *>("deleteDialog");
                return d && d->property("opened").toBool();
            };

            // 1. Del/Backspace shortcut is ignored in Years compressed view and during multi-selection.
            ui.backend->setGridGranularity("years");
            QTRY_COMPARE(ui.backend->gridGranularity(), QString("years"));
            pressKey(ui.window, Qt::Key_Delete);
            pressKey(ui.window, Qt::Key_Backspace);
            QTest::qWait(80);
            QVERIFY(!dialogOpen());

            ui.backend->setGridGranularity("days");
            QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));
            ui.backend->toggleSelected(0);
            ui.backend->toggleSelected(1);
            QCOMPARE(ui.backend->selectedCount(), 2);
            pressKey(ui.window, Qt::Key_Delete);
            pressKey(ui.window, Qt::Key_Backspace);
            QTest::qWait(80);
            QVERIFY(!dialogOpen());
            ui.backend->clearSelection();

            // 1b. Clicking a gallery tile then pressing Backspace or Del opens the confirmation dialog;
            // same after double-clicking into the viewer.
            settle(ui.window);
            QQuickItem *geoTile0 = nullptr;
            QTRY_VERIFY((geoTile0 = ui.visibleTile("icloud|geo-0")) != nullptr);
            click(ui.window, geoTile0);
            QTRY_COMPARE(ui.backend->focusedIndex(), 0);
            pressKey(ui.window, Qt::Key_Backspace);
            QTRY_VERIFY(dialogOpen());
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!dialogOpen());

            pressKey(ui.window, Qt::Key_Delete);
            QTRY_VERIFY(dialogOpen());
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!dialogOpen());

            doubleClick(ui.window, geoTile0);
            QTRY_VERIFY(ui.backend->viewerOpen());
            QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("geo-0"));
            pressKey(ui.window, Qt::Key_Backspace);
            QTRY_VERIFY(dialogOpen());
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY(!dialogOpen());
            ui.backend->closeViewer();
            QTRY_VERIFY(!ui.backend->viewerOpen());

            // 2. Open Places, open drawer (3 photos), open geo-0 in Places viewer.
            ui.backend->openMap();
            QTRY_COMPARE(ui.backend->activeView(), QString("map"));
            QTRY_COMPARE(ui.backend->mapController()->totalGeoCount(), 3);
            ui.backend->mapController()->openVisiblePhotosDrawer();
            QTRY_VERIFY(ui.backend->mapController()->drawerOpen());
            QCOMPARE(ui.backend->mapController()->drawerPhotos().size(), 3);
            ui.backend->mapController()->openDrawerPhoto(0);
            QTRY_VERIFY(ui.backend->viewerOpen());
            QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("geo-0"));

            // 3. Hold delete of geo-0, step viewer right to geo-1 -> ack keeps viewer on geo-1 (does not jump to geo-2).
            QVERIFY(mode("hold"));
            pressKey(ui.window, Qt::Key_Delete);
            QTRY_VERIFY(dialogOpen());
            click(ui.window, named(ui.root, "deleteConfirmButton"));
            QTRY_VERIFY(!dialogOpen());
            QTRY_VERIFY(ui.backend->deleteTarget().value("pending").toBool());
            pressKey(ui.window, Qt::Key_Right);
            QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("geo-1"));
            QVERIFY(writeFile(ui.dir.filePath("favorite.release"), "release"));
            QTRY_VERIFY(!ui.backend->deleteTarget().value("pending").toBool());
            QTRY_COMPARE(ui.backend->totalCount(), 2);
            QCOMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("geo-1"));
            QTRY_COMPARE(ui.backend->mapController()->drawerPhotos().size(), 2);
            QVERIFY(isDeletedInDb(ui.dir.filePath("data/catalog.db"), "geo-0"));

            // 4. Delete active geo-1 in Places viewer -> advances to geo-2 with geo-2's dimensions via noteViewerPhoto().
            QVERIFY(QFile::remove(ui.dir.filePath("favorite.release")));
            QVERIFY(mode("success"));
            QTRY_COMPARE(ui.backend->viewerContentWidth(), 800);
            pressKey(ui.window, Qt::Key_Delete);
            QTRY_VERIFY(dialogOpen());
            click(ui.window, named(ui.root, "deleteConfirmButton"));
            QTRY_VERIFY(!dialogOpen());
            QTRY_COMPARE(ui.backend->viewerAsset().value("assetId").toString(), QString("geo-2"));
            QTRY_COMPARE(ui.backend->viewerContentWidth(), 1200);
            QTRY_COMPARE(ui.backend->viewerContentHeight(), 900);
            QTRY_COMPARE(ui.backend->mapController()->drawerPhotos().size(), 1);
            QVERIFY(isDeletedInDb(ui.dir.filePath("data/catalog.db"), "geo-1"));

            // 5. Switch to All Photos, delete geo-2 there, then goBack() -> Places history never reopens deleted geo-2.
            ui.backend->showSource("");
            QTRY_COMPARE(ui.backend->activeView(), QString("all"));
            QTRY_VERIFY(!ui.backend->viewerOpen());
            QTRY_COMPARE(ui.backend->totalCount(), 1);
            QTRY_VERIFY(ui.backend->deleteTarget().value("enabled").toBool());
            pressKey(ui.window, Qt::Key_Delete);
            QTRY_VERIFY(dialogOpen());
            click(ui.window, named(ui.root, "deleteConfirmButton"));
            QTRY_VERIFY(!dialogOpen());
            QTRY_COMPARE(ui.backend->totalCount(), 0);
            QVERIFY(isDeletedInDb(ui.dir.filePath("data/catalog.db"), "geo-2"));
            QVERIFY(!ui.backend->mapController()->drawerOpen());

            ui.backend->goBack();
            QTRY_COMPARE(ui.backend->activeView(), QString("map"));
            QTest::qWait(80);
            QVERIFY(!ui.backend->viewerOpen());
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }

        // Part B: Capability loss while dialog is open closes it; sidecar crash preserves SQLite state.
        {
            UiHarness ui;
            const QString script = ui.dir.filePath("favorite.py");
            QVERIFY(QFile::copy(QFINDTESTDATA("../tests/favorite_sidecar.py"), script));
            QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
            QVERIFY(ui.init("delete-crash-and-revoke", "en", false, seedGeo, script, true));
            QTRY_VERIFY(ui.backend->canDelete());
            QTRY_COMPARE(ui.backend->totalCount(), 3);

            auto dialogOpen = [&]() -> bool {
                auto *d = ui.window->findChild<QObject *>("deleteDialog");
                return d && d->property("opened").toBool();
            };

            // Open confirmation dialog, then revoke capability via signOut -> dialog closes automatically.
            pressKey(ui.window, Qt::Key_Delete);
            QTRY_VERIFY(dialogOpen());
            ui.backend->signOut();
            QTRY_VERIFY(!ui.backend->canDelete());
            QTRY_VERIFY(!dialogOpen());
            QCOMPARE(ui.backend->totalCount(), 3);
            QVERIFY(!isDeletedInDb(ui.dir.filePath("data/catalog.db"), "geo-0"));
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }

        // Part C: Sidecar crash during delete revokes capability, shows error, and preserves SQLite state.
        {
            UiHarness ui;
            const QString script = ui.dir.filePath("favorite.py");
            QVERIFY(QFile::copy(QFINDTESTDATA("../tests/favorite_sidecar.py"), script));
            QVERIFY(QFile::setPermissions(script, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));
            const auto mode = [&](const char *v) { return writeFile(ui.dir.filePath("favorite.mode"), v); };
            QVERIFY(ui.init("delete-sidecar-crash", "en", false, seedGeo, script, true));
            QTRY_VERIFY(ui.backend->canDelete());
            QTRY_COMPARE(ui.backend->totalCount(), 3);

            auto dialogOpen = [&]() -> bool {
                auto *d = ui.window->findChild<QObject *>("deleteDialog");
                return d && d->property("opened").toBool();
            };

            QVERIFY(mode("crash"));
            pressKey(ui.window, Qt::Key_Delete);
            QTRY_VERIFY(dialogOpen());
            click(ui.window, named(ui.root, "deleteConfirmButton"));
            QTRY_VERIFY(!dialogOpen());
            QTRY_VERIFY(!ui.backend->canDelete());
            QTRY_VERIFY(!ui.backend->errorMessage().isEmpty());
            QCOMPARE(ui.backend->totalCount(), 3);
            QVERIFY(!isDeletedInDb(ui.dir.filePath("data/catalog.db"), "geo-0"));
            QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
        }
    }

    // F1.17: grid tiles say what they are (kind, day, favorite, selected) and expose their
    // focus and selection, but only while a screen reader listens; every control a pointer
    // can operate has a name in the main views, popups and dialogs.
    void accessibleNamesCoverTilesAndControls() {
        UiHarness ui;
        QVERIFY(ui.init("a11y-names", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        const auto tileIface = [&](const QString &key) {
            QQuickItem *tile = ui.visibleTile(key);
            return tile ? QAccessible::queryAccessibleInterface(tile) : nullptr;
        };
        const QString day = ui.backend->rowModel()->dayLabel(20261215); // the grid's own heading
        QVERIFY(!day.isEmpty());

        // Nobody listening: tiles format no names while they scroll.
        QVERIFY(tileIface("icloud|2026-12-0"));
        QCOMPARE(tileIface("icloud|2026-12-0")->text(QAccessible::Name), QString());

        QAccessible::setActive(true);
        const auto inactive = qScopeGuard([] { QAccessible::setActive(false); });
        QTRY_COMPARE(tileIface("icloud|2026-12-0")->text(QAccessible::Name), "Photo, " + day + ", favorite");
        QAccessibleInterface *first = tileIface("icloud|2026-12-0");
        QCOMPARE(first->role(), QAccessible::ListItem);
        QVERIFY(first->state().focusable && first->state().selectable);
        QCOMPARE(ui.backend->focusedIndex(), 0);
        QVERIFY(first->state().focused);
        QVERIFY(!first->state().selected);
        QCOMPARE(tileIface("icloud|2026-12-1")->text(QAccessible::Name), "Photo, " + day);
        QVERIFY(!tileIface("icloud|2026-12-1")->state().focused);

        pressChar(ui.window, 'X');
        QTRY_COMPARE(tileIface("icloud|2026-12-0")->text(QAccessible::Name), "Photo, " + day + ", favorite, selected");
        QVERIFY(tileIface("icloud|2026-12-0")->state().selected);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!tileIface("icloud|2026-12-0")->state().selected);

        // The screen reader's focus action moves the grid's focus, and keys then act on that photo.
        const auto focusedKey = [&] {
            return ui.backend->rowModel()->assetAt(ui.backend->focusedIndex()).value("compositeKey").toString();
        };
        tileIface("icloud|2026-12-2")->actionInterface()->doAction(QAccessibleActionInterface::setFocusAction());
        QTRY_COMPARE(focusedKey(), QString("icloud|2026-12-2"));
        QVERIFY(tileIface("icloud|2026-12-2")->state().focused);
        QVERIFY(!tileIface("icloud|2026-12-0")->state().focused);
        QVERIFY(named(ui.root, "gridArea")->hasActiveFocus());
        pressChar(ui.window, 'X');
        QTRY_VERIFY(tileIface("icloud|2026-12-2")->state().selected);
        QVERIFY(!tileIface("icloud|2026-12-0")->state().selected);
        QCOMPARE(ui.backend->selectedCount(), 1);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE(ui.backend->selectedCount(), 0);

        // The screen reader's press opens the photo.
        tileIface("icloud|2026-12-1")->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
        QTRY_VERIFY(ui.backend->viewerOpen());
        QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), QString("icloud|2026-12-1"));
        auto *canvas = QAccessible::queryAccessibleInterface(named(ui.root, "viewerCanvas"));
        QVERIFY(canvas);
        QCOMPARE(canvas->role(), QAccessible::Graphic);
        QCOMPARE(canvas->text(QAccessible::Name), "Photo, " + day);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());

        const auto audit = [&](const QString &state) {
            settle(ui.window);
            const QStringList gaps = unnamedControls(ui.root);
            QVERIFY2(gaps.isEmpty(), qPrintable(state + ": no accessible name for\n  " + gaps.join("\n  ")));
        };
        audit("grid");
        pressChar(ui.window, 'I');
        QTRY_VERIFY(named(ui.root, "infoPanel") && named(ui.root, "infoPanel")->isVisible());
        audit("info drawer");
        pressChar(ui.window, 'I');
        pressKey(ui.window, Qt::Key_Menu);
        QTRY_VERIFY(ui.window->findChild<QObject *>("contextMenu")->property("opened").toBool());
        audit("context menu");
        pressKey(ui.window, Qt::Key_Escape);
        for (const char *popupName : {"help", "debugDialog", "preferencesDialog", "aboutDialog", "signOutDialog", "applicationMenu", "signInDialog",
                                       "twoFactorDialog", "accountDialog", "uploadConfirmDialog", "albumProposalDialog", "deleteDialog"}) {
            auto *popup = ui.window->findChild<QObject *>(popupName);
            QVERIFY2(popup, popupName);
            QMetaObject::invokeMethod(popup, "open");
            QTRY_VERIFY2(popup->property("opened").toBool(), popupName);
            audit(QString::fromLatin1(popupName));
            QMetaObject::invokeMethod(popup, "close");
            QTRY_VERIFY2(!popup->property("visible").toBool(), popupName);
        }
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        audit("viewer");
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        pressChar(ui.window, 'P');
        QTRY_VERIFY(named(ui.root, "mapView") && named(ui.root, "mapView")->isVisible());
        audit("map");
        pressChar(ui.window, 'P');
        QTRY_VERIFY(!named(ui.root, "mapView") || !named(ui.root, "mapView")->isVisible());
        for (char view : {'2', '1'}) {
            pressChar(ui.window, view);
            QTRY_COMPARE(ui.backend->gridGranularity(), QString(view == '2' ? "months" : "years"));
            audit(view == '2' ? "months" : "years");
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // F1.17: g g / G go to the top and bottom, [ and ] to the month above or below, Ctrl+A
    // selects the whole view; each is off where it makes no sense. Checked by photo identity.
    void keyboardJumpsAndSelectAll() {
        QTemporaryDir script;
        UiHarness ui;
        QVERIFY(ui.init("keys-jumps", "en", false, seedMultiYearCatalog, catalogBatchSidecar(script.path()), true));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        const auto focusedKey = [&] { return ui.backend->rowModel()->compositeKeyAt(ui.backend->focusedIndex()); };
        const auto landsOn = [&](const QString &key) {
            QTRY_COMPARE(focusedKey(), key);
            QTRY_VERIFY2(ui.visibleTile(key), qPrintable(key + " is not on screen"));
        };
        QCOMPARE(focusedKey(), QString("icloud|2026-12-0"));

        pressKey(ui.window, Qt::Key_BracketRight);
        landsOn("icloud|2026-11-0");
        pressKey(ui.window, Qt::Key_Right);
        pressKey(ui.window, Qt::Key_Right);
        landsOn("icloud|2026-11-2");
        pressKey(ui.window, Qt::Key_BracketLeft); // from inside November: the month above
        landsOn("icloud|2026-12-0");
        pressKey(ui.window, Qt::Key_BracketLeft); // nothing above the newest month
        QTest::qWait(50);
        QCOMPARE(focusedKey(), QString("icloud|2026-12-0"));
        for (int i = 0; i < 3; ++i)
            pressKey(ui.window, Qt::Key_BracketRight);
        landsOn("icloud|2026-09-0");

        pressKey(ui.window, Qt::Key_G, Qt::ShiftModifier);
        landsOn("icloud|2018-01-5");
        pressKey(ui.window, Qt::Key_BracketRight); // nothing below the oldest month
        QTest::qWait(50);
        QCOMPARE(focusedKey(), QString("icloud|2018-01-5"));
        pressKey(ui.window, Qt::Key_BracketLeft);
        landsOn("icloud|2018-02-0");

        // Two g's more than a second apart are not g g; the next quick one is.
        pressKey(ui.window, Qt::Key_G);
        QTest::qWait(1100);
        pressKey(ui.window, Qt::Key_G);
        QTest::qWait(50);
        QCOMPARE(focusedKey(), QString("icloud|2018-02-0"));
        pressKey(ui.window, Qt::Key_G);
        landsOn("icloud|2026-12-0");
        // Moving in between cancels it: g, Right, g stays put, and that g starts a new g g.
        pressKey(ui.window, Qt::Key_G);
        pressKey(ui.window, Qt::Key_Right);
        landsOn("icloud|2026-12-1");
        pressKey(ui.window, Qt::Key_G);
        QTest::qWait(50);
        QCOMPARE(focusedKey(), QString("icloud|2026-12-1"));
        pressKey(ui.window, Qt::Key_G);
        landsOn("icloud|2026-12-0");
        // So does moving the keyboard focus: g, Tab, g stays put too.
        pressKey(ui.window, Qt::Key_Right);
        landsOn("icloud|2026-12-1");
        QQuickItem *grid = named(ui.root, "gridArea");
        grid->forceActiveFocus(Qt::OtherFocusReason);
        QVERIFY(grid->hasActiveFocus());
        pressKey(ui.window, Qt::Key_G);
        pressKey(ui.window, Qt::Key_Tab);
        QTRY_VERIFY(!grid->hasActiveFocus());
        QVERIFY(!ui.window->property("typing").toBool()); // the second g still reaches the shortcut
        pressKey(ui.window, Qt::Key_G);
        QTest::qWait(50);
        QCOMPARE(focusedKey(), QString("icloud|2026-12-1"));
        grid->forceActiveFocus(Qt::OtherFocusReason);
        pressKey(ui.window, Qt::Key_G);
        pressKey(ui.window, Qt::Key_G);
        landsOn("icloud|2026-12-0");

        // Ctrl+A selects the view; X takes the focused photo out; Esc clears.
        pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
        QTRY_COMPARE(ui.backend->selectedCount(), 648);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0")->property("isTileSelected").toBool());
        QVERIFY(ui.visibleTile("icloud|2026-12-1")->property("isTileSelected").toBool());
        QVERIFY(ui.backend->isSelected(647));
        pressChar(ui.window, 'X');
        QTRY_COMPARE(ui.backend->selectedCount(), 647);
        QTRY_VERIFY(!ui.visibleTile("icloud|2026-12-0")->property("isTileSelected").toBool());
        QVERIFY(ui.visibleTile("icloud|2026-12-1")->property("isTileSelected").toBool());
        // A photo that arrives meanwhile is in the view, so it is selected too; the one taken out stays out.
        QVERIFY(addNewestPhoto(ui.dir.filePath("data"), "arrived", 16, 3000));
        ui.backend->refreshNow();
        QTRY_COMPARE(ui.backend->totalCount(), 649);
        QTRY_VERIFY(ui.visibleTile("icloud|arrived") && ui.visibleTile("icloud|arrived")->property("isTileSelected").toBool());
        QCOMPARE(ui.backend->selectedCount(), 648);
        QVERIFY(!ui.visibleTile("icloud|2026-12-0")->property("isTileSelected").toBool());
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE(ui.backend->selectedCount(), 0);
        QTRY_VERIFY(!ui.visibleTile("icloud|2026-12-1")->property("isTileSelected").toBool());
        pressKey(ui.window, Qt::Key_Home);
        landsOn("icloud|arrived");
        pressKey(ui.window, Qt::Key_Right);
        landsOn("icloud|2026-12-0");

        // In All, rows run across months: ] still lands on the month's first photo.
        pressChar(ui.window, '4');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("all"));
        pressKey(ui.window, Qt::Key_BracketRight);
        landsOn("icloud|2026-11-0");
        pressKey(ui.window, Qt::Key_BracketRight);
        landsOn("icloud|2026-10-0");
        pressChar(ui.window, '3');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));


        // Off in the viewer, Places, Years/Months, dialogs and while typing.
        const auto keysDoNothing = [&](const char *where) {
            const QString before = focusedKey();
            pressKey(ui.window, Qt::Key_BracketRight);
            pressKey(ui.window, Qt::Key_BracketLeft);
            pressKey(ui.window, Qt::Key_G, Qt::ShiftModifier);
            pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
            QTest::qWait(50);
            QVERIFY2(focusedKey() == before, where);
            QVERIFY2(ui.backend->selectedCount() == 0, where);
        };
        const QString opened = focusedKey();
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY(ui.backend->viewerOpen());
        keysDoNothing("viewer");
        QCOMPARE(ui.backend->viewerAsset().value("compositeKey").toString(), opened);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY(!ui.backend->viewerOpen());
        for (char view : {'2', '1'}) {
            pressChar(ui.window, view);
            QTRY_COMPARE(ui.backend->gridGranularity(), QString(view == '2' ? "months" : "years"));
            keysDoNothing(view == '2' ? "months" : "years");
        }
        pressChar(ui.window, '3');
        auto *prefs = ui.window->findChild<QObject *>("preferencesDialog");
        QMetaObject::invokeMethod(prefs, "open");
        QTRY_VERIFY(prefs->property("opened").toBool());
        keysDoNothing("preferences");
        QMetaObject::invokeMethod(prefs, "close");
        QTRY_VERIFY(!prefs->property("visible").toBool());
        pressChar(ui.window, 'P');
        QTRY_VERIFY(named(ui.root, "mapView") && named(ui.root, "mapView")->isVisible());
        keysDoNothing("places");
        auto *search = named(ui.root, "mapSearchInput");
        QVERIFY(search);
        click(ui.window, search);
        QTRY_VERIFY(search->hasActiveFocus());
        pressKey(ui.window, Qt::Key_BracketRight);
        QTRY_COMPARE(search->property("text").toString(), QString("]"));
        keysDoNothing("typing in the place search");
        pressKey(ui.window, Qt::Key_Escape);

        // The ? overlay lists them.
        pressKey(ui.window, Qt::Key_Escape);
        auto *help = ui.window->findChild<QObject *>("help");
        QMetaObject::invokeMethod(help, "open");
        QTRY_VERIFY(help->property("opened").toBool());
        for (const char *keys : {"g g / G", "[ / ]", "Ctrl+A"}) {
            QVERIFY2(findItem(ui.root, [&](QQuickItem *i) {
                         return i->isVisible() && i->property("text").toString() == QLatin1String(keys);
                     }), keys);
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void gridKeyboardAndCtrlWheelTileZoomWithIndependentModes() {
        UiHarness ui;
        QVERIFY(ui.init("grid-zoom-keys-wheel", "en", false, seedMultiYearCatalog));
        auto *gridArea = named(ui.root, "gridArea");
        auto *gridList = named(ui.root, "gridList");
        auto *hud = named(ui.root, "gridZoomHud");
        QVERIFY(gridArea && gridList && hud);

        chitra::PhotoRowModel *model = ui.backend->rowModel();
        QSignalSpy resets(model, &QAbstractItemModel::modelReset);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);
        const int autoDaysCols = gridArea->property("computedColumns").toInt();
        QVERIFY(autoDaysCols >= 3);
        resets.clear();

        // Keyboard '+' enlarges tiles (fewer columns), marks zoomBusy during settle, and shows
        // the transient Ghost HUD with a keyboard-accessible Reset chip.
        pressChar(ui.window, '+');
        QTRY_VERIFY(gridArea->property("computedColumns").toInt() < autoDaysCols);
        const int largerCols = gridArea->property("computedColumns").toInt();
        QCOMPARE(model->columns(), largerCols);
        QCOMPARE(resets.count(), 0);
        QVERIFY(ui.backend->daysTileZoom() > 1.0);
        QTRY_VERIFY(hud->isVisible());
        auto *resetBtn = named(ui.root, "gridZoomHudReset");
        QVERIFY(resetBtn && resetBtn->isVisible());
        QVERIFY(resetBtn->property("activeFocusOnTab").toBool());
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel,
                                   "top tile renders green fixture pixels after zoom in");

        // Keyboard activation (Return) on the Reset chip restores dynamic Auto (1.0).
        resetBtn->forceActiveFocus();
        QTRY_VERIFY(resetBtn->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), autoDaysCols);
        QCOMPARE(ui.backend->daysTileZoom(), 1.0);
        QCOMPARE(resets.count(), 0);

        // Ctrl++ / Ctrl+- / Ctrl+0 also resize and reset tiles without resetting the model.
        pressKey(ui.window, Qt::Key_Equal, Qt::ControlModifier);
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), largerCols);
        pressKey(ui.window, Qt::Key_Minus, Qt::ControlModifier);
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), autoDaysCols);
        QCOMPARE(resets.count(), 0);

        // Independent zoom memory: zoom Days larger, switch to All Photos ('4'), zoom All denser,
        // then switch back ('3') and confirm both modes kept their own zoom factor.
        pressChar(ui.window, '=');
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), largerCols);
        const double savedDaysZoom = ui.backend->daysTileZoom();
        QVERIFY(savedDaysZoom > 1.0);

        pressChar(ui.window, '4');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("all"));
        QCOMPARE(ui.backend->allTileZoom(), 1.0);
        const int autoAllCols = gridArea->property("computedColumns").toInt();
        resets.clear();
        // Zoom All Photos out to compact/dense tiles (< 110px) and verify adaptive chrome.
        for (int i = 0; i < 4; ++i)
            pressChar(ui.window, '-');
        QTRY_VERIFY(gridArea->property("computedColumns").toInt() > autoAllCols);
        const int denseAllCols = gridArea->property("computedColumns").toInt();
        const double savedAllZoom = ui.backend->allTileZoom();
        QVERIFY(savedAllZoom < 1.0);
        QVERIFY(gridArea->property("chromeTier").toInt() < 2);
        QCOMPARE(resets.count(), 0);

        pressChar(ui.window, '3');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), largerCols);
        QCOMPARE(ui.backend->daysTileZoom(), savedDaysZoom);
        QCOMPARE(ui.backend->allTileZoom(), savedAllZoom);

        // '0' resets only the active mode (Days), leaving All Photos untouched.
        pressChar(ui.window, '0');
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), autoDaysCols);
        QCOMPARE(ui.backend->daysTileZoom(), 1.0);
        QCOMPARE(ui.backend->allTileZoom(), savedAllZoom);
        pressChar(ui.window, '4');
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), denseAllCols);
        pressChar(ui.window, '0');
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), autoAllCols);
        pressChar(ui.window, '3');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));

        // Jump away from the top to March 2019 (red fixture tiles) before testing Ctrl+Wheel
        // anchoring, fractional wheel accumulation, and plain-wheel scrolling.
        auto *march = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(march);
        click(ui.window, march);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0") != nullptr);
        QTRY_VERIFY(!gridList->property("moving").toBool());
        QVERIFY(gridList->property("contentY").toReal() > 200.0);
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "March 2019 red before Ctrl+Wheel");
        resets.clear();

        auto sendCtrlWheelDelta = [&](const QPointF &pos, int angleY) {
            QWheelEvent event(pos, ui.window->mapToGlobal(pos.toPoint()), QPoint(0, 0),
                              QPoint(0, angleY), Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase,
                              false, Qt::MouseEventNotSynthesized, waylandSeatDevice());
            event.setTimestamp(QTest::lastMouseTimestamp += 10);
            QCoreApplication::sendEvent(ui.window, &event);
        };

        QQuickItem *marchTile = ui.visibleTile("icloud|2019-03-0");
        QVERIFY(marchTile);
        const QPointF marchPos = marchTile->mapToScene(QPointF(marchTile->width() / 2, marchTile->height() / 2));
        const int colsBeforeWheel = gridArea->property("computedColumns").toInt();
        // March 2019 is the only red month: red under the cursor means the photo that was
        // under it is still there, not merely somewhere on screen.
        const auto redUnderCursor = [&] {
            const QImage frame = grabScene(ui.window);
            int red = 0;
            for (int dy = -4; dy <= 4; ++dy)
                for (int dx = -4; dx <= 4; ++dx)
                    red += isRedPixel(frame.pixelColor((marchPos * frame.devicePixelRatio()).toPoint() + QPoint(dx, dy))) ? 1 : 0;
            return red > 40;
        };

        // High-resolution wheel deltas (< 120) accumulate before triggering a step:
        // 7 x 15 = 105 must not step yet; the 8th +15 reaches 120 and steps once.
        for (int i = 0; i < 7; ++i)
            sendCtrlWheelDelta(marchPos, 15);
        QCOMPARE(gridArea->property("computedColumns").toInt(), colsBeforeWheel);
        sendCtrlWheelDelta(marchPos, 15);
        QTRY_VERIFY(gridArea->property("computedColumns").toInt() < colsBeforeWheel);
        QCOMPARE(resets.count(), 0);
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel,
                                   "March 2019 tile stays anchored under cursor after Ctrl+Wheel zoom in");
        QTRY_VERIFY2(!gridArea->property("zoomBusy").toBool() && redUnderCursor(),
                     "March 2019 must stay under the cursor after Ctrl+Wheel zoom in");

        // Ctrl+Wheel down zooms back out without scrolling away from March 2019.
        sendCtrlWheelDelta(marchPos, -120);
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), colsBeforeWheel);
        QCOMPARE(resets.count(), 0);
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel,
                                   "March 2019 tile stays anchored under cursor after Ctrl+Wheel zoom out");
        QTRY_VERIFY2(!gridArea->property("zoomBusy").toBool() && redUnderCursor(),
                     "March 2019 must stay under the cursor after Ctrl+Wheel zoom out");

        // A Ctrl+wheel notch that arrives while a zoom settle still scales the grid down
        // around its focal row must still zoom, even where the shrunken grid no longer
        // covers the cursor (here: its top edge).
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        pressChar(ui.window, '+');
        QVERIFY(gridArea->property("computedColumns").toInt() < colsBeforeWheel);
        QVERIFY(gridArea->property("visualScale").toReal() < 0.95);
        const QPointF topEdge = gridArea->mapToScene(QPointF(gridArea->width() * 0.25, 3));
        QVERIFY(!gridList->contains(gridList->mapFromScene(topEdge)));
        sendCtrlWheelDelta(topEdge, -120);
        QCOMPARE(gridArea->property("computedColumns").toInt(), colsBeforeWheel);
        QCOMPARE(resets.count(), 0);

        // Plain mouse wheel scrolls down normally from the same position.
        const qreal beforePlainWheel = gridList->property("contentY").toReal();
        waylandWheel(ui.window, gridList, -2);
        QTRY_VERIFY(gridList->property("contentY").toReal() > beforePlainWheel + 50.0);
        QCOMPARE(resets.count(), 0);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #367: a column change used to rebuild every tile of every live row (an integer
    // Repeater model), stalling the window and blanking the thumbnails. Tiles now survive.
    void gridZoomKeepsTileItemsAcrossColumnChanges() {
        UiHarness ui;
        QVERIFY(ui.init("grid-zoom-tile-reuse", "en", false, seedMultiYearCatalog));
        auto *gridArea = named(ui.root, "gridArea");
        auto *gridList = named(ui.root, "gridList");
        QVERIFY(gridArea && gridList);
        chitra::PhotoRowModel *model = ui.backend->rowModel();
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        const int cols = gridArea->property("computedColumns").toInt();
        QCOMPARE(model->tileSlots()->rowCount(), cols);

        QList<QPointer<QQuickItem>> before;
        collectNamed(gridList, "tileThumbnail", before);
        QVERIFY(before.size() >= cols);

        // Tiles showing a photo keep pixels on screen while the step hands them another
        // photo (#361): none may drop to its blank, loading state.
        QTRY_VERIFY(std::all_of(before.cbegin(), before.cend(), [](const QPointer<QQuickItem> &tile) {
            return !tile || !tile->isVisible() || tile->property("status").toInt() == 1;
        }));
        before.removeAll(QPointer<QQuickItem>());
        // On screen only: the list may recycle a row outside the viewport for another
        // part of the day, and a recycled tile starts blank by design.
        const auto onScreen = [gridList](QQuickItem *tile) {
            const qreal y = tile->mapToItem(gridList, QPointF(0, 0)).y();
            return tile->isVisible() && y >= 0 && y + tile->height() <= gridList->height();
        };
        QSet<QQuickItem *> blanked;
        QObject guard;
        for (const auto &tile : before) {
            if (onScreen(tile))
                connect(tile.data(), &QQuickItem::opacityChanged, &guard, [&blanked, item = tile.data()] {
                    if (item->opacity() < 1.0)
                        blanked.insert(item);
                });
        }

        // Zoom out one step: more columns. Every existing tile is kept.
        pressChar(ui.window, '-');
        QTRY_VERIFY(gridArea->property("computedColumns").toInt() > cols);
        const int moreCols = gridArea->property("computedColumns").toInt();
        QCOMPARE(model->tileSlots()->rowCount(), moreCols);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        // The ListView may still let go of a row as the view re-anchors; the old code
        // lost every tile.
        int gone = 0;
        for (const auto &tile : before)
            gone += tile ? 0 : 1;
        QVERIFY2(gone * 4 <= before.size(),
                 qPrintable(QString("a zoom-out step recreated %1 of %2 tiles").arg(gone).arg(before.size())));
        // Image.retainWhileLoading is Qt 6.8+; older Qt (still supported) doesn't retain.
        // A slot left without a photo (the short last row of a day) goes blank by design.
        if (QLibraryInfo::version() >= QVersionNumber(6, 8)) {
            int blankedWithPhoto = 0;
            for (const auto &tile : before)
                blankedWithPhoto += tile && blanked.contains(tile.data()) && onScreen(tile)
                    && !tile->property("contentKey").toString().isEmpty() ? 1 : 0;
            QCOMPARE(blankedWithPhoto, 0);
        }
        QList<QPointer<QQuickItem>> afterOut;
        collectNamed(gridList, "tileThumbnail", afterOut);
        QSet<QQuickItem *> known;
        for (const auto &tile : afterOut)
            known.insert(tile.data());

        // Zoom back in: tiles are reused, and the spare slots stay for the way back out.
        pressChar(ui.window, '+');
        QTRY_COMPARE(gridArea->property("computedColumns").toInt(), cols);
        QCOMPARE(model->tileSlots()->rowCount(), moreCols);
        QList<QPointer<QQuickItem>> afterIn;
        collectNamed(gridList, "tileThumbnail", afterIn);
        int created = 0;
        for (const auto &tile : afterIn)
            created += known.contains(tile.data()) ? 0 : 1;
        QVERIFY2(created * 4 <= afterIn.size(),
                 qPrintable(QString("a zoom-in step created %1 of %2 tiles").arg(created).arg(afterIn.size())));
        ui.verifyTileRenderedColor("icloud|2026-12-0", isGreenPixel, "first tile after zooming out and back");

        // Once the zoom has rested, the spare slots go.
        QTRY_COMPARE_WITH_TIMEOUT(model->tileSlots()->rowCount(), cols, 6000);
    }

    // #368: Qt Wayland delivers a touchpad pinch as the difference between successive
    // platform scales, and PinchHandler compounds those as ratios (closing to 0.4x reads as
    // 0.55x, opening to 2.5x as 4.3x). The handlers must report the real finger spread.
    void pinchHandlersFollowFingerSpread() {
        UiHarness ui;
        QVERIFY(ui.init("grid-pinch-finger-scale", "en", false, seedMultiYearCatalog));
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        QObject *pinch = gridArea->findChild<QObject *>("gridPinchHandler");
        if (!pinch)
            pinch = ui.window->findChild<QObject *>("gridPinchHandler");
        QVERIFY(pinch);
        const QPointF center = gridArea->mapToScene(QPointF(gridArea->width() * 0.45, gridArea->height() * 0.45));
        const QPointF globalCenter = ui.window->mapToGlobal(center);
        const auto send = [&](Qt::NativeGestureType type, qreal value) {
            QNativeGestureEvent event(type, waylandSeatDevice(), 2, center, center, globalCenter, value, QPointF());
            event.setTimestamp(QTest::lastMouseTimestamp += 8);
            QCoreApplication::sendEvent(ui.window, &event);
        };

        // Fingers close to 0.4x of their starting spread in 30 even steps.
        send(Qt::BeginNativeGesture, 0);
        for (int i = 0; i < 30; ++i)
            send(Qt::ZoomNativeGesture, -0.02);
        QVERIFY2(qAbs(pinch->property("fingerScale").toReal() - 0.4) < 0.005,
                 qPrintable(QString("closing to 0.4x read as %1").arg(pinch->property("fingerScale").toReal())));
        send(Qt::EndNativeGesture, 0);
        QCOMPARE(pinch->property("fingerScale").toReal(), 1.0);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());

        // Fingers open to 2.5x in 30 even steps.
        send(Qt::BeginNativeGesture, 0);
        for (int i = 0; i < 30; ++i)
            send(Qt::ZoomNativeGesture, 0.05);
        QVERIFY2(qAbs(pinch->property("fingerScale").toReal() - 2.5) < 0.005,
                 qPrintable(QString("opening to 2.5x read as %1").arg(pinch->property("fingerScale").toReal())));
        send(Qt::EndNativeGesture, 0);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());

        // Out and back to exactly the starting spread ends on the starting columns.
        pressChar(ui.window, '3');
        pressChar(ui.window, '0');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        const int cols = gridArea->property("computedColumns").toInt();
        send(Qt::BeginNativeGesture, 0);
        for (int i = 0; i < 20; ++i)
            send(Qt::ZoomNativeGesture, 0.025);
        QVERIFY(gridArea->property("computedColumns").toInt() < cols);
        for (int i = 0; i < 20; ++i)
            send(Qt::ZoomNativeGesture, -0.025);
        send(Qt::EndNativeGesture, 0);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        QCOMPARE(gridArea->property("computedColumns").toInt(), cols);
    }

    void gridCtrlTouchpadZoomFollowsFingerTravel_data() {
        QTest::addColumn<qreal>("scrollFactor");
        QTest::newRow("no compositor scroll factor") << 0.0;
        QTest::newRow("Hyprland scroll factor 0.4") << 0.4;
    }

    // #369: the same finger travel zooms by the same amount whatever touchpad scroll
    // factor the compositor applied to the deltas before the app saw them.
    void gridCtrlTouchpadZoomFollowsFingerTravel() {
        QFETCH(qreal, scrollFactor);
        UiHarness ui;
        ui.hyprlandTouchpadScrollFactor = scrollFactor;
        QVERIFY(ui.init("grid-ctrl-swipe-finger-travel", "en", false, seedMultiYearCatalog));
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        const auto drawnWidth = [&] {
            QQuickItem *tile = ui.visibleTile("icloud|2026-12-0");
            return tile ? tile->mapRectToScene(QRectF(0, 0, tile->width(), tile->height())).width() : 0.0;
        };
        const qreal before = drawnWidth();
        QVERIFY(before > 0);
        const QPointF center = gridArea->mapToScene(QPointF(gridArea->width() * 0.45, gridArea->height() * 0.45));
        const QPointF globalCenter = ui.window->mapToGlobal(center);
        // 150 px of finger travel towards larger tiles, as 30 events. The compositor
        // delivers that travel multiplied by its scroll factor.
        const int fingerPx = 150;
        const int events = 30;
        const int delivered = qRound(fingerPx * (scrollFactor > 0 ? scrollFactor : 1.0) / events);
        QCOMPARE(qreal(delivered * events), fingerPx * (scrollFactor > 0 ? scrollFactor : 1.0));
        for (int i = 0; i < events; ++i) {
            QWheelEvent event(center, globalCenter, QPoint(0, delivered), QPoint(0, delivered * 12), Qt::NoButton,
                              Qt::ControlModifier, Qt::ScrollUpdate, false, Qt::MouseEventNotSynthesized,
                              waylandSeatDevice());
            event.setTimestamp(QTest::lastMouseTimestamp += 8);
            QCoreApplication::sendEvent(ui.window, &event);
        }
        // Before the fingers lift: the drawn tiles have grown by e^(travel * gain).
        const qreal ratio = drawnWidth() / before;
        const qreal expected = std::exp(fingerPx * 0.002);
        QVERIFY2(qAbs(ratio - expected) < 0.04 * expected,
                 qPrintable(QString("150 px of finger travel drew tiles %1x, expected %2x").arg(ratio).arg(expected)));
        QWheelEvent end(center, globalCenter, QPoint(), QPoint(), Qt::NoButton, Qt::ControlModifier, Qt::ScrollEnd,
                        false, Qt::MouseEventNotSynthesized, waylandSeatDevice());
        end.setTimestamp(QTest::lastMouseTimestamp += 8);
        QCoreApplication::sendEvent(ui.window, &end);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
    }

    // #369: one Ctrl+two-finger swipe crosses at most one view, even when the fingers rest
    // (or a slow frame lands) between its events. A 120 ms pause used to end the gesture,
    // so the rest of the swipe crossed again, from Days through Months into Years.
    void gridCtrlTouchpadSwipeCrossesOneViewDespitePauses() {
        UiHarness ui;
        QVERIFY(ui.init("grid-ctrl-swipe-one-crossing", "en", false, seedMultiYearCatalog));
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        QCOMPARE(ui.backend->gridGranularity(), QString("days"));
        const QPointF center = gridArea->mapToScene(QPointF(gridArea->width() * 0.45, gridArea->height() * 0.45));
        const QPointF globalCenter = ui.window->mapToGlobal(center);
        const auto sendCtrl = [&](Qt::ScrollPhase phase, int angle) {
            QWheelEvent event(center, globalCenter, QPoint(0, qRound(angle / 12.0)), QPoint(0, angle), Qt::NoButton,
                              Qt::ControlModifier, phase, false, Qt::MouseEventNotSynthesized, waylandSeatDevice());
            event.setTimestamp(QTest::lastMouseTimestamp += 8);
            QCoreApplication::sendEvent(ui.window, &event);
        };
        // 4000 px of zoom-out travel: far more than Days -> Months needs, resting 150 ms
        // between bursts while the fingers stay down (no ScrollEnd).
        for (int burst = 0; burst < 8; ++burst) {
            for (int i = 0; i < 50; ++i)
                sendCtrl(Qt::ScrollUpdate, -120);
            QTest::qWait(150);
        }
        sendCtrl(Qt::ScrollEnd, 0);
        QCOMPARE(ui.backend->gridGranularity(), QString("months"));
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
    }

    void gridZoomGestureHandoffAndModeMemory() {
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        UiHarness ui;
        QVERIFY(ui.init("grid-zoom-handoff", "en", false, seedMultiYearCatalog));
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0") != nullptr);
        const QPointF center = gridArea->mapToScene(QPointF(gridArea->width() * 0.45, gridArea->height() * 0.45));
        const QPointF globalCenter = ui.window->mapToGlobal(center);
        auto sendGesture = [&](Qt::NativeGestureType type, qreal value) {
            QNativeGestureEvent event(type, waylandSeatDevice(), 2, center, center, globalCenter, value, QPointF());
            event.setTimestamp(QTest::lastMouseTimestamp += 8);
            QCoreApplication::sendEvent(ui.window, &event);
        };
        auto sendCtrl = [&](Qt::ScrollPhase phase, int angleY) {
            QWheelEvent event(center, globalCenter, QPoint(0, qRound(angleY / 12.0)), QPoint(0, angleY),
                              Qt::NoButton, Qt::ControlModifier, phase, false,
                              Qt::MouseEventNotSynthesized, waylandSeatDevice());
            event.setTimestamp(QTest::lastMouseTimestamp += 8);
            QCoreApplication::sendEvent(ui.window, &event);
        };
        const auto scale = [&] { return gridArea->property("visualScale").toReal(); };
        const auto cols = [&] { return gridArea->property("computedColumns").toInt(); };
        // Poll with plain waits: the settle advances on rendered frames.
        const auto waitIdle = [&] {
            for (int i = 0; i < 60 && gridArea->property("zoomBusy").toBool(); ++i)
                QTest::qWait(100);
            return !gridArea->property("zoomBusy").toBool();
        };

        // Ctrl+wheel over a date header keeps that header under the pointer instead of
        // centering the day's first photo there (which scrolled the header away).
        {
            auto *gridList = named(ui.root, "gridList");
            QVERIFY(gridList);
            const auto rowItem = [&](int row) {
                QQuickItem *item = nullptr;
                QMetaObject::invokeMethod(gridList, "itemAtIndex", Q_RETURN_ARG(QQuickItem *, item), Q_ARG(int, row));
                return item;
            };
            int headerRow = 1; // the second day's header, below the top of the library
            while (headerRow < 8 && !(rowItem(headerRow) && rowItem(headerRow)->property("isHeader").toBool()))
                ++headerRow;
            QQuickItem *header = rowItem(headerRow);
            QVERIFY(header && header->property("isHeader").toBool());
            const int dayFirst = ui.backend->rowModel()->assetIndexAt(headerRow + 1, 0);
            QVERIFY(dayFirst > 0);
            const QPointF at = header->mapToScene(QPointF(header->width() * 0.3, header->height() * 0.5));
            QWheelEvent event(at, ui.window->mapToGlobal(at), QPoint(), QPoint(0, 120), Qt::NoButton,
                              Qt::ControlModifier, Qt::NoScrollPhase, false, Qt::MouseEventNotSynthesized,
                              waylandSeatDevice());
            event.setTimestamp(QTest::lastMouseTimestamp += 10);
            QCoreApplication::sendEvent(ui.window, &event);
            QVERIFY(waitIdle());
            QTRY_VERIFY(cols() < gridArea->property("autoColumns").toInt());
            // Zooming reflows rows: find the header again through its day's first photo.
            QQuickItem *after = rowItem(ui.backend->rowModel()->rowForAssetIndex(dayFirst) - 1);
            QVERIFY(after && after->property("isHeader").toBool());
            const qreal y = after->mapToScene(QPointF(0, after->height() * 0.5)).y();
            QVERIFY2(qAbs(y - at.y()) < 6, qPrintable(QString("header moved from y=%1 to %2").arg(at.y()).arg(y)));
            pressChar(ui.window, '0');
            QTRY_COMPARE(ui.backend->daysTileZoom(), 1.0);
            QVERIFY(waitIdle());
            QTest::qWait(350); // past the wheel accumulator's reset
        }

        // One pinch update that doubles the size crosses several column thresholds: all of
        // them are committed, so the release settles near half the columns, not one step in.
        {
            ui.backend->setDaysTileZoom(0.5);
            QVERIFY(waitIdle());
            QTRY_VERIFY(cols() >= 9);
            const int before = cols();
            QVERIFY(before >= 9);
            sendGesture(Qt::BeginNativeGesture, 0);
            sendGesture(Qt::ZoomNativeGesture, 1.0);
            sendGesture(Qt::EndNativeGesture, 0);
            QVERIFY(waitIdle());
            QVERIFY2(cols() <= before - 2, qPrintable(QString("a 2x pinch went %1 -> %2 columns").arg(before).arg(cols())));
            pressChar(ui.window, '0');
            QTRY_COMPARE(ui.backend->daysTileZoom(), 1.0);
            QVERIFY(waitIdle());
        }

        // A pinch that interrupts a running settle carries on from the drawn scale instead of
        // snapping to the unscaled layout on its first update.
        pressChar(ui.window, '+');
        const qreal drawn = scale();
        QVERIFY2(qAbs(drawn - 1.0) > 0.05, "the step must start a visible settle");
        sendGesture(Qt::BeginNativeGesture, 0);
        sendGesture(Qt::ZoomNativeGesture, 0.01);
        QVERIFY2(qAbs(scale() - drawn * 1.01) < 0.02,
                 qPrintable(QString("pinch over a settle jumped from %1 to %2").arg(drawn).arg(scale())));
        sendGesture(Qt::EndNativeGesture, 0);
        QVERIFY(waitIdle());
        QTRY_VERIFY(qAbs(scale() - 1.0) < 0.01);
        pressChar(ui.window, '0');
        QTRY_COMPARE(ui.backend->daysTileZoom(), 1.0);
        QVERIFY(waitIdle());

        // Phased Ctrl+touchpad scrolling (ScrollUpdate without ScrollBegin, then ScrollEnd)
        // zooms continuously and monotonically, and the zoom settles afterwards.
        const int autoCols = cols();
        int prev = autoCols;
        for (int i = 0; i < 14; ++i) {
            sendCtrl(Qt::ScrollUpdate, 120);
            QVERIFY2(cols() <= prev, qPrintable(QString("Ctrl+touchpad step %1: %2 -> %3").arg(i).arg(prev).arg(cols())));
            prev = cols();
        }
        sendCtrl(Qt::ScrollEnd, 0);
        QVERIFY(cols() < autoCols);
        QVERIFY(waitIdle());
        QTRY_VERIFY(qAbs(scale() - 1.0) < 0.01);
        // The photo under the zoom point is still drawn there, with its fixture pixels.
        const QImage frame = grabScene(ui.window);
        int green = 0; // a 9x9 patch, so a tile gap under the point can't fail it
        for (int dy = -4; dy <= 4; ++dy)
            for (int dx = -4; dx <= 4; ++dx)
                green += isGreenPixel(frame.pixelColor((center * frame.devicePixelRatio()).toPoint() + QPoint(dx, dy))) ? 1 : 0;
        QVERIFY2(green > 40, qPrintable(QString("%1 green pixels under the zoom point").arg(green)));

        // Zooming in from Months returns to the grid mode it came from (All Photos here), by
        // Ctrl+wheel over the month cards and by Reset, which resets that mode only.
        const double daysZoom = ui.backend->daysTileZoom();
        QVERIFY(daysZoom > 1.0);
        pressChar(ui.window, '4');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("all"));
        // Straight to the densest tiles (the column floor), then one '-' crosses into Months:
        // stepping there key by key only repeats what the step tests already cover.
        auto zoomOutToMonths = [&] {
            ui.backend->setAllTileZoom(0.15);
            QVERIFY(waitIdle());
            for (int i = 0; i < 4 && ui.backend->gridGranularity() == QString("all"); ++i) {
                pressChar(ui.window, '-');
                QVERIFY(waitIdle());
            }
            QTRY_COMPARE(ui.backend->gridGranularity(), QString("months"));
            QVERIFY(waitIdle());
        };
        zoomOutToMonths();
        QVERIFY(ui.backend->allTileZoom() < 1.0);
        // The pinch-in detent names where it goes: All Photos, where zoom came from.
        sendGesture(Qt::BeginNativeGesture, 0);
        sendGesture(Qt::ZoomNativeGesture, 0.1);
        QTRY_COMPARE(named(ui.root, "gridZoomHudLabel")->property("text").toString(),
                     QCoreApplication::translate("Main", "→ All Photos"));
        sendGesture(Qt::EndNativeGesture, 0);
        QCOMPARE(ui.backend->gridGranularity(), QString("months"));
        QVERIFY(waitIdle());
        QTest::qWait(350); // past the wheel accumulator's reset
        QTRY_VERIFY(named(ui.root, "monthsList") && named(ui.root, "monthsList")->isVisible());
        sendCtrl(Qt::NoScrollPhase, 120);
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("all"));
        QVERIFY(waitIdle());
        zoomOutToMonths();
        pressChar(ui.window, '0');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("all"));
        QCOMPARE(ui.backend->allTileZoom(), 1.0);
        QCOMPARE(ui.backend->daysTileZoom(), daysZoom);

        // Keyboard zoom in from Years opens the active year, not whichever card is mid-screen.
        zoomOutToMonths();
        pressChar(ui.window, '-');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("years"));
        QVERIFY(waitIdle());
        const int activeYear = gridArea->property("activeYear").toInt();
        QVERIFY(activeYear >= 2018);
        pressChar(ui.window, '+');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("months"));
        QTRY_COMPARE(gridArea->property("activeYear").toInt(), activeYear);
        QVERIFY(waitIdle());

        // A requested month beside others in its row stays the one keyboard zoom opens.
        // February is never first in its row at 2-4 columns (months run Dec..Jan).
        QObject *compItem = named(ui.root, "compressedViewsLoader")->property("item").value<QObject *>();
        QVERIFY(compItem && compItem->property("monthColumns").toInt() > 1);
        QMetaObject::invokeMethod(compItem, "scrollToYearMonth", Q_ARG(QVariant, 2019), Q_ARG(QVariant, 2));
        QVERIFY(compItem->property("monthColumns").toInt() <= 4);
        QTRY_COMPARE(gridArea->property("activeMonth").toInt(), 2);
        QCOMPARE(gridArea->property("activeYear").toInt(), 2019);
        QTest::qWait(200); // let the list settle and re-sync: the pin must survive it
        QCOMPARE(gridArea->property("activeMonth").toInt(), 2);
        pressChar(ui.window, '+');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("all"));
        QVERIFY(waitIdle());
        QTRY_VERIFY(ui.visibleTile("icloud|2019-02-0") != nullptr);

        // A two-notch Ctrl+wheel event crosses one view at a time: Years -> Months, not on
        // into the grid before Months has positioned itself.
        zoomOutToMonths();
        pressChar(ui.window, '-');
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("years"));
        QVERIFY(waitIdle());
        QTest::qWait(350); // past the wheel accumulator's reset
        sendCtrl(Qt::NoScrollPhase, 240);
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("months"));
        QVERIFY(waitIdle());
        QCOMPARE(ui.backend->gridGranularity(), QString("months"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // RTL: Row lays out only a row's own tiles, right to left, so a tail row narrower than
    // the grid must hit-test by its own tile count, not the grid's column count.
    void gridZoomAnchorsRtlPartialRow() {
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        UiHarness ui;
        QVERIFY(ui.init("grid-zoom-rtl-anchor", "ar", false, seedMultiYearCatalog));
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        QTRY_VERIFY(ui.visibleTile("icloud|2026-11-1") != nullptr);
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        // Each fixture month is one day of six photos: at more than six columns, every row
        // is a partial one.
        for (int i = 0; i < 12 && gridArea->property("computedColumns").toInt() <= 6; ++i) {
            pressChar(ui.window, '-');
            QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
        }
        QVERIFY(gridArea->property("computedColumns").toInt() > 6);
        for (const char *key : {"icloud|2026-11-1", "icloud|2026-11-4"}) {
            QTRY_VERIFY(ui.visibleTile(key) != nullptr);
            auto *tile = ui.visibleTile(key);
            const QPointF at = gridArea->mapFromItem(tile, QPointF(tile->width() / 2, tile->height() / 2));
            QVariant anchor;
            QVERIFY(QMetaObject::invokeMethod(gridArea, "focalAnchor", Q_RETURN_ARG(QVariant, anchor),
                                              Q_ARG(QVariant, at.x()), Q_ARG(QVariant, at.y())));
            QCOMPARE(anchor.toMap().value("asset").toInt(), tile->property("flatIdx").toInt());
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #361/#367: a column change hands live tiles other photos. A tile whose new photo is
    // still loading keeps the pixels it had, also across a second step taken before the
    // first replacement arrived, and then shows the replacement.
    void gridZoomHoldsPixelsWhileReassignedTileLoads() {
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        if (QLibraryInfo::version() < QVersionNumber(6, 8))
            QSKIP("Image.retainWhileLoading needs Qt 6.8");
        UiHarness ui;
        const QString green = ui.dir.filePath("green.png");
        const QString blue = ui.dir.filePath("blue.png");
        const QString release = ui.dir.filePath("release");
        const QString mock = ui.dir.filePath("zoom-reassign-sync");
        QVERIFY(saveSolidPng(green, QColor("#208050")));
        QVERIFY(saveSolidPng(blue, QColor("#2050d0")));
        const QByteArray script = QByteArray(
            "#!/usr/bin/env python3\nimport json, os, shutil, sys, time\nfrom pathlib import Path\n"
            "args=sys.argv[1:]\ncache=Path(args[args.index('--cache-dir')+1])\n"
            "blue, release = ") + QStringLiteral("'%1', '%2'\n").arg(blue, release).toUtf8() + QByteArray(
            "for line in sys.stdin:\n"
            "    msg=json.loads(line)\n"
            "    if msg.get('cmd')=='auth_resume':\n"
            "        print(json.dumps({'event':'auth_state','state':'authenticated'}),flush=True)\n"
            "    elif msg.get('cmd')=='fetch_assets' and msg.get('tier')=='thumb':\n"
            "        while not os.path.exists(release): time.sleep(0.01)\n"
            "        for aid in msg.get('asset_ids',[]):\n"
            "            rel='thumbs/test/'+aid+'.png'\n"
            "            target=cache/rel\n"
            "            target.parent.mkdir(parents=True,exist_ok=True)\n"
            "            shutil.copy(blue,str(target)+'.tmp')\n"
            "            os.replace(str(target)+'.tmp',target)\n"
            "            print(json.dumps({'event':'asset_ready','asset_id':aid,'tier':'thumb','rel_path':rel,'cache_key':'t-'+aid}),flush=True)\n"
            "    elif msg.get('cmd')=='shutdown': break\n");
        QVERIFY(writeFile(mock, script));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        // One day of photos, newest first. Every third has a cached green thumbnail; the
        // rest must be fetched, and the mock sidecar holds those fetches. Whatever the
        // column count, a zoom-in step moves a cached photo's tile on to an uncached one.
        const int count = 60;
        const auto seed = [&green, count](const QString &data, const QString &root) {
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::SourceInfo src;
            src.sourceId = "icloud";
            src.kind = "icloud";
            src.label = "iCloud Photos";
            src.configJson = "{}";
            if (!db.upsertSource(src))
                return false;
            QList<chitra::LightAsset> assets;
            for (int i = 0; i < count; ++i) {
                chitra::LightAsset a;
                a.sourceId = src.sourceId;
                a.assetId = QStringLiteral("re-%1").arg(i);
                a.filename = a.assetId + ".png";
                a.localDay = 20261215;
                a.captureEpochMs = 1797336000000LL - i * 60000LL;
                a.width = 96;
                a.height = 72;
                a.thumbChecksum = "t-" + a.assetId;
                assets.append(a);
            }
            if (!fixtures::seedAssets(db, src.sourceId, assets))
                return false;
            QFile gf(green);
            if (!gf.open(QIODevice::ReadOnly))
                return false;
            const QByteArray bytes = gf.readAll();
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            for (int i = 0; i < count; i += 3) {
                if (cache.storeBytes(assets.at(i).thumbChecksum, chitra::CacheTier::Thumb, "png", bytes).isEmpty())
                    return false;
            }
            return true;
        };
        QVERIFY(ui.init("grid-zoom-reassign-hold", "en", false, seed, mock, true));
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        const auto key = [](int i) { return QStringLiteral("icloud|re-%1").arg(i); };
        const int cols = gridArea->property("computedColumns").toInt();
        QVERIFY(cols >= 5 && 2 * cols < count);
        // A cached photo in the second row, far enough left to stay in that row.
        int first = cols;
        while (first % 3 != 0)
            ++first;
        ui.verifyTileRenderedColor(key(first), isGreenPixel, "the tile starts green");
        QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());

        // Its tile, sampled from a frame grabbed straight after each key press.
        QPointer<QQuickItem> tile = ui.visibleTile(key(first));
        QVERIFY(tile);
        const auto heldGreen = [&](int photo, const char *what) {
            if (ui.visibleTile(key(photo)) != tile.data())
                return QStringLiteral("%1: the tile was not handed photo %2").arg(what).arg(photo);
            auto *thumb = named(tile, "tileThumbnail");
            if (!thumb || thumb->property("status").toInt() != 2)
                return QStringLiteral("%1: the replacement is not loading (status %2, key %3, rendered %4, source %5)").arg(what)
                    .arg(thumb ? thumb->property("status").toInt() : -1).arg(thumb ? thumb->property("contentKey").toString() : QString(),
                         thumb ? thumb->property("renderedKey").toString() : QString(), thumb ? thumb->property("source").toString() : QString());
            const QImage frame = grabScene(ui.window);
            const QPointF center = tile->mapToScene(QPointF(tile->width() / 2, tile->height() / 2));
            const QColor c = frame.pixelColor((center * frame.devicePixelRatio()).toPoint());
            return isGreenPixel(c) ? QString() : QStringLiteral("%1: tile drew %2").arg(what, c.name());
        };
        pressChar(ui.window, '+');
        QCOMPARE(gridArea->property("computedColumns").toInt(), cols - 1);
        QString problem = heldGreen(first - 1, "first step");
        QVERIFY2(problem.isEmpty(), qPrintable(problem));
        // A second step before the first replacement arrived (rapid Ctrl+wheel, a pinch).
        pressChar(ui.window, '+');
        QCOMPARE(gridArea->property("computedColumns").toInt(), cols - 2);
        problem = heldGreen(first - 2, "second step");
        QVERIFY2(problem.isEmpty(), qPrintable(problem));

        // Released, the tile shows its new photo.
        QVERIFY(writeFile(release, "go"));
        ui.verifyTileRenderedColor(key(first - 2), isBluePixel, "replacement renders blue");
    }

    void gridZoomRetainsTextureWhileReplacementDecodePending() {
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        // Image.retainWhileLoading is Qt 6.8+; older Qt (still supported) simply doesn't retain.
        if (QLibraryInfo::version() < QVersionNumber(6, 8))
            QSKIP("Image.retainWhileLoading needs Qt 6.8");
        UiHarness ui;
        const QString green = ui.dir.filePath("green.png");
        const QString blue = ui.dir.filePath("blue.png");
        const QString release = ui.dir.filePath("release");
        const QString mock = ui.dir.filePath("zoom-delayed-sync");
        QVERIFY(saveSolidPng(green, QColor("#208050")));
        QVERIFY(saveSolidPng(blue, QColor("#2050d0")));
        const QByteArray script = QByteArray(
            "#!/usr/bin/env python3\nimport json, os, shutil, sys, time\nfrom pathlib import Path\n"
            "args=sys.argv[1:]\ncache=Path(args[args.index('--cache-dir')+1])\n"
            "blue, release = ") + QStringLiteral("'%1', '%2'\n").arg(blue, release).toUtf8() + QByteArray(
            "for line in sys.stdin:\n"
            "    msg=json.loads(line)\n"
            "    if msg.get('cmd')=='auth_resume':\n"
            "        print(json.dumps({'event':'auth_state','state':'authenticated'}),flush=True)\n"
            "    elif msg.get('cmd')=='fetch_assets' and msg.get('tier')=='thumb':\n"
            "        while not os.path.exists(release): time.sleep(0.01)\n"
            "        for aid in msg.get('asset_ids',[]):\n"
            "            rel='thumbs/test/'+aid+'.png'\n"
            "            target=cache/rel\n"
            "            target.parent.mkdir(parents=True,exist_ok=True)\n"
            "            shutil.copy(blue,str(target)+'.tmp')\n"
            "            os.replace(str(target)+'.tmp',target)\n"
            "            print(json.dumps({'event':'asset_ready','asset_id':aid,'tier':'thumb','rel_path':rel,'cache_key':'t-'+aid}),flush=True)\n"
            "    elif msg.get('cmd')=='shutdown': break\n");
        QVERIFY(writeFile(mock, script));
        QVERIFY(QFile::setPermissions(mock, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner));

        QString cachedThumbPath;
        const auto seed = [&green, &cachedThumbPath](const QString &data, const QString &root) {
            chitra::CatalogDb db(QDir(data).filePath("catalog.db"));
            if (!db.open())
                return false;
            chitra::SourceInfo src;
            src.sourceId = "icloud";
            src.kind = "icloud";
            src.label = "iCloud Photos";
            src.configJson = "{}";
            if (!db.upsertSource(src))
                return false;
            chitra::LightAsset a;
            a.sourceId = src.sourceId;
            a.assetId = "hold-0";
            a.filename = "hold-0.png";
            a.localDay = 20261215;
            a.captureEpochMs = 1797336000000LL;
            a.width = 96;
            a.height = 72;
            a.thumbChecksum = "t-hold-0";
            if (!fixtures::seedAssets(db, src.sourceId, {a}))
                return false;
            QFile gf(green);
            if (!gf.open(QIODevice::ReadOnly))
                return false;
            chitra::CacheManager cache(&db, QDir(root).filePath("cache"));
            cachedThumbPath = cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", gf.readAll());
            return !cachedThumbPath.isEmpty();
        };

        QVERIFY(ui.init("grid-zoom-retain-texture", "en", false, seed, mock, true));
        auto *gridArea = named(ui.root, "gridArea");
        QVERIFY(gridArea);
        ui.verifyTileRenderedColor("icloud|hold-0", isGreenPixel, "initial tile renders green");
        auto *tile = ui.visibleTile("icloud|hold-0");
        QVERIFY(tile);
        auto *sharp = named(tile, "tileThumbnail");
        QVERIFY(sharp);
        QVERIFY(sharp->property("hasRetainWhileLoading").toBool());

        // Remove the cached disk file so the next settled decode bucket must fetch from the
        // mocked sidecar and stays held in Image.Loading until `release` is written.
        const int initialBucket = gridArea->property("settledDecodePixels").toInt();
        QVERIFY(QFile::remove(cachedThumbPath));

        // Zoom in until targetDecodePixels crosses into a larger bucket.
        for (int i = 0; i < 4 && gridArea->property("targetDecodePixels").toInt() == initialBucket; ++i)
            pressChar(ui.window, '+');
        QVERIFY(gridArea->property("targetDecodePixels").toInt() > initialBucket);
        // Decode bucket stays frozen while zoom settle animation is busy, then upgrades.
        QTRY_VERIFY(gridArea->property("settledDecodePixels").toInt() > initialBucket);
        auto currentSharp = [&]() -> QQuickItem * {
            QQuickItem *t = ui.visibleTile("icloud|hold-0");
            return t ? named(t, "tileThumbnail") : nullptr;
        };
        QTRY_VERIFY(currentSharp() != nullptr && currentSharp()->property("status").toInt() == 2); // Image.Loading (held by sidecar)
        QVERIFY(qFuzzyCompare(currentSharp()->opacity(), 1.0));

        // Directly grab intermediate rendered frames while replacement decode is still pending:
        // retained green pixels must remain on screen with zero blank flash.
        for (int f = 0; f < 3; ++f) {
            ui.window->update();
            const QImage frame = grabScene(ui.window);
            QVERIFY(!frame.isNull());
            QPointer<QQuickItem> curTile = ui.visibleTile("icloud|hold-0");
            QPointer<QQuickItem> curSharp = curTile ? named(curTile, "tileThumbnail") : nullptr;
            QVERIFY(curTile && curSharp);
            const QPointF center = curTile->mapToScene(QPointF(curTile->width() / 2, curTile->height() / 2));
            const QPoint px = (center * frame.devicePixelRatio()).toPoint();
            QVERIFY(frame.rect().contains(px));
            const QColor c = frame.pixelColor(px);
            QVERIFY2(isGreenPixel(c), qPrintable(QString("Blank flash on frame %1: %2 (status=%3)")
                .arg(f).arg(c.name()).arg(curSharp->property("status").toInt())));
            QCOMPARE(curSharp->property("status").toInt(), 2);
        }

        // Release the held replacement decode and verify clean transition to the new blue pixels.
        QVERIFY(writeFile(release, "go"));
        ui.verifyTileRenderedColor("icloud|hold-0", isBluePixel, "replacement decode finishes cleanly");
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void gridTouchpadPinchAndContinuousGranularityZoom() {
        if (!isOffscreenPlatform())
            QSKIP("Window sizes are owned by the compositor on a live session");
        UiHarness ui;
        QVERIFY(ui.init("grid-pinch-granularity", "en", false, seedMultiYearCatalog));
        auto *gridArea = named(ui.root, "gridArea");
        auto *gridList = named(ui.root, "gridList");
        auto *hud = named(ui.root, "gridZoomHud");
        QVERIFY(gridArea && gridList && hud);

        // Jump to March 2019 (red fixture tiles) so we verify focal anchoring and rendered pixels.
        auto *march = ui.scrollScrubberToMonth(2019, 3);
        QVERIFY(march);
        click(ui.window, march);
        QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0") != nullptr);
        QTRY_VERIFY(!gridList->property("moving").toBool());
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "March 2019 before pinch");

        const QPointF center = gridArea->mapToScene(QPointF(gridArea->width() * 0.45, gridArea->height() * 0.45));
        const QPointF globalCenter = ui.window->mapToGlobal(center);
        InputClock clock;
        QVERIFY(clock.drive(gridList->findChild<QObject *>("gridWheelScroller")));
        const int initialCols = gridArea->property("computedColumns").toInt();
        auto sendGesture = [&](Qt::NativeGestureType type, qreal value) {
            QNativeGestureEvent event(type, waylandSeatDevice(), 2, center, center, globalCenter, value, QPointF());
            event.setTimestamp(QTest::lastMouseTimestamp += 8);
            QCoreApplication::sendEvent(ui.window, &event);
        };

        // A jump made right after a touchpad scroll (the timeline, a key) is not stray
        // input: a pinch that follows must not roll the view back from it.
        {
            touchpadScroll(ui.window, center, -240, 2, 0);
            const qreal jumped = gridList->property("contentY").toReal() + 400.0;
            gridList->setProperty("contentY", jumped);
            sendGesture(Qt::BeginNativeGesture, 0);
            sendGesture(Qt::EndNativeGesture, 0);
            QVERIFY2(qAbs(gridList->property("contentY").toReal() - jumped) < 2.0,
                     "a pinch must not undo a jump made after the stray scroll");
            QTRY_VERIFY(!gridArea->property("zoomBusy").toBool());
            click(ui.window, march);
            QTRY_VERIFY(ui.visibleTile("icloud|2019-03-0") != nullptr);
            QTRY_VERIFY(!gridList->property("moving").toBool());
            clock.advance(300); // past the stray-scroll window
        }
        const qreal preScrollY = gridList->property("contentY").toReal();

        // Simulate Wayland/libinput emitting two stray two-finger ScrollUpdate events right before
        // BeginNativeGesture: verify the stray scroll moves the list, and BeginNativeGesture alone
        // restores preScrollY before any scale-driven reflow happens.
        touchpadScroll(ui.window, center, -240, 2, 0);
        QVERIFY2(gridList->property("contentY").toReal() > preScrollY + 10.0,
                 "Stray pre-pinch scroll should move the list before pinch begins");

        sendGesture(Qt::BeginNativeGesture, 0);
        QTRY_VERIFY2(qAbs(gridList->property("contentY").toReal() - preScrollY) < 2.0,
                     "BeginNativeGesture must roll back stray pre-pinch touchpad scroll");

        // Monotonic positive-only pinch must never bounce backward (columns never increase).
        int prevCols = initialCols;
        for (int i = 0; i < 16; ++i) {
            sendGesture(Qt::ZoomNativeGesture, 0.03);
            const int curCols = gridArea->property("computedColumns").toInt();
            QVERIFY2(curCols <= prevCols,
                     qPrintable(QString("Non-monotonic pinch step %1: %2 -> %3").arg(i).arg(prevCols).arg(curCols)));
            prevCols = curCols;
        }
        sendGesture(Qt::EndNativeGesture, 0);
        QTRY_VERIFY(gridArea->property("computedColumns").toInt() < initialCols);
        QTRY_VERIFY(qAbs(gridArea->property("visualScale").toReal() - 1.0) < 0.01);
        ui.verifyTileRenderedColor("icloud|2019-03-0", isRedPixel, "March 2019 anchored after pinch in");
        // Transient HUD dismisses itself after pinch ends.
        QTRY_VERIFY_WITH_TIMEOUT(!gridArea->property("zoomHudVisible").toBool(), 3000);

        // Continuous pinch out past the densest tile limit crosses into Months, then Years!
        for (int burst = 0; burst < 6 && ui.backend->gridGranularity() == QString("days"); ++burst)
            touchpadPinch(ui.window, center, QList<qreal>(12, -0.05));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("months"));
        QTRY_VERIFY(named(ui.root, "monthsList") != nullptr && named(ui.root, "monthsList")->isVisible());

        // Pinch out again in Months crosses into Years.
        touchpadPinch(ui.window, center, QList<qreal>(10, -0.04));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("years"));
        QTRY_VERIFY(named(ui.root, "yearsList") != nullptr && named(ui.root, "yearsList")->isVisible());

        // Responsive Years & Months sizing on wide window: Years switches to 2 columns,
        // preserves the requested second-column year (2019) as active, and keeps it across repacks.
        ui.window->resize(QSize(1500, 900));
        auto *compressed = named(ui.root, "compressedViewsLoader");
        QVERIFY(compressed);
        QTRY_VERIFY(compressed->property("item").value<QObject *>() != nullptr);
        QObject *compItem = compressed->property("item").value<QObject *>();
        QTRY_COMPARE(compItem->property("yearColumns").toInt(), 2);
        QVERIFY(compItem->property("yearCardHeight").toInt() >= 210);

        // 2019 sits in the second column of a 2-up year row (2026..2018 -> [2026,2025], [2024,2023], [2022,2021], [2020,2019]).
        QMetaObject::invokeMethod(compItem, "scrollToYear", Q_ARG(QVariant, 2019));
        QTRY_COMPARE(gridArea->property("activeYear").toInt(), 2019);

        // Resizing down to 1-column Years and back to 2-column preserves 2019 instead of jumping to the top.
        ui.window->resize(QSize(920, 740));
        QTRY_COMPARE(compItem->property("yearColumns").toInt(), 1);
        QTRY_COMPARE(gridArea->property("activeYear").toInt(), 2019);
        ui.window->resize(QSize(1500, 900));
        QTRY_COMPARE(compItem->property("yearColumns").toInt(), 2);
        QTRY_COMPARE(gridArea->property("activeYear").toInt(), 2019);

        // Scrolling by hand releases the pin: the active year follows the view again even
        // while 2019's row is still partly on screen.
        auto *yearsList = named(ui.root, "yearsList");
        QVERIFY(yearsList);
        // Let the repack's restore finish first: it scrolls to 2019 and pins it again.
        QTRY_COMPARE(compItem->property("syncedYearColumns").toInt(), 2);
        QTRY_VERIFY(!yearsList->property("moving").toBool());
        waylandWheel(ui.window, yearsList, 1);
        QTRY_VERIFY(!yearsList->property("moving").toBool() && compItem->property("pinnedActiveYear").toInt() == 0);
        // 2019 is a second-column year: only the pin makes it active.
        QTRY_VERIFY(gridArea->property("activeYear").toInt() != 2019);

        // Pinch back in from Years -> Months -> Days.
        const QPointF wideCenter = gridArea->mapToScene(QPointF(gridArea->width() * 0.45, gridArea->height() * 0.45));
        touchpadPinch(ui.window, wideCenter, QList<qreal>(10, 0.04));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("months"));
        QTRY_VERIFY(compItem->property("monthCardHeight").toInt() > 152);

        touchpadPinch(ui.window, wideCenter, QList<qreal>(10, 0.04));
        QTRY_COMPARE(ui.backend->gridGranularity(), QString("days"));
        QTRY_VERIFY(gridList->isVisible());
        QTRY_VERIFY(qAbs(gridArea->property("visualScale").toReal() - 1.0) < 0.01);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #465: "/" and Enter search; the grid stays until the photos are here, then shows them best
    // first, and Escape goes back to the place the search began at.
    void searchShowsRankedPhotosAndEscapeReturns() {
        UiHarness ui;
        QVERIFY(ui.init("search-ranked", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({"2019-03-2", "2026-12-0", "2018-01-5"});
        worker.hold(true);
        auto *grid = named(ui.root, "gridList");
        auto *count = named(ui.root, "photoCountLabel");
        auto *rail = named(ui.root, "scrubberRail");
        QTRY_VERIFY_WITH_TIMEOUT(rail->isVisible(), kWorkerMs);
        auto *loader = named(ui.root, "searchFieldLoader");
        QVERIFY(!loader->property("active").toBool()); // nothing of it is loaded until it's used
        QVERIFY(!ui.backend->findChild<chitra::SearchController *>());
        QVERIFY(!ui.backend->findChild<chitra::PeopleController *>());

        ui.backend->setFocusedIndex(300);
        QVERIFY(QMetaObject::invokeMethod(grid, "positionViewAtIndex", Q_ARG(int, ui.backend->rowModel()->rowForAssetIndex(300)), Q_ARG(int, 0)));
        QTRY_VERIFY_WITH_TIMEOUT(grid->property("contentY").toReal() > 1000, kWorkerMs);
        QTest::qWait(200); // the grid has told where it is (viewportPrioTimer)
        settle(ui.window);
        const qreal before = grid->property("contentY").toReal();
        const auto topRow = [&] {
            int row = -1;
            QMetaObject::invokeMethod(grid, "indexAt", Q_RETURN_ARG(int, row), Q_ARG(qreal, 5.0),
                                      Q_ARG(qreal, grid->property("contentY").toReal() + 1));
            return row;
        };
        const int top = topRow();
        QVERIFY(top > 0);

        pressChar(ui.window, '/');
        auto *input = named(ui.root, "searchInput");
        QVERIFY(input && input->hasActiveFocus());
        typeText(ui.window, "quiet dogs"); // Q and D are shortcuts elsewhere
        QCOMPARE(input->property("text").toString(), QString("quiet dogs"));
        QCOMPARE(worker.asked().size(), 0); // not while typing
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        QVERIFY(named(ui.root, "searchIcon")->property("running").toBool());
        QCOMPARE(grid->property("contentY").toReal(), before);
        QCOMPARE(ui.backend->totalCount(), 648);
        QCOMPARE(ui.backend->activeView(), QString("all"));

        const auto edges = [&] { // where the photos start, and the field ends
            auto *box = named(ui.root, "searchBox");
            return QPointF(box->mapToScene(QPointF(box->width(), 0)).x(), named(ui.root, "gridArea")->mapToScene(QPointF()).y());
        };
        const QPointF edgesBefore = edges();
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.visibleTile("icloud|2019-03-2"), kWorkerMs);
        settle(ui.window);
        const QStringList order{"icloud|2019-03-2", "icloud|2026-12-0", "icloud|2018-01-5"};
        qreal x = -1;
        for (const QString &key : order) { // left to right, in one row without day headers
            auto *tile = ui.visibleTile(key);
            QVERIFY2(tile, qPrintable(key));
            QVERIFY(tile->mapToScene(QPointF()).x() > x);
            QCOMPARE(tile->mapToScene(QPointF()).y(), ui.visibleTile(order.first())->mapToScene(QPointF()).y());
            x = tile->mapToScene(QPointF()).x();
        }
        QVERIFY(!rail->isVisible());
        QCOMPARE(count->property("text").toString(), QString("3 photos"));
        QCOMPARE(named(ui.root, "viewHeading")->property("text").toString(), QString("Search"));
        // Nothing to switch between, and nothing moves for it.
        auto *switcher = named(ui.root, "granularitySwitcher");
        QVERIFY(switcher && !switcher->isEnabled());
        QCOMPARE(edges(), edgesBefore);
        QVERIFY(!input->hasActiveFocus()); // the keys are the grid's now
        ui.snapshot("results");
        pressChar(ui.window, '1');
        QCOMPARE(ui.backend->gridGranularity(), QString("all"));

        // The viewer steps in the order shown, and its Escape comes back to the results.
        click(ui.window, ui.visibleTile(order.first()));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->viewerOpen(), kWorkerMs);
        pressChar(ui.window, '/'); // not here
        QVERIFY(!input->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Right);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->viewerAsset().value("compositeKey").toString(), order[1], kWorkerMs);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->viewerOpen(), kWorkerMs);
        QCOMPARE(ui.backend->activeView(), QString("search"));

        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QCOMPARE(ui.backend->totalCount(), 648);
        QCOMPARE(ui.backend->focusedIndex(), 300);
        QVERIFY(input->property("text").toString().isEmpty());
        QTest::qWait(200);
        QVERIFY2(top - topRow() == 0 || top - topRow() == 1, // the day's heading shows with its first row
                 qPrintable(QStringLiteral("%1, was %2").arg(topRow()).arg(top)));
        QTRY_VERIFY_WITH_TIMEOUT(rail->isVisible(), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.hasVisibleLibraryFocus(), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Escape stops the first search also once a click has taken the keyboard out of the field.
    void searchIsStoppedByEscapeFromTheGrid() {
        UiHarness ui;
        QVERIFY(ui.init("search-stop", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({"2019-03-2"});
        worker.hold(true);
        pressChar(ui.window, '/');
        typeText(ui.window, "dogs");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        click(ui.window, ui.visibleTile("icloud|2026-12-1"));
        QVERIFY(!named(ui.root, "searchInput")->hasActiveFocus());
        QVERIFY(ui.backend->search()->isRunning());
        pressKey(ui.window, Qt::Key_Escape);
        QVERIFY(!ui.backend->search()->isRunning());
        QTRY_COMPARE_WITH_TIMEOUT(worker.stopped(), 1, kWorkerMs);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QCOMPARE(ui.backend->totalCount(), 648);
        QVERIFY(named(ui.root, "searchInput")->property("text").toString().isEmpty());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void searchChipsByKeyboardAndMouse() {
        UiHarness ui;
        QVERIFY(ui.init("search-chips", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        const auto chips = [&] { return named(ui.root, "searchChips")->property("count").toInt(); };
        const auto text = [&] { return named(ui.root, "searchInput")->property("text").toString(); };

        // A date alone: its days, with the timeline.
        pressKey(ui.window, Qt::Key_F, Qt::ControlModifier);
        typeText(ui.window, "march 2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 6, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.visibleTile("icloud|2019-03-0"), kWorkerMs);
        QCOMPARE(ui.backend->gridGranularity(), QString("days"));
        QTRY_COMPARE_WITH_TIMEOUT(chips(), 1, kWorkerMs);
        QVERIFY(text().isEmpty());
        auto *chip = named(ui.root, "searchChip0");
        QCOMPARE(QAccessible::queryAccessibleInterface(chip)->text(QAccessible::Name), QString("Date: March 2019"));

        // Text in photos as well.
        worker.find({"2019-03-1", "2019-04-1"});
        pressChar(ui.window, '/');
        typeText(ui.window, "\"exit\"");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 1, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(chips(), 2, kWorkerMs);
        ui.snapshot("chips");

        // By mouse: the date goes, and what is left is searched for.
        click(ui.window, named(ui.root, "searchChipRemove0"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 2, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(chips(), 1, kWorkerMs);

        // Backspace: back to its words, to edit; then to nothing, which ends the search.
        pressChar(ui.window, '/');
        pressKey(ui.window, Qt::Key_Backspace);
        QTRY_COMPARE_WITH_TIMEOUT(chips(), 0, kWorkerMs);
        QCOMPARE(text(), QString("\"exit\""));
        pressKey(ui.window, Qt::Key_A, Qt::ControlModifier);
        pressKey(ui.window, Qt::Key_Backspace);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        QCOMPARE(ui.backend->totalCount(), 648);

        // By keyboard: Shift+Tab to a chip's button.
        pressChar(ui.window, '/');
        typeText(ui.window, "2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 72, kWorkerMs);
        pressChar(ui.window, '/');
        pressKey(ui.window, Qt::Key_Backtab, Qt::ShiftModifier);
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchChipRemove0")->hasActiveFocus(), kWorkerMs);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);

        // In Places both keys go to its own field.
        pressChar(ui.window, 'P');
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("map"), kWorkerMs);
        QQuickItem *places = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((places = named(ui.root, "mapSearchInput")) && places->isVisible(), kWorkerMs);
        pressChar(ui.window, '/');
        QTRY_VERIFY_WITH_TIMEOUT(places->hasActiveFocus(), kWorkerMs);
        QVERIFY(places->property("text").toString().isEmpty());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // So that Recently Added shows them all.
    static bool makeAllRecent(const QString &dataDir) {
        return execCatalog(dataDir, qPrintable(QStringLiteral("UPDATE assets SET added_epoch_ms = %1;").arg(QDateTime::currentMSecsSinceEpoch() - 1000)));
    }

    // #478: whoever goes elsewhere while the field has the keyboard, typing or waiting for a search,
    // has the keys for what is there then.
    void leavingTheSearchFieldHandsOverTheKeyboard_data() {
        QTest::addColumn<QString>("to");
        QTest::addColumn<bool>("running");
        for (const char *to : {"navFavorites", "navRecent", "navAll", "navPeople", "rail", "show"}) {
            QTest::addRow("%s, typing", to) << to << false;
            QTest::addRow("%s, searching", to) << to << true;
        }
    }
    void leavingTheSearchFieldHandsOverTheKeyboard() {
        QFETCH(QString, to);
        QFETCH(bool, running);
        UiHarness ui;
        QVERIFY(ui.init("search-left", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedPeopleCatalog(dataDir, rootDir) && makeAllRecent(dataDir)
                && execCatalog(dataDir, "UPDATE assets SET is_favorite = 1;");
        }));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.people(peopleCounts());
        worker.find({"2019-03-2"});
        worker.hold(running);
        pressChar(ui.window, '/');
        auto *input = named(ui.root, "searchInput");
        QTRY_VERIFY(input && input->hasActiveFocus());
        typeText(ui.window, "dogs");
        if (running) {
            pressKey(ui.window, Qt::Key_Return);
            QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        }
        QVERIFY(input->hasActiveFocus());
        if (to == "show") {
            ui.backend->openViewerForKeys({"icloud|2026-12-3"});
            QTRY_VERIFY_WITH_TIMEOUT(!input->hasActiveFocus(), kWorkerMs);
            QVERIFY(ui.backend->viewerOpen());
            pressKey(ui.window, Qt::Key_Escape);
            QVERIFY(!ui.backend->viewerOpen());
        } else if (to == "rail") {
            auto *march = ui.scrollScrubberToMonth(2019, 3);
            QVERIFY(march);
            click(ui.window, march);
            QTRY_VERIFY_WITH_TIMEOUT(ui.visibleTile("icloud|2019-03-0"), kWorkerMs);
            QTRY_VERIFY_WITH_TIMEOUT(!input->hasActiveFocus(), kWorkerMs);
        } else {
            click(ui.window, named(ui.root, qPrintable(to)));
            worker.hold(false); // for the question of People
            QTRY_VERIFY_WITH_TIMEOUT(!input->hasActiveFocus(), kWorkerMs);
        }
        QVERIFY(!ui.backend->search()->isRunning());
        if (to == "navPeople") {
            QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("people"), kWorkerMs);
            QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "peopleGrid") && named(ui.root, "peopleGrid")->hasActiveFocus(), kWorkerMs);
        } else {
            QTRY_VERIFY_WITH_TIMEOUT(ui.backend->totalCount() > 0, kWorkerMs);
            settle(ui.window);
            const int focused = ui.backend->focusedIndex();
            pressKey(ui.window, Qt::Key_Right);
            QTRY_COMPARE_WITH_TIMEOUT(ui.backend->focusedIndex(), qMax(0, focused) + 1, kWorkerMs);
        }
        if (to == "navFavorites" || to == "navRecent" || to == "navPeople") {
            QTest::keyClick(ui.window, Qt::Key_Left, Qt::AltModifier);
            QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        }
        ui.warnings.removeIf([](const QString &line) { return line.contains("image://face/crop-lost"); }); // its file is gone
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The clear button empties the field to type in it again: that isn't going elsewhere.
    void clearingTheSearchKeepsTheKeyboard() {
        UiHarness ui;
        QVERIFY(ui.init("search-clear", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        pressChar(ui.window, '/');
        typeText(ui.window, "2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        settle(ui.window);
        click(ui.window, named(ui.root, "searchClearButton"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 648, kWorkerMs);
        settle(ui.window);
        typeText(ui.window, "dogs");
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString("dogs"));
    }

    // The same with another search on its way, which clearing ends too.
    void clearingTheSearchWhileAnotherRunsKeepsTheKeyboard() {
        UiHarness ui;
        QVERIFY(ui.init("search-clear-running", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.makeIndex();
        pressChar(ui.window, '/');
        typeText(ui.window, "2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        settle(ui.window);
        worker.hold(true);
        pressChar(ui.window, '/');
        typeText(ui.window, " dogs");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->search()->isRunning(), kWorkerMs);
        click(ui.window, named(ui.root, "searchClearButton"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 648, kWorkerMs);
        settle(ui.window);
        typeText(ui.window, "cats");
        QCOMPARE(named(ui.root, "searchInput")->property("text").toString(), QString("cats"));
    }

    // #478: the exact place, known only once its photo has loaded, doesn't pull back a grid that was
    // scrolled in the meantime.
    void aLatePlaceLeavesAScrolledGridAlone() {
        UiHarness ui;
        QVERIFY(ui.init("late-place", "en", false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        auto *grid = named(ui.root, "gridList");
        const auto top = [&] {
            int row = -1;
            QMetaObject::invokeMethod(grid, "indexAt", Q_RETURN_ARG(int, row), Q_ARG(qreal, 16.0),
                                      Q_ARG(qreal, grid->property("contentY").toReal() + 8));
            return row;
        };
        emit ui.backend->navigationPositionRequested(20, 0, 0, false, 0);
        settle(ui.window);
        QCOMPARE(top(), 20);
        emit ui.backend->navigationPositionRequested(22, 0, 0, false, 0, true);
        settle(ui.window);
        QCOMPARE(top(), 22);
        wheel(ui.window, grid, 120);
        QTRY_VERIFY(top() < 22);
        emit ui.backend->navigationPositionRequested(24, 0, 0, false, 0, true);
        settle(ui.window);
        QVERIFY(top() < 22);
    }

    // #478: Escape after a search puts the grid back to the pixel, also with a row half scrolled out.
    void escapeRestoresTheScrollOffset_data() {
        QTest::addColumn<QString>("view");
        QTest::addColumn<QString>("mode");
        QTest::addColumn<int>("past"); // pixels scrolled on after the keys
        for (const char *mode : {"days", "all"}) {
            for (int past : {0, 37, 90}) {
                QTest::addRow("all photos, %s, %d", mode, past) << "all" << mode << past;
                QTest::addRow("recent, %s, %d", mode, past) << "recent" << mode << past;
            }
        }
    }
    void escapeRestoresTheScrollOffset() {
        QFETCH(QString, view);
        QFETCH(QString, mode);
        QFETCH(int, past);
        UiHarness ui;
        QVERIFY(ui.init("search-offset", "en", false, [](const QString &dataDir, const QString &rootDir) {
            return seedMultiYearCatalog(dataDir, rootDir) && makeAllRecent(dataDir);
        }));
        ui.backend->setGridGranularity(mode);
        ui.backend->setView(view);
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        auto *grid = named(ui.root, "gridList");
        QTRY_VERIFY(ui.visibleTile("icloud|2026-12-0"));
        SearchWorker worker(ui.dir.filePath("data"));
        pressKey(ui.window, Qt::Key_PageDown);
        pressKey(ui.window, Qt::Key_PageDown);
        pressKey(ui.window, Qt::Key_Right);
        settle(ui.window);
        grid->setProperty("contentY", grid->property("contentY").toReal() + past);
        settle(ui.window);
        const int focused = ui.backend->focusedIndex();
        // contentY itself may be counted from elsewhere after the photos were replaced.
        const auto place = [&] {
            auto *tile = ui.visibleTile(ui.backend->rowModel()->compositeKeyAt(focused));
            return tile ? tile->mapToItem(grid, QPointF()) : QPointF(-1e6, -1e6);
        };
        const QPointF before = place();
        QVERIFY(before.y() > -1000 && !grid->property("atYBeginning").toBool());
        pressChar(ui.window, '/');
        typeText(ui.window, "2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->totalCount() > 0 && ui.backend->totalCount() < 648, kWorkerMs);
        settle(ui.window);
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->activeView(), view);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 648, kWorkerMs);
        settle(ui.window);
        QCOMPARE(ui.backend->focusedIndex(), focused);
        QCOMPARE(place(), before);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void searchSaysWhyThereAreNoPhotos_data() {
        QTest::addColumn<QString>("code");
        QTest::addColumn<QString>("heading");
        QTest::addColumn<bool>("command");
        QTest::newRow("no index") << "index_missing" << "Search isn\u2019t set up yet" << true;
        QTest::newRow("faces not looked for") << "faces_missing" << "Your photos haven\u2019t been checked for faces yet" << true;
        QTest::newRow("nothing found") << "" << "No photos match" << false;
        QTest::newRow("failed") << "internal" << "The search didn\u2019t work" << false;
    }
    void searchSaysWhyThereAreNoPhotos() {
        QFETCH(QString, code);
        QFETCH(QString, heading);
        QFETCH(bool, command);
        UiHarness ui;
        QVERIFY(ui.init("search-state", "en", true, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        if (code.isEmpty())
            worker.find({});
        else
            worker.fail(code, 70);
        pressChar(ui.window, '/');
        typeText(ui.window, "dogs");
        pressKey(ui.window, Qt::Key_Return);
        QQuickItem *title = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((title = named(ui.root, "searchStateTitle")) && title->isVisible(), kWorkerMs);
        QCOMPARE(title->property("text").toString(), heading);
        QVERIFY(!named(ui.root, "emptyState")->isVisible());
        QCOMPARE(named(ui.root, "photoCountLabel")->isVisible(), code.isEmpty());
        settle(ui.window);
        ui.snapshot("state-" + (code.isEmpty() ? QString("none") : code));
        auto *copy = named(ui.root, "searchStateCopy");
        QCOMPARE(copy && copy->isVisible(), command);
        if (command) {
            click(ui.window, copy);
            QCOMPARE(QGuiApplication::clipboard()->text(), QString("chitra index"));
        }
        // The log, by keyboard from the field, where D is a letter.
        auto *diagnostics = named(ui.root, "searchStateDiagnostics");
        QCOMPARE(diagnostics && diagnostics->isVisible(), code == "internal");
        if (code == "internal") {
            for (int i = 0; i < 20 && !diagnostics->hasActiveFocus(); ++i)
                pressKey(ui.window, Qt::Key_Tab);
            QVERIFY(diagnostics->hasActiveFocus());
            pressKey(ui.window, Qt::Key_Return);
            auto *dialog = ui.engine.rootObjects().constFirst()->findChild<QObject *>("debugDialog");
            QTRY_VERIFY_WITH_TIMEOUT(dialog && dialog->property("opened").toBool(), kWorkerMs);
            pressKey(ui.window, Qt::Key_Escape);
            QTRY_VERIFY_WITH_TIMEOUT(!dialog->property("visible").toBool(), kWorkerMs);
            pressChar(ui.window, '/');
        }
        // The field keeps the keyboard, to change the search or leave it.
        QVERIFY(named(ui.root, "searchInput")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QCOMPARE(ui.backend->totalCount(), 648);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #478: opened from People, a person without photos leads back there, and there is nothing to reword.
    void aPersonWithoutPhotosSaysWhereEscapeGoes_data() {
        QTest::addColumn<QString>("code");
        QTest::addColumn<QString>("heading");
        QTest::addColumn<QString>("explanation");
        QTest::newRow("none found") << "" << "No photos match" << "Chitra didn\u2019t recognize John Adams in any photo it has looked at.";
        QTest::newRow("no picture") << "no_face_crops" << "Can\u2019t recognize John Adams yet"
                                    << "Chitra goes by the pictures of a face that iCloud keeps, and has none here. They arrive as your library syncs.";
    }
    void aPersonWithoutPhotosSaysWhereEscapeGoes() {
        QFETCH(QString, code);
        QFETCH(QString, heading);
        QFETCH(QString, explanation);
        UiHarness ui;
        QVERIFY(ui.init("person-none", "en", true, seedPeopleCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.people(peopleCounts(), 600, 648);
        code.isEmpty() ? worker.find({}) : worker.fail(code, 70);
        const auto text = [&](const char *name) {
            auto *item = named(ui.root, name);
            return item && item->isVisible() ? item->property("text").toString() : QString();
        };
        click(ui.window, named(ui.root, "navPeople"));
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "person_p-adams"), kWorkerMs);
        settle(ui.window);
        click(ui.window, named(ui.root, "person_p-adams"));
        QTRY_COMPARE_WITH_TIMEOUT(text("searchStateTitle"), heading, kWorkerMs);
        QCOMPARE(text("searchStateText"), explanation);
        QCOMPARE(text("searchStateEscape"), QString("Press Esc to go back to People."));
        settle(ui.window);
        ui.snapshot(code.isEmpty() ? "none" : "no-picture");
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("people"), kWorkerMs);

        // From the photos the same search leads back to them, and more words can be taken away.
        click(ui.window, named(ui.root, "navAll"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        pressChar(ui.window, '/');
        typeText(ui.window, "john adams dogs");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(text("searchStateEscape"), QString("Press Esc to go back to your photos."), kWorkerMs);
        if (code.isEmpty())
            QCOMPARE(text("searchStateText"), QString("Try other words, or remove a part of the search."));
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        ui.warnings.removeIf([](const QString &line) { return line.contains("image://face/crop-lost"); }); // its file is gone
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #478: offline, what is on this computer can be looked at all the same, and the sheet says what isn't.
    void moreOfThisComputersPhotosOffline() {
        UiHarness ui;
        QVERIFY(ui.init("index-more-local", "en", true, seedPeopleCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.people(peopleCounts(), 600, 648);
        worker.status({{"index", "ok"}, {"provider", "cuda"}, {"gpu_runtime_downloaded", true}, {"pending", 3},
                       {"faces", QJsonObject{{"waiting", 7000}, {"needs_larger", 7000}}}});
        worker.build({});
        click(ui.window, named(ui.root, "navPeople"));
        QQuickItem *button = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((button = named(ui.root, "peopleIndexButton")) && button->isVisible(), kWorkerMs);
        settle(ui.window);
        click(ui.window, button);
        auto *dialog = ui.window->findChild<QObject *>("indexDialog");
        QTRY_VERIFY_WITH_TIMEOUT(dialog->property("opened").toBool(), kWorkerMs);
        auto *sheet = dialog->property("contentItem").value<QQuickItem *>();
        QTRY_VERIFY_WITH_TIMEOUT(named(sheet, "indexSheetOffline"), kWorkerMs);
        QCOMPARE(named(sheet, "indexSheetOffline")->property("text").toString(),
                 QString("It downloads no photos this time, because iCloud is offline or signed out."));
        QVERIFY(named(sheet, "indexSheetWhat"));
        QVERIFY(!named(sheet, "indexSheetFetch") && !named(sheet, "indexSheetLeft"));
        QVERIFY(!named(sheet, "indexSheetGpu")); // what the graphics card needs is here
        QTRY_VERIFY_WITH_TIMEOUT(named(sheet, "indexStartButton")->hasActiveFocus(), kWorkerMs);
        settle(ui.window);
        ui.snapshot("sheet");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->noticeMessage(),
                                  QString("Chitra looked at the photos on this computer, but iCloud is offline or signed out."), kWorkerMs);
        QCOMPARE(ui.backend->errorMessage(), QString());
        QVERIFY(worker.asked().contains("index --json"));
        ui.warnings.removeIf([](const QString &line) { return line.contains("image://face/crop-lost"); }); // its file is gone
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // How many photos seedPeopleCatalog's people are in: John Adams in most, the Qs in ever fewer.
    static QMap<QString, int> peopleCounts() {
        QMap<QString, int> counts{{"p-adams", 1200}, {"p-jefferson", 900}, {"p-washington", 1}, {"p-lost", -1}};
        for (int i = 1; i <= 16; ++i)
            counts.insert(QStringLiteral("q%1").arg(i, 2, 10, QLatin1Char('0')), 500 - i);
        return counts;
    }

    // Whether the round picture on screen is this fixture's face, by its colours at some points.
    static bool showsFace(UiHarness &ui, const QString &person, const QString &fixture) {
        auto *cell = named(ui.root, qPrintable("person_" + person));
        auto *face = cell ? named(cell, "face") : nullptr;
        const QImage frame = grabScene(ui.window), crop(CHITRA_SOURCE_DIR "/fixtures/portraits/crop-" + fixture + ".jpg");
        if (!face || frame.isNull() || crop.isNull())
            return false;
        const QImage small = crop.scaled(face->width(), face->width(), Qt::IgnoreAspectRatio, Qt::SmoothTransformation);
        const auto distance = [](const QColor &a, const QColor &b) {
            return qAbs(a.red() - b.red()) + qAbs(a.green() - b.green()) + qAbs(a.blue() - b.blue());
        };
        int off = 0;
        for (int x = 20; x < face->width() - 20; x += 8) {
            for (int y = 20; y < face->width() - 20; y += 8) {
                const QPointF at = face->mapToScene(QPointF(x, y)) * frame.devicePixelRatio();
                off += distance(frame.pixelColor(at.toPoint()), small.pixelColor(x, y)) > 60;
            }
        }
        const QPointF corner = face->mapToScene(QPointF(2, 2)) * frame.devicePixelRatio(); // the page shows there
        const QPointF beside = face->mapToScene(QPointF(-6, 2)) * frame.devicePixelRatio();
        return off <= 4 && distance(frame.pixelColor(corner.toPoint()), frame.pixelColor(beside.toPoint())) < 8;
    }

    // #466: People by keyboard. It appears once the numbers are known, a person's page is the
    // worker's photos by date, and going back is to the same place.
    void peopleByKeyboard() {
        UiHarness ui;
        QVERIFY(ui.init("people", "en", false, seedPeopleCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.people(peopleCounts(), 600, 648);
        worker.hold(true);
        auto *row = named(ui.root, "navPeople");
        QVERIFY(row && row->isVisible());
        QCOMPARE(row->property("count").toInt(), 20); // the pet is not one of them
        auto *loader = named(ui.root, "peopleLoader");
        QVERIFY(!loader->property("active").toBool()); // nothing of it is loaded until it's used

        ui.window->resize(1100, 700);
        settle(ui.window);
        click(ui.window, row);
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        QVERIFY(named(ui.root, "searchIcon")->property("running").toBool());
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QVERIFY(ui.visibleTile("icloud|2026-12-0"));
        QVERIFY(!loader->property("active").toBool());
        const auto searchBox = [&] {
            auto *box = named(ui.root, "searchBox");
            return box->mapRectToScene(QRectF(0, 0, box->width(), box->height()));
        };
        const QRectF boxBefore = searchBox();
        pressKey(ui.window, Qt::Key_Escape); // not now
        QTRY_COMPARE_WITH_TIMEOUT(worker.stopped(), 1, kWorkerMs);
        QVERIFY(!named(ui.root, "searchIcon")->property("running").toBool());
        row->forceActiveFocus(Qt::TabFocusReason);
        pressKey(ui.window, Qt::Key_Return); // by keyboard, too
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 2, kWorkerMs);
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("people"), kWorkerMs);
        auto *grid = named(ui.root, "peopleGrid");
        QVERIFY(grid && grid->isVisible());
        QTRY_VERIFY_WITH_TIMEOUT(grid->hasActiveFocus(), kWorkerMs);
        settle(ui.window);
        QVERIFY(!named(ui.root, "searchIcon")->property("running").toBool());
        QCOMPARE(searchBox().topRight(), boxBefore.topRight());
        QCOMPARE(named(ui.root, "viewHeading")->property("text").toString(), QString("People"));
        QVERIFY(!named(ui.root, "photoCountLabel")->isVisible());
        QVERIFY(!named(ui.root, "emptyState")->isVisible());
        QVERIFY(!named(ui.root, "scrubberRail")->isVisible());
        QCOMPARE(named(ui.root, "peopleNote")->property("text").toString(), QString("Faces checked in 600 of 648 photos so far"));
        const auto text = [&](const char *person, const char *part) {
            auto *cell = named(ui.root, qPrintable(QStringLiteral("person_%1").arg(person)));
            auto *item = cell ? named(cell, part) : nullptr;
            return item && item->isVisible() ? item->property("text").toString() : QString();
        };
        QCOMPARE(text("p-adams", "name"), QString("John Adams"));
        QCOMPARE(text("p-adams", "count"), QString("1,200 photos"));
        QVERIFY(!named(ui.root, "person_rex"));
        QTRY_VERIFY_WITH_TIMEOUT(showsFace(ui, "p-adams", "adams"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(showsFace(ui, "p-jefferson", "jefferson"), kWorkerMs);
        QVERIFY(!showsFace(ui, "p-adams", "jefferson"));
        QCOMPARE(text("p-adams", "initial"), QString());
        QCOMPARE(text("q01", "initial"), QString("Q")); // no picture
        ui.snapshot("grid");

        // Arrows, Home and End; the keys do nothing to the photos meanwhile.
        const auto current = [&] { return ui.backend->people()->property("focused").toString(); };
        const int columns = grid->property("columns").toInt();
        QVERIFY(columns > 2);
        pressKey(ui.window, Qt::Key_Right);
        QCOMPARE(current(), QString("p-jefferson"));
        pressKey(ui.window, Qt::Key_Left);
        pressKey(ui.window, Qt::Key_Left); // the first already
        QCOMPARE(current(), QString("p-adams"));
        pressKey(ui.window, Qt::Key_Down);
        QCOMPARE(current(), QStringLiteral("q%1").arg(columns - 1, 2, 10, QLatin1Char('0')));
        pressKey(ui.window, Qt::Key_Up);
        QCOMPARE(current(), QString("p-adams"));
        pressChar(ui.window, 'X');
        QCOMPARE(ui.backend->selectedCount(), 0);
        pressKey(ui.window, Qt::Key_End);
        QCOMPARE(current(), QString("p-lost")); // no number: last
        QTRY_VERIFY_WITH_TIMEOUT(grid->property("contentY").toReal() > 0, kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(text("p-lost", "initial"), QString("\u00c9"), kWorkerMs); // its file is gone
        QCOMPARE(text("p-lost", "count"), QString());
        pressKey(ui.window, Qt::Key_Left);
        QCOMPARE(current(), QString("p-washington"));
        QCOMPARE(text("p-washington", "count"), QString("1 photo"));
        QTRY_VERIFY_WITH_TIMEOUT(showsFace(ui, "p-washington", "washington"), kWorkerMs);
        const qreal scrolled = grid->property("contentY").toReal();
        auto *cell = named(ui.root, "person_p-washington");
        QAccessibleInterface *spoken = QAccessible::queryAccessibleInterface(cell);
        QCOMPARE(spoken->text(QAccessible::Name), QString("George Washington"));
        QCOMPARE(spoken->text(QAccessible::Description), QString("1 photo"));
        QCOMPARE(spoken->role(), QAccessible::ListItem);

        // His photos: those the worker found, by date, with the timeline. People stays until then.
        worker.find({"2018-01-5", "2026-12-0", "2019-03-2"});
        worker.hold(true);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 3, kWorkerMs);
        QVERIFY(worker.asked().last().contains("--person=p-washington"));
        QCOMPARE(ui.backend->activeView(), QString("people"));
        QVERIFY(named(ui.root, "searchIcon")->property("running").toBool());
        worker.hold(false);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.visibleTile("icloud|2019-03-2"), kWorkerMs);
        settle(ui.window);
        QVERIFY(!grid->isVisible());
        QStringList shown;
        for (int i = 0; i < ui.backend->totalCount(); ++i)
            shown << ui.backend->rowModel()->compositeKeyAt(i);
        QCOMPARE(shown, QStringList({"icloud|2026-12-0", "icloud|2019-03-2", "icloud|2018-01-5"}));
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "scrubberRail")->isVisible(), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(ui.hasVisibleLibraryFocus(), kWorkerMs);
        auto *note = named(ui.root, "byFaceNote");
        QVERIFY(note->isVisible());
        QVERIFY(note->property("text").toString().startsWith("Found by likeness"));
        QVERIFY(note->mapToScene(QPointF(0, note->height())).y() <= named(ui.root, "gridArea")->mapToScene(QPointF()).y()); // over no photo
        QCOMPARE(named(ui.root, "searchChips")->property("count").toInt(), 1);
        ui.snapshot("person");
        QCOMPARE(ui.backend->focusedIndex(), 0);
        pressKey(ui.window, Qt::Key_Right); // the grid has the keys
        QCOMPARE(ui.backend->focusedIndex(), 1);

        // Esc: the same person, at the same place. So do Alt+Left and Alt+Right.
        const auto back = [&] {
            return ui.backend->activeView() == "people" && grid == named(ui.root, "peopleGrid") && grid->hasActiveFocus()
                && current() == "p-washington" && grid->property("contentY").toReal() == scrolled;
        };
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(back(), kWorkerMs);
        QVERIFY(showsFace(ui, "p-washington", "washington"));
        pressKey(ui.window, Qt::Key_Right, Qt::AltModifier);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 3, kWorkerMs);
        QCOMPARE(ui.backend->activeView(), QString("search"));
        pressKey(ui.window, Qt::Key_Left, Qt::AltModifier);
        QTRY_VERIFY_WITH_TIMEOUT(back(), kWorkerMs);

        // "/" searches from here, and Esc from the field comes back to People, as does Enter with nothing typed.
        pressChar(ui.window, '/');
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchInput")->hasActiveFocus(), kWorkerMs);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->search()->isRunning(), kWorkerMs);
        QTest::qWait(50);
        QCOMPARE(ui.backend->activeView(), QString("people"));
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(back(), kWorkerMs);
        pressChar(ui.window, '/');
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchInput")->hasActiveFocus(), kWorkerMs);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(back(), kWorkerMs);
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QCOMPARE(ui.backend->totalCount(), 648);
        QVERIFY(!loader->property("active").toBool());
        QTRY_VERIFY_WITH_TIMEOUT(ui.hasVisibleLibraryFocus(), kWorkerMs);
        // The view is gone, but not the place in it.
        pressKey(ui.window, Qt::Key_Right, Qt::AltModifier);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("people"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "peopleGrid") && named(ui.root, "peopleGrid")->hasActiveFocus(), kWorkerMs);
        settle(ui.window);
        QCOMPARE(named(ui.root, "peopleGrid")->property("contentY").toReal(), scrolled);
        QCOMPARE(ui.backend->people()->property("focused").toString(), QString("p-washington"));
        ui.warnings.removeIf([](const QString &line) { return line.contains("image://face/crop-lost"); }); // its file is gone
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void peopleByMouseAndWithoutAnIndex() {
        UiHarness ui;
        QVERIFY(ui.init("people-no-index", "en", true, seedPeopleCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.failPeople("faces_missing", 18);
        click(ui.window, named(ui.root, "navPeople"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("people"), kWorkerMs);
        settle(ui.window);
        auto *grid = named(ui.root, "peopleGrid");
        QCOMPARE(grid->property("count").toInt(), 20); // by name
        QCOMPARE(ui.backend->people()->people().first().toMap()["id"].toString(), QString("p-washington"));
        QTRY_VERIFY_WITH_TIMEOUT(showsFace(ui, "p-washington", "washington"), kWorkerMs);
        QVERIFY(!named(named(ui.root, "person_p-washington"), "count")->property("text").toString().contains("photo"));
        auto *note = named(ui.root, "peopleNote");
        QVERIFY(note->isVisible());
        QCOMPARE(note->property("text").toString(), QString("Your photos haven\u2019t been checked for faces yet"));
        auto *copy = named(ui.root, "peopleCopy");
        QVERIFY(copy->isVisible());
        QVERIFY(note->mapToScene(QPointF(0, note->height())).y() <= grid->mapToScene(QPointF()).y());
        click(ui.window, copy);
        QCOMPARE(QGuiApplication::clipboard()->text(), QString("chitra index"));
        ui.snapshot("grid");

        // By mouse, and unsure: it says so instead.
        waylandWheel(ui.window, grid, -1);
        QTRY_VERIFY_WITH_TIMEOUT(grid->property("contentY").toReal() > 0, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!grid->property("moving").toBool(), kWorkerMs);
        settle(ui.window);
        QVERIFY(QMetaObject::invokeMethod(grid, "positionViewAtBeginning"));
        settle(ui.window);
        worker.answer({{"ids", QJsonArray{"2019-03-2"}}, {"weak", true}});
        click(ui.window, named(named(ui.root, "person_p-washington"), "face"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("search"), kWorkerMs);
        QVERIFY(worker.asked().last().contains("--person=p-washington"));
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "byFaceNote")->property("text").toString().startsWith("Chitra isn\u2019t sure"), kWorkerMs);
        // Forward and back with the view unloaded in between.
        ui.backend->setView("all");
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 648, kWorkerMs);
        QVERIFY(!named(ui.root, "byFaceNote")->isVisible());
        pressKey(ui.window, Qt::Key_Left, Qt::AltModifier);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 1, kWorkerMs);
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "peopleGrid") && named(ui.root, "peopleGrid")->hasActiveFocus(), kWorkerMs);
        ui.warnings.removeIf([](const QString &line) { return line.contains("image://face/crop-lost"); }); // its file is gone
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void peopleReadRightToLeft() {
        UiHarness ui;
        QVERIFY(ui.init("people-ar", "ar", false, seedPeopleCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.people(peopleCounts(), 600, 648);
        click(ui.window, named(ui.root, "navPeople"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("people"), kWorkerMs);
        settle(ui.window);
        const auto x = [&](const char *person) { return named(ui.root, person)->mapToScene(QPointF()).x(); };
        QVERIFY(x("person_p-adams") > x("person_p-jefferson"));
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "peopleGrid")->hasActiveFocus(), kWorkerMs);
        pressKey(ui.window, Qt::Key_Left);
        QCOMPARE(ui.backend->people()->property("focused").toString(), QString("p-jefferson"));
        ui.snapshot("grid");
        ui.warnings.removeIf([](const QString &line) { return line.contains("image://face/crop-lost"); }); // its file is gone
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The field fits beside the bar's other controls at any width and in either direction.
    // #467: search is set up from the search that needed it, by keyboard: the sheet says what is
    // downloaded, only Start starts it, the cloud shows how far it is, and then the search answers.
    void searchIsSetUpFromTheWindow_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<QSize>("window");
        QTest::newRow("en") << "en" << QSize(1100, 700);
        QTest::newRow("de, small") << "de" << QSize(720, 480);
        QTest::newRow("ar") << "ar" << QSize(1100, 700);
    }

    void searchIsSetUpFromTheWindow() {
        QFETCH(QString, language);
        QFETCH(QSize, window);
        const bool english = language == "en";
        UiHarness ui;
        QVERIFY(ui.init("index-setup-" + language, language, false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        ui.window->resize(window);
        QTRY_COMPARE(ui.root->size().toSize(), window);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.removeIndex();
        worker.status({{"index", "missing"}, {"missing_bytes", QJsonObject{{"model", 755'000'000}, {"face_model", 39'000'000}}}, {"provider", "cuda"}});
        worker.build({QJsonObject{{"event", "progress"}, {"stage", "images"}, {"done", 300}, {"total", 648}, {"rate", 2.0}}});
        worker.holdBuild(true);
        worker.find({"2019-03-2"});
        pressChar(ui.window, '/');
        typeText(ui.window, "dogs");
        pressKey(ui.window, Qt::Key_Return);
        QQuickItem *button = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((button = named(ui.root, "searchStateIndexButton")) && button->isVisible(), kWorkerMs);
        QVERIFY(named(ui.root, "searchStateCopy")->isVisible()); // the command stays
        QCOMPARE(worker.asked(), QStringList());
        auto *dialog = ui.window->findChild<QObject *>("indexDialog");
        QVERIFY(dialog);
        QVERIFY(!ui.window->findChild<QObject *>("indexSheet")); // not loaded until it's used
        const auto tabTo = [&](QQuickItem *item) {
            for (int i = 0; i < 40 && !item->hasActiveFocus(); ++i)
                pressKey(ui.window, Qt::Key_Tab);
            return item->hasActiveFocus();
        };
        QVERIFY(tabTo(button));
        const auto sheetText = [&](const char *name) {
            auto *item = dialog->property("contentItem").value<QQuickItem *>();
            auto *label = item ? named(item, qPrintable(QStringLiteral("indexSheet%1").arg(name))) : nullptr;
            return label && label->isVisible() ? label->property("text").toString() : QString();
        };

        // Not now.
        worker.hold(true);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(dialog->property("opened").toBool(), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(worker.asked().size(), 1, kWorkerMs);
        QVERIFY(!sheetText("Checking").isEmpty());
        auto *start = named(dialog->property("contentItem").value<QQuickItem *>(), "indexStartButton");
        QVERIFY(start->isVisible() && !start->isEnabled());
        QVERIFY(!start->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return); // too early: it doesn't say yet what it would do
        QVERIFY(dialog->property("opened").toBool());
        QVERIFY(!ui.backend->isIndexRunning());
        worker.hold(false);
        QTRY_VERIFY_WITH_TIMEOUT(!sheetText("Download").isEmpty(), kWorkerMs);
        if (english) {
            QCOMPARE(sheetText("Download"), QString("First it downloads what it needs for that, about 794 MB."));
            QCOMPARE(sheetText("Gpu"), QString("It uses your NVIDIA graphics card. What that needs is downloaded if it isn’t here yet, up to 2.4 GB."));
            QCOMPARE(sheetText("Private"), QString("This happens on this computer, and nothing leaves it."));
        }
        settle(ui.window);
        ui.snapshot("sheet");
        auto *sheet = dialog->property("contentItem").value<QQuickItem *>();
        for (const char *name : {"indexStartButton", "indexCancelButton"}) {
            auto *item = named(sheet, name);
            const QRectF at = item->mapRectToScene(QRectF(0, 0, item->width(), item->height()));
            QVERIFY(item->isVisible() && QRectF(QPointF(), ui.root->size()).contains(at));
        }
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(!dialog->property("visible").toBool(), kWorkerMs);
        QCOMPARE(worker.asked().size(), 1);
        QVERIFY(!ui.backend->isIndexRunning());

        // Now.
        QVERIFY(tabTo(button));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(!sheetText("Download").isEmpty(), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(named(sheet, "indexStartButton")->hasActiveFocus(), kWorkerMs);
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(!dialog->property("visible").toBool(), kWorkerMs);
        QVERIFY(ui.backend->isIndexRunning());
        auto *state = named(ui.root, "searchStateIndexStatus");
        if (english)
            QTRY_COMPARE_WITH_TIMEOUT(state->property("text").toString(), QString("Getting search ready: 300 of 648"), kWorkerMs);
        else
            QTRY_VERIFY_WITH_TIMEOUT(state->property("text").toString().contains("648") || state->property("text").toString().contains(QStringLiteral("٦٤٨")), kWorkerMs);
        QCOMPARE(worker.asked().last(), QString("index --json"));
        QVERIFY(!named(ui.root, "searchStateCopy")->isVisible()); // it would only say that this one runs
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        click(ui.window, named(ui.root, "syncStatusButton"));
        QTRY_VERIFY_WITH_TIMEOUT(popup->property("opened").toBool(), kWorkerMs);
        QCOMPARE(popup->findChild<QQuickItem *>("indexStatusLabel")->property("text"), state->property("text")); // below "Can’t reach iCloud"
        QVERIFY(popup->findChild<QQuickItem *>("indexStopAction")->isVisible());
        if (english)
            QCOMPARE(popup->findChild<QQuickItem *>("indexTimeLabel")->property("text").toString(), QString("About 3 minutes left in this step"));
        settle(ui.window);
        ui.snapshot("progress");
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(!popup->property("visible").toBool(), kWorkerMs);

        // The search that waited for it.
        QCOMPARE(ui.backend->totalCount(), 0);
        worker.makeIndex();
        worker.holdBuild(false);
        QTRY_VERIFY_WITH_TIMEOUT(ui.visibleTile("icloud|2019-03-2"), kWorkerMs);
        QCOMPARE(ui.backend->totalCount(), 1);
        QCOMPARE(popup->findChild<QQuickItem *>("indexStatusLabel")->property("text").toString(), QString()); // it is over
        if (english)
            QCOMPARE(ui.backend->noticeMessage(), QString("Search is ready"));
        pressKey(ui.window, Qt::Key_Escape);
        QCOMPARE(ui.backend->activeView(), QString("all"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #481: nobody asks for search, and it gets ready. The first time a notice says so, once; Search,
    // People and the cloud's menu say how far it is, and why when it isn't going on.
    void searchGetsReadyByItself_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<QSize>("window");
        QTest::newRow("en") << "en" << QSize(1100, 700);
        QTest::newRow("de, small") << "de" << QSize(720, 480);
        QTest::newRow("ar") << "ar" << QSize(1100, 700);
    }

    void searchGetsReadyByItself() {
        QFETCH(QString, language);
        QFETCH(QSize, window);
        const bool english = language == "en";
        std::unique_ptr<SearchWorker> worker;
        UiHarness ui;
        ui.autoIndex = true;
        QVERIFY(ui.init("auto-index-" + language, language, false, [&](const QString &dataDir, const QString &rootDir) {
            worker = std::make_unique<SearchWorker>(dataDir);
            worker->removeIndex();
            worker->status({{"index", "missing"}, {"missing_bytes", QJsonObject{{"model", 1'100'000'000}, {"face_model", 39'000'000}}}, {"provider", "cpu"},
                            {"faces", QJsonObject{{"waiting", 12'000}, {"needs_larger", 12'000}}}});
            worker->build({QJsonObject{{"event", "progress"}, {"stage", "images"}, {"done", 300}, {"total", 648}, {"rate", 2.0}}});
            worker->holdBuild(true);
            worker->find({"2019-03-2"});
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "INSERT OR IGNORE INTO cache_entries (cache_key, tier, rel_path) VALUES ('t', 'thumb', 'thumbs/t');");
        }));
        ui.window->resize(window);
        QTRY_COMPARE(ui.root->size().toSize(), window);
        const auto textOf = [&](const char *name) {
            auto *item = named(ui.root, name);
            return item && item->isVisible() ? item->property("text").toString() : QString();
        };

        QTRY_VERIFY_WITH_TIMEOUT(!textOf("indexNoticeText").isEmpty(), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(worker->asked().filter("index --json").size(), 1, kWorkerMs);
        settle(ui.window);
        QVERIFY(ui.visibleTile("icloud|2026-12-0")); // the photos stay in view, and the keyboard stays theirs
        for (const char *name : {"indexNoticeText", "indexNoticeStop", "indexNoticePreferences", "indexNoticeDismiss"}) {
            auto *item = named(ui.root, name);
            if (!item->isVisible() && window.width() < 800 && QByteArray(name) == "indexNoticePreferences")
                continue; // gives way first
            QVERIFY2(item->isVisible() && !item->hasActiveFocus()
                         && ui.root->boundingRect().contains(item->mapRectToItem(ui.root, item->boundingRect())), name);
        }
        if (english) {
            QCOMPARE(textOf("indexNoticeText"),
                     QString("Getting search ready on this computer. Downloads up to 1.1 GB to start."));
        }
        ui.snapshot("notice");
        const auto focusOn = [&](const char *name) {
            for (int i = 0; i < 40 && !named(ui.root, name)->hasActiveFocus(); ++i)
                pressKey(ui.window, Qt::Key_Tab);
            return named(ui.root, name)->hasActiveFocus();
        };
        // Its settings, and then it goes away for good. A narrow window has no room for the button.
        if (!named(ui.root, "indexNoticePreferences")->isVisible()) {
            ui.window->resize(1600, window.height());
            QTRY_VERIFY(named(ui.root, "indexNoticePreferences")->isVisible());
        }
        QVERIFY(focusOn("indexNoticePreferences"));
        pressKey(ui.window, Qt::Key_Return);
        auto *preferences = ui.window->findChild<QObject *>("preferencesDialog");
        QTRY_VERIFY_WITH_TIMEOUT(preferences->property("opened").toBool(), kWorkerMs);
        QVERIFY(named(preferences->property("contentItem").value<QQuickItem *>(), "setting_search.index"));
        QVERIFY(named(preferences->property("contentItem").value<QQuickItem *>(), "setting_search.index")->isVisible());
        settle(ui.window);
        ui.snapshot("search-preferences");
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(!preferences->property("visible").toBool(), kWorkerMs);
        QVERIFY(focusOn("indexNoticeDismiss"));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(textOf("indexNoticeText").isEmpty(), kWorkerMs);
        QVERIFY(ui.backend->isIndexRunning());

        // A search has to wait, and says how far it is. The keyboard is where it belongs.
        pressChar(ui.window, '/');
        typeText(ui.window, "dogs");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(!textOf("searchStateIndexStatus").isEmpty(), kWorkerMs);
        if (english) {
            QCOMPARE(textOf("searchStateTitle"), QString("Search is being prepared"));
            QTRY_COMPARE_WITH_TIMEOUT(textOf("searchStateIndexStatus"), QString("Getting search ready: 300 of 648"), kWorkerMs);
        }
        QVERIFY(textOf("searchStateCopy").isEmpty()); // nothing to do for the user
        if (english)
            QCOMPARE(textOf("searchStateIndexButton"), QString("Stop"));
        settle(ui.window);
        ui.snapshot("preparing");

        // Stop, in the menu, holds. The menu, Search and People offer to go on.
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        auto *menu = popup->property("contentItem").value<QQuickItem *>();
        const auto openMenu = [&] {
            auto *cloud = named(ui.root, "syncStatusButton"), *header = named(ui.root, "syncHeader");
            if (!header->boundingRect().contains(cloud->mapRectToItem(header, cloud->boundingRect())))
                return false; // pushed out by the button before it
            click(ui.window, cloud);
            return QTest::qWaitFor([&] { return popup->property("opened").toBool(); }, kWorkerMs);
        };
        QVERIFY(openMenu());
        QVERIFY(!named(menu, "indexResumeAction")->isVisible());
        click(ui.window, named(menu, "indexStopAction"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->autoIndex()->property("state").toString(), QString("stopped"), kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!popup->property("visible").toBool(), kWorkerMs);
        const QString held = "Getting search ready was stopped. It goes on the next time you start Chitra.";
        if (english) {
            QCOMPARE(textOf("searchStateTitle"), QString("Search isn’t ready yet"));
            QCOMPARE(textOf("searchStateText"), held);
            QCOMPARE(textOf("searchStateIndexButton"), QString("Continue"));
        }
        QVERIFY(openMenu());
        if (english)
            QCOMPARE(named(menu, "indexHeldLabel")->property("text").toString(), held);
        QVERIFY(named(menu, "indexResumeAction")->isVisible() && !named(menu, "indexStopAction")->isVisible());
        settle(ui.window);
        ui.snapshot("stopped");
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(!popup->property("visible").toBool(), kWorkerMs);

        // It goes on, and the search that waited is answered.
        QVERIFY(focusOn("searchStateIndexButton"));
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->isIndexRunning(), kWorkerMs);
        QVERIFY(textOf("indexNoticeText").isEmpty()); // said once
        worker->makeIndex();
        worker->status({{"index", "ok"}, {"provider", "cpu"}});
        worker->holdBuild(false);
        QTRY_VERIFY_WITH_TIMEOUT(ui.visibleTile("icloud|2019-03-2"), kWorkerMs);
        QCOMPARE(ui.backend->totalCount(), 1);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->autoIndex()->property("state").toString(), QString("idle"), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The notice says how much is downloaded: in all once that is known.
    void searchNoticeAddsUpTheDownloads_data() {
        QTest::addColumn<QJsonArray>("statuses");
        QTest::addColumn<QString>("says");
        const QJsonObject missing{{"index", "missing"}, {"provider", "cpu"}}, ready{{"index", "ok"}, {"provider", "cpu"}, {"pending", 0},
            {"faces", QJsonObject{{"waiting", 12'000}, {"needs_larger", 12'000}}}, {"text", QJsonObject{{"waiting", 400}, {"needs_larger", 400}}}};
        QTest::newRow("known") << QJsonArray{missing, ready} << "Getting search ready on this computer. Downloads about 2.4 GB, once.";
        QTest::newRow("known at once") << QJsonArray{ready} << "Getting search ready on this computer. Downloads about 2.4 GB, once.";
        QTest::newRow("not yet") << QJsonArray{missing} << "Getting search ready on this computer.";
    }
    void searchNoticeAddsUpTheDownloads() {
        QFETCH(QJsonArray, statuses);
        QFETCH(QString, says);
        std::unique_ptr<SearchWorker> worker;
        QTemporaryDir sidecar;
        UiHarness ui;
        ui.autoIndex = true;
        QVERIFY(ui.init("auto-index-notice", "en", true, [&](const QString &dataDir, const QString &rootDir) {
            worker = std::make_unique<SearchWorker>(dataDir);
            worker->removeIndex();
            worker->statuses(statuses);
            worker->build({});
            worker->holdBuild(true);
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "INSERT OR IGNORE INTO cache_entries (cache_key, tier, rel_path) VALUES ('t', 'thumb', 'thumbs/t');");
        }, recordingSidecar(sidecar.path()), true));
        if (statuses.size() > 1) { // the first run is over, and the notice still there
            QTRY_COMPARE_WITH_TIMEOUT(worker->asked().filter("index --json").size(), 1, kWorkerMs);
            worker->holdBuild(false);
        }
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "indexNoticeText") && named(ui.root, "indexNoticeText")->isVisible(), kWorkerMs);
        QTRY_VERIFY2_WITH_TIMEOUT(named(ui.root, "indexNoticeText") && named(ui.root, "indexNoticeText")->property("text").toString() == says,
                                  qPrintable(ui.backend->autoIndex()->property("state").toString()), kWorkerMs);
        // One line at the default window size, or two in a longer language.
        ui.window->resize(1100, 700);
        QTRY_COMPARE(ui.root->size().toSize(), QSize(1100, 700));
        const QStringList catalogs = QDir(":/i18n").entryList({"*.json"});
        QVERIFY(catalogs.size() > 10);
        for (const QString &catalog : catalogs) {
            if (statuses.size() > 1)
                break; // the notice goes with the last run
            const QString language = QFileInfo(catalog).completeBaseName();
            QVERIFY(writeFile(ui.dir.filePath("language"), language.toUtf8()));
            QTRY_COMPARE_WITH_TIMEOUT(ui.translator->language(), language, kWorkerMs);
            settle(ui.window);
            const int lines = named(ui.root, "indexNoticeText")->property("lineCount").toInt();
            QVERIFY2(lines == 1 || (lines == 2 && language != "en"), qPrintable(QString("%1: %2 lines").arg(language).arg(lines)));
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // The notice is one row at the default window size, Info panel or not (#531). Narrower, or in a
    // longer language, Preferences… goes before the text wraps.
    void searchNoticeStaysOnOneRow() {
        std::unique_ptr<SearchWorker> worker;
        QTemporaryDir sidecar;
        UiHarness ui;
        ui.autoIndex = true;
        QVERIFY(ui.init("auto-index-row", "en", true, [&](const QString &dataDir, const QString &rootDir) {
            worker = std::make_unique<SearchWorker>(dataDir);
            worker->removeIndex();
            worker->status({{"index", "missing"}, {"missing_bytes", QJsonObject{{"model", 1'100'000'000}}}, {"provider", "cpu"}});
            worker->build({});
            worker->holdBuild(true);
            return seedMultiYearCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "INSERT OR IGNORE INTO cache_entries (cache_key, tier, rel_path) VALUES ('t', 'thumb', 'thumbs/t');");
        }, recordingSidecar(sidecar.path()), true));
        const auto item = [&](const char *name) { return named(ui.root, name); };
        const auto shown = [&](const char *name) { return item(name) && item(name)->isVisible(); };
        const auto resize = [&](int width) {
            ui.window->resize(width, 800);
            QTRY_COMPARE(ui.root->size().toSize(), QSize(width, 800));
            settle(ui.window);
        };
        const auto rect = [&](const char *name) { return item(name)->mapRectToItem(ui.root, item(name)->boundingRect()); };
        const auto lines = [&] { return item("indexNoticeText")->property("lineCount").toInt(); };
        const auto oneRow = [&] { return item("indexNotice")->height() == item("indexNoticeStop")->height() + 16; };
        const auto stacked = [&] { return rect("indexNoticeStop").top() >= rect("indexNoticeText").bottom(); };
        // Nothing of the notice overlaps, leaves it or is cut off.
        const auto intact = [&] {
            const QRectF notice = rect("indexNotice");
            QList<QRectF> parts;
            for (const char *name : {"indexNoticeText", "indexNoticeStop", "indexNoticePreferences", "indexNoticeDismiss"}) {
                if (!shown(name))
                    continue;
                const QRectF part = rect(name);
                if (!notice.contains(part) || std::any_of(parts.cbegin(), parts.cend(), [&](const QRectF &other) { return other.intersects(part); }))
                    return false;
                parts.append(part);
            }
            auto *text = item("indexNoticeText");
            return text->property("contentWidth").toReal() <= text->width() && text->property("contentHeight").toReal() <= text->height();
        };

        // Preferences… goes only when the whole row, with its margins and gaps, has no room.
        const auto goneTooSoon = [&] {
            const auto wide = [&](const char *name) { return std::ceil(item(name)->implicitWidth()); };
            return !shown("indexNoticePreferences") && !stacked()
                && wide("indexNoticeText") + 12 + wide("indexNoticeStop") + 8 + wide("indexNoticePreferences") + 8
                           + wide("indexNoticeDismiss") + 32
                       <= item("indexNotice")->width();
        };

        QTRY_VERIFY_WITH_TIMEOUT(shown("indexNoticeText"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(item("indexNoticeText")->property("text").toString(),
                                  QString("Getting search ready on this computer. Downloads up to 1.1 GB to start."), kWorkerMs);
        for (const bool info : {false, true}) {
            if (info) {
                click(ui.window, ui.visibleTile("icloud|2026-12-0"));
                QTest::keyClick(ui.window, Qt::Key_I);
                QTRY_VERIFY(shown("infoPanel"));
            }
            resize(1280);
            qInfo() << "1280, info" << info << "notice" << item("indexNotice")->width() << "preferences" << shown("indexNoticePreferences");
            QVERIFY2(oneRow() && lines() == 1, info ? "info open" : "info closed");
            QVERIFY(shown("indexNoticeStop") && shown("indexNoticeDismiss") && intact() && !goneTooSoon());
            QCOMPARE(item("indexNoticeDismiss")->width(), item("indexNoticeDismiss")->height());
            QCOMPARE(item("indexNoticeDismiss")->height(), item("indexNoticeStop")->height());
        }
        ui.snapshot("notice-info");
        resize(1100);
        qInfo() << "1100 notice" << item("indexNotice")->width() << "preferences" << shown("indexNoticePreferences");
        QVERIFY(oneRow() && lines() == 1 && intact() && !goneTooSoon());

        // Every language: the text only wraps once Preferences… is gone or there is a row of buttons below.
        const QStringList catalogs = QDir(":/i18n").entryList({"*.json"});
        QVERIFY(catalogs.size() > 10);
        for (const QString &catalog : catalogs) {
            const QString language = QFileInfo(catalog).completeBaseName();
            QVERIFY(writeFile(ui.dir.filePath("language"), language.toUtf8()));
            QTRY_COMPARE_WITH_TIMEOUT(ui.translator->language(), language, kWorkerMs);
            for (const int width : {1280, 1100, 900}) {
                resize(width);
                const QString where = QString("%1 at %2").arg(language).arg(width);
                QVERIFY2(intact() && shown("indexNoticeStop") && shown("indexNoticeDismiss"), qPrintable(where));
                QVERIFY2(!shown("indexNoticePreferences") || lines() == 1 || stacked(), qPrintable(where));
                QVERIFY2(!goneTooSoon(), qPrintable(where));
            }
        }
        QVERIFY(writeFile(ui.dir.filePath("language"), "en"));
        QTRY_COMPARE_WITH_TIMEOUT(ui.translator->language(), QString("en"), kWorkerMs);

        // A Preferences… button that goes hands the keyboard to Stop.
        resize(1600);
        QVERIFY(shown("indexNoticePreferences"));
        for (int i = 0; i < 40 && !item("indexNoticePreferences")->hasActiveFocus(); ++i)
            pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(item("indexNoticePreferences")->hasActiveFocus());
        for (int width = 1550; width >= 900 && shown("indexNoticePreferences"); width -= 50)
            resize(width);
        QVERIFY(!shown("indexNoticePreferences"));
        QTRY_VERIFY(item("indexNoticeStop")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(item("indexNoticeDismiss")->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Backtab);
        QVERIFY(item("indexNoticeStop")->hasActiveFocus());

        // Narrow: both still take the pointer.
        resize(900);
        QVERIFY(intact());
        for (const char *name : {"indexNoticeStop", "indexNoticeDismiss"}) {
            // Held, and let go elsewhere: the pointer reaches it, and nothing happens yet.
            QTest::mousePress(ui.window, Qt::LeftButton, {}, rect(name).center().toPoint());
            QVERIFY2(item(name)->property("down").toBool(), name);
            QTest::mouseRelease(ui.window, Qt::LeftButton, {}, rect("indexNoticeText").center().toPoint());
        }
        click(ui.window, item("indexNoticeDismiss"));
        QTRY_VERIFY(!shown("indexNoticeText"));
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // Most of a library can wait for iCloud: People, a search that finds nothing and the cloud's menu say
    // so, and promise nothing. The cloud also says it to a pointer that rests on it.
    void whatWaitsForICloudIsSaid() {
        std::unique_ptr<SearchWorker> worker;
        UiHarness ui;
        ui.autoIndex = true;
        QVERIFY(ui.init("auto-index-icloud", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            worker = std::make_unique<SearchWorker>(dataDir);
            worker->status({{"index", "ok"}, {"provider", "cpu"}, {"faces", QJsonObject{{"waiting", 48}, {"needs_larger", 48}}}});
            worker->people(peopleCounts(), 600, 648);
            worker->find({});
            return seedPeopleCatalog(dataDir, rootDir)
                && execCatalog(dataDir, "INSERT OR IGNORE INTO cache_entries (cache_key, tier, rel_path) VALUES ('t', 'thumb', 'thumbs/t');");
        }));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->autoIndex()->property("waitingFor").toString(), QString("offline"), kWorkerMs);
        const QString menuSays = "Search: the rest of your photos waits until iCloud can be reached.";
        auto *cloud = named(ui.root, "syncStatusButton");
        settle(ui.window);
        QTest::mouseMove(ui.window, cloud->mapToScene(QPointF(cloud->width() / 2, cloud->height() / 2)).toPoint());
        const auto tooltip = [&]() -> QObject * {
            QObject *tip = QQmlProperty(cloud, "ToolTip.toolTip", qmlContext(cloud)).read().value<QObject *>();
            return tip && tip->property("visible").toBool() ? tip : nullptr;
        };
        QTRY_VERIFY_WITH_TIMEOUT(tooltip(), kWorkerMs);
        QVERIFY2(tooltip()->property("text").toString().contains(menuSays), qPrintable(tooltip()->property("text").toString()));

        click(ui.window, cloud);
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        QTRY_VERIFY_WITH_TIMEOUT(popup->property("opened").toBool(), kWorkerMs);
        auto *menu = popup->property("contentItem").value<QQuickItem *>();
        QVERIFY(named(menu, "indexHeldLabel")->isVisible());
        QCOMPARE(named(menu, "indexHeldLabel")->property("text").toString(), menuSays);
        QVERIFY(!named(menu, "indexResumeAction")->isVisible()); // it couldn't do anything
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_VERIFY_WITH_TIMEOUT(!popup->property("visible").toBool(), kWorkerMs);

        const QString rest = "The rest of your photos waits until iCloud can be reached.";
        click(ui.window, named(ui.root, "navPeople"));
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "peopleNote") && named(ui.root, "peopleNote")->isVisible(), kWorkerMs);
        QCOMPARE(named(ui.root, "peopleNote")->property("text").toString(), "Faces checked in 600 of 648 photos. " + rest);
        settle(ui.window);
        ui.snapshot("people");

        pressChar(ui.window, '/');
        typeText(ui.window, "\"invoice\"");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchStateTitle") && named(ui.root, "searchStateTitle")->isVisible(), kWorkerMs);
        QCOMPARE(named(ui.root, "searchStateTitle")->property("text").toString(), QString("No photos match"));
        QCOMPARE(named(ui.root, "searchStateText")->property("text").toString(), "Try other words, or remove a part of the search.\n" + rest);
        ui.warnings.removeIf([](const QString &line) { return line.contains("image://face/crop-lost"); }); // its file is gone
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #481: what needs the user is said, with what to do, in Search and People.
    void searchSaysWhatItWaitsFor_data() {
        QTest::addColumn<QByteArray>("mode");
        QTest::addColumn<QByteArray>("sql");
        QTest::addColumn<QString>("detail");
        QTest::addColumn<QString>("button");
        const QByteArray image = "INSERT OR IGNORE INTO cache_entries (cache_key, tier, rel_path) VALUES ('t', 'thumb', 'thumbs/t');";
        QTest::newRow("no photo is here") << QByteArray("auto") << QByteArray("DELETE FROM cache_entries;")
            << "No photos are on this computer yet. Chitra looks at them as they arrive." << "";
        QTest::newRow("offline") << QByteArray("auto") << image
            << "The rest of your photos waits until iCloud can be reached." << "";
        QTest::newRow("not allowed") << QByteArray("local") << image
            << "This needs photos that aren’t on this computer, and Chitra is set not to download them by itself." << "Look at more photos…";
    }

    void searchSaysWhatItWaitsFor() {
        QFETCH(QByteArray, mode);
        QFETCH(QByteArray, sql);
        QFETCH(QString, detail);
        QFETCH(QString, button);
        std::unique_ptr<SearchWorker> worker;
        UiHarness ui;
        ui.autoIndex = true;
        QVERIFY(ui.init("auto-index-waits", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            worker = std::make_unique<SearchWorker>(dataDir);
            worker->status({{"index", "ok"}, {"provider", "cpu"}, {"text", QJsonObject{{"waiting", 30}, {"needs_larger", 30}}}});
            worker->fail("ocr_missing", 70);
            return seedPeopleCatalog(dataDir, rootDir) && execCatalog(dataDir, sql);
        }));
        QTRY_VERIFY_WITH_TIMEOUT(ui.backend->autoIndex()->property("state").toString() == "idle", kWorkerMs);
        ui.backend->setSetting("search.index", QString::fromUtf8(mode));
        pressChar(ui.window, '/');
        typeText(ui.window, "\"invoice\"");
        pressKey(ui.window, Qt::Key_Return);
        const auto textOf = [&](const char *name) {
            auto *item = named(ui.root, name);
            return item && item->isVisible() ? item->property("text").toString() : QString();
        };
        QTRY_COMPARE_WITH_TIMEOUT(textOf("searchStateText"), detail, kWorkerMs);
        QCOMPARE(textOf("searchStateTitle"), QString("Search isn’t ready yet"));
        QCOMPARE(textOf("searchStateIndexButton"), button);
        if (!button.isEmpty()) {
            click(ui.window, named(ui.root, "searchStateIndexButton"));
            QTRY_COMPARE_WITH_TIMEOUT(ui.backend->indexJob()->plan().value("ready").toBool(), true, kWorkerMs);
        }
        ui.warnings.removeIf([](const QString &line) { return line.contains("Photo not cached while offline."); });
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void searchSaysWhyItIsNotReady_data() {
        QTest::addColumn<bool>("battery");
        QTest::addColumn<QString>("problem");
        QTest::addColumn<QString>("title");
        QTest::addColumn<QString>("detail");
        QTest::addColumn<QString>("button");
        QTest::newRow("on battery") << true << "" << "Search isn’t ready yet" << "Getting search ready waits until this computer is plugged in. It goes on the next time Chitra starts or syncs then." << "Continue";
        QTest::newRow("no network") << false << "download_failed" << "Search isn’t ready yet"
                                    << "Couldn’t download what search needs. Check your connection and try again." << "Try again";
    }

    void searchSaysWhyItIsNotReady() {
        QFETCH(bool, battery);
        QFETCH(QString, problem);
        QFETCH(QString, title);
        QFETCH(QString, detail);
        QFETCH(QString, button);
        std::unique_ptr<SearchWorker> worker;
        UiHarness ui;
        ui.autoIndex = true;
        QVERIFY(ui.init("auto-index-held", "en", false, [&](const QString &dataDir, const QString &rootDir) {
            worker = std::make_unique<SearchWorker>(dataDir);
            worker->removeIndex();
            worker->status({{"index", "missing"}, {"provider", "cpu"}});
            worker->build({QJsonObject{{"error", QJsonObject{{"code", problem}, {"message", "as the test asked"}}}}}, 1);
            return seedPeopleCatalog(dataDir, rootDir) && QDir(rootDir).mkpath("power/BAT0")
                && writeFile(QDir(rootDir).filePath("power/BAT0/status"), battery ? "Discharging\n" : "Full\n")
                && execCatalog(dataDir, "INSERT OR IGNORE INTO cache_entries (cache_key, tier, rel_path) VALUES ('t', 'thumb', 'thumbs/t');");
        }));
        const QString state = battery ? "battery" : "failed";
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->autoIndex()->property("state").toString(), state, kWorkerMs);
        QCOMPARE(ui.backend->errorMessage(), QString()); // not over the photos
        pressChar(ui.window, '/');
        typeText(ui.window, "dogs");
        pressKey(ui.window, Qt::Key_Return);
        const auto textOf = [&](const char *name) {
            auto *item = named(ui.root, name);
            return item && item->isVisible() ? item->property("text").toString() : QString();
        };
        QTRY_COMPARE_WITH_TIMEOUT(textOf("searchStateTitle"), title, kWorkerMs);
        QCOMPARE(textOf("searchStateText"), detail);
        QCOMPARE(textOf("searchStateIndexButton"), button);
        QCOMPARE(worker->asked().filter("index --json").size(), battery ? 0 : 1);
        // The user can have it all the same.
        worker->holdBuild(true);
        click(ui.window, named(ui.root, "searchStateIndexButton"));
        QTRY_COMPARE_WITH_TIMEOUT(textOf("searchStateTitle"), QString("Search is being prepared"), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(worker->asked().filter("index --json").size(), battery ? 1 : 2, kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #483: the cloud and its menu say everything that goes on: what matters most first, the rest below it.
    void cloudMenuSaysWhatGoesOn() {
        QTemporaryDir script;
        QVERIFY(syncStatusState(script.path(), "authenticated", "idle"));
        UiHarness ui;
        QVERIFY(ui.init("cloud-activity", "en", false, seedMultiYearCatalog, syncStatusSidecar(script.path()), true));
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->authState(), QString("authenticated"), kWorkerMs);
        auto *header = named(ui.root, "syncHeader");
        auto *icon = named(ui.root, "syncStateIcon");
        auto *button = named(ui.root, "syncStatusButton");
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        click(ui.window, button);
        QTRY_VERIFY_WITH_TIMEOUT(popup->property("opened").toBool(), kWorkerMs);
        auto *menu = popup->property("contentItem").value<QQuickItem *>();
        // The state, whether the cloud turns, and the menu's lines from the top.
        const auto shown = [&] {
            QStringList out{header->property("coreState").toString(), icon->property("animate").toBool() ? "turns" : "still"};
            for (const char *name : {"syncStatusLabel", "syncTimeLabel", "uploadStatusLabel", "indexStatusLabel", "indexTimeLabel", "backgroundStatusLabel"}) {
                if (auto *label = named(menu, name); label->isVisible())
                    out << label->property("text").toString();
            }
            return out;
        };
        const auto goOn = [&](const QString &auth, const QString &phase, const QJsonObject &background, bool dies = false) {
            QJsonObject more{{"background", background}};
            if (dies)
                more.insert("dies", true);
            return syncStatusState(script.path(), auth, phase, false, 0, more);
        };
        const QJsonObject people{{"phase", "people"}, {"done", 0}, {"total", 0}}, none{{"phase", ""}, {"done", 0}, {"total", 0}};
        const auto details = [](int done) { return QJsonObject{{"phase", "details"}, {"done", done}, {"total", 60'000}}; };
        const QString index = "Getting search ready: 12,000 of 67,000", time = "About 46 minutes left in this step";
        using Lines = QStringList;
        QCOMPARE(shown(), (Lines{"connected", "still", "iCloud connected"}));

        // What the sidecar does after a sync. That isn't a sync: the next can start any time.
        QVERIFY(goOn("authenticated", "idle", people));
        ui.backend->refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "still", "Syncing people…"}), kWorkerMs);
        QVERIFY(!ui.backend->syncBusy());
        QVERIFY(named(menu, "syncRefreshAction")->isEnabled());
        QVERIFY(goOn("authenticated", "idle", {{"phase", "media_types"}, {"done", 25}, {"total", 60'000}}));
        ui.backend->refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "still", "Getting media types: 25 of 60,000"}), kWorkerMs);
        for (const int done : {3'000, 3'025}) {
            QVERIFY(goOn("authenticated", "idle", details(done)));
            ui.backend->refreshNow();
            QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "still", "Getting photo details: " + QLocale(QLocale::English).toString(done) + " of 60,000"}), kWorkerMs);
        }

        // Search being prepared comes before it, and a sync before both.
        SearchWorker worker(ui.dir.filePath("data"));
        worker.status({{"index", "missing"}, {"provider", "cpu"}});
        worker.build({QJsonObject{{"event", "progress"}, {"stage", "images"}, {"done", 12'000}, {"total", 67'000}, {"rate", 20.0}}});
        worker.holdBuild(true);
        chitra::IndexJob *job = ui.backend->indexJob();
        job->check("");
        QTRY_VERIFY_WITH_TIMEOUT(job->plan().value("ready").toBool(), kWorkerMs);
        QVERIFY(job->start());
        const QString photos = "Getting photo details: 3,025 of 60,000";
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "still", index, time, photos}), kWorkerMs);
        QVERIFY(named(menu, "indexStopAction")->isVisible());
        settle(ui.window);
        ui.snapshot("index");
        // The same to a screen reader and in the tooltip.
        QAccessibleInterface *spoken = QAccessible::queryAccessibleInterface(button);
        QCOMPARE(spoken->text(QAccessible::Name), QString("iCloud status: Working in the background"));
        QCOMPARE(spoken->text(QAccessible::Description), (Lines{index, time, photos, "Show account and sync details"}).join('\n'));
        // Files that wait don't take the headline, nor come between the index and its time.
        const auto upload = [&](const QString &state) {
            return syncStatusState(script.path(), "authenticated", "idle", false, 0, {{"background", details(3'025)},
                {"events", QJsonArray{QJsonObject{{"event", "upload_state"}, {"upload_id", 1}, {"state", state}}}}});
        };
        QVERIFY(upload("queued"));
        ui.backend->refreshNow();
        const QString waiting = "1 file waits until iCloud is connected"; // this sidecar offers no uploads
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "still", index, time, waiting, photos}), kWorkerMs);
        QCOMPARE(spoken->text(QAccessible::Description), (Lines{index, time, waiting, photos, "Show account and sync details"}).join('\n'));
        QVERIFY(upload("discarded"));
        ui.backend->refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "still", index, time, photos}), kWorkerMs);
        QVERIFY(goOn("authenticated", "albums", details(3'025)));
        ui.backend->refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"syncing", "turns", "Syncing albums…", index, time, photos}), kWorkerMs);
        settle(ui.window);
        ui.snapshot("sync");

        // Paused or without iCloud, that is what matters; search goes on by itself.
        QVERIFY(goOn("authenticated", "idle", none));
        ui.backend->toggleSyncPaused();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"paused", "still", "Library updates paused", index, time}), kWorkerMs);
        ui.backend->toggleSyncPaused();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "still", index, time}), kWorkerMs);
        QVERIFY(goOn("authenticated", "idle", people));
        ui.backend->refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"background", "still", index, time, "Syncing people…"}), kWorkerMs);
        QVERIFY(goOn("authenticated", "albums", people, true)); // with the sidecar gone, nothing of it goes on
        ui.backend->refreshNow();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"unreachable", "still", "Can’t reach iCloud", index, time}), kWorkerMs);
        QCOMPARE(ui.backend->backgroundPhase(), QString());
        job->stop();
        worker.holdBuild(false);
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"unreachable", "still", "Can’t reach iCloud"}), kWorkerMs);
        QVERIFY(goOn("authenticated", "idle", none));
        ui.backend->retryAuth();
        QTRY_COMPARE_WITH_TIMEOUT(shown(), (Lines{"connected", "still", "iCloud connected"}), kWorkerMs);
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #467: a search that found nothing offers more photos where that can help: for text and people.
    void searchWithoutPhotosOffersMore_data() {
        QTest::addColumn<QString>("query");
        QTest::addColumn<bool>("offers");
        QTest::newRow("text") << "\"receipt\"" << true;
        QTest::newRow("a person") << "John Adams" << true;
        QTest::newRow("a description") << "dogs" << false;
        QTest::newRow("a date") << "1987" << false;
    }

    void searchWithoutPhotosOffersMore() {
        QFETCH(QString, query);
        QFETCH(bool, offers);
        UiHarness ui;
        QVERIFY(ui.init("search-more", "en", false, seedPeopleCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({});
        pressChar(ui.window, '/');
        typeText(ui.window, query);
        pressKey(ui.window, Qt::Key_Return);
        QQuickItem *title = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((title = named(ui.root, "searchStateTitle")) && title->isVisible(), kWorkerMs);
        auto *button = named(ui.root, "searchStateIndexButton");
        QCOMPARE(button && button->isVisible(), offers);
        QVERIFY(!named(ui.root, "searchStateCopy")->isVisible());
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    // #467: People that were looked for in a part of the library offers more, says how much that is,
    // needs iCloud for it, can be stopped from the cloud, and counts again.
    void peopleLookAtMorePhotos_data() {
        QTest::addColumn<bool>("online");
        QTest::newRow("online") << true;
        QTest::newRow("offline") << false;
    }

    void peopleLookAtMorePhotos() {
        QFETCH(bool, online);
        QTemporaryDir script;
        UiHarness ui;
        QVERIFY(ui.init(online ? "index-more" : "index-more-offline", "en", true, seedPeopleCatalog,
                        online ? signOutSidecar(script.path()) : QString(), online));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        if (online)
            QTRY_COMPARE(ui.backend->authState(), QString("authenticated"));
        SearchWorker worker(ui.dir.filePath("data"));
        worker.people(peopleCounts(), 600, 648);
        worker.status({{"index", "ok"}, {"provider", "cuda"},
                       {"faces", QJsonObject{{"waiting", 7000}, {"needs_larger", 7000}}}});
        worker.build({QJsonObject{{"event", "progress"}, {"stage", "fetch"}, {"done", 20}, {"total", 5000}}});
        worker.holdBuild(true);
        click(ui.window, named(ui.root, "navPeople"));
        QQuickItem *button = nullptr;
        QTRY_VERIFY_WITH_TIMEOUT((button = named(ui.root, "peopleIndexButton")) && button->isVisible(), kWorkerMs);
        QCOMPARE(button->property("text").toString(), QString("Look at more photos…"));
        settle(ui.window);
        for (int i = 0; i < 40 && !button->hasActiveFocus(); ++i)
            pressKey(ui.window, Qt::Key_Tab);
        QVERIFY(button->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        auto *dialog = ui.window->findChild<QObject *>("indexDialog");
        QTRY_VERIFY_WITH_TIMEOUT(dialog->property("opened").toBool(), kWorkerMs);
        auto *sheet = dialog->property("contentItem").value<QQuickItem *>();
        QTRY_VERIFY_WITH_TIMEOUT(named(sheet, online ? "indexSheetFetch" : "indexSheetOffline"), kWorkerMs);
        QCOMPARE(bool(named(sheet, "indexSheetOffline")), !online);
        QCOMPARE(bool(named(sheet, "indexSheetFetch")), online); // no promise that can't be kept
        if (online) {
            QCOMPARE(named(sheet, "indexSheetFetch")->property("text").toString(),
                     QString("It downloads thumbnails of 5,000 photos from iCloud, about 500 MB, and looks for faces in them."));
            QCOMPARE(named(sheet, "indexSheetLeft")->property("text").toString(), QString("2,000 more are left for another time."));
            // An index made with --cpu hasn't got what the graphics card needs.
            QVERIFY(named(sheet, "indexSheetGpu"));
            QVERIFY(named(sheet, "indexSheetGpu")->property("text").toString().endsWith("up to 2.4 GB."));
        }
        QCOMPARE(named(sheet, "indexStartButton")->isEnabled(), online);
        QTRY_VERIFY_WITH_TIMEOUT(named(sheet, online ? "indexStartButton" : "indexCancelButton")->hasActiveFocus(), kWorkerMs);
        settle(ui.window);
        ui.snapshot("sheet");
        const int asked = worker.asked().size();
        pressKey(ui.window, Qt::Key_Return);
        if (!online) { // Return is Cancel's
            QTRY_VERIFY_WITH_TIMEOUT(!dialog->property("visible").toBool(), kWorkerMs);
            QVERIFY(!ui.backend->isIndexRunning());
            QCOMPARE(worker.asked().size(), asked);
            return;
        }
        QTRY_VERIFY_WITH_TIMEOUT(!dialog->property("visible").toBool(), kWorkerMs);
        QTRY_COMPARE_WITH_TIMEOUT(named(ui.root, "peopleIndexStatus")->property("text").toString(), QString("Downloading photos for search: 20 of 5,000"), kWorkerMs);
        QCOMPARE(worker.asked().last(), QString("index --json --fetch-thumbnails --fetch-limit 5000"));
        settle(ui.window);
        ui.snapshot("running");
        worker.people(peopleCounts(), 620, 648);
        auto *popup = ui.window->findChild<QObject *>("syncDetailsPopup");
        click(ui.window, named(ui.root, "syncStatusButton"));
        QTRY_VERIFY_WITH_TIMEOUT(popup->property("opened").toBool(), kWorkerMs);
        auto *stop = popup->findChild<QQuickItem *>("indexStopAction");
        for (int i = 0; i < 10 && !stop->hasActiveFocus(); ++i)
            pressKey(ui.window, Qt::Key_Down);
        QVERIFY(stop->hasActiveFocus());
        pressKey(ui.window, Qt::Key_Return);
        QTRY_VERIFY_WITH_TIMEOUT(!ui.backend->isIndexRunning(), kWorkerMs);
        QCOMPARE(worker.stopped(), 1);
        QCOMPARE(ui.backend->noticeMessage(), QString("Stopped. What is done is kept."));
        QTRY_COMPARE_WITH_TIMEOUT(named(ui.root, "peopleNote")->property("text").toString(), QString("Faces checked in 620 of 648 photos so far"), kWorkerMs);
        ui.warnings.removeIf([](const QString &warning) { return warning.contains("crop-lost"); }); // the fixture's lost picture
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }

    void searchFieldFitsTheToolbar_data() {
        QTest::addColumn<QString>("language");
        QTest::addColumn<int>("width");
        for (const char *language : {"en", "ar", "de"}) {
            for (const int width : {1500, 1000, 640})
                QTest::addRow("%s-%d", language, width) << QString(language) << width;
        }
    }
    void searchFieldFitsTheToolbar() {
        QFETCH(QString, language);
        QFETCH(int, width);
        UiHarness ui;
        QVERIFY(ui.init(QStringLiteral("search-fit-%1-%2").arg(language).arg(width), language, false, seedMultiYearCatalog));
        QTRY_COMPARE(ui.backend->totalCount(), 648);
        if (width < 700)
            ui.window->setProperty("sidebarOpen", false);
        ui.window->resize(width, 700);
        QTRY_COMPARE(ui.root->width(), qreal(width));
        // Down to where the field has no room: how wide that is depends on the font, and the QA
        // runner's empty home folder has another one than a desktop.
        if (language == "de" && width == 640) {
            settle(ui.window);
            while (named(ui.root, "searchBox")->width() >= 90) {
                QVERIFY(width > 400);
                ui.window->resize(width -= 20, 700);
                QTRY_COMPARE(ui.root->width(), qreal(width));
                settle(ui.window);
            }
        }
        SearchWorker worker(ui.dir.filePath("data"));
        worker.find({"2019-03-2"});
        const auto rect = [&](const char *name) {
            auto *item = named(ui.root, name);
            return item && item->isVisible() ? item->mapRectToScene(QRectF(0, 0, item->width(), item->height())) : QRectF();
        };
        const auto fits = [&](const QStringList &others) {
            settle(ui.window);
            const QRectF box = rect("searchBox");
            QVERIFY(box.width() >= 34);
            QVERIFY(box.left() >= 0 && box.right() <= width);
            for (const QString &other : others)
                QVERIFY2(!rect(qPrintable(other)).intersects(box), qPrintable(other));
        };
        const QStringList buttons{"gridInfoButton", "exportButton", "refreshButton"};
        const QStringList all = QStringList{"viewHeading", "photoCountLabel", "granularitySwitcher"} + buttons;
        fits(all);
        // Where the field has no room, the magnifying glass is a button, also once it was used.
        const auto button = [&]() -> QAccessibleInterface * {
            QList<QAccessibleInterface *> open{QAccessible::queryAccessibleInterface(ui.window)};
            while (!open.isEmpty()) {
                QAccessibleInterface *item = open.takeFirst();
                if (item && item->object() && item->object()->objectName() == "searchBox")
                    return item;
                for (int i = 0; item && i < item->childCount(); ++i)
                    open << item->child(i);
            }
            return nullptr;
        };
        QVERIFY(button());
        const qreal resting = rect("searchBox").width();
        pressChar(ui.window, '/');
        QTRY_VERIFY_WITH_TIMEOUT(rect("searchBox").width() >= qMax(resting, 200.0), kWorkerMs);
        fits(buttons); // to type in, it may cover the rest
        ui.snapshot("focused");
        typeText(ui.window, "dogs 2019");
        pressKey(ui.window, Qt::Key_Return);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->totalCount(), 1, kWorkerMs);
        QTRY_VERIFY_WITH_TIMEOUT(!named(ui.root, "searchInput")->hasActiveFocus(), kWorkerMs);
        fits(QStringList{"viewHeading", "photoCountLabel"} + buttons);
        ui.snapshot("results");
        pressKey(ui.window, Qt::Key_Escape);
        QTRY_COMPARE_WITH_TIMEOUT(ui.backend->activeView(), QString("all"), kWorkerMs);
        settle(ui.window);
        const bool room = named(ui.root, "searchFieldLoader")->isVisible();
        QCOMPARE(room, resting >= 90);
        if (language == "de" && width <= 640)
            QVERIFY(!room);
        QCOMPARE(button() == nullptr, room);
        if (!room) {
            button()->actionInterface()->doAction(QAccessibleActionInterface::pressAction());
            QTRY_VERIFY_WITH_TIMEOUT(named(ui.root, "searchInput")->hasActiveFocus(), kWorkerMs);
            QVERIFY(!button());
        }
        QVERIFY2(ui.warnings.isEmpty(), qPrintable(ui.warnings.join('\n')));
    }
};

QTEST_MAIN(QaUiTests)
#include "qa_ui_tests.moc"
