// Puts photos in an iCloud album: one that exists, one it creates first, or a Shared Album. At most
// one album_create and then one album_add, or one shared_album_add, each sent once: whatever happens
// to the answer, nothing is sent again. Shared by AlbumProposal and AlbumPicker, which ask the user first and say how
// it went. See docs/architecture.md, "Adding to albums".

#pragma once

#include <QMap>
#include <QObject>
#include <QStringList>
#include <QVector>

#include <functional>
#include <utility>

namespace chitra {

class ICloudSource;

// A title can have 4096 bytes and line breaks; what is said of an album has to fit the window, on one line.
QString shortAlbumTitle(const QString &title);

class AlbumWrite : public QObject {
    Q_OBJECT
public:
    struct Result {
        // Why there is no new album: album_created's code, or "interrupted" when no answer will
        // come. No photo was sent then.
        QString createProblem;
        QString albumId;
        int added = 0;
        // Shared Library photos that iCloud isn't ready to put in an album yet: a later sync adds
        // them (#686), in the order asked. Not in left.
        QStringList waiting;
        // The photos iCloud didn't confirm, in the order asked, each with why: a code of
        // docs/sync-protocol.md, where not_confirmed is one that may be in the album.
        QVector<std::pair<QString, QString>> left;
        QString code; // of the answer as a whole, as album_unavailable; "" when none came
        int count(const char *code) const; // of those left
    };
    using Done = std::function<void(const Result &)>;
    // An answer about the photos asked for, in that order: what became of each.
    static Result resultOf(const QStringList &asked, const QStringList &added, const QStringList &waiting,
                           const QMap<QString, QString> &failed, const QString &code);

    // done is called once per write that started.
    AlbumWrite(ICloudSource *source, Done done, QObject *parent = nullptr);

    // Both return false, and done is not called, when nothing was sent.
    bool create(const QString &title, const QStringList &assetIds); // no ids: an empty album
    bool add(const QString &albumId, const QStringList &assetIds);
    bool post(const QString &albumId, const QStringList &assetIds); // to a Shared Album
    // Ends a post before its next photo; done still comes, once iCloud settled the last one.
    void stopPost();
    // No answer will come any more: ends what is under way.
    void interrupted();

signals:
    void postProgress(int done, int total); // photos of a post

private:
    enum class State { Idle, Creating, Adding };

    void onCreated(int requestId, bool ok, const QString &albumId, const QString &code);
    void onAdded(int requestId, const QStringList &added, const QStringList &waiting,
                 const QMap<QString, QString> &failed, const QString &code);
    void notSent(const QString &code = {});
    bool begin(int request, const QString &albumId, const QStringList &assetIds);
    void finish(const Result &result);

    ICloudSource *m_source;
    Done m_done;
    State m_state = State::Idle;
    int m_request = 0; // the command awaiting its answer
    bool m_posting = false; // it is a shared_album_add
    QStringList m_ids;
    QString m_albumId;
};

} // namespace chitra
