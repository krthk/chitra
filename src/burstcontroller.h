// Burst stacks (#29): the frames a burst's top photo stands for in the view, read when something asks for them. Three do: the grid's
// tile, which shows the frame under the pointer; the viewer, with all of them in a strip; and the delete question.
// A stack is named by its top photo's composite key. See docs/arch/ui-and-grid.md, "Bursts".

#pragma once

#include <QAbstractListModel>
#include <QHash>
#include <QObject>
#include <QSet>
#include <QStringList>
#include <QTimer>
#include <QVector>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>

#include "types.h"

class QThreadPool;

namespace chitra {

class CacheManager;
class CatalogDb;

// The frames of the viewer's strip.
class BurstFrames : public QAbstractListModel {
    Q_OBJECT
public:
    enum Roles { KeyRole = Qt::UserRole + 1, ThumbUrlRole, TopRole };

    using QAbstractListModel::QAbstractListModel;
    int rowCount(const QModelIndex &parent = {}) const override { return parent.isValid() ? 0 : int(m_frames.size()); }
    QVariant data(const QModelIndex &index, int role) const override;
    QHash<int, QByteArray> roleNames() const override;

private:
    friend class BurstController;
    void reset(const QString &top, QVector<LightAsset> frames);
    int indexOf(const QString &key) const;

    QString m_top;
    QVector<LightAsset> m_frames;
};

class BurstController : public QObject {
    Q_OBJECT
    // The grid's tile that shows another frame than its top photo; empty: none does.
    Q_PROPERTY(QString peekKey READ peekKey NOTIFY peekChanged)
    Q_PROPERTY(int peekIndex READ peekIndex NOTIFY peekChanged) // -1 until the frames are read
    Q_PROPERTY(int peekCount READ peekCount NOTIFY peekChanged)
    // The picture to show over the tile's: of the frame, or of the last one whose picture was here. Empty: the tile's own.
    Q_PROPERTY(QString peekUrl READ peekUrl NOTIFY peekChanged)
    // The stack that is open in the viewer.
    Q_PROPERTY(QAbstractItemModel *frames READ frames CONSTANT)
    Q_PROPERTY(int count READ count NOTIFY stackChanged)     // known before its frames are; 0: the photo is no stack
    Q_PROPERTY(int current READ current NOTIFY stackChanged) // -1 until the frames are read
    // Delete was asked for, and the stacks in it are being read.
    Q_PROPERTY(bool listing READ listing NOTIFY listingChanged)
public:
    static constexpr int kMaxRequests = 4; // downloads for a tile at a time

    struct Hooks {
        std::function<void(const LightAsset &)> request; // download this frame's thumbnail; frameLoaded() says how it went
        std::function<void(const LightAsset &)> cancel;
        std::function<void(const QString &)> log; // for Diagnostics, and so the usage recording
        // The view's stacks are BurstCounts::whole, not ::folded.
        std::function<bool()> whole = [] { return false; };
    };

    BurstController(QThreadPool *pool, const CatalogDb *db, CacheManager *cache, Hooks hooks, QObject *parent = nullptr);

    QString peekKey() const { return m_peek.key; }
    int peekIndex() const { return m_peek.index; }
    int peekCount() const { return int(m_peek.frames.size()); }
    QString peekUrl() const { return m_peek.url; }
    // The pointer is this far across the tile, 0 to 1 from where its first frame is.
    Q_INVOKABLE void peek(const QString &key, double at);
    // From the frame on show, at first the top photo.
    Q_INVOKABLE void stepPeek(const QString &key, int delta);
    Q_INVOKABLE void endPeek();
    void frameLoaded(const QString &key, bool ok);
    void setRestMs(int ms) { m_rest.setInterval(ms); } // tests: how long a frame is looked at before it is downloaded

    QAbstractItemModel *frames() { return &m_stack.frames; }
    int count() const { return m_stack.count; }
    int current() const { return m_stack.current; }
    Q_INVOKABLE void show(int index);
    Q_INVOKABLE void step(int delta);
    // The viewer moved to this photo, of a stack of so many; 0: it is none. Opens on the frame a tile shows of it.
    void openStack(const QString &key, int count);
    void closeStack();
    QString stackKey() const { return m_stack.key; }
    // The frame the viewer shows instead of its photo, if it isn't the top photo.
    std::optional<LightAsset> frameOnShow() const;
    std::optional<LightAsset> frameAt(int index) const;
    int lastStep() const { return m_stack.lastStep; } // 1 or -1: how the user got to this frame; 0: not by stepping
    void framesDeleted(const QSet<QString> &keys);
    void setFavorite(const QSet<QString> &keys, bool favorite);

    bool listing() const { return m_listing; }
    // Reads the photos of the stacks among these, and hands over all ids to delete and those of them that are folded.
    using Listed = std::function<void(const QStringList &ids, const QStringList &folded)>;
    void list(const QStringList &ids, const QSet<QString> &tops, Listed done);

    void catalogChanged(const QHash<QString, int> &counts);
    void reset(); // another library, or none

signals:
    void peekChanged();
    void stackChanged();
    // The viewer shows another frame, or (other = false) the same one, changed in the catalog. byUser: they went to it.
    void frameChanged(bool other, bool byUser);
    void topGone(); // the catalog has the top photo of the viewer's stack no more
    void listingChanged();
    // The delete question can be asked, about `asked` with all photos of their stacks: ids. folded: those of them that
    // have a tile nowhere. The others are the top photos, favorites, and frames the user picked.
    void deletionListed(const QStringList &asked, const QStringList &ids, const QStringList &folded);

private:
    struct Frame {
        LightAsset asset;
        bool here = false;   // its thumbnail is on disk
        bool failed = false; // or can't be had: not asked for again
        bool folded = false; // read for list() alone
    };
    struct Peek {
        QString key;
        double at = -1; // where the pointer is; -1: start from the top photo
        int steps = 0;  // before the frames were read
        int index = -1;
        QVector<Frame> frames;
        QString url;
        QSet<QString> asked; // downloads on their way
    };
    struct Stack {
        QString key;
        int count = 0;
        int current = -1;
        int steps = 0;
        int lastStep = 0;
        BurstFrames frames;
    };

    bool startPeek(const QString &key); // false: it has begun
    void readPeek();
    void readStack();
    void checkStack();
    void dropPeek();
    void showPeek(int index);
    void showPeekPicture();
    void requestPeekFrame();
    // The photos of each of these stacks, read off the GUI thread. done() runs on it. Nothing is read, nor done() called,
    // if `gen` has moved on by then.
    using Gen = std::shared_ptr<std::atomic_int>;
    enum class Also { Nothing, Pictures, Folded }; // fills in Frame::here, or Frame::folded
    void read(const QStringList &tops, Also also, const Gen &gen, std::function<void(const QVector<QVector<Frame>> &)> done);
    void clearStack();
    void setFrames(QVector<LightAsset> frames, int current);
    void keepFrames(const QVector<LightAsset> &left);

    QThreadPool *m_pool;
    const CatalogDb *m_db;
    CacheManager *m_cache;
    Hooks m_hooks;
    Peek m_peek;
    Stack m_stack;
    QTimer m_rest;
    const Gen m_peekGen = std::make_shared<std::atomic_int>(0);
    const Gen m_stackGen = std::make_shared<std::atomic_int>(0);
    const Gen m_listGen = std::make_shared<std::atomic_int>(0);
    bool m_listing = false;
};

} // namespace chitra
