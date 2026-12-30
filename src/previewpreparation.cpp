#include "previewpreparation.h"

#include <QFile>
#include <QMetaObject>
#include <sqlite3.h>

#include "cachemanager.h"
#include "catalogdb.h"

namespace chitra {

PreviewPreparation::PreviewPreparation(const QString &dbPath, const QString &cacheRoot, QObject *parent)
    : QObject(parent), m_dbPath(dbPath), m_cacheRoot(cacheRoot) {
    m_pool.setMaxThreadCount(1);
}

PreviewPreparation::~PreviewPreparation() {
    m_stopping.store(true);
    m_pool.waitForDone();
}

void PreviewPreparation::setEnabled(bool enabled) {
    if (m_enabled == enabled)
        return;
    m_enabled = enabled;
    if (enabled && !m_active)
        refresh();
    else
        advance();
}

void PreviewPreparation::refresh() {
    if (m_active) {
        m_refreshAgain = true;
        return;
    }
    m_active = true;
    m_afterRowid = 0;
    m_exhausted = false;
    m_foundWork = false;
    advance();
}

void PreviewPreparation::offline() {
    setEnabled(false);
    m_pending.clear();
    m_refreshAgain = true;
}

void PreviewPreparation::cancelled(const QStringList &assetIds) {
    for (const QString &id : assetIds)
        m_pending.remove(id);
    advance();
}

void PreviewPreparation::assetFailed(const QString &sourceId, const QString &assetId, CacheTier tier) {
    if (tier == CacheTier::PreviewSource && m_pending.value(assetId).sourceId == sourceId) {
        m_pending.remove(assetId);
        advance();
    }
}

void PreviewPreparation::assetReady(const QString &sourceId, const QString &assetId, CacheTier tier, const QString &path) {
    if (tier != CacheTier::PreviewSource || !m_pending.contains(assetId)
        || m_pending.value(assetId).sourceId != sourceId)
        return;
    const Item item = m_pending.take(assetId);
    ++m_jobs;
    m_pool.start([this, item, path] {
        CatalogDb db(m_dbPath);
        bool saved = false;
        bool writeFailed = false;
        if (!m_stopping.load() && db.openExisting()) {
            CacheManager cache(&db, m_cacheRoot);
            // The asset's checksum may have changed since this batch was read.
            // Only accept a working file recorded under the captured fingerprint;
            // otherwise a new rendition could poison another asset sharing it.
            const bool matches = cache.lookupPath(item.cacheKey, CacheTier::PreviewSource, false) == path;
            saved = matches && !cache.ensurePreview(item.cacheKey, path).isEmpty();
            // This working copy is never a normal grid thumbnail. Retained
            // previews, originals and user-requested thumbnails are untouched.
            writeFailed = matches && !saved && !CacheManager::decodeImage(path, QSize(192, 192), Qt::KeepAspectRatio).isNull();
            if (matches && !writeFailed)
                cache.discardPreviewSource(item.cacheKey);
        }
        QMetaObject::invokeMethod(this, [this, item, saved, writeFailed] {
            --m_jobs;
            if (writeFailed) {
                // Stop before a full/unwritable disk accumulates working copies
                // for the rest of the library. A later refresh can retry.
                m_exhausted = true;
                m_refreshAgain = false;
            }
            if (saved)
                emit previewReady(item.sourceId + QLatin1Char('|') + item.assetId);
            else
                emit error(QStringLiteral("Could not save a photo preview; keeping any valid working copy"));
            advance();
        }, Qt::QueuedConnection);
    });
}

void PreviewPreparation::advance() {
    if (!m_enabled || !m_active || m_scanBusy || m_jobs || !m_pending.isEmpty() || m_stopping.load())
        return;
    if (m_exhausted) {
        m_active = false;
        if (!m_foundWork)
            m_preparedRevision = m_passRevision;
        emit finished();
        if (m_refreshAgain) {
            m_refreshAgain = false;
            refresh();
        }
        return;
    }
    m_scanBusy = true;
    const qint64 after = m_afterRowid;
    m_pool.start([this, after, prepared = m_preparedRevision] {
        qint64 cursor = after;
        QList<Item> requests;
        QStringList ready;
        QString failure;
        bool exhausted = false;
        qint64 revision = 0;
        CatalogDb db(m_dbPath);
        sqlite3 *reader = nullptr;
        sqlite3_stmt *scan = nullptr;
        if (!db.openExisting(&failure)) {
            exhausted = true;
        } else if (after == 0 && (revision = db.revision()) != 0 && revision == prepared) {
            exhausted = true; // nothing was added or changed since, and no preview removed
        } else if (sqlite3_open_v2(QFile::encodeName(m_dbPath).constData(), &reader, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
            failure = QStringLiteral("Could not read preview preparation catalog");
            exhausted = true;
        } else {
            sqlite3_busy_timeout(reader, 100);
            const char *sql =
                "SELECT a.rowid, a.source_id, a.asset_id, "
                "COALESCE(NULLIF(a.edited_thumb_checksum, ''), NULLIF(m.thumb_checksum, ''), a.source_id || '|' || a.asset_id) AS k, "
                // iCloud listed no picture to make a preview of: asking would fail after every
                // sync. A sync that brings one fills these in. Shared Albums may list none.
                "a.source_id='icloud' AND a.edited_thumb_checksum='' AND m.thumb_checksum='' AND m.medium_checksum='' "
                // NOT INDEXED seeks the rowid cursor. Without ANALYZE statistics SQLite picks
                // the source index, and reads and sorts the rest of the library for each batch.
                "FROM assets a NOT INDEXED JOIN masters m ON m.source_id=a.source_id AND m.master_id=a.master_id "
                "WHERE a.rowid > ?1 AND a.is_deleted=0 AND a.source_id IN ('icloud','icloud_shared') "
                "AND NOT EXISTS (SELECT 1 FROM cache_entries p WHERE p.cache_key=k AND p.tier='preview') "
                "ORDER BY a.rowid LIMIT 64;";
            if (sqlite3_prepare_v2(reader, sql, -1, &scan, nullptr) != SQLITE_OK) {
                failure = QString::fromUtf8(sqlite3_errmsg(reader));
                exhausted = true;
            } else {
                sqlite3_bind_int64(scan, 1, after);
                CacheManager cache(&db, m_cacheRoot);
                int rc = SQLITE_ROW;
                while (!m_stopping.load() && requests.size() < 16 && (rc = sqlite3_step(scan)) == SQLITE_ROW) {
                    cursor = sqlite3_column_int64(scan, 0);
                    const auto text = [scan](int col) {
                        return QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(scan, col)));
                    };
                    const Item item{text(1), text(2), text(3)};
                    QString thumbnail = cache.lookupPath(item.cacheKey, CacheTier::Thumb, false);
                    if (thumbnail.isEmpty())
                        thumbnail = cache.lookupPath(item.sourceId + QLatin1Char('|') + item.assetId, CacheTier::Thumb, false);
                    if (thumbnail.isEmpty())
                        thumbnail = cache.lookupPath(item.cacheKey, CacheTier::PreviewSource, false);
                    if (!thumbnail.isEmpty() && !cache.ensurePreview(item.cacheKey, thumbnail).isEmpty()) {
                        cache.discardPreviewSource(item.cacheKey);
                        ready << item.sourceId + QLatin1Char('|') + item.assetId;
                    } else if (!thumbnail.isEmpty()
                               && !CacheManager::decodeImage(thumbnail, QSize(192, 192), Qt::KeepAspectRatio).isNull()) {
                        failure = QStringLiteral("Could not save photo previews; preparation stopped");
                        exhausted = true;
                        requests.clear();
                        break;
                    } else if (!sqlite3_column_int(scan, 4))
                        requests << item;
                }
                exhausted = exhausted || (rc == SQLITE_DONE && cursor == after);
                if (rc != SQLITE_DONE && rc != SQLITE_ROW) {
                    failure = QString::fromUtf8(sqlite3_errmsg(reader));
                    exhausted = true;
                }
            }
        }
        sqlite3_finalize(scan);
        if (reader)
            sqlite3_close(reader);
        QMetaObject::invokeMethod(this, [this, after, revision, cursor, requests, ready, exhausted, failure] {
            m_scanBusy = false;
            if (after == 0)
                m_passRevision = revision;
            if (!requests.isEmpty() || !failure.isEmpty())
                m_foundWork = true;
            m_afterRowid = cursor;
            m_exhausted = exhausted;
            for (const QString &key : ready)
                emit previewReady(key);
            if (!failure.isEmpty())
                emit error(failure);
            QHash<QString, QStringList> groups;
            for (const Item &item : requests) {
                m_pending.insert(item.assetId, item);
                groups[item.sourceId] << item.assetId;
            }
            // A pause/hide can arrive while the worker is reading the batch.
            // Leave it unrequested for a later pass rather than start downloads.
            if (!m_enabled) {
                m_pending.clear();
                m_afterRowid = 0;
            } else {
                for (auto it = groups.cbegin(); it != groups.cend(); ++it)
                    emit thumbnailsNeeded(it.key(), it.value());
            }
            advance();
        }, Qt::QueuedConnection);
    });
}

} // namespace chitra
