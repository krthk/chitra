#include "recordprobe.h"

#include "backend.h"
#include "buildinfo.h"
#include "recorder.h"
#include "searchcontroller.h"

#include <QAbstractEventDispatcher>
#include <QGuiApplication>
#include <QJsonArray>
#include <QKeyEvent>
#include <QKeySequence>
#include <QMouseEvent>
#include <QPointer>
#include <QQmlApplicationEngine>
#include <QQuickItem>
#include <QQuickWindow>
#include <QScreen>
#include <QWheelEvent>

#include <algorithm>
#include <atomic>
#include <thread>

namespace chitra::rec {

namespace {

constexpr int64_t kMs = 1000000;
constexpr int64_t kWheelGapNs = 300 * kMs;
constexpr int64_t kBusyNs = 8 * kMs;
constexpr int kTargetDepth = 4;

QtMessageHandler g_previousHandler = nullptr;
bool g_handlerInstalled = false;

void messageHandler(QtMsgType type, const QMessageLogContext &context, const QString &message) {
    if (type != QtDebugMsg && type != QtInfoMsg)
        qtMessage(type, context.category, message);
    if (g_previousHandler)
        g_previousHandler(type, context, message);
}

void installHandler() {
    if (g_handlerInstalled)
        return;
    g_previousHandler = qInstallMessageHandler(messageHandler);
    g_handlerInstalled = true;
}

void removeHandler() {
    if (!g_handlerInstalled)
        return;
    // Put the one before back, unless another was installed after this one.
    const QtMessageHandler current = qInstallMessageHandler(g_previousHandler);
    if (current != messageHandler)
        qInstallMessageHandler(current);
    else
        g_handlerInstalled = false;
}

// Whether what is typed into item is a secret (a password, a code): then neither the key
// nor the text is recorded.
bool sensitive(const QQuickItem *item) {
    if (!item)
        return false;
    const QVariant echo = item->property("echoMode");
    if (echo.isValid() && echo.toInt() != 0) // TextInput.Normal
        return true;
    const int hints = item->inputMethodQuery(Qt::ImHints).toInt();
    return hints & (Qt::ImhSensitiveData | Qt::ImhHiddenText);
}

// "Sidebar" for a QML type's "Sidebar_QMLTYPE_12".
QString typeName(const QObject *object) {
    QString name = QString::fromLatin1(object->metaObject()->className());
    if (const qsizetype cut = name.indexOf(QLatin1String("_QML")); cut > 0)
        name.truncate(cut);
    return name;
}

// The objectNames from item up, outer to inner, the innermost kTargetDepth; or its type.
// The window's own items (its root, ApplicationWindow's frame) say nothing: left out.
QString targetPath(QQuickItem *item) {
    if (!item)
        return {};
    QStringList names;
    const QQuickItem *root = item->window() ? item->window()->contentItem() : nullptr;
    for (QQuickItem *i = item; i && i != root; i = i->parentItem()) {
        if (!i->objectName().isEmpty() && !i->objectName().startsWith(QLatin1String("ApplicationWindow")))
            names.prepend(i->objectName());
    }
    while (names.size() > kTargetDepth)
        names.removeFirst();
    return names.isEmpty() ? QLatin1Char('(') + typeName(item) + QLatin1Char(')') : names.join(QLatin1Char('/'));
}

// The children of item at a point of the scene, the one drawn on top first.
QList<QQuickItem *> childrenAt(QQuickItem *item, const QPointF &scene) {
    QList<QQuickItem *> children = item->childItems();
    std::reverse(children.begin(), children.end());
    std::stable_sort(children.begin(), children.end(), [](QQuickItem *a, QQuickItem *b) { return a->z() > b->z(); });
    children.removeIf([&](QQuickItem *child) {
        // Nor one that only watches the presses on what is under it.
        if (!child->isVisible() || child->opacity() <= 0 || child->property("watchesOnly").toBool())
            return true;
        // Sizeless items often only hold others: look inside them anyway.
        return child->width() > 0 && child->height() > 0 && !child->contains(child->mapFromScene(scene));
    });
    return children;
}

// What a press of button at a point reaches: the innermost enabled item on top that takes
// that button (a MouseArea, a button), else the innermost item drawn there. A disabled item
// (and all in it) takes no press: it goes to what is under it. MouseArea has an enabled of
// its own, which keeps the area from taking presses but not what is in it.
QQuickItem *itemAt(QQuickItem *item, const QPointF &scene, Qt::MouseButton button, bool taking) {
    for (QQuickItem *child : childrenAt(item, scene)) {
        if (taking && !child->isEnabled())
            continue;
        if (QQuickItem *inner = itemAt(child, scene, button, taking))
            return inner;
        const bool sized = child->width() > 0 && child->height() > 0;
        if (sized && (taking ? bool(child->acceptedMouseButtons() & button) && child->property("enabled").toBool() : true))
            return child;
    }
    return nullptr;
}

QQuickItem *itemAt(QQuickItem *root, const QPointF &scene, Qt::MouseButton button) {
    if (QQuickItem *taker = itemAt(root, scene, button, true))
        return taker;
    return itemAt(root, scene, button, false);
}

bool modifierOnly(int key) {
    switch (key) {
    case Qt::Key_Shift:
    case Qt::Key_Control:
    case Qt::Key_Alt:
    case Qt::Key_AltGr:
    case Qt::Key_Meta:
    case Qt::Key_Super_L:
    case Qt::Key_Super_R:
    case Qt::Key_CapsLock:
    case Qt::Key_NumLock:
    case Qt::Key_unknown:
        return true;
    default:
        return false;
    }
}

class Probe : public QObject {
public:
    void attach(QQuickWindow *window, Backend *backend) {
        m_window = window;
        m_backend = backend;
        m_firstFrame = false;
        m_bursts = FrameBursts();
        m_frameBegan.store(0);
        m_loopStart = 0;
        m_lastWheel = 0;
        m_lastKey = nullptr;
        m_haveView = false;
        m_catalogReady = false;
        m_searchHooked = false;
        m_hidden = window && (window->visibility() == QWindow::Hidden || window->visibility() == QWindow::Minimized);
        m_awaitingFrame.store(false);
        m_pressPending = false;

        qApp->installEventFilter(this);
        if (window) {
            updateRefreshRate();
            // On the render thread: plain counters and the ring, nothing else.
            m_connections << connect(window, &QQuickWindow::frameSwapped, this, [this] { onFrameSwapped(); },
                                     Qt::DirectConnection);
            // When the making of a frame began, to tell a slow frame from a pause.
            m_connections << connect(window, &QQuickWindow::afterAnimating, this,
                                     [this] { m_frameBegan.store(now(), std::memory_order_relaxed); },
                                     Qt::DirectConnection);
            m_connections << connect(window, &QWindow::screenChanged, this, [this] { updateRefreshRate(); });
            m_connections << connect(window, &QWindow::activeChanged, this, [this] {
                const bool active = m_window && m_window->isActive();
                focus(active ? Focus::Active : Focus::Inactive);
                if (!active)
                    flushSoon("inactive");
            });
            m_connections << connect(window, &QWindow::visibilityChanged, this, [this](QWindow::Visibility v) {
                const bool hidden = v == QWindow::Hidden || v == QWindow::Minimized;
                if (hidden == m_hidden)
                    return;
                m_hidden = hidden;
                focus(hidden ? Focus::Hidden : Focus::Shown);
                if (hidden)
                    flushSoon("hidden");
            });
        }
        // A pass of the event loop: from the first event it delivers (the filter below; glib's
        // dispatcher sends no awake() before the events it then delivers) to aboutToBlock().
        if (auto *dispatcher = QAbstractEventDispatcher::instance(thread())) {
            m_connections << connect(dispatcher, &QAbstractEventDispatcher::aboutToBlock, this, [this] {
                if (!m_loopStart)
                    return;
                const int64_t t = now();
                if (t - m_loopStart > kBusyNs)
                    busy(m_loopStart, t - m_loopStart);
                m_loopStart = 0;
            }, Qt::DirectConnection);
        }
        if (backend) {
            m_connections << connect(backend, &Backend::viewChanged, this, [this] { recordView(); });
            m_connections << connect(backend, &Backend::viewerChanged, this, [this] { recordView(); });
            m_connections << connect(backend, &Backend::searchCreated, this, [this] { recordView(); });
            m_connections << connect(backend, &Backend::noticeChanged, this, [this] { recordNotice(); });
            m_connections << connect(backend, &Backend::debugLogChanged, this, [this] {
                const QStringList lines = m_backend->debugLogs();
                if (!lines.isEmpty())
                    log(lines.constLast());
            });
            m_connections << connect(backend, &Backend::syncChanged, this, [this] { recordSync(); });
            m_connections << connect(backend, &Backend::catalogUpdated, this, [this] { recordCatalog(); });
            // What Backend said before this attached (the recording started before the QML
            // loaded): recorded now, once.
            m_lastNotice.clear();
            m_lastError.clear();
            recordNotice();
            for (const QString &line : backend->debugLogs())
                log(line);
            m_lastPhase.clear();
            recordSync(); // a sync already under way
            recordView();
            recordCatalog();
        }
        m_attached = true;
    }

    void detach() {
        if (!m_attached)
            return;
        endUnreleasedPress();
        m_attached = false;
        qApp->removeEventFilter(this);
        for (const QMetaObject::Connection &c : std::as_const(m_connections))
            disconnect(c);
        m_connections.clear();
    }

protected:
    bool eventFilter(QObject *object, QEvent *event) override {
        if (!m_loopStart)
            m_loopStart = now();
        switch (event->type()) {
        case QEvent::MouseButtonPress:
        case QEvent::MouseButtonDblClick:
            // The window gets it first, then each item: once, from the window.
            if (object == m_window) {
                const auto *mouse = static_cast<QMouseEvent *>(event);
                if (event->type() == QEvent::MouseButtonDblClick && m_pressPending && mouse->button() == m_pressButton) {
                    m_pressKind = InputKind::DoubleClick; // said of the press just seen
                    break;
                }
                endUnreleasedPress();
                m_pressTime = now();
                m_pressKind = event->type() == QEvent::MouseButtonDblClick ? InputKind::DoubleClick : InputKind::Click;
                m_pressButton = mouse->button();
                // Interned at release: an id held outside the ring could be reused when the
                // string space switches halves during the hold.
                m_pressTarget = targetPath(itemAt(m_window->contentItem(), mouse->scenePosition(), mouse->button()));
                m_pressPending = true;
                m_pressFrozen = false;
                inputPress(m_pressKind, intern(m_pressTarget), m_pressTime);
                awaitFrame();
            }
            break;
        // Recorded now: most controls act on release, and the hold is the user's own time.
        case QEvent::MouseButtonRelease:
            if (object == m_window && m_pressPending
                && static_cast<QMouseEvent *>(event)->button() == m_pressButton) {
                const int64_t t = now();
                m_pressPending = false;
                input(m_pressKind, intern(m_pressTarget), 0, 0, false, t, pressHalf(t), true,
                      uint32_t(std::clamp<int64_t>((t - m_pressTime) / 1000, 0, UINT32_MAX)));
                awaitFrame();
            }
            break;
        case QEvent::Wheel:
            if (object == m_window) {
                const int64_t t = now();
                const bool first = t - m_lastWheel >= kWheelGapNs;
                m_lastWheel = t;
                if (first) {
                    const auto *wheel = static_cast<QWheelEvent *>(event);
                    freezePress();
                    // What a click there would reach.
                    input(InputKind::Wheel,
                          intern(targetPath(itemAt(m_window->contentItem(), wheel->scenePosition(), Qt::LeftButton))), 0, 0,
                          false, t);
                    awaitFrame();
                }
            }
            break;
        // Every key press is offered to the focused item as this before Shortcuts see it,
        // and a Shortcut that takes the key means no KeyPress follows.
        case QEvent::ShortcutOverride: {
            const auto *key = static_cast<QKeyEvent *>(event);
            if (event == m_lastKey && key->timestamp() == m_lastKeyTime)
                break; // the same press, passed on to another receiver
            m_lastKey = event;
            m_lastKeyTime = key->timestamp();
            recordKey(key);
            break;
        }
        case QEvent::KeyRelease:
            m_lastKey = nullptr;
            break;
        default:
            break;
        }
        return false;
    }

private:
    void awaitFrame() { m_awaitingFrame.store(true, std::memory_order_release); }

    // The pending press to the frame it drew, 0 for none yet. The flag is shared with keys
    // and wheels, but a frame that cleared it after the press read its time after the press.
    uint32_t pressFrameMicros(int64_t until) const {
        if (m_awaitingFrame.load(std::memory_order_acquire))
            return 0;
        int64_t frame = m_lastAwaitedFrame.load(std::memory_order_acquire);
        // The render thread clears the flag before it reads the clock and publishes the time:
        // a frame caught between the two is the press's, so give it a moment to say when.
        for (int i = 0; frame < m_pressTime && i < 64; ++i) {
            std::this_thread::yield();
            frame = m_lastAwaitedFrame.load(std::memory_order_acquire);
        }
        if (frame > until)
            return 0; // drawn after the release: the release's frame, not the press's
        const int64_t took = frame - m_pressTime;
        return took < 0 ? 0 : uint32_t(std::clamp<int64_t>(took / 1000, 1, UINT32_MAX));
    }

    // The flag is shared: a key or wheel during the hold would take the frame the press drew,
    // or give the press its own. So the press half stops where it stood when one came.
    void freezePress() {
        if (m_pressPending && !m_pressFrozen) {
            m_pressFrozenMicros = pressFrameMicros(now());
            m_pressFrozen = true;
        }
    }
    uint32_t pressHalf(int64_t until) const { return m_pressFrozen ? m_pressFrozenMicros : pressFrameMicros(until); }

    // A press whose release never reached the window (another press came, or the recording
    // ends): recorded as it stands. A key or wheel during a hold leaves the press waiting.
    void endUnreleasedPress() {
        if (!m_pressPending)
            return;
        m_pressPending = false;
        input(m_pressKind, intern(m_pressTarget), 0, 0, false, m_pressTime, pressHalf(now()), false);
    }

    void recordKey(const QKeyEvent *key) {
        if (modifierOnly(key->key()) || !m_window)
            return;
        freezePress();
        const int64_t t = now();
        const QString text = key->text();
        const bool printable = text.size() == 1 && text.at(0).isPrint();
        Qt::KeyboardModifiers modifiers = key->modifiers() & ~Qt::KeypadModifier;
        // "!" rather than "Shift+!": the symbol already says Shift was held.
        if (printable && (text.at(0).isPunct() || text.at(0).isSymbol()))
            modifiers &= ~Qt::ShiftModifier;
        const QString sequence =
            QKeySequence(QKeyCombination(modifiers, Qt::Key(key->key()))).toString(QKeySequence::PortableText);
        QQuickItem *focused = m_window->activeFocusItem();
        if (sensitive(focused)) {
            input(InputKind::Key, intern(targetPath(focused)), 0, 0, key->isAutoRepeat(), t);
            awaitFrame();
            return;
        }
        input(InputKind::Key, intern(targetPath(focused)), intern(sequence), printable ? intern(text) : 0,
              key->isAutoRepeat(), t);
        awaitFrame();
    }

    void updateRefreshRate() {
        const QScreen *screen = m_window ? m_window->screen() : nullptr;
        const qreal hz = screen && screen->refreshRate() > 1 ? screen->refreshRate() : 60.0;
        m_refreshMilliHz.store(uint32_t(hz * 1000), std::memory_order_relaxed);
    }

    // The render thread's: frames come in bursts, each written once it is over or long.
    void onFrameSwapped() {
        // Taken before the time: an input that comes between them waits for the next frame,
        // rather than being given one that swapped before it.
        const bool awaited = m_awaitingFrame.load(std::memory_order_relaxed)
            && m_awaitingFrame.exchange(false, std::memory_order_acq_rel);
        const int64_t t = now();
        if (!m_firstFrame) {
            m_firstFrame = true;
            milestone(Milestone::FirstFrame, t);
        }
        if (awaited) {
            m_lastAwaitedFrame.store(t, std::memory_order_release);
            inputFrame(t);
        }
        const uint32_t milliHz = m_refreshMilliHz.load(std::memory_order_relaxed);
        FrameBursts::Burst done;
        if (m_bursts.swapped(t, m_frameBegan.load(std::memory_order_relaxed), milliHz, &done))
            frames(done.start, done.frames, done.duration, done.late, done.worst, milliHz);
    }

    // The query as recorded: each chip (a date, a person, an album…) as [kind:label], then the words.
    static QString searchQuery(const SearchController &search) {
        QString query;
        for (const QVariant &chip : search.chips()) {
            const QVariantMap c = chip.toMap();
            query += QLatin1Char('[') + c.value(QStringLiteral("kind")).toString() + QLatin1Char(':')
                + c.value(QStringLiteral("label")).toString() + QStringLiteral("] ");
        }
        return query + search.text();
    }

    void recordView() {
        if (!m_searchHooked) {
            // Created on the first search; not before, to change nothing.
            if (SearchController *search = m_backend->existingSearch()) {
                m_connections << connect(search, &SearchController::queryChanged, this, [this] { recordView(); });
                m_searchHooked = true;
            }
        }
        const SearchController *search = m_backend->existingSearch();
        const QString view = m_backend->activeView(), album = m_backend->activeAlbumId();
        const QString query = search ? searchQuery(*search) : QString();
        const bool viewer = m_backend->viewerOpen();
        const int index = viewer ? m_backend->viewerIndex() : -1;
        if (m_haveView && view == m_view && album == m_album && query == m_search && viewer == m_viewer
            && index == m_index)
            return;
        m_haveView = true;
        m_view = view;
        m_album = album;
        m_search = query;
        m_viewer = viewer;
        m_index = index;
        rec::view(intern(view), intern(album), viewer, index, intern(query));
    }

    void recordNotice() {
        const QString notice = m_backend->noticeMessage(), error = m_backend->errorMessage();
        if (notice != m_lastNotice && !notice.isEmpty())
            rec::notice(notice);
        if (error != m_lastError && !error.isEmpty())
            rec::error(error);
        m_lastNotice = notice;
        m_lastError = error;
    }

    void recordSync() {
        const QString phase = m_backend->syncPhase();
        if (phase == m_lastPhase)
            return;
        m_lastPhase = phase;
        sync(phase);
    }

    void recordCatalog() {
        if (m_catalogReady || m_backend->wholeLibraryCount() <= 0)
            return;
        m_catalogReady = true;
        milestone(Milestone::CatalogReady, now());
    }

    QPointer<QQuickWindow> m_window;
    Backend *m_backend = nullptr;
    QList<QMetaObject::Connection> m_connections;
    bool m_attached = false;
    std::atomic<bool> m_awaitingFrame{false};
    std::atomic<int64_t> m_lastAwaitedFrame{0}; // set on the render thread
    std::atomic<uint32_t> m_refreshMilliHz{60000};

    std::atomic<int64_t> m_frameBegan{0}; // set on the GUI thread, read on the render thread

    // The render thread's.
    bool m_firstFrame = false;
    FrameBursts m_bursts;

    // The GUI thread's.
    int64_t m_loopStart = 0;
    int64_t m_lastWheel = 0;
    bool m_pressPending = false; // a press waiting for its release
    int64_t m_pressTime = 0;
    InputKind m_pressKind = InputKind::Click;
    Qt::MouseButton m_pressButton = Qt::NoButton;
    QString m_pressTarget;
    bool m_pressFrozen = false; // a key or wheel came during the hold
    uint32_t m_pressFrozenMicros = 0;
    const QEvent *m_lastKey = nullptr;
    quint64 m_lastKeyTime = 0;
    bool m_hidden = false;
    bool m_catalogReady = false;
    bool m_searchHooked = false;
    bool m_haveView = false;
    QString m_view, m_album, m_search;
    bool m_viewer = false;
    int m_index = -1;
    QString m_lastNotice, m_lastError, m_lastPhase;
};

// Made by the first install() and never deleted: the render thread may still be in
// onFrameSwapped() while finish() runs.
Probe *g_probe = nullptr;

} // namespace

bool startIfWanted(Backend &backend) {
    if (on() || backend.demoMode() || !backend.recordSetting())
        return false;
    QJsonArray screens;
    for (const QScreen *screen : QGuiApplication::screens()) {
        screens.append(QJsonObject{{QStringLiteral("w"), screen->size().width()},
                                   {QStringLiteral("h"), screen->size().height()},
                                   {QStringLiteral("hz"), qRound(screen->refreshRate() * 10) / 10.0},
                                   {QStringLiteral("dpr"), screen->devicePixelRatio()}});
    }
    const QJsonObject info{
        {QStringLiteral("version"), QStringLiteral(CHITRA_VERSION)},
        {QStringLiteral("commit"), buildCommit()},
        {QStringLiteral("exe"), QCoreApplication::applicationFilePath()},
        {QStringLiteral("qt"), QString::fromLatin1(qVersion())},
        {QStringLiteral("platform"), QGuiApplication::platformName()},
        {QStringLiteral("screens"), screens},
    };
    if (!start(defaultDirectory(), info))
        return false;
    installHandler(); // now, to hear what loading the QML says
    return true;
}

void install(QQmlApplicationEngine &engine, Backend &backend) {
    if (!on())
        return;
    milestone(Milestone::QmlLoaded, now());
    if (!g_probe)
        g_probe = new Probe;
    g_probe->attach(qobject_cast<QQuickWindow *>(engine.rootObjects().value(0)), &backend);
}

void finish() {
    if (g_probe)
        g_probe->detach();
    removeHandler();
    stop();
}

} // namespace chitra::rec
