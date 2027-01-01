// Test fixtures: photos written into a catalog the way chitra-sync and its downloads leave
// them, so the UI reads them through the same cache paths as a real iCloud library.

#pragma once

#include "cachemanager.h"
#include "catalogdb.h"
#include "types.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHash>
#include <QString>
#include <QVector>

#include <sqlite3.h>

#include <functional>

namespace fixtures {

inline QByteArray readFile(const QString &path) {
    QFile file(path);
    return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
}

// The cache folder Backend::Options pairs with a catalog in these tests: <tmp>/data/catalog.db
// goes with <tmp>/cache.
inline QString cacheRootFor(const chitra::CatalogDb &db) {
    return QDir(QFileInfo(db.dbPath()).absolutePath() + QStringLiteral("/../cache")).absolutePath();
}

// A photo of the iCloud library (or of another source). What a test needs besides, it sets;
// the rest stays as in a bare LightAsset.
inline chitra::LightAsset asset(const QString &id, const QString &filename = {}, int localDay = 0,
                                qint64 captureMs = 0, quint8 flags = chitra::FlagNone,
                                const QString &sourceId = QStringLiteral("icloud")) {
    chitra::LightAsset a;
    a.sourceId = sourceId;
    a.assetId = id;
    a.filename = filename;
    a.localDay = localDay;
    a.captureEpochMs = captureMs;
    a.flags = flags;
    return a;
}

// Replaces sourceId's photos with `assets`, as a sync that saw the others go would: listed
// rows are upserted (columns set elsewhere, such as is_hidden, are kept). Each
// asset with a file in `files` (asset id -> path) gets that file cached as it would be once
// downloaded: a photo as its thumbnail, display image and original, a video as its video.
inline bool seedAssets(chitra::CatalogDb &db, const QString &sourceId, const QVector<chitra::LightAsset> &assets,
                       const QHash<QString, QString> &files = {}, const QString &cacheRoot = QString()) {
    sqlite3 *conn = nullptr;
    if (sqlite3_open(db.dbPath().toUtf8().constData(), &conn) != SQLITE_OK) {
        sqlite3_close(conn);
        return false;
    }
    sqlite3_busy_timeout(conn, 5000);
    auto exec = [conn](const char *sql) { return sqlite3_exec(conn, sql, nullptr, nullptr, nullptr) == SQLITE_OK; };
    const QByteArray src = sourceId.toUtf8();
    auto bindText = [](sqlite3_stmt *stmt, int index, const QByteArray &value) {
        sqlite3_bind_text(stmt, index, value.constData(), int(value.size()), SQLITE_TRANSIENT);
    };
    auto run = [&](const char *sql, const std::function<void(sqlite3_stmt *)> &bind) {
        sqlite3_stmt *stmt = nullptr;
        if (sqlite3_prepare_v2(conn, sql, -1, &stmt, nullptr) != SQLITE_OK)
            return false;
        bind(stmt);
        const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
        sqlite3_finalize(stmt);
        return ok;
    };

    bool ok = exec("BEGIN IMMEDIATE;")
        && run("UPDATE assets SET is_deleted = 1 WHERE source_id = ?1;", [&](sqlite3_stmt *s) { bindText(s, 1, src); });
    for (const chitra::LightAsset &a : assets) {
        if (!ok)
            break;
        const QByteArray id = a.assetId.toUtf8();
        ok = run("INSERT INTO masters (source_id, master_id, filename, item_type, width, height, "
                 "original_checksum, thumb_checksum) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8) "
                 "ON CONFLICT(source_id, master_id) DO UPDATE SET filename = excluded.filename, "
                 "item_type = excluded.item_type, width = excluded.width, height = excluded.height, "
                 "original_checksum = excluded.original_checksum, thumb_checksum = excluded.thumb_checksum, "
                 "is_deleted = 0;",
                 [&](sqlite3_stmt *s) {
                     bindText(s, 1, src);
                     bindText(s, 2, id);
                     bindText(s, 3, a.filename.toUtf8());
                     bindText(s, 4, a.isVideo() ? QByteArray("video") : QByteArray("image"));
                     sqlite3_bind_int(s, 5, a.width);
                     sqlite3_bind_int(s, 6, a.height);
                     bindText(s, 7, a.originalChecksum.toUtf8());
                     bindText(s, 8, a.thumbChecksum.toUtf8());
                 })
            && run("INSERT INTO assets (source_id, asset_id, zone_name, master_id, capture_epoch_ms, tz_offset_sec, "
                   "local_day, added_epoch_ms, is_favorite) VALUES (?1, ?2, ?8, ?2, ?3, ?4, ?5, ?6, ?7) "
                   "ON CONFLICT(source_id, asset_id) DO UPDATE SET capture_epoch_ms = excluded.capture_epoch_ms, "
                   "tz_offset_sec = excluded.tz_offset_sec, local_day = excluded.local_day, is_deleted = 0;",
                   [&](sqlite3_stmt *s) {
                       bindText(s, 1, src);
                       bindText(s, 2, id);
                       sqlite3_bind_int64(s, 3, a.captureEpochMs);
                       sqlite3_bind_int(s, 4, a.tzOffsetSec);
                       sqlite3_bind_int(s, 5, a.localDay);
                       sqlite3_bind_int64(s, 6, a.addedEpochMs);
                       sqlite3_bind_int(s, 7, a.isFavorite() ? 1 : 0);
                       bindText(s, 8, a.zoneName.isEmpty() ? QByteArray("PrimarySync") : a.zoneName.toUtf8());
                   });
    }
    ok = ok
        && run("DELETE FROM assets WHERE source_id = ?1 AND is_deleted = 1;", [&](sqlite3_stmt *s) { bindText(s, 1, src); })
        && run("DELETE FROM masters WHERE source_id = ?1 AND master_id NOT IN "
               "(SELECT master_id FROM assets WHERE source_id = ?1);",
               [&](sqlite3_stmt *s) { bindText(s, 1, src); });

    // Cached files go where CacheManager would put them; written plainly (no fsync per file)
    // because large fixtures cache hundreds of them.
    const QDir root(cacheRoot.isEmpty() ? cacheRootFor(db) : cacheRoot);
    QHash<QString, QByteArray> bytesByPath;
    auto cacheFile = [&](const QString &cacheKey, chitra::CacheTier tier, const QString &path) {
        auto it = bytesByPath.find(path);
        if (it == bytesByPath.end()) {
            QFile in(path);
            if (!in.open(QIODevice::ReadOnly))
                return false;
            it = bytesByPath.insert(path, in.readAll());
        }
        const QString rel = chitra::CacheManager::shardedRelPath(tier, cacheKey, QFileInfo(path).suffix().toLower());
        QFile out(root.filePath(rel));
        if (!QDir().mkpath(QFileInfo(out).absolutePath()) || !out.open(QIODevice::WriteOnly)
            || out.write(*it) != it->size())
            return false;
        out.close();
        return run("INSERT OR REPLACE INTO cache_entries (cache_key, tier, rel_path, size_bytes) VALUES (?1, ?2, ?3, ?4);",
                   [&](sqlite3_stmt *s) {
                       bindText(s, 1, cacheKey.toUtf8());
                       bindText(s, 2, chitra::cacheTierName(tier).toUtf8());
                       bindText(s, 3, rel.toUtf8());
                       sqlite3_bind_int64(s, 4, it->size());
                   });
    };
    for (const chitra::LightAsset &a : assets) {
        const QString path = files.value(a.assetId);
        if (!ok || path.isEmpty())
            continue;
        const QString key = a.compositeKey();
        if (a.isVideo()) {
            ok = cacheFile(key, chitra::CacheTier::Video, path);
        } else {
            ok = cacheFile(a.thumbChecksum.isEmpty() ? key : a.thumbChecksum, chitra::CacheTier::Thumb, path)
                && cacheFile(key, chitra::CacheTier::Display, path)
                && cacheFile(a.originalChecksum.isEmpty() ? key : a.originalChecksum, chitra::CacheTier::Original, path);
        }
    }
    ok = ok && exec("COMMIT;");
    if (!ok)
        exec("ROLLBACK;");
    sqlite3_close(conn);
    return ok;
}

// A GIF of plain red, green (#208050) or blue frames, one for each of `frames` ('r', 'g', 'b'), each shown for delayMs.
inline QByteArray gifBytes(const QSize &size, const QByteArray &frames, int delayMs = 100) {
    const auto word = [](int n) { return QByteArray().append(char(n & 0xff)).append(char(n >> 8 & 0xff)); };
    QByteArray out = "GIF89a" + word(size.width()) + word(size.height())
        + QByteArray::fromHex("910000" "e02020" "208050" "2040e0" "000000") // four colors
        + QByteArray::fromHex("21ff0b") + "NETSCAPE2.0" + QByteArray::fromHex("0301000000"); // loops for ever
    for (const char color : frames) {
        out += QByteArray::fromHex("21f90400") + word(delayMs / 10) + QByteArray::fromHex("0000") + ',' + word(0) + word(0)
            + word(size.width()) + word(size.height()) + QByteArray::fromHex("0002");
        // LZW kept trivial: a clear code before every two pixels holds the codes at three bits.
        const int pixel = color == 'r' ? 0 : color == 'g' ? 1 : 2;
        QByteArray data;
        unsigned bits = 0, held = 0;
        const auto code = [&](unsigned value) {
            bits |= value << held;
            for (held += 3; held >= 8; held -= 8, bits >>= 8)
                data += char(bits & 0xff);
        };
        for (qint64 i = 0, n = qint64(size.width()) * size.height(); i < n; ++i) {
            if (i % 2 == 0)
                code(4);
            code(pixel);
        }
        code(5);
        data += char(bits & 0xff);
        for (qsizetype at = 0; at < data.size(); at += 255) {
            const QByteArray block = data.mid(at, 255);
            out += char(block.size());
            out += block;
        }
        out += '\0';
    }
    return out + ';';
}

// Stand-ins for `claude` and `codex` in <root>/bin, to be the whole PATH: they record their
// arguments in <root>/log and, like the real ones, know whether they have the entry.
inline bool fakeAgent(const QString &root, const QByteArray &name) {
    const QByteArray claude = "case $2 in\n"
                              "add) [ -e \"$have\" ] && { echo already exists >&2; exit 1; }; : > \"$have\" ;;\n"
                              "remove) [ -e \"$have\" ] || exit 1; /usr/bin/rm \"$have\" ;;\nesac\n";
    const QByteArray codex = "case $2 in\nadd) : > \"$have\" ;;\nget) [ -e \"$have\" ] || exit 1 ;;\n"
                             "remove) /usr/bin/rm -f \"$have\" ;;\nesac\n";
    const QString bin = root + QStringLiteral("/bin");
    QFile file(bin + '/' + QString::fromLatin1(name));
    if (!QDir().mkpath(bin) || !file.open(QIODevice::WriteOnly))
        return false;
    file.write("#!/bin/sh\necho " + name + " \"$@\" >> '" + QFile::encodeName(root) + "/log'\nhave='"
               + QFile::encodeName(root) + "/" + name + ".has'\n" + (name == "claude" ? claude : codex));
    file.close();
    return file.setPermissions(QFile::ReadOwner | QFile::WriteOwner | QFile::ExeOwner);
}

} // namespace fixtures
