// Plays an animated GIF in the viewer, over the photo's still (#930). Qt's own AnimatedImage
// reads and decodes on the GUI thread; this does both on a pool thread, one frame ahead.
//
// The next frame is asked for only once the one before it was drawn, so a window that draws
// nothing (hidden, minimized, on another workspace) stops it, and drawing again resumes it.
#pragma once

#include <QFutureWatcher>
#include <QImage>
#include <QQuickItem>
#include <QTimer>

#include <memory>

namespace chitra {

class GifPlayer : public QQuickItem {
    Q_OBJECT
    // The GIF's file. One that can't be played (a single frame, broken, too large) never shows.
    Q_PROPERTY(QString path READ path WRITE setPath NOTIFY pathChanged)
    // True while a frame of it is on screen.
    Q_PROPERTY(bool showing READ showing NOTIFY showingChanged)

public:
    // A frame is held decoded about four times over (the reader's, the one shown, its texture and the next): 56 MiB.
    static constexpr qint64 kMaxPixels = 2560 * 1440;

    explicit GifPlayer(QQuickItem *parent = nullptr);
    ~GifPlayer() override;

    QString path() const { return m_path; }
    void setPath(const QString &path);
    bool showing() const { return m_showing; }
    // For the tests.
    int framesShown() const { return m_framesShown; }
    int framesAsked() const { return m_framesAsked; } // of the pool thread
    bool failed() const { return !m_reader && !m_path.isEmpty(); }

signals:
    void pathChanged();
    void showingChanged();

protected:
    QSGNode *updatePaintNode(QSGNode *node, UpdatePaintNodeData *) override;

private:
    struct Frame {
        QImage image; // null: the GIF can't be played
        int delayMs = 0;
    };
    class Reader;

    void readNext();
    void frameDrawn();
    void showNext();
    void setShowing(bool showing);

    QString m_path;
    std::shared_ptr<Reader> m_reader;
    QFutureWatcher<Frame> m_next;
    QTimer m_delay;
    Frame m_frame;
    bool m_frameIsNew = false; // not in the scene yet
    bool m_showing = false;
    int m_framesShown = 0;
    int m_framesAsked = 0;
};

} // namespace chitra
