#include "albumwrite.h"

#include <QSet>

#include <algorithm>

#include "syncbridge.h"

namespace chitra {

QString shortAlbumTitle(const QString &title) {
    // On one line: every run of spaces, tabs, line and paragraph separators is one space.
    const QString line = title.simplified();
    return line.size() > 80 ? line.left(79) + QChar(0x2026) : line;
}

int AlbumWrite::Result::count(const char *code) const {
    return int(std::count_if(left.cbegin(), left.cend(), [code](const auto &photo) { return photo.second == QLatin1String(code); }));
}

AlbumWrite::AlbumWrite(ICloudSource *source, Done done, QObject *parent)
    : QObject(parent), m_source(source), m_done(std::move(done)) {
    connect(source, &ICloudSource::albumCreated, this, &AlbumWrite::onCreated);
    connect(source, &ICloudSource::albumAdded, this, &AlbumWrite::onAdded);
    connect(source, &ICloudSource::workStopped, this, &AlbumWrite::interrupted);
    // The sidecar couldn't start the command, so nothing went to iCloud.
    connect(source, &ICloudSource::commandFailed, this, [this](int requestId, const QString &) {
        if (requestId != m_request || m_state == State::Idle)
            return;
        if (m_state == State::Creating) {
            Result result;
            result.createProblem = QStringLiteral("not_sent"); // so no one is asked to look for it
            finish(result);
        } else {
            notSent();
        }
    });
    connect(source, &ICloudSource::sharedAlbumProgress, this, [this](int requestId, int done, int total) {
        if (m_posting && requestId == m_request)
            emit postProgress(done, total);
    });
}

bool AlbumWrite::create(const QString &title, const QStringList &assetIds) {
    if (m_state != State::Idle)
        return false;
    m_request = m_source->createAlbum(title);
    if (!m_request)
        return false;
    m_ids = assetIds;
    m_state = State::Creating;
    return true;
}

bool AlbumWrite::add(const QString &albumId, const QStringList &assetIds) {
    return m_state == State::Idle && begin(m_source->addToAlbum(albumId, assetIds), albumId, assetIds);
}

bool AlbumWrite::post(const QString &albumId, const QStringList &assetIds) {
    if (m_state != State::Idle || !begin(m_source->postToSharedAlbum(albumId, assetIds), albumId, assetIds))
        return false;
    m_posting = true;
    return true;
}

bool AlbumWrite::begin(int request, const QString &albumId, const QStringList &assetIds) {
    if (!request)
        return false;
    m_request = request;
    m_ids = assetIds;
    m_albumId = albumId;
    m_state = State::Adding;
    return true;
}

void AlbumWrite::stopPost() {
    if (m_posting)
        m_source->cancelSharedAlbumPost(m_request);
}

void AlbumWrite::onCreated(int requestId, bool ok, const QString &albumId, const QString &code) {
    if (m_state != State::Creating || requestId != m_request)
        return;
    if (!ok || albumId.isEmpty()) {
        Result result;
        result.createProblem = code.isEmpty() ? QStringLiteral("album_create_failed") : code;
        finish(result);
        return;
    }
    m_albumId = albumId;
    if (m_ids.isEmpty()) {
        Result result;
        result.albumId = albumId;
        finish(result);
        return;
    }
    m_state = State::Adding;
    m_request = m_source->addToAlbum(albumId, m_ids);
    if (!m_request) // the session was lost in between
        notSent();
}

void AlbumWrite::onAdded(int requestId, const QStringList &added, const QStringList &waiting,
                         const QMap<QString, QString> &failed, const QString &code) {
    if (m_state != State::Adding || requestId != m_request)
        return;
    // Turned down before anything went to iCloud: these come without a word on any photo.
    if (added.isEmpty() && waiting.isEmpty() && failed.isEmpty()
        && (code == QLatin1String("write_busy") || code == QLatin1String("album_unavailable")
            || code == QLatin1String("writes_unavailable") || code == QLatin1String("invalid_request"))) {
        notSent(code);
        return;
    }
    Result result = resultOf(m_ids, added, waiting, failed, code);
    result.albumId = m_albumId;
    finish(result);
}

AlbumWrite::Result AlbumWrite::resultOf(const QStringList &asked, const QStringList &added, const QStringList &waiting,
                                        const QMap<QString, QString> &failed, const QString &code) {
    static const QSet<QString> notAdded{
        QStringLiteral("not_addable"), QStringLiteral("no_file"), QStringLiteral("refused"),
        QStringLiteral("album_full"), QStringLiteral("not_sent"), QStringLiteral("cancelled")};
    Result result;
    result.code = code;
    result.added = int(added.size());
    const QSet<QString> in(added.begin(), added.end());
    const QSet<QString> later(waiting.begin(), waiting.end());
    for (const QString &id : asked) {
        if (in.contains(id))
            continue;
        if (later.contains(id)) {
            result.waiting << id;
            continue;
        }
        QString why = failed.value(id);
        if (!notAdded.contains(why)) // or no word on it
            why = QStringLiteral("not_confirmed");
        result.left.emplace_back(id, why);
    }
    return result;
}

void AlbumWrite::notSent(const QString &code) {
    Result result;
    result.albumId = m_albumId;
    result.code = code;
    for (const QString &id : std::as_const(m_ids))
        result.left.emplace_back(id, QStringLiteral("not_sent"));
    finish(result);
}

void AlbumWrite::interrupted() {
    if (m_state == State::Creating) {
        Result result;
        result.createProblem = QStringLiteral("interrupted");
        finish(result);
    } else if (m_state == State::Adding) {
        onAdded(m_request, {}, {}, {}, {});
    }
}

void AlbumWrite::finish(const Result &result) {
    m_state = State::Idle;
    m_request = 0;
    m_posting = false;
    m_ids.clear();
    m_albumId.clear();
    m_done(result);
}

} // namespace chitra
