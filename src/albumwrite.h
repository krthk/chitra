// Puts photos in an iCloud album: one that exists, or one it creates first. At most one
// album_create and then one album_add, each sent once: whatever happens to the answer, nothing
// is sent again. Shared by AlbumProposal and AlbumPicker, which ask the user first and say how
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

class AlbumWrite : public QObject {
    Q_OBJECT
public:
    struct Result {
        // Why there is no new album: album_created's code, or "interrupted" when no answer will
        // come. No photo was sent then.
        QString createProblem;
        QString albumId;
        int added = 0;
        // The photos iCloud didn't confirm, in the order asked, each with not_addable, refused,
        // not_sent, or not_confirmed (it may be in the album).
        QVector<std::pair<QString, QString>> left;
        int unconfirmed = 0; // how many of them are not_confirmed
    };
    using Done = std::function<void(const Result &)>;

    // done is called once per write that started.
    AlbumWrite(ICloudSource *source, Done done, QObject *parent = nullptr);

    // Both return false, and done is not called, when nothing was sent.
    bool create(const QString &title, const QStringList &assetIds); // no ids: an empty album
    bool add(const QString &albumId, const QStringList &assetIds);
    // No answer will come any more: ends what is under way.
    void interrupted();

private:
    enum class State { Idle, Creating, Adding };

    void onCreated(int requestId, bool ok, const QString &albumId, const QString &code);
    void onAdded(int requestId, const QStringList &added, const QMap<QString, QString> &failed, const QString &code);
    void addFailed(const QString &code);
    void finish(const Result &result);

    ICloudSource *m_source;
    Done m_done;
    State m_state = State::Idle;
    int m_request = 0; // the command awaiting its answer
    QStringList m_ids;
    QString m_albumId;
};

} // namespace chitra
