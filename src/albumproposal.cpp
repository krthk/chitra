#include "albumproposal.h"

#include <QCoreApplication>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPointer>
#include <QSet>
#include <QThreadPool>

#include <algorithm>
#include <utility>

#include "config.h"
#include "syncbridge.h"

namespace chitra {

namespace {

const QString kNotConnected = QStringLiteral("Chitra can't reach iCloud or is signed out of it");

} // namespace

AlbumProposal::AlbumProposal(QThreadPool *pool, CatalogDb *db, ICloudSource *source, Hooks hooks, QObject *parent)
    : QObject(parent), m_pool(pool), m_db(db), m_source(source), m_hooks(std::move(hooks)) {
    connect(source, &ICloudSource::albumCreated, this, &AlbumProposal::onCreated);
    connect(source, &ICloudSource::albumAdded, this, &AlbumProposal::onAdded);
    // The answer to a command can't come any more.
    connect(source, &ICloudSource::workStopped, this, &AlbumProposal::interrupted);
    // Another account's library: these photos aren't in it.
    connect(source, &ICloudSource::libraryCleared, this, [this] {
        if (m_state == State::Checking || m_state == State::Asking)
            finish(QStringLiteral("unavailable"), QStringLiteral("no_photos"),
                   QStringLiteral("the library was removed or replaced"));
    });
}

QString AlbumProposal::titleProblem(const QString &title) {
    const QString name = title.trimmed();
    if (name.isEmpty())
        return QStringLiteral("the album needs a title");
    if (name.size() > kMaxTitleLength)
        return QStringLiteral("the title is longer than %1 characters").arg(kMaxTitleLength);
    // Line breaks of every kind too: a title is one line.
    if (std::any_of(name.begin(), name.end(), [](QChar c) {
            const QChar::Category category = c.category();
            return category == QChar::Other_Control || category == QChar::Separator_Line
                || category == QChar::Separator_Paragraph;
        }))
        return QStringLiteral("the title has control characters or line breaks");
    return {};
}

QString AlbumProposal::blocked() const {
    return m_hooks.canAlbums() ? QString() : tr("Connecting to iCloud…");
}

void AlbumProposal::connectionChanged() {
    if (m_state == State::Asking && unreachable()) {
        m_hooks.error(tr("Can’t add photos while iCloud isn’t connected. Sign in or check the connection, then try again."));
        finish(QStringLiteral("unavailable"), QStringLiteral("not_connected"), kNotConnected);
        return;
    }
    emit blockedChanged();
}

void AlbumProposal::propose(const QString &title, const QStringList &assetIds, const QString &activationToken,
                            const Answer &answer) {
    const QString name = title.trimmed();
    QStringList ids = assetIds;
    ids.removeDuplicates();
    ids.removeAll(QString());

    const QString unavailable = QStringLiteral("unavailable");
    const auto refuse = [&](const QString &reason, const QString &message) {
        answer(QString::fromUtf8(QJsonDocument(QJsonObject{{QStringLiteral("outcome"), unavailable},
                                                           {QStringLiteral("reason"), reason},
                                                           {QStringLiteral("title"), name},
                                                           {QStringLiteral("requested"), ids.size()},
                                                           {QStringLiteral("added"), 0},
                                                           {QStringLiteral("skipped"), QJsonArray()},
                                                           {QStringLiteral("message"), message}})
                                     .toJson(QJsonDocument::Compact)));
    };
    if (m_state != State::Idle) {
        refuse(QStringLiteral("busy"), QStringLiteral("Chitra is still busy with another proposed album"));
        return;
    }
    if (const QString problem = titleProblem(name); !problem.isEmpty()) {
        refuse(QStringLiteral("invalid"), problem);
        return;
    }
    if (ids.isEmpty() || ids.size() > kMaxPhotos) {
        refuse(QStringLiteral("invalid"), QStringLiteral("give 1 to %1 photos").arg(kMaxPhotos));
        return;
    }
    // Right after starting, it is worth showing the sheet: Create turns on once connected. With
    // writes off, checked() refuses, once it can also say which photos it doesn't know.
    if (m_hooks.writesEnabled() && unreachable()) {
        refuse(QStringLiteral("not_connected"), kNotConnected);
        return;
    }

    m_state = State::Checking;
    m_answer = answer;
    m_title = name;
    m_requested = int(ids.size());
    m_pool->start([self = QPointer<AlbumProposal>(this), db = m_db, ids, activationToken, generation = ++m_generation] {
        const QVector<CatalogDb::AlbumCandidate> candidates = db->albumCandidates(ids);
        QMetaObject::invokeMethod(qApp, [self, candidates, activationToken, generation] {
            if (self && self->m_state == State::Checking && self->m_generation == generation)
                self->checked(candidates, activationToken);
        }, Qt::QueuedConnection);
    });
}

void AlbumProposal::checked(const QVector<CatalogDb::AlbumCandidate> &candidates, const QString &activationToken) {
    for (const CatalogDb::AlbumCandidate &photo : candidates) {
        if (!photo.problem.isEmpty()) {
            skip(photo.assetId, photo.problem);
            continue;
        }
        m_ids << photo.assetId;
        m_photos << QVariantMap{{QStringLiteral("key"), QString(QStringLiteral("icloud|") + photo.assetId)},
                                {QStringLiteral("filename"), photo.filename}};
    }
    m_leftOut = int(m_skipped.size());
    if (!m_hooks.canAlbums() && !m_hooks.writesEnabled()) {
        const bool byEnvironment = config::setByEnvironment(*config::find(QStringLiteral("icloud.writes")));
        finish(QStringLiteral("unavailable"), QStringLiteral("writes_off"),
               byEnvironment ? QStringLiteral("iCloud writes are turned off")
                             : QStringLiteral("iCloud writes are turned off in config.toml"));
        return;
    }
    if (m_ids.isEmpty()) {
        finish(QStringLiteral("unavailable"), QStringLiteral("no_photos"),
               QStringLiteral("none of these photos can be added to an album"));
        return;
    }
    if (unreachable()) { // since propose()
        finish(QStringLiteral("unavailable"), QStringLiteral("not_connected"), kNotConnected);
        return;
    }
    m_state = State::Asking;
    emit changed();
    emit asked(activationToken);
}

void AlbumProposal::create() {
    if (m_state != State::Asking || !m_hooks.canAlbums())
        return;
    m_request = m_source->createAlbum(m_title);
    if (!m_request)
        return; // the sheet stays, and says why
    m_state = State::Creating;
    m_hooks.notice(tr("Creating “%1” in iCloud…").arg(m_title));
    emit changed();
}

void AlbumProposal::cancel() {
    if (m_state == State::Asking)
        finish(QStringLiteral("cancelled"));
}

void AlbumProposal::close() {
    if (m_state == State::Checking || m_state == State::Asking)
        finish(QStringLiteral("cancelled"), QStringLiteral("closed"), QStringLiteral("Chitra was closed"));
    else
        interrupted();
}

void AlbumProposal::onCreated(int requestId, bool ok, const QString &albumId, const QString &code) {
    if (m_state != State::Creating || requestId != m_request)
        return;
    if (!ok || albumId.isEmpty()) {
        m_hooks.error(tr("Couldn’t create “%1” in iCloud. Nothing was added.").arg(m_title));
        finish(QStringLiteral("failed"), code,
               code == QLatin1String("write_busy") ? QStringLiteral("Chitra is creating another album; try again")
               : code == QLatin1String("album_create_failed")
                   ? QStringLiteral("iCloud didn't confirm the album; check that it isn't there before trying again")
                   : QStringLiteral("iCloud can't take a new album right now"));
        return;
    }
    m_albumId = albumId;
    m_state = State::Adding;
    m_request = m_source->addToAlbum(albumId, m_ids);
    if (!m_request) { // the session was lost in between
        QMap<QString, QString> unsent;
        for (const QString &id : std::as_const(m_ids))
            unsent.insert(id, QStringLiteral("not_sent"));
        onAdded(0, {}, unsent);
    }
}

void AlbumProposal::onAdded(int requestId, const QStringList &added, const QMap<QString, QString> &failed) {
    if (m_state != State::Adding || requestId != m_request)
        return;
    m_added = int(added.size());
    const QSet<QString> in(added.begin(), added.end());
    int unconfirmed = 0; // iCloud may have taken these
    for (const QString &id : std::as_const(m_ids)) {
        if (in.contains(id))
            continue;
        const QString code = failed.value(id);
        if (code == QLatin1String("not_addable")) {
            skip(id, QStringLiteral("no longer in the Personal Library"));
        } else if (code == QLatin1String("refused")) {
            skip(id, QStringLiteral("iCloud refused it"));
        } else if (code == QLatin1String("not_sent")) {
            skip(id, QStringLiteral("not sent: the connection to iCloud was lost"));
        } else {
            ++unconfirmed;
            skip(id, QStringLiteral("not confirmed by iCloud: it may be in the album"));
        }
    }
    const int missing = int(m_ids.size()) - m_added;
    if (unconfirmed > 0) {
        m_hooks.error(tr("Created “%1”, but iCloud didn’t confirm adding %Ln items. Check the album before trying again.",
                         "", unconfirmed).arg(m_title));
        finish(QStringLiteral("created"), QStringLiteral("unconfirmed"),
               QStringLiteral("the album was created and %1 of %2 photos were added; iCloud didn't confirm %3 others, which "
                              "may be in it too: check the album before trying again")
                   .arg(m_added).arg(m_ids.size()).arg(unconfirmed));
        return;
    }
    if (missing > 0) {
        m_hooks.error(tr("Created “%1”, but %Ln items couldn’t be added.", "", missing).arg(m_title));
        finish(QStringLiteral("created"), QStringLiteral("incomplete"),
               QStringLiteral("the album was created, but only %1 of %2 photos were added").arg(m_added).arg(m_ids.size()));
        return;
    }
    m_hooks.notice(tr("Created “%1” with %Ln items.", "", m_added).arg(m_title));
    finish(QStringLiteral("created"));
}

// Nothing more will be heard about the command that is out. It is never sent again.
void AlbumProposal::interrupted() {
    if (m_state == State::Creating) {
        m_hooks.error(tr("Couldn’t create “%1” in iCloud. Nothing was added.").arg(m_title));
        finish(QStringLiteral("failed"), QStringLiteral("interrupted"),
               QStringLiteral("the connection to iCloud ended before it confirmed the album; check that it isn't there "
                              "before trying again"));
    } else if (m_state == State::Adding) {
        onAdded(m_request, {}, {});
    }
}

void AlbumProposal::skip(const QString &assetId, const QString &reason) {
    m_skipped << QJsonObject{{QStringLiteral("id"), assetId}, {QStringLiteral("reason"), reason}};
}

void AlbumProposal::finish(const QString &outcome, const QString &reason, const QString &message) {
    QJsonObject result{{QStringLiteral("outcome"), outcome},
                       {QStringLiteral("title"), m_title},
                       {QStringLiteral("requested"), m_requested},
                       {QStringLiteral("added"), m_added},
                       {QStringLiteral("skipped"), m_skipped}};
    if (!reason.isEmpty())
        result.insert(QStringLiteral("reason"), reason);
    if (!m_albumId.isEmpty())
        result.insert(QStringLiteral("album_id"), m_albumId);
    if (!message.isEmpty())
        result.insert(QStringLiteral("message"), message);
    const Answer answer = std::exchange(m_answer, {});
    m_state = State::Idle;
    m_request = 0;
    m_title.clear();
    m_ids.clear();
    m_photos.clear();
    m_requested = m_added = m_leftOut = 0;
    m_skipped = {};
    m_albumId.clear();
    emit changed();
    answer(QString::fromUtf8(QJsonDocument(result).toJson(QJsonDocument::Compact)));
}

} // namespace chitra
