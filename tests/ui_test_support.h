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
#include <QPainter>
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
#include "source_dir.h"
#include "cachemanager.h"
#include "catalogdb.h"
#include "config.h"
#include "demo.h"
#include "singleinstance.h"
#include "filepicker.h"
#include "theme.h"
#include "translator.h"

#include "fixture_assets.h"
#include "standin.h"
#include "search_worker.h"
#include "syncbridge.h"
#include "test_runner.h"

namespace chitra_test {

// In the paced run (CHITRA_TEST_PACE_MS, docs/qa.md) the app comes to rest before every click and key press. For a
// test of input that comes sooner than that: a double-click, a key while the last one is still at work. While one of
// these lives, input isn't held back. Not for a test that merely fails when paced: that one is a flake.
struct AtSpeed {
    static inline int count = 0;
    static inline int waits = 0; // how often input was held back
    AtSpeed() { ++count; }
    ~AtSpeed() { --count; }
    Q_DISABLE_COPY_MOVE(AtSpeed)
};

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

// A mouse wheel notch with Ctrl held, at a place in the window.
inline void ctrlWheel(QQuickWindow *window, const QPointF &scenePos, int notches) {
    QWheelEvent event(scenePos, window->mapToGlobal(scenePos), QPoint(0, 15 * notches), QPoint(0, 120 * notches),
                      Qt::NoButton, Qt::ControlModifier, Qt::NoScrollPhase, false, Qt::MouseEventNotSynthesized,
                      waylandSeatDevice());
    event.setTimestamp(QTest::lastMouseTimestamp += 10);
    InputClock::tick(10);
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

// Esc until the search is over and the field has let go of the keyboard: one takes the keyboard to the photos, and
// another ends a search they are of. Fails here if two don't.
inline void clearSearch(QQuickWindow *window, QQuickItem *root) {
    QQuickItem *input = named(root, "searchInput"); // none until the field is first used
    if (!input)
        return;
    const auto inUse = [&] {
        return input->hasActiveFocus() || !input->property("text").toString().isEmpty() || named(root, "searchChip0");
    };
    for (int i = 0; i < 2 && inUse(); ++i)
        pressKey(window, Qt::Key_Escape);
    QVERIFY2(!inUse(), qPrintable(QString("still in use after two Esc: \"%1\", focused %2, chips %3")
                                      .arg(input->property("text").toString())
                                      .arg(input->hasActiveFocus())
                                      .arg(named(root, "searchChip0") != nullptr)));
}

// The field is in use and the shelf under the bar has opened (#697), once its first lists were counted: from
// then on the photos stay where they are while the field is typed in. Its height, by which they moved down.
inline qreal waitForSearchShelf(QQuickWindow *window, QQuickItem *root) {
    QQuickItem *shelf = nullptr;
    [&] { QTRY_VERIFY_WITH_TIMEOUT((shelf = named(root, "searchShelf")) && shelf->property("shown").toBool(), 30000); }();
    settle(window);
    return shelf && shelf->property("shown").toBool() ? shelf->height() : -1;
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
    if (text.isEmpty())
        return;
    pressChar(window, char(text.at(0).unicode()));
    const AtSpeed oneGo; // paced, only its first letter waits
    for (const QChar ch : text.mid(1))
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

inline QByteArray solidPngBytes(const QColor &color, int w = 160, int h = 120) {
    QImage img(w, h, QImage::Format_RGB32);
    img.fill(color);
    QByteArray out;
    QBuffer buffer(&out);
    buffer.open(QIODevice::WriteOnly);
    img.save(&buffer, "PNG");
    return out;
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

// The recording on for one test (CHITRA_RECORD), into dir, with the ring's runtime directory
// (XDG_RUNTIME_DIR, recorder.h) the temporary directory too: all of it gone when the test
// ends, and the environment as it was. Declare it before the UiHarness.
struct TestRecording {
    QTemporaryDir temp;
    const QString dir = QDir(temp.path()).filePath("rec");
    const QByteArray oldRuntime = qgetenv("XDG_RUNTIME_DIR");
    const bool hadRuntime = qEnvironmentVariableIsSet("XDG_RUNTIME_DIR");

    TestRecording() {
        qputenv("CHITRA_RECORD", "1");
        qputenv("CHITRA_RECORD_DIR", dir.toUtf8());
        qputenv("XDG_RUNTIME_DIR", temp.path().toUtf8()); // 0700, as a runtime directory is
    }
    ~TestRecording() {
        qunsetenv("CHITRA_RECORD");
        qunsetenv("CHITRA_RECORD_DIR");
        if (hadRuntime)
            qputenv("XDG_RUNTIME_DIR", oldRuntime);
        else
            qunsetenv("XDG_RUNTIME_DIR");
    }
};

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
    // Every notice shown, in order. A notice hides itself after a few seconds, so a test that
    // waits for something else first reads this, not backend->noticeMessage().
    QStringList notices;
    QMetaObject::Connection noticeWatch; // cut first as the harness goes: ~Backend clears its notice
    QQuickWindow *window = nullptr;
    QQuickItem *root = nullptr;
    QString artifactPrefix;
    bool initialized = false;
    bool icloudWrites = true; // the app's default; false writes writes = false to config.toml
    QByteArray configText; // written to config.toml before the backend starts
    bool demo = false;
    bool openSignIn = false;
    bool autoIndex = false; // as in the app, but on a computer that is plugged in
    chitra::Backend::Options::Reader reader = chitra::Backend::Options::Reader::Never;
    // Hyprland's input:touchpad:scroll_factor, answered by a fake hyprctl; 0 runs
    // without Hyprland. Omarchy sets 0.4, and the touchpad recordings were made there.
    // Use a factor other than 1: init waits until the theme has read it.
    qreal hyprlandTouchpadScrollFactor = 0;
    bool desktopAnimations = true; // false: the fake hyprctl says Hyprland's are off
    // What the app asked to open in another app (config.toml, and Open with…, as tests have no
    // app chooser); nothing is really opened.
    QList<QUrl> openedUrls;
    bool openerWorks = true;
    std::function<void()> whileOpening; // runs inside the opener, before it answers
    QThreadPool *ioPool = nullptr; // the backend's, to keep its two workers busy

    ~UiHarness();

    bool init(const QString &prefix,
              const QString &language = QStringLiteral("en"),
              bool light = false,
              const std::function<bool(const QString &dataDir, const QString &rootDir)> &seedDb = {},
              const QString &syncExecutable = QString(),
              bool autoStartICloud = false);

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
            // The photo itself, without the wash it has while the pointer is on it (#789).
            QPointer<QQuickItem> wash = named(root, "tileHoverWash");
            if (wash)
                wash->setVisible(false);
            window->update();
            const QImage frame = grabScene(window);
            if (wash)
                wash->setVisible(true);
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

// Opens the catalog and adds the iCloud source.
inline bool addICloudSource(chitra::CatalogDb &db) {
    return db.open() && db.upsertSource({"icloud", "icloud", "iCloud Photos", "{}", 0, 0});
}

// A 96x72 iCloud photo "<id>.png" taken at noon UTC on `day`, or that many seconds before.
inline chitra::LightAsset photo(const QString &id, const QDate &day, int secondsBefore = 0) {
    chitra::LightAsset a;
    a.sourceId = "icloud";
    a.assetId = id;
    a.filename = id + ".png";
    a.localDay = day.year() * 10000 + day.month() * 100 + day.day();
    a.captureEpochMs = QDateTime(day, QTime(12, 0), QTimeZone::UTC).toMSecsSinceEpoch() - secondsBefore * 1000;
    a.width = 96;
    a.height = 72;
    return a;
}

// Adds the photos "yyyy-MM-0"… of a month, newest first, all with the picture at `path`.
inline void addMonth(QVector<chitra::LightAsset> &assets, QHash<QString, QString> &files, const QDate &date, int count,
                     const QString &path) {
    for (int i = 0; i < count; ++i) {
        assets.push_back(photo(date.toString("yyyy-MM-") + QString::number(i), date, i));
        files.insert(assets.last().assetId, path);
    }
}

// Whether the window's popup of that name is open.
inline bool popupOpen(const UiHarness &ui, const char *name) {
    auto *popup = ui.window->findChild<QObject *>(name);
    return popup && popup->property("opened").toBool();
}

inline bool seedMultiYearCatalog(const QString &dataDir, const QString &rootDir) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!addICloudSource(db))
        return false;
    QVector<chitra::LightAsset> assets;
    QHash<QString, QString> files;
    assets.reserve(108 * 6);
    for (QDate month(2018, 1, 15); month <= QDate(2026, 12, 15); month = month.addMonths(1)) {
        const QColor color = (month == QDate(2019, 3, 15)) ? QColor("#d02040") : QColor("#208050");
        const QString path = QDir(rootDir).filePath(month.toString("yyyy-MM") + ".png");
        if (!saveSolidPng(path, color))
            return false;
        addMonth(assets, files, month, 6, path);
        assets[assets.size() - 6].flags = chitra::FlagFavorite;
    }
    return fixtures::seedAssets(db, "icloud", assets, files);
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

// A picture for cover crops: red, with a green band at the start of its longer side and a blue one at its
// end, each 15% of it. Returns its file URL.
inline QString bandedPicture(const QString &path, const QSize &size) {
    QImage image(size, QImage::Format_RGB32);
    image.fill(QColor("#d02040"));
    const bool wide = size.width() > size.height();
    const int band = (wide ? size.width() : size.height()) * 15 / 100;
    QPainter painter(&image);
    painter.fillRect(wide ? QRect(0, 0, band, size.height()) : QRect(0, 0, size.width(), band), QColor("#208050"));
    painter.fillRect(wide ? QRect(size.width() - band, 0, band, size.height())
                          : QRect(0, size.height() - band, size.width(), band), QColor("#2040d0"));
    painter.end();
    return image.save(path) ? QUrl::fromLocalFile(path).toString() : QString();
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
            || !QFile::copy(sourcePath("fixtures/portraits/crop-") + name + ".jpg", folder + '/' + hash + ".jpg"))
            return false;
    }
    return execCatalog(dataDir, sql.toUtf8());
}

// How many photos seedPeopleCatalog's people are in: John Adams in most, the Qs in ever fewer.
inline QMap<QString, int> peopleCounts() {
    QMap<QString, int> counts{{"p-adams", 640}, {"p-jefferson", 600}, {"p-washington", 1}, {"p-lost", -1}};
    for (int i = 1; i <= 16; ++i)
        counts.insert(QStringLiteral("q%1").arg(i, 2, 10, QLatin1Char('0')), 500 - i);
    return counts;
}

// A small library spanning only 2023..2025 (like a single album): with so few years, each
// year's band on the fisheye rail is taller than the expanded-year height.
inline bool seedFewYearsCatalog(const QString &dataDir, const QString &rootDir) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    const QString path = QDir(rootDir).filePath("few-years.png");
    if (!addICloudSource(db) || !saveSolidPng(path, QColor("#208050")))
        return false;
    QVector<chitra::LightAsset> assets;
    QHash<QString, QString> files;
    for (QDate month(2023, 6, 15); month <= QDate(2025, 4, 15); month = month.addMonths(2))
        addMonth(assets, files, month, 3, path);
    return fixtures::seedAssets(db, "icloud", assets, files);
}

// A 68-year family archive (1960..2026 plus a sparse 1-photo oldest decade in 1954, spanning
// 8 decades) that exceeds the flat timeline rail's vertical capacity, with distinct solid-color
// marker months in multiple decades and a short oldest decade (< 1 viewport tall).
inline bool seedTimelineYearsCatalog(const QString &dataDir, const QString &rootDir, int firstYear) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    const QString greenPath = QDir(rootDir).filePath("many-green.png");
    const QString bluePath = QDir(rootDir).filePath("many-blue.png");
    const QString redPath = QDir(rootDir).filePath("many-red.png");
    const QString purplePath = QDir(rootDir).filePath("many-purple.png");
    if (!addICloudSource(db) || !saveSolidPng(greenPath, QColor("#208050")) || !saveSolidPng(bluePath, QColor("#2050d0"))
            || !saveSolidPng(redPath, QColor("#d02040")) || !saveSolidPng(purplePath, QColor("#9020c0")))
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
            const QString path = (year == 2025 && month == 7) ? bluePath
                               : (year == 1994 && month == 6) ? redPath
                               : (year == 1975 && month == 9) ? purplePath
                               : greenPath;
            addMonth(assets, files, QDate(year, month, 15), countPerMonth, path);
        }
    }
    return fixtures::seedAssets(db, "icloud", assets, files);
}

inline bool seedManyYearsCatalog(const QString &dataDir, const QString &rootDir) {
    return seedTimelineYearsCatalog(dataDir, rootDir, 1960);
}

// 14 populated years across a 122-year span (2015..2026 plus stray EXIF outlier dates 1970 & 1904):
// tests that decade collapse keys off populated year count vs rail height, not (maxYear - minYear).
inline bool seedOutlierYearsCatalog(const QString &dataDir, const QString &rootDir) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    const QString greenPath = QDir(rootDir).filePath("outlier-green.png");
    const QString redPath = QDir(rootDir).filePath("outlier-red.png");
    if (!addICloudSource(db) || !saveSolidPng(greenPath, QColor("#208050")) || !saveSolidPng(redPath, QColor("#d02040")))
        return false;

    QList<int> years = {1904, 1970};
    for (int y = 2015; y <= 2026; ++y)
        years.push_back(y);

    QVector<chitra::LightAsset> assets;
    QHash<QString, QString> files;
    for (int year : years)
        addMonth(assets, files, QDate(year, 5, 15), 3, (year == 1970) ? redPath : greenPath);
    return fixtures::seedAssets(db, "icloud", assets, files);
}

// 12 iCloud photos from Nov 2026 with blue cached thumbnails and no favorites.
inline bool seedCachedICloudPhotos(const QString &dataDir, const QString &rootDir) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!addICloudSource(db))
        return false;
    const QByteArray bluePng = solidPngBytes(QColor("#2050d0"), 96, 72);
    chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
    QVector<chitra::LightAsset> cloud;
    for (int i = 0; i < 12; ++i) {
        chitra::LightAsset a = photo(QString("cloud-%1").arg(i), QDate(2026, 11, 15), i);
        a.filename = a.assetId + ".HEIC";
        a.thumbChecksum = "qa-thumb-" + a.assetId;
        if (cache.storeBytes(a.thumbChecksum, chitra::CacheTier::Thumb, "png", bluePng).isEmpty())
            return false;
        cloud.push_back(a);
    }
    return fixtures::seedAssets(db, "icloud", cloud);
}

// iCloud photos "sel-000"… of one day, newest first, each with its own colour cached as thumbnail
// and original; sel-001 is a favorite.
inline bool seedSelectable(const QString &dataDir, const QString &rootDir, int count) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!addICloudSource(db))
        return false;
    chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
    QVector<chitra::LightAsset> photos;
    for (int i = 0; i < count; ++i) {
        chitra::LightAsset a = photo(QString("sel-%1").arg(i, 3, 10, QLatin1Char('0')), QDate(2026, 11, 15), i);
        a.filename = a.assetId + ".PNG";
        if (i == 1)
            a.flags |= chitra::FlagFavorite;
        photos.push_back(a);
        if (i >= 40) // enough on screen; a large selection needs no pixels
            continue;
        const QByteArray png = solidPngBytes(QColor::fromHsv(i * 9, 200, 200), 96, 72);
        for (const chitra::CacheTier tier : {chitra::CacheTier::Thumb, chitra::CacheTier::Original}) {
            if (cache.storeBytes(a.compositeKey(), tier, "png", png).isEmpty())
                return false;
        }
    }
    return fixtures::seedAssets(db, "icloud", photos);
}

// #49 fixture: five years of iCloud photos (40 a month, ids "yyyy-MM-i") with no thumbnail on
// disk, like the years the eager prefetch hasn't reached.
inline bool seedUncachedICloudYears(const QString &dataDir, const QString &) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!addICloudSource(db))
        return false;
    QVector<chitra::LightAsset> assets;
    for (QDate month(2021, 1, 15); month <= QDate(2025, 12, 15); month = month.addMonths(1)) {
        for (int i = 0; i < 40; ++i) {
            chitra::LightAsset a = photo(month.toString("yyyy-MM-") + QString::number(i), month, i);
            a.filename = a.assetId + ".HEIC";
            a.thumbChecksum = "t-" + a.assetId;
            assets.push_back(a);
        }
    }
    return fixtures::seedAssets(db, "icloud", assets);
}

// A signed-in sidecar that never answers a download and appends every command it gets to
// <script>.jsonl, in the order the app sent them.
inline QString recordingSidecar(const QString &directory) {
    return fakeSidecar(directory, "serve(log='recording-sync.jsonl', auth_resume=lambda msg: auth(apple_id='qa@example.com'))\n",
                       "recording-sync");
}

// The commands a stand-in has logged to `path` so far (complete lines only).
inline QList<QJsonObject> loggedCommands(const QString &path) {
    QFile log(path);
    QList<QJsonObject> out;
    if (!log.open(QIODevice::ReadOnly))
        return out;
    QList<QByteArray> lines = log.readAll().split('\n');
    lines.removeLast(); // empty after the last newline, or a line still being written
    for (const QByteArray &line : std::as_const(lines))
        out << QJsonDocument::fromJson(line).object();
    return out;
}

// The commands recordingSidecar has logged so far.
inline QList<QJsonObject> recordedCommands(const QString &sidecar) {
    return loggedCommands(QFileInfo(sidecar).path() + "/recording-sync.jsonl");
}

inline bool isThumbFetch(const QJsonObject &cmd, const QString &priority) {
    return cmd.value("cmd").toString() == "fetch_assets" && cmd.value("tier").toString() == "thumb"
        && cmd.value("priority").toString() == priority;
}

inline bool isThumbCancel(const QJsonObject &cmd) {
    return cmd.value("cmd").toString() == "cancel_fetches" && cmd.value("tier").toString() == "thumb";
}

// The recorder's log once it has caught up with the app: every command sent before this call,
// then one marker, a display fetch for `markerId` (a photo that nothing else opens): it goes out
// at once, where a thumbnail's would wait to share a message. The recorder is another process, so
// a command the app has just sent may not be in its log yet; it logs in order. Empty on a timeout.
inline QList<QJsonObject> caughtUpCommands(chitra::Backend *backend, const QString &sidecar, const QString &markerId) {
    const qsizetype from = recordedCommands(sidecar).size(); // past any earlier marker, which was waited for
    QList<QJsonObject> caughtUp;
    backend->icloudSource()->requestAsset(markerId, chitra::CacheTier::Display, true);
    (void)QTest::qWaitFor([&] {
        const QList<QJsonObject> cmds = recordedCommands(sidecar);
        for (qsizetype i = from; i < cmds.size(); ++i) {
            if (cmds.at(i).value("tier").toString() == "display" && cmds.at(i).value("asset_ids").toArray() == QJsonArray{markerId})
                caughtUp = cmds.first(i + 1);
        }
        return !caughtUp.isEmpty();
    });
    return caughtUp;
}

// Python for a stand-in: deliver() stores a picture as a photo's thumbnail under its checksum
// "t-<id>", atomically as the real sidecar does.
inline const QByteArray kDeliverThumb = R"PY(
import shutil
def stage(aid, png):
    rel = 'thumbs/test/' + aid + '.png'
    target = cache / rel
    target.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy(png, str(target) + '.tmp')
    os.replace(str(target) + '.tmp', target)
    return rel
def thumb_ready(aid, rel):
    return dict(event='asset_ready', asset_id=aid, tier='thumb', rel_path=rel, cache_key='t-' + aid)
def deliver(aid, png):
    emit(**thumb_ready(aid, stage(aid, png)))
)PY";

// A signed-in stand-in whose thumbnail fetches wait for a file "release" beside it, and then get
// the picture `png`, a file beside it too.
inline QString heldThumbSidecar(const QString &folder, const QByteArray &png) {
    return fakeSidecar(folder, kDeliverThumb + R"PY(
def fetch(msg):
    if msg['tier'] != 'thumb':
        return
    while not (here / 'release').exists():
        time.sleep(0.01)
    for aid in msg['asset_ids']:
        deliver(aid, here / ')PY" + png + R"PY(')
serve(auth_resume=lambda msg: auth(apple_id=''), fetch_assets=fetch)
)PY");
}

// iCloud photos of one day, newest first and a minute apart, with the thumbnail checksum "t-<id>"
// and no thumbnail on disk.
inline bool seedThumbPhotos(const QString &dataDir, const QStringList &ids, const QSize &size = {96, 72}) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!addICloudSource(db))
        return false;
    QVector<chitra::LightAsset> assets;
    for (const QString &id : ids) {
        chitra::LightAsset a = photo(id, QDate(2026, 12, 15), 60 * int(assets.size()));
        a.width = size.width();
        a.height = size.height();
        a.thumbChecksum = "t-" + id;
        assets << a;
    }
    return fixtures::seedAssets(db, "icloud", assets);
}

// Caches the picture at `png` as that photo's thumbnail; the cached file's path, empty on failure.
inline QString cacheThumb(const QString &dataDir, const QString &rootDir, const QString &id, const QString &png) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!db.open())
        return {};
    chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
    return cache.storeBytes("t-" + id, chitra::CacheTier::Thumb, "png", fixtures::readFile(png));
}

// Python for a stand-in that downloads when the test says so. put() copies `source` into the cache
// whole, as the real one does, and says it is there; gate() waits for a file beside the script;
// fetches() answers fetch_assets by running handle(asset, tier) on a thread for each.
inline const QByteArray kPutOnGate = R"PY(
import shutil
def put(asset, tier, rel, source, key=None):
    target = cache / rel
    target.parent.mkdir(parents=True, exist_ok=True)
    part = cache / f'copying-{threading.get_ident()}'
    shutil.copyfile(here / source, part)
    part.replace(target)
    emit('asset_ready', source_id='icloud', asset_id=asset, tier=tier, cache_key=key or 'icloud|' + asset, rel_path=rel)
def gate(name, seconds=8):
    for _ in range(int(seconds / 0.02)):
        if (here / name).exists():
            return True
        time.sleep(0.02)
    return False
def fetches(handle):
    def fetch(msg):
        for asset in msg['asset_ids']:
            threading.Thread(target=handle, args=(asset, msg['tier']), daemon=True).start()
    return fetch
def resume(msg):
    auth(apple_id='')
def synced(msg):
    emit('sync_progress', phase='idle', synced=3, total=3)
)PY";

inline bool isGreenPixel(const QColor &c) { return c.green() > 100 && c.red() < 80 && c.blue() < 110; }

inline bool isRedPixel(const QColor &c) { return c.red() > 150 && c.green() < 100 && c.blue() < 110; }
inline bool isBluePixel(const QColor &c) { return c.blue() > 150 && c.red() < 100; }
inline bool isYellowPixel(const QColor &c) { return c.red() > 180 && c.green() > 160 && c.blue() < 90; }

// #10 fixture: a 2400x1600 photo with a solid red third, a 1 px checker, and a solid blue third,
// plus a second small photo so stepping can reset zoom.
inline bool seedZoomCatalog(const QString &dataDir, const QString &rootDir) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!addICloudSource(db))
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

    chitra::LightAsset zoom = photo("zoom-0", QDate(2024, 6, 15));
    zoom.filename = "zoom.png";
    zoom.width = 2400;
    zoom.height = 1600;
    chitra::LightAsset other = photo("other-0", QDate(2024, 6, 15), 1);
    other.filename = "other.png";
    return fixtures::seedAssets(db, "icloud", {zoom, other}, {{zoom.assetId, bigPath}, {other.assetId, smallPath}});
}

// Three iCloud photos on one day: the newest in Lisbon with an iPhone's EXIF in its thumbnail
// (as Apple's derivatives keep it), the others without location or camera tags.
inline bool seedInfoCatalog(const QString &dataDir, const QString &rootDir) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    if (!addICloudSource(db))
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
        chitra::LightAsset a = photo(QString("info-%1").arg(i), QDate(2025, 3, 15));
        a.filename = QString("IMG_48%1.HEIC").arg(21 + i);
        a.thumbChecksum = "t-" + a.assetId;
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

// The color near the right edge of a picture on screen; empty until it is there.
inline QString rightEdgeOf(QQuickWindow *window, QQuickItem *picture) {
    if (!picture || picture->property("status").toInt() != 1)
        return {};
    window->update();
    const QImage frame = grabScene(window);
    const QPointF point = picture->mapToScene(QPointF(picture->width() - 6, picture->height() / 2));
    return frame.pixelColor((point * frame.devicePixelRatio()).toPoint()).name();
}

// Drive the real backend at its external sidecar boundary; state and media stay synthetic.
inline QString syncStatusSidecar(const QString &directory) {
    return fakeSidecar(directory, R"PY(
def state():
    return json.loads((here / 'state.json').read_text())
def progress(now, phase=None):
    emit('sync_progress', phase=phase or now['phase'], synced=now.get('synced', 125480), total=300000)
    if 'background' in now:
        emit('background_progress', **now['background'])
def resume(msg):
    now = state()
    emit('auth_state', state=now['auth'], apple_id='qa@example.com')
    progress(now)
def start(msg):
    now = state()
    for event in now.get('events', []):
        emit(**event)
    progress(now)
    if now.get('dies'):
        sys.exit(1)
def stop(msg):
    now = state()
    if not now.get('hold_stop', False):
        progress(now, 'idle')
serve(log='commands.jsonl', auth_resume=resume, sync_start=start, sync_stop=stop)
)PY", "sync-status");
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

// An asset whose thumbnail is cached under `checksum`, edited or not.
inline chitra::LightAsset checksumAsset(const QString &source, const QString &id, const QString &filename, const QString &checksum,
                                        int day, qint64 epochMs, const QSize &size) {
    chitra::LightAsset a;
    a.sourceId = source;
    a.assetId = id;
    a.filename = filename;
    a.thumbChecksum = a.editedChecksum = checksum;
    a.localDay = day;
    a.captureEpochMs = epochMs;
    a.width = size.width();
    a.height = size.height();
    return a;
}

// The first column of a query's first row, on its own read-only connection; empty without one.
inline QString queryCatalog(const QString &dataDir, const QByteArray &sql) {
    sqlite3 *db = nullptr;
    sqlite3_stmt *stmt = nullptr;
    QString value;
    if (sqlite3_open_v2(QDir(dataDir).filePath("catalog.db").toUtf8().constData(), &db, SQLITE_OPEN_READONLY, nullptr) == SQLITE_OK
        && sqlite3_prepare_v2(db, sql.constData(), -1, &stmt, nullptr) == SQLITE_OK && sqlite3_step(stmt) == SQLITE_ROW)
        value = QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(stmt, 0)));
    sqlite3_finalize(stmt);
    sqlite3_close(db);
    return value;
}

// Gives a photo of iCloud a bandedPicture() four times as wide as high for its thumbnail.
inline bool giveWideThumbnail(const QString &dataDir, const QString &rootDir, const QString &assetId) {
    chitra::CatalogDb db(QDir(dataDir).filePath("catalog.db"));
    const QString path = QDir(rootDir).filePath("wide-" + assetId + ".png");
    QFile file(path);
    if (!db.open() || bandedPicture(path, QSize(400, 100)).isEmpty() || !file.open(QIODevice::ReadOnly))
        return false;
    chitra::CacheManager cache(&db, QDir(rootDir).filePath("cache"));
    return !cache.storeBytes("wide-" + assetId, chitra::CacheTier::Thumb, "png", file.readAll()).isEmpty()
        && execCatalog(dataDir, "UPDATE masters SET thumb_checksum = 'wide-" + assetId.toUtf8() + "' WHERE master_id = "
                                "(SELECT master_id FROM assets WHERE asset_id = '" + assetId.toUtf8() + "');");
}

// seedMultiYearCatalog, last looked at when added times were 1000, with one photo added since.
inline bool seedOneNewPhoto(const QString &dataDir, const QString &rootDir) {
    return seedMultiYearCatalog(dataDir, rootDir)
        && execCatalog(dataDir, "UPDATE sources SET last_opened_epoch_ms = 1000 WHERE source_id = 'icloud';"
                                "UPDATE assets SET added_epoch_ms = 500;"
                                "UPDATE assets SET added_epoch_ms = 2000 WHERE asset_id = '2026-12-0';");
}

// The new photo stays new however long the test takes: two seconds at the top of All Photos count as having seen it,
// and its badge then goes with the view.
inline bool keepNewPhotosUnseen(QQuickWindow *window) {
    auto *timer = window->findChild<QObject *>("newestSeenTimer");
    return timer && timer->setProperty("interval", 3600 * 1000);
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
    return fakeSidecar(directory, R"PY(
def start(msg):
    emit('catalog_batch')
    emit('sync_progress', phase='idle', synced=1, total=1)
serve(auth_resume=lambda msg: auth(apple_id='qa@example.com'), sync_start=start)
)PY", "catalog-batch");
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
    return fakeSidecar(directory, R"PY(
import sqlite3
db = args[args.index('--db') + 1]
clears = 0
def clear(msg):
    global clears
    clears += 1
    auth('clearing_library', 'new@example.com')
    if clears == 1:
        emit('error', code='clear_library', message='Could not clear the library: disk full')
        auth('account_mismatch', 'new@example.com')
        return
    with sqlite3.connect(db) as catalog:
        catalog.execute("DELETE FROM assets WHERE source_id = 'icloud'")
    emit('library_cleared')
    auth('authenticated', 'new@example.com')
def start(msg):
    with sqlite3.connect(db) as catalog:
        catalog.execute("INSERT OR IGNORE INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, "
                        "local_day, added_epoch_ms) VALUES ('icloud', 'theirs', '', '', 1797336000000, 20261215, 2000)")
    emit('catalog_batch')
    emit('sync_progress', phase='idle', synced=1, total=1)
serve(log='other-account.commands', auth_resume=lambda msg: auth('account_mismatch', 'new@example.com'),
      sign_out=lambda msg: auth('needs_login', ''), clear_library=clear, sync_start=start)
)PY", "other-account");
}

// A sidecar that signs out (v11). Removing the library deletes its rows, reports 40 percent and
// then waits until `finish` exists next to it.
inline QString signOutSidecar(const QString &directory, const QString &state = QStringLiteral("authenticated")) {
    return fakeSidecar(directory, QByteArray(R"PY(
import sqlite3
finish = here / 'finish'
def sign_out(msg):
    if msg.get('remove_library'):
        auth('clearing_library', '')
        with sqlite3.connect(args[args.index('--db') + 1]) as catalog:
            for table in ('upload_queue', 'assets', 'masters', 'albums'):
                catalog.execute('DELETE FROM ' + table)
        emit('library_cleared')
        emit('library_removal', percent=40)
        while not finish.exists():
            time.sleep(0.02)
        if finish.read_text() == 'fail':
            emit('error', code='clear_library', reason='remove_library', message='disk trouble')
    auth('needs_login', '')
serve(log='sign-out.commands', auth_resume=lambda msg: auth('@STATE@', 'qa@example.com'), sign_out=sign_out)
)PY").replace("@STATE@", state.toUtf8()), "sign-out");
}

// Lets the removal the sign-out sidecar is in the middle of end, well or badly. The sidecar reads
// the file the moment it is there, so it is put in place whole.
inline bool finishSignOutRemoval(const QTemporaryDir &dir, const QByteArray &how = {}) {
    const QString part = dir.filePath("finish.part");
    return writeFile(part, how) && QFile::rename(part, dir.filePath("finish"));
}

// How often a stand-in logged `command`, " remove" after one that asks for the library to go.
inline int timesSent(const QString &log, const QByteArray &command) {
    int sent = 0;
    for (const QJsonObject &cmd : loggedCommands(log))
        sent += command == cmd.value("cmd").toString().toUtf8() + (cmd.value("remove_library").toBool() ? " remove" : "");
    return sent;
}

inline int sentToSignOutSidecar(const QTemporaryDir &dir, const QByteArray &command) {
    return timesSent(dir.filePath("sign-out.commands"), command);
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

inline chitra::LightAsset slideshowAsset(int i, quint8 flags = chitra::FlagNone) {
    chitra::LightAsset a = photo(QStringLiteral("s%1").arg(i), QDate(2026, 12, 10), i);
    a.filename = a.assetId + (flags & chitra::FlagVideo ? ".MOV" : ".PNG");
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
                                 "selectionAlbumButton", "selectionCopyButton", "exportButton", "selectionDeleteButton",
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
