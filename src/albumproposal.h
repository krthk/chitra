// An album another program proposes (`chitra propose album`, #436): the photos and title are
// shown in a sheet, and nothing is written to iCloud unless the user presses Create. It lives
// in memory until answered; there is one at a time. Creating it is the sidecar's album_create,
// then its album_add with the photos. See docs/architecture.md, "Album proposals".

#pragma once

#include <QJsonArray>
#include <QObject>
#include <QStringList>
#include <QVariant>

#include <functional>

#include "catalogdb.h"

class QThreadPool;

namespace chitra {

class ICloudSource;

class AlbumProposal : public QObject {
    Q_OBJECT
    // The sheet is up, waiting for create() or cancel().
    Q_PROPERTY(bool asking READ asking NOTIFY changed)
    Q_PROPERTY(QString title READ title NOTIFY changed)
    // {key, filename} of each photo that would be added, in the order proposed.
    Q_PROPERTY(QVariantList photos READ photos NOTIFY changed)
    // How many of the proposed photos can't be added.
    Q_PROPERTY(int leftOut READ leftOut NOTIFY changed)
    // Why Create is off right now, or "" when it is on.
    Q_PROPERTY(QString blocked READ blocked NOTIFY blockedChanged)
public:
    // As many as a search returns at most, and as many as a person can still look through.
    static constexpr int kMaxPhotos = 500;
    static constexpr int kMaxTitleLength = 255; // as the app's own album name field

    struct Hooks {
        std::function<bool()> canAlbums;     // the sidecar's canAlbums, right now
        std::function<bool()> writesEnabled; // the icloud.writes switch
        std::function<bool()> connecting;    // under way, so canAlbums may still turn on
        std::function<void(const QString &)> notice;
        std::function<void(const QString &)> error;
    };
    // Gets the outcome as JSON, once: {outcome: created|cancelled|failed|unavailable, reason?,
    // album_id?, title, requested, added, skipped: [{id, reason}], message?}. English, as it is
    // for the command line.
    using Answer = std::function<void(const QString &)>;

    AlbumProposal(QThreadPool *pool, CatalogDb *db, ICloudSource *source, Hooks hooks, QObject *parent = nullptr);

    // Why this title can't name an album, in English, or "". The sidecar's album_title_ok(),
    // with a length that can be shown in full.
    static QString titleProblem(const QString &title);

    bool asking() const { return m_state == State::Asking; }
    QString title() const { return m_title; }
    QVariantList photos() const { return m_photos; }
    int leftOut() const { return m_leftOut; }
    QString blocked() const;

    // Whether iCloud can be written to, or is about to be, may have changed. When it can't, the
    // proposal ends: the sheet covers what could reconnect (R, Sign In).
    void connectionChanged();

    // Shows the sheet, or answers at once with why not.
    void propose(const QString &title, const QStringList &assetIds, const QString &activationToken,
                 const Answer &answer);
    Q_INVOKABLE void create();
    Q_INVOKABLE void cancel();
    // Chitra is quitting: answers for the user.
    void close();

signals:
    void changed();
    void blockedChanged();
    void asked(const QString &activationToken);

private:
    enum class State { Idle, Checking, Asking, Creating, Adding };

    void checked(const QVector<CatalogDb::AlbumCandidate> &candidates, const QString &activationToken);
    void onCreated(int requestId, bool ok, const QString &albumId, const QString &code);
    void onAdded(int requestId, const QStringList &added, const QMap<QString, QString> &failed);
    void interrupted();
    bool unreachable() const { return !m_hooks.canAlbums() && !m_hooks.connecting(); }
    void skip(const QString &assetId, const QString &reason);
    void finish(const QString &outcome, const QString &reason = {}, const QString &message = {});

    QThreadPool *m_pool;
    CatalogDb *m_db;
    ICloudSource *m_source;
    Hooks m_hooks;

    State m_state = State::Idle;
    int m_generation = 0; // of the proposal a catalog check belongs to
    int m_request = 0;    // the command awaiting its answer
    QString m_title;
    QStringList m_ids; // the photos to add
    QVariantList m_photos;
    int m_requested = 0;
    int m_added = 0;
    int m_leftOut = 0;
    QJsonArray m_skipped;
    QString m_albumId;
    Answer m_answer;
};

} // namespace chitra
