#include "albumwrite.h"

#include <QSet>

#include "syncbridge.h"

namespace chitra {

AlbumWrite::AlbumWrite(ICloudSource *source, Done done, QObject *parent)
    : QObject(parent), m_source(source), m_done(std::move(done)) {
    connect(source, &ICloudSource::albumCreated, this, &AlbumWrite::onCreated);
    connect(source, &ICloudSource::albumAdded, this, &AlbumWrite::onAdded);
    connect(source, &ICloudSource::workStopped, this, &AlbumWrite::interrupted);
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
    if (m_state != State::Idle)
        return false;
    m_request = m_source->addToAlbum(albumId, assetIds);
    if (!m_request)
        return false;
    m_ids = assetIds;
    m_albumId = albumId;
    m_state = State::Adding;
    return true;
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
        addFailed(QStringLiteral("not_sent"));
}

void AlbumWrite::onAdded(int requestId, const QStringList &added, const QMap<QString, QString> &failed,
                         const QString &code) {
    if (m_state != State::Adding || requestId != m_request)
        return;
    // Turned down before anything went to iCloud: these come without a word on any photo.
    if (added.isEmpty() && failed.isEmpty()
        && (code == QLatin1String("write_busy") || code == QLatin1String("album_unavailable")
            || code == QLatin1String("writes_unavailable") || code == QLatin1String("invalid_request"))) {
        addFailed(QStringLiteral("not_sent"));
        return;
    }
    Result result;
    result.albumId = m_albumId;
    result.added = int(added.size());
    const QSet<QString> in(added.begin(), added.end());
    for (const QString &id : std::as_const(m_ids)) {
        if (in.contains(id))
            continue;
        QString why = failed.value(id);
        if (why != QLatin1String("not_addable") && why != QLatin1String("refused")) {
            why = QStringLiteral("not_confirmed");
            ++result.unconfirmed;
        }
        result.left.emplace_back(id, why);
    }
    finish(result);
}

void AlbumWrite::addFailed(const QString &code) {
    Result result;
    result.albumId = m_albumId;
    for (const QString &id : std::as_const(m_ids))
        result.left.emplace_back(id, code);
    finish(result);
}

void AlbumWrite::interrupted() {
    if (m_state == State::Creating) {
        Result result;
        result.createProblem = QStringLiteral("interrupted");
        finish(result);
    } else if (m_state == State::Adding) {
        onAdded(m_request, {}, {}, {});
    }
}

void AlbumWrite::finish(const Result &result) {
    m_state = State::Idle;
    m_request = 0;
    m_ids.clear();
    m_albumId.clear();
    m_done(result);
}

} // namespace chitra
