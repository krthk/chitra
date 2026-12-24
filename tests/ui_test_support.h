#pragma once
// Click-through UI tests: what every ui_tests_<domain>.cpp shares.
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
#include "test_runner.h"

namespace chitra_test {


inline bool isOffscreenPlatform() {
    return QGuiApplication::platformName().contains(QStringLiteral("offscreen"), Qt::CaseInsensitive);
}

inline QString graphicsApiName(QSGRendererInterface::GraphicsApi api) {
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

inline QQuickItem *findItem(QQuickItem *root, const std::function<bool(QQuickItem *)> &matches) {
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

inline void collectNamed(QQuickItem *root, const QString &name, QList<QPointer<QQuickItem>> &out) {
    if (!root)
        return;
    if (root->objectName() == name)
        out.append(root);
    const auto children = root->childItems();
    for (QQuickItem *child : children)
        collectNamed(child, name, out);
}

inline QQuickItem *named(QQuickItem *root, const QString &name) {
    return findItem(root, [&](QQuickItem *i) { return i->objectName() == name; });
}

// Every visible item of that name, in the order they are laid out in the tree.
inline QList<QQuickItem *> allNamed(QQuickItem *root, const QString &name) {
    QList<QQuickItem *> found;
    if (root->objectName() == name && root->isVisible())
        found << root;
    for (QQuickItem *child : root->childItems())
        found << allNamed(child, name);
    return found;
}

// The keys of every row the shortcuts panel (?) shows.
inline QStringList shortcutKeys(QQuickItem *root) {
    QStringList keys;
    for (QQuickItem *row : allNamed(root, "shortcutRow"))
        keys << row->property("keys").toString();
    return keys;
}

inline QVariantMap mapProperty(QQuickItem *item, const char *name) {
    const QVariant value = item->property(name);
    return value.canConvert<QJSValue>() ? value.value<QJSValue>().toVariant().toMap() : value.toMap();
}

inline bool inViewport(QQuickItem *item, QQuickItem *viewport) {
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
inline void settle(QQuickWindow *window) {
    QVERIFY2(QQuickTest::qWaitForPolish(window), "window still has items waiting for polish");
}

// Clicks where the item is now, without running the event loop first.
inline void clickPlaced(QQuickWindow *window, QQuickItem *item, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    QVERIFY2(item != nullptr, "Attempted to click null QQuickItem");
    QVERIFY2(item->isVisible() && item->width() > 0 && item->height() > 0,
             qPrintable(QStringLiteral("Item not clickable: %1").arg(item->objectName())));
    const QPoint point = item->mapToScene(QPointF(item->width() / 2, item->height() / 2)).toPoint();
    QTest::mouseMove(window, point);
    QTest::mouseClick(window, Qt::LeftButton, modifiers, point);
}

inline void click(QQuickWindow *window, QQuickItem *item, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    QPointer<QQuickItem> target(item);
    QVERIFY2(target != nullptr, "Attempted to click null QQuickItem");
    settle(window);
    QVERIFY2(target != nullptr, "Click target was destroyed during settle");
    clickPlaced(window, target, modifiers);
}

// For items a model can rebuild while the window settles, such as map pins: looks the item
// up only after that, so the click can't land on a deleted one (#345).
inline void clickNamed(QQuickWindow *window, QQuickItem *root, const QString &name) {
    settle(window);
    clickPlaced(window, named(root, name));
}

inline void rightClick(QQuickWindow *window, QQuickItem *item, QPointF localPos = QPointF(-1, -1)) {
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
inline void waitForPlaced(QQuickWindow *window, QQuickItem *item) {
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
inline void useDefaultWindowSize(QQuickWindow *window) {
    window->resize(1120, 740);
    QTRY_COMPARE(window->contentItem()->size(), QSizeF(1120, 740));
}

// Presses at the item's centre and moves by delta in steps, leaving the button held: a drag
// that has not been released yet. Release with QTest::mouseRelease at the returned point.
inline QPoint pressAndDrag(QQuickWindow *window, QQuickItem *item, const QPoint &delta) {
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

inline void doubleClick(QQuickWindow *window, QQuickItem *item) {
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
inline bool scrollStopped(const QObject *scroller) {
    return !scroller->property("easing").toBool() && !scroller->property("coasting").toBool();
}

inline void wheel(QQuickWindow *window, QQuickItem *item, int delta) {
    QVERIFY2(item != nullptr, "Attempted to wheel null QQuickItem");
    settle(window);
    const QPointF pos = item->mapToScene(QPointF(item->width() / 2, item->height() / 2));
    QWheelEvent event(pos, window->mapToGlobal(pos.toPoint()), QPoint(), QPoint(0, delta),
                      Qt::NoButton, Qt::NoModifier, Qt::NoScrollPhase, false);
    event.setTimestamp(QTest::lastMouseTimestamp += 10);
    InputClock::tick(10);
    QCoreApplication::sendEvent(window, &event);
}

inline void wheelAt(QQuickWindow *window, const QPoint &scenePos, int delta) {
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
inline const QPointingDevice *waylandSeatDevice() {
    static QPointingDevice *device = [] {
        auto *d = new QPointingDevice(QStringLiteral("touchpad"), 0, QInputDevice::DeviceType::TouchPad,
                                      QPointingDevice::PointerType::Finger,
                                      QInputDevice::Capability::Position, 5, 0);
        return d;
    }();
    return device;
}

inline void waylandWheel(QQuickWindow *window, QQuickItem *item, int notches, int gapMs = 10) {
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
inline void touchpadScroll(QQuickWindow *window, const QPointF &scenePos, int angleDelta, int events,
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
inline void touchpadPinch(QQuickWindow *window, const QPointF &scenePos, const QList<qreal> &steps) {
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

inline void pressKey(QQuickWindow *window, Qt::Key key, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    if (!window->isActive()) {
        window->requestActivate();
        QTest::qWait(25);
    }
    QTest::keyClick(window, key, modifiers);
}

inline void pressChar(QQuickWindow *window, char ch, Qt::KeyboardModifiers modifiers = Qt::NoModifier) {
    if (!window->isActive()) {
        window->requestActivate();
        QTest::qWait(25);
    }
    QTest::keyClick(window, ch, modifiers);
}

// Types ASCII text into the focused item, a key press per character (QTest::keyClicks
// takes only widgets).
inline void typeText(QQuickWindow *window, const QString &text) {
    for (const QChar ch : text)
        pressChar(window, char(ch.unicode()));
}

inline bool writeFile(const QString &path, const QByteArray &data) {
    QFile file(path);
    return file.open(QIODevice::WriteOnly) && file.write(data) == data.size();
}

inline bool saveSolidPng(const QString &path, const QColor &color, int w = 96, int h = 72) {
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
inline QImage grabScene(QQuickWindow *window) {
    QImage frame = window->grabWindow();
    if (!frame.isNull() && window->width() > 0)
        frame.setDevicePixelRatio(qreal(frame.width()) / window->width());
    return frame;
}

// The physical pixels of a scene-coordinate rectangle.
inline QImage cropScene(const QImage &frame, const QRect &scene) {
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
inline QStringList unnamedControls(QQuickItem *root) {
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

inline bool seedMultiYearCatalog(const QString &dataDir, const QString &rootDir) {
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
inline bool seedPeopleCatalog(const QString &dataDir, const QString &rootDir) {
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
inline bool seedFewYearsCatalog(const QString &dataDir, const QString &rootDir) {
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
inline bool seedTimelineYearsCatalog(const QString &dataDir, const QString &rootDir, int firstYear) {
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

inline bool seedManyYearsCatalog(const QString &dataDir, const QString &rootDir) {
    return seedTimelineYearsCatalog(dataDir, rootDir, 1960);
}

// 14 populated years across a 122-year span (2015..2026 plus stray EXIF outlier dates 1970 & 1904):
// tests that decade collapse keys off populated year count vs rail height, not (maxYear - minYear).
inline bool seedOutlierYearsCatalog(const QString &dataDir, const QString &rootDir) {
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
inline bool seedCachedICloudPhotos(const QString &dataDir, const QString &rootDir) {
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

// iCloud photos "sel-000"… of one day, newest first, each with its own colour cached as thumbnail
// and original; sel-001 is a favorite.
inline bool seedSelectable(const QString &dataDir, const QString &rootDir, int count) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    chitra::SourceInfo icloud;
    icloud.sourceId = "icloud";
    icloud.kind = "icloud";
    icloud.label = "iCloud Photos";
    if (!db.open() || !db.upsertSource(icloud))
        return false;
    chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
    QVector<chitra::LightAsset> photos;
    for (int i = 0; i < count; ++i) {
        chitra::LightAsset a;
        a.sourceId = icloud.sourceId;
        a.assetId = QString("sel-%1").arg(i, 3, 10, QLatin1Char('0'));
        a.filename = a.assetId + ".PNG";
        a.localDay = 20261115;
        a.captureEpochMs = QDateTime(QDate(2026, 11, 15), QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - i * 1000;
        a.width = 96;
        a.height = 72;
        if (i == 1)
            a.flags |= chitra::FlagFavorite;
        photos.push_back(a);
        if (i >= 40) // enough on screen; a large selection needs no pixels
            continue;
        QImage image(96, 72, QImage::Format_RGB32);
        image.fill(QColor::fromHsv(i * 9, 200, 200));
        QByteArray png;
        QBuffer buffer(&png);
        if (!buffer.open(QIODevice::WriteOnly) || !image.save(&buffer, "PNG"))
            return false;
        for (const chitra::CacheTier tier : {chitra::CacheTier::Thumb, chitra::CacheTier::Original}) {
            if (cache.storeBytes(a.compositeKey(), tier, "png", png).isEmpty())
                return false;
        }
    }
    return fixtures::seedAssets(db, icloud.sourceId, photos);
}

// #49 fixture: five years of iCloud photos (40 a month, ids "yyyy-MM-i") with no thumbnail on
// disk, like the years the eager prefetch hasn't reached.
inline bool seedUncachedICloudYears(const QString &dataDir, const QString &) {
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
inline QString recordingSidecar(const QString &directory) {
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
inline QList<QJsonObject> recordedCommands(const QString &sidecar) {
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

inline bool isThumbFetch(const QJsonObject &cmd, const QString &priority) {
    return cmd.value("cmd").toString() == "fetch_assets" && cmd.value("tier").toString() == "thumb"
        && cmd.value("priority").toString() == priority;
}

inline bool isThumbCancel(const QJsonObject &cmd) {
    return cmd.value("cmd").toString() == "cancel_fetches" && cmd.value("tier").toString() == "thumb";
}

// The recorder's log once it has caught up with the app: every command sent before this call,
// then one marker, a fetch for `markerId` alone (a photo without a thumbnail that nothing
// else asks for by itself). The recorder is another process, so a command the app has just
// sent may not be in its log yet; it logs in order. Empty on a timeout.
inline QList<QJsonObject> caughtUpCommands(chitra::Backend *backend, const QString &sidecar, const QString &markerId) {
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
inline bool seedCappedICloud(const QString &dataDir, const QString &rootDir) {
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

inline bool isGreenPixel(const QColor &c) { return c.green() > 100 && c.red() < 80 && c.blue() < 110; }

inline bool isRedPixel(const QColor &c) { return c.red() > 150 && c.green() < 100 && c.blue() < 110; }
inline bool isBluePixel(const QColor &c) { return c.blue() > 150 && c.red() < 100; }
inline bool isYellowPixel(const QColor &c) { return c.red() > 180 && c.green() > 160 && c.blue() < 90; }

// #10 fixture: a 2400x1600 photo with a solid red third, a 1 px checker, and a solid blue third,
// plus a second small photo so stepping can reset zoom.
inline bool seedZoomCatalog(const QString &dataDir, const QString &rootDir) {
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
inline bool seedInfoCatalog(const QString &dataDir, const QString &rootDir) {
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

// Drive the real backend at its external sidecar boundary; state and media stay synthetic.
inline QString syncStatusSidecar(const QString &directory) {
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

inline bool syncStatusState(const QString &directory, const QString &auth, const QString &phase, bool holdStop = false, int synced = 125480,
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
inline bool execCatalog(const QString &dataDir, const QByteArray &sql) {
    sqlite3 *raw = nullptr;
    if (sqlite3_open(QDir(dataDir).filePath("catalog.db").toUtf8().constData(), &raw) != SQLITE_OK)
        return false;
    sqlite3_busy_timeout(raw, 5000);
    const int rc = sqlite3_exec(raw, sql.constData(), nullptr, nullptr, nullptr);
    sqlite3_close(raw);
    return rc == SQLITE_OK;
}

// seedMultiYearCatalog, last looked at when added times were 1000, with one photo added since.
inline bool seedOneNewPhoto(const QString &dataDir, const QString &rootDir) {
    return seedMultiYearCatalog(dataDir, rootDir)
        && execCatalog(dataDir, "UPDATE sources SET last_opened_epoch_ms = 1000 WHERE source_id = 'icloud';"
                                "UPDATE assets SET added_epoch_ms = 500;"
                                "UPDATE assets SET added_epoch_ms = 2000 WHERE asset_id = '2026-12-0';");
}

// A photo newer than everything in seedMultiYearCatalog, synced with its thumbnail.
inline bool addNewestPhoto(const QString &dataDir, const QByteArray &id, int day, int addedMs) {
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

inline qint64 storedNewCutoff(const QString &dataDir) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!db.open())
        return -1;
    for (const auto &source : db.listSources(false))
        if (source.sourceId == QLatin1String("icloud"))
            return source.lastOpenedEpochMs;
    return -1;
}

// A signed-in sidecar that reports a catalog change for every sync it is asked for.
inline QString catalogBatchSidecar(const QString &directory) {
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
inline bool seedICloudLibrary(const QString &dataDir, const QString &rootDir) {
    return seedMultiYearCatalog(dataDir, rootDir)
        && execCatalog(dataDir, "UPDATE sources SET last_opened_epoch_ms = 1000, account_id = 'first' "
                                "WHERE source_id = 'icloud';");
}

// A sidecar whose cached session belongs to another account than the library. The first
// clear_library fails, the next one works and the new account's only photo is synced.
inline QString otherAccountSidecar(const QString &directory) {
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
inline QString signOutSidecar(const QString &directory, const QString &state = QStringLiteral("authenticated")) {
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

// Lets the removal the sign-out sidecar is in the middle of end, well or badly. The sidecar reads
// the file the moment it is there, so it is put in place whole.
inline bool finishSignOutRemoval(const QTemporaryDir &dir, const QByteArray &how = {}) {
    const QString part = dir.filePath("finish.part");
    return writeFile(part, how) && QFile::rename(part, dir.filePath("finish"));
}

inline int sentToSignOutSidecar(const QTemporaryDir &dir, const QByteArray &command) {
    QFile log(dir.filePath("sign-out.commands"));
    return log.open(QIODevice::ReadOnly) ? int(log.readAll().split('\n').count(command)) : 0;
}

// F1.18 slideshow fixture: six iCloud photos on one day, newest first. s2's display image is
// corrupt, s3 is a video whose still is blue, s4 a Live Photo with its clip on disk, and s5
// wraps round to s0. Each photo is 1-coloured, so a pixel names it. The interval is long
// enough never to pass by itself: tests trigger the timer instead.
inline const QColor kSlideRed("#d02040"), kSlideGreen("#20a050"), kSlideBlue("#2050d0"), kSlideAmber("#c88a20"),
    kSlidePurple("#8040c0");

inline bool writeSlideshowConfig(const QString &rootDir) {
    return QDir().mkpath(QDir(rootDir).filePath("config/chitra"))
        && writeFile(QDir(rootDir).filePath("config/chitra/config.toml"), "[slideshow]\ninterval_s = 600\n");
}

inline QByteArray solidPngBytes(const QColor &color, int w = 160, int h = 120) {
    QImage img(w, h, QImage::Format_RGB32);
    img.fill(color);
    QByteArray out;
    QBuffer buffer(&out);
    buffer.open(QIODevice::WriteOnly);
    img.save(&buffer, "PNG");
    return out;
}

inline chitra::LightAsset slideshowAsset(int i, quint8 flags = chitra::FlagNone) {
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

inline bool seedSlideshowCatalog(const QString &dataDir, const QString &rootDir) {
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
inline QObject *slideshowPopup(QQuickItem *root) {
    auto *loader = named(root, "slideshowLoader");
    return loader ? loader->property("item").value<QObject *>() : nullptr;
}

// Whether c lies on the line from a to b (a crossfade's frame), within tol per channel.
inline bool isBlendOf(const QColor &c, const QColor &a, const QColor &b, int tol = 14) {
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

inline bool sameColor(const QColor &a, const QColor &b, int tol = 14) {
    return isBlendOf(a, b, b, tol);
}

} // namespace chitra_test

using namespace chitra_test;


// What every class of the suite inherits, so each is set up the same way.
class UiTestBase : public QObject {
    Q_OBJECT

protected:
    static QRectF sceneRect(QQuickItem *item) { return item->mapRectToScene(QRectF(0, 0, item->width(), item->height())); }

    // What the grid's bar shows is exactly `expected`, from its leading side to its trailing one,
    // with nothing on top of anything else or past the bar's ends.
    static void verifyBar(const UiHarness &ui, const QStringList &expected) {
        settle(ui.window);
        auto *bar = named(ui.root, "gridBar");
        QVERIFY(bar && bar->isVisible());
        const QRectF inside = sceneRect(bar);
        const bool rtl = QGuiApplication::layoutDirection() == Qt::RightToLeft;
        for (const char *name : {"selectionClearButton", "selectionCountLabel", "viewHeading", "photoCountLabel",
                                 "viewLibraryLabel", "newPhotosBadge", "searchBox", "selectionFavoriteButton",
                                 "selectionCopyButton", "exportButton", "selectionDeleteButton",
                                 "gridInfoButton", "importButton"}) {
            auto *item = named(ui.root, name);
            QVERIFY2(item, name);
            QVERIFY2(item->isVisible() == expected.contains(QLatin1String(name)), name);
        }
        qreal edge = 0; // how far the bar is taken, from its leading side
        for (const QString &name : expected) {
            auto *item = named(ui.root, name);
            QVERIFY2(item && item->isVisible() && item->width() > 0, qPrintable(name));
            const QRectF rect = sceneRect(item);
            QVERIFY2(inside.contains(rect), qPrintable(name));
            const qreal start = rtl ? inside.right() - rect.right() : rect.left() - inside.left();
            QVERIFY2(start >= edge, qPrintable(QStringLiteral("%1 starts at %2, before %3").arg(name).arg(start).arg(edge)));
            edge = start + rect.width();
        }
    }

protected slots:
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

private slots:
    void initTestCase() {
        QQuickStyle::setStyle("Material");
        letNewChildrenBeStopped();
    }
};
