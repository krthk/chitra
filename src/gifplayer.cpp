#include "gifplayer.h"

#include <QImageReader>
#include <QQuickWindow>
#include <QSGImageNode>
#include <QtConcurrent/QtConcurrentRun>

namespace chitra {

// Used by one pool thread at a time: the next frame is asked for after the last one came.
class GifPlayer::Reader {
public:
    explicit Reader(QString path) : m_path(std::move(path)) {}

    Frame next() {
        if (m_read >= m_count && !rewind())
            return {};
        Frame frame;
        if (!m_reader->read(&frame.image)) {
            return {};
        }
        ++m_read;
        // As browsers do: a GIF that asks for no delay, or next to none, means "as usual".
        const int delay = m_reader->nextImageDelay();
        frame.delayMs = delay <= 10 ? 100 : delay;
        // What the scene graph uploads as it is, so the render thread converts nothing.
        frame.image.convertTo(frame.image.hasAlphaChannel() ? QImage::Format_ARGB32_Premultiplied : QImage::Format_RGB32);
        return frame;
    }

private:
    bool rewind() {
        m_read = 0;
        m_reader = std::make_unique<QImageReader>(m_path, "gif");
        if (m_count > 0) // counting them goes through the whole file
            return true;
        const QSize size = m_reader->size();
        if (size.isEmpty() || qint64(size.width()) * size.height() > kMaxPixels)
            return false;
        const int count = m_reader->imageCount();
        m_count = count > 1 ? count : 0;
        return m_count > 0;
    }

    const QString m_path;
    std::unique_ptr<QImageReader> m_reader;
    int m_count = 0;
    int m_read = 0;
};

GifPlayer::GifPlayer(QQuickItem *parent) : QQuickItem(parent) {
    setFlag(ItemHasContents);
    m_delay.setSingleShot(true);
    m_delay.setTimerType(Qt::PreciseTimer);
    connect(&m_delay, &QTimer::timeout, this, &GifPlayer::showNext);
    connect(&m_next, &QFutureWatcherBase::finished, this, &GifPlayer::showNext);
}

GifPlayer::~GifPlayer() = default;

void GifPlayer::setPath(const QString &path) {
    if (m_path == path)
        return;
    m_path = path;
    m_delay.stop();
    m_next.setFuture({}); // a frame of the other file still being read is dropped
    m_frame = {};
    m_frameIsNew = false;
    setShowing(false);
    update();
    m_reader = path.isEmpty() ? nullptr : std::make_shared<Reader>(path);
    if (m_reader)
        readNext();
    emit pathChanged();
}

void GifPlayer::readNext() {
    ++m_framesAsked;
    // One still waiting for a thread when its GIF is left reads nothing.
    m_next.setFuture(QtConcurrent::run([left = std::weak_ptr(m_reader)] {
        const auto reader = left.lock();
        return reader ? reader->next() : Frame();
    }));
}

// Once the frame on screen had its time and the next one is read, whichever comes last.
void GifPlayer::showNext() {
    if (m_delay.isActive() || m_frameIsNew || !m_reader || !m_next.isFinished() || m_next.future().resultCount() == 0)
        return;
    m_frame = m_next.result();
    if (m_frame.image.isNull()) {
        m_reader.reset();
        setShowing(false);
    } else {
        m_frameIsNew = true;
    }
    update();
}

QSGNode *GifPlayer::updatePaintNode(QSGNode *old, UpdatePaintNodeData *) {
    auto *node = static_cast<QSGImageNode *>(old);
    if (m_frame.image.isNull()) {
        delete node;
        return nullptr;
    }
    if (!node || m_frameIsNew) {
        if (!node) {
            node = window()->createImageNode();
            node->setOwnsTexture(true);
            node->setFiltering(QSGTexture::Linear);
        }
        node->setTexture(window()->createTextureFromImage(m_frame.image));
    }
    node->setRect(boundingRect());
    if (m_frameIsNew) {
        m_frameIsNew = false;
        QMetaObject::invokeMethod(this, &GifPlayer::frameDrawn, Qt::QueuedConnection); // this is the render thread
    }
    return node;
}

void GifPlayer::frameDrawn() {
    if (!m_reader || m_frame.image.isNull()) // another file since
        return;
    ++m_framesShown;
    setShowing(true);
    m_delay.start(m_frame.delayMs);
    readNext();
}

void GifPlayer::setShowing(bool showing) {
    if (m_showing == showing)
        return;
    m_showing = showing;
    emit showingChanged();
}

} // namespace chitra
