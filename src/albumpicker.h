// Add to Album (#573): puts the photos the user chose in Chitra in one of their albums, in a new
// one, or in a Shared Album (#632), and makes empty albums. Nothing is written to iCloud before
// addTo(), create() or postTo(), which only a row, the Create button and the Post button of
// AlbumPickerSheet.qml lead to, or a drop on one of the user's own albums (addDropped); each then
// writes once (AlbumWrite). See docs/architecture.md, "Adding to albums".

#pragma once

#include <QObject>
#include <QStringList>
#include <QVariant>

#include <functional>
#include <optional>

#include "albumwrite.h"
#include "catalogdb.h"

class QThreadPool;

namespace chitra {

class ICloudSource;

class AlbumPicker : public QObject {
    Q_OBJECT
    // The photos are being looked up; the sheet comes next.
    Q_PROPERTY(bool checking READ checking NOTIFY changed)
    // The sheet is up, waiting for addTo(), create(), postTo() or cancel().
    Q_PROPERTY(bool asking READ asking NOTIFY changed)
    // How many photos would be added; none when it only makes an album.
    Q_PROPERTY(int count READ count NOTIFY changed)
    // How many of the chosen photos can't be added.
    Q_PROPERTY(int leftOut READ leftOut NOTIFY changed)
    // The albums to choose from, as they were when the sheet opened, so that no row moves under
    // the pointer: {albumId, title, itemCount, coverKey, coverUrl, shared}. The Shared Albums
    // (shared), which only postTo() takes, come last.
    Q_PROPERTY(QVariantList albums READ albums NOTIFY changed)
    // Why nothing can be added right now, or "" when it can.
    Q_PROPERTY(QString blocked READ blocked NOTIFY blockedChanged)
    // The same for posting to a Shared Album.
    Q_PROPERTY(QString postBlocked READ postBlocked NOTIFY blockedChanged)
    // Photos are on their way to a Shared Album, until iCloud settled the last one: this many of
    // postTotal, which is 0 until the first word on it. Also those of files dropped on a Shared
    // Album (postingUploads), which the sidecar posts once they are uploaded (#670).
    Q_PROPERTY(bool posting READ posting NOTIFY postChanged)
    Q_PROPERTY(bool postingUploads READ postingUploads NOTIFY postChanged) // nothing here can stop those
    Q_PROPERTY(int postDone READ postDone NOTIFY postChanged)
    Q_PROPERTY(int postTotal READ postTotal NOTIFY postChanged)
    Q_PROPERTY(QString postTitle READ postTitle NOTIFY postChanged)
    Q_PROPERTY(bool stopping READ stopping NOTIFY postChanged) // the user stopped it
    // The Shared Album the photos were dropped on, while the sheet asks before posting to it; ""
    // otherwise. Only Post sends them, as from the sheet.
    Q_PROPERTY(QString dropPost READ dropPost NOTIFY changed)
public:
    struct Target {
        QStringList ids; // photos of the iCloud library, in order
        int leftOut = 0; // chosen too, but not such photos
    };
    struct Hooks {
        std::function<bool()> canAlbums;  // the sidecar's canAlbums, right now
        std::function<bool()> canSharedAlbums;
        std::function<bool()> connecting; // under way, so canAlbums may still turn on
        std::function<bool()> busy;       // an album another program proposed is asked about or written
        std::function<Target()> target;   // what to add, right now; no ids when nothing can be
        // The one the photos were dropped on is among them even while it is open.
        std::function<QVariantList(const QString &dropAlbum)> albums;
        std::function<void(const QString &)> notice;
        std::function<void(const QString &)> error;
        std::function<void()> makingEmpty;                     // an album without photos is being created
        std::function<void(const QString &albumId)> madeEmpty; // and here it is
        std::function<QString(const QString &albumId)> albumTitle; // as the sidebar shows it
    };

    AlbumPicker(QThreadPool *pool, CatalogDb *db, ICloudSource *source, Hooks hooks, QObject *parent = nullptr);

    bool idle() const { return m_state == State::Idle; }
    bool checking() const { return m_state == State::Checking; }
    bool asking() const { return m_state == State::Asking; }
    int count() const { return int(m_ids.size()); }
    int leftOut() const { return m_leftOut; }
    QVariantList albums() const { return m_albums; }
    QString blocked() const;
    QString postBlocked() const;
    bool posting() const { return m_posting || m_uploadPost.running; }
    bool postingUploads() const { return !m_posting && m_uploadPost.running; }
    int postDone() const { return m_posting ? m_postDone : m_uploadPost.done; }
    int postTotal() const { return m_posting ? m_postTotal : m_uploadPost.total; }
    QString postTitle() const { return m_posting ? m_title : m_uploadPost.running ? m_uploadPost.title : QString(); }
    bool stopping() const { return m_stopping; }
    QString dropPost() const { return m_dropPost; }

    // As AlbumProposal's.
    void connectionChanged();

    // Photos dropped on a sidebar album (#574), or put back by AlbumRemoval: the choice is made, so there is
    // no sheet, unless it is a Shared Album, which the sheet asks about first (dropPost). The caller has seen
    // that there are photos and that the album takes them.
    bool addDropped(const QString &albumId, bool shared, const Target &target);

    // Asks where to put the photos chosen right now. What is added is what was chosen here,
    // whatever is selected later.
    Q_INVOKABLE void open();
    // Asks for the name of an empty album.
    Q_INVOKABLE void openNew();
    Q_INVOKABLE void addTo(const QString &albumId); // one of the user's own
    // A Shared Album: other people see the photos, also if the user removes them again later.
    Q_INVOKABLE void postTo(const QString &albumId);
    Q_INVOKABLE void stopPosting();
    Q_INVOKABLE void create(const QString &title);
    Q_INVOKABLE void cancel();
    Q_INVOKABLE bool titleOk(const QString &title) const;

signals:
    void changed();
    void blockedChanged();
    void postChanged();

private:
    enum class State { Idle, Checking, Asking, Writing };

    bool refused();
    bool stillAdding();
    void lookUp(const QStringList &ids);
    void checked(const QVector<CatalogDb::AlbumCandidate> &candidates);
    // The title of that album if the sheet offers it, as a Shared Album or as one of the user's own.
    std::optional<QString> offered(const QString &albumId, bool shared) const;
    void sent(const QString &title, bool creating, const QString &notice);
    void written(const AlbumWrite::Result &result);
    // The line about photos that weren't posted. With the file names of dropped files, which the user
    // knows them by, it names one of those and counts the rest.
    static QString postProblem(const AlbumWrite::Result &result, const QString &title,
                               const QMap<QString, QString> &names = {});
    // The sidecar posts files dropped on a Shared Album once they are uploaded (#670).
    void uploadPostProgress(const QString &albumId, int done, int total);
    void uploadPostFinished(const QString &albumId, const QStringList &added, const QStringList &waiting,
                            const QMap<QString, QString> &failed, const QMap<QString, QString> &names,
                            const QString &code, bool last);
    void reset();
    // A drop on a Shared Album needs only posting, which iCloud may allow while the user's own
    // albums can't be written.
    bool unreachable() const {
        return !(m_dropShared ? m_hooks.canSharedAlbums() : m_hooks.canAlbums()) && !m_hooks.connecting();
    }
    QString notConnected() const;

    QThreadPool *m_pool;
    CatalogDb *m_db;
    Hooks m_hooks;
    AlbumWrite m_write;

    State m_state = State::Idle;
    int m_generation = 0; // of the open() a catalog check belongs to
    QStringList m_ids;
    int m_leftOut = 0;
    QVariantList m_albums;
    QString m_title; // of the album being written to
    QString m_dropAlbum; // the photos were dropped on it
    bool m_dropShared = false; // and it is a Shared Album
    QString m_dropPost;        // which the sheet would offer, to confirm
    bool m_creating = false;
    bool m_posting = false;
    bool m_stopping = false;
    int m_postDone = 0;
    int m_postTotal = 0;
    struct {
        bool running = false;
        int done = 0;
        int total = 0;
        QString title;
        // What an album's answers in the sidecar's pass said so far, one per batch of up to 500, so
        // that a later batch's success doesn't hide an earlier one's failures. Cleared after the
        // album's last answer, and when the sidecar stops.
        QStringList asked, added, waiting;
        QMap<QString, QString> failed, names;
        QString code;
    } m_uploadPost;
};

} // namespace chitra
