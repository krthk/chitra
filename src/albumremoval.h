// Remove from Album (#33, #669): takes photos out of the open album. In the user's own albums that
// happens at once, the photos stay in the library, and the notice offers to put them back. A post
// of a Shared Album goes for everyone in it and can't be put back, so RemovePostsSheet.qml asks
// first. Each removal is one command, sent once: whatever happens to the answer, nothing is sent
// again. See docs/architecture.md, "Removing photos from an album".

#pragma once

#include <QMap>
#include <QObject>
#include <QStringList>

#include <functional>

class QThreadPool;

namespace chitra {

class CatalogDb;
class ICloudSource;

class AlbumRemoval : public QObject {
    Q_OBJECT
    // The posts are being looked up; the sheet comes next.
    Q_PROPERTY(bool checking READ checking NOTIFY changed)
    // The sheet is up, waiting for confirm() or cancel().
    Q_PROPERTY(bool asking READ asking NOTIFY changed)
    // How many photos would be removed.
    Q_PROPERTY(int count READ count NOTIFY changed)
    // How many of the chosen posts are someone else's, and stay.
    Q_PROPERTY(int leftOut READ leftOut NOTIFY changed)
    // The album's title, short enough for the question to be read to its end.
    Q_PROPERTY(QString title READ title NOTIFY changed)
    // The notice on screen tells of a removal that undo() takes back.
    Q_PROPERTY(bool canUndo READ canUndo NOTIFY changed)
public:
    struct Target {
        QStringList ids; // photos in the album, in order; none when nothing can be removed
        QString albumId;
        QString title;
        bool shared = false; // a Shared Album
    };
    struct Hooks {
        std::function<bool()> canAlbums; // the sidecar's canAlbums, right now
        std::function<bool()> canSharedAlbums;
        std::function<bool()> busy;      // another change to the user's albums is under way
        std::function<Target()> target;  // what to remove, right now
        std::function<bool(const QString &albumId)> listed; // whether there still is such a Shared Album
        std::function<void(const QString &text, bool undo)> notice; // undo: it stays up longer
        std::function<void(const QString &)> error;
        std::function<bool(const QString &albumId, const QStringList &ids)> putBack; // says how it went itself
    };

    AlbumRemoval(QThreadPool *pool, CatalogDb *db, ICloudSource *source, Hooks hooks, QObject *parent = nullptr);

    bool checking() const { return m_state == State::Checking; }
    bool asking() const { return m_state == State::Asking; }
    bool removing() const { return m_state == State::Removing; }
    int count() const { return int(m_target.ids.size()); }
    int leftOut() const { return m_leftOut; }
    QString title() const;
    bool canUndo() const { return m_state == State::Idle && !m_undoIds.isEmpty(); }

    // The capabilities or the list of albums changed: the question and the offer to undo may be over.
    void recheck();
    // What the window says now; the offer to undo ends with its notice.
    void messageChanged(const QString &text);
    void endUndo();

    // Removes the photos chosen right now, whatever is selected or open later. Asks first in a Shared Album.
    Q_INVOKABLE void start();
    // Removes these from an album of the user's own: the delete question has asked about them.
    Q_INVOKABLE void removeFrom(const QString &albumId, const QString &title, const QStringList &ids);
    Q_INVOKABLE void confirm();
    Q_INVOKABLE void cancel();
    // Puts back what the last removal took out. Once, unless another add is in the way.
    Q_INVOKABLE void undo();

signals:
    void changed();
    void chosen(); // which photos it is about is settled; the user may select others from here on
    // After changed(), before anything is said: iCloud confirmed that these left the album, which may be none.
    // all: every photo that was sent.
    void finished(const QString &albumId, bool shared, const QStringList &ids, bool all);

private:
    enum class State { Idle, Checking, Asking, Removing };

    bool refused();
    void checked(const QStringList &removable);
    void send();
    void answered(int requestId, const QStringList &removed, const QMap<QString, QString> &failed, const QString &code);
    // wasSent: false when it is known that nothing went to iCloud.
    void finish(const QStringList &confirmed, const QMap<QString, QString> &failed, bool wasSent);
    void reset();
    // What was said just now tells of photos that undo() puts back.
    void offerUndo(const QString &albumId, const QStringList &ids);

    QThreadPool *m_pool;
    CatalogDb *m_db;
    ICloudSource *m_source;
    Hooks m_hooks;

    State m_state = State::Idle;
    int m_generation = 0; // of the start() a catalog check belongs to
    int m_request = 0;    // the command awaiting its answer
    Target m_target;
    int m_leftOut = 0;
    QString m_undoAlbum;
    QStringList m_undoIds;
    QString m_undoNotice;
    QString m_message; // what the window says now
};

} // namespace chitra
