#include "schemamigrations.h"

#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QRegularExpression>

#include <sqlite3.h>

#include <algorithm>
#include <chrono>
#include <thread>

namespace chitra {

namespace {

const QLatin1String kSkipIfPrefix("-- skip-if:");

QString exec(sqlite3 *db, const QByteArray &sql) {
    char *errmsg = nullptr;
    if (sqlite3_exec(db, sql.constData(), nullptr, nullptr, &errmsg) == SQLITE_OK)
        return QString();
    const QString err = QString::fromUtf8(errmsg ? errmsg : sqlite3_errmsg(db));
    sqlite3_free(errmsg);
    return err.isEmpty() ? QStringLiteral("unknown SQLite error") : err;
}

// PRAGMA journal_mode = WAL, waiting out other openers doing the same. SQLite doesn't
// call the busy handler for every lock this pragma takes: when another connection holds
// RESERVED on a rollback-journal database, the switch fails at once with SQLITE_BUSY.
// Retry with a short backoff for up to timeoutMs (mirrors chitra_sync.schema._switch_to_wal).
QString switchToWal(sqlite3 *db, int timeoutMs) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    auto delay = std::chrono::milliseconds(5);
    for (;;) {
        char *errmsg = nullptr;
        const int rc = sqlite3_exec(db, "PRAGMA journal_mode = WAL;", nullptr, nullptr, &errmsg);
        if (rc == SQLITE_OK)
            return QString();
        const QString err = QString::fromUtf8(errmsg ? errmsg : sqlite3_errmsg(db));
        sqlite3_free(errmsg);
        const int primary = rc & 0xff;
        if ((primary != SQLITE_BUSY && primary != SQLITE_LOCKED) || std::chrono::steady_clock::now() >= deadline)
            return err.isEmpty() ? QStringLiteral("unknown SQLite error") : err;
        std::this_thread::sleep_for(delay);
        delay = std::min(delay * 2, std::chrono::milliseconds(100));
    }
}

// Runs a query and reports whether it returned a row.
bool returnsRow(sqlite3 *db, const QByteArray &sql, QString *errorOut) {
    sqlite3_stmt *stmt = nullptr;
    if (sqlite3_prepare_v2(db, sql.constData(), -1, &stmt, nullptr) != SQLITE_OK) {
        *errorOut = QString::fromUtf8(sqlite3_errmsg(db));
        sqlite3_finalize(stmt);
        return false;
    }
    const int rc = sqlite3_step(stmt);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE)
        *errorOut = QString::fromUtf8(sqlite3_errmsg(db));
    sqlite3_finalize(stmt);
    return rc == SQLITE_ROW;
}

QString writeBackup(const QString &dbPath, int fromVersion, int maxBackups, QString *errorOut) {
    const QString folder = SchemaMigrations::backupDirectory(dbPath);
    if (!QDir().mkpath(folder)) {
        *errorOut = QStringLiteral("cannot create %1").arg(folder);
        return QString();
    }
    QFile::setPermissions(folder, QFileDevice::ReadOwner | QFileDevice::WriteOwner | QFileDevice::ExeOwner);

    const QString stem = QFileInfo(dbPath).completeBaseName();
    // Names sort chronologically (retention relies on it), so a clash moves the stamp on by 1 ms.
    QDateTime when = QDateTime::currentDateTimeUtc();
    QString target;
    do {
        const QString stamp = when.toString(QStringLiteral("yyyyMMdd-HHmmss-zzz"));
        target = QDir(folder).filePath(QStringLiteral("%1-%2-v%3.db").arg(stem, stamp).arg(fromVersion));
        when = when.addMSecs(1);
    } while (QFileInfo::exists(target));

    // A second connection reads the last committed snapshot (WAL included); the
    // migrating connection holds the write lock, so nothing can commit meanwhile.
    sqlite3 *reader = nullptr;
    if (sqlite3_open_v2(dbPath.toUtf8().constData(), &reader, SQLITE_OPEN_READWRITE | SQLITE_OPEN_FULLMUTEX, nullptr)
        != SQLITE_OK) {
        *errorOut = QString::fromUtf8(reader ? sqlite3_errmsg(reader) : "cannot open database");
        sqlite3_close(reader);
        return QString();
    }
    sqlite3_busy_timeout(reader, SchemaMigrations::kLockTimeoutMs);
    sqlite3_stmt *stmt = nullptr;
    const QByteArray targetUtf8 = target.toUtf8();
    bool ok = sqlite3_prepare_v2(reader, "VACUUM INTO ?1;", -1, &stmt, nullptr) == SQLITE_OK;
    if (ok) {
        sqlite3_bind_text(stmt, 1, targetUtf8.constData(), targetUtf8.size(), SQLITE_TRANSIENT);
        ok = sqlite3_step(stmt) == SQLITE_DONE;
    }
    if (!ok)
        *errorOut = QString::fromUtf8(sqlite3_errmsg(reader));
    sqlite3_finalize(stmt);
    sqlite3_close(reader);
    if (!ok) {
        QFile::remove(target);
        return QString();
    }
    QFile::setPermissions(target, QFileDevice::ReadOwner | QFileDevice::WriteOwner);

    if (maxBackups > 0) {
        const QStringList all = SchemaMigrations::listBackups(dbPath);
        for (qsizetype i = 0; i + maxBackups < all.size(); ++i)
            QFile::remove(all.at(i));
    }
    return target;
}

} // namespace

QVector<MigrationStep> SchemaMigrations::load(const QString &directory, QString *errorOut) {
    static const QRegularExpression nameRe(QStringLiteral("^(\\d{3})_([a-z0-9_]+)\\.sql$"));
    QVector<MigrationStep> steps;
    const QDir dir(directory);
    for (const QString &name : dir.entryList({QStringLiteral("*.sql")}, QDir::Files, QDir::Name)) {
        const QRegularExpressionMatch match = nameRe.match(name);
        if (!match.hasMatch()) {
            if (errorOut)
                *errorOut = QStringLiteral("Migration file name %1 is not NNN_name.sql").arg(name);
            return {};
        }
        QFile file(dir.filePath(name));
        if (!file.open(QIODevice::ReadOnly)) {
            if (errorOut)
                *errorOut = QStringLiteral("Cannot read migration %1").arg(file.fileName());
            return {};
        }
        MigrationStep step;
        step.version = match.captured(1).toInt();
        step.fileName = name;
        step.sql = file.readAll();
        step.skipIf = parseSkipIf(step.sql);
        steps.push_back(step);
    }
    std::sort(steps.begin(), steps.end(),
              [](const MigrationStep &a, const MigrationStep &b) { return a.version < b.version; });
    for (qsizetype i = 0; i < steps.size(); ++i) {
        if (steps.at(i).version != i + 1) {
            QStringList names;
            for (const MigrationStep &s : steps)
                names << s.fileName;
            if (errorOut)
                *errorOut = QStringLiteral("Migrations must be numbered 001, 002, … without gaps or duplicates; found %1")
                                .arg(names.join(QStringLiteral(", ")));
            return {};
        }
    }
    return steps;
}

QStringList SchemaMigrations::parseSkipIf(const QByteArray &sql) {
    QStringList guards;
    for (const QString &line : QString::fromUtf8(sql).split(QLatin1Char('\n'))) {
        const QString text = line.trimmed();
        if (text.startsWith(kSkipIfPrefix)) {
            const QString query = text.mid(kSkipIfPrefix.size()).trimmed();
            if (!query.isEmpty())
                guards << query;
        }
    }
    return guards;
}

QString SchemaMigrations::backupDirectory(const QString &dbPath) {
    return QFileInfo(dbPath).absoluteDir().filePath(QStringLiteral("backups"));
}

QStringList SchemaMigrations::listBackups(const QString &dbPath) {
    const QDir dir(backupDirectory(dbPath));
    const QString pattern = QFileInfo(dbPath).completeBaseName() + QStringLiteral("-*.db");
    QStringList paths;
    for (const QString &name : dir.entryList({pattern}, QDir::Files, QDir::Name))
        paths << dir.filePath(name);
    return paths;
}

int SchemaMigrations::userVersion(sqlite3 *db, bool *ok) {
    sqlite3_stmt *stmt = nullptr;
    int version = 0;
    bool good = sqlite3_prepare_v2(db, "PRAGMA user_version;", -1, &stmt, nullptr) == SQLITE_OK
        && sqlite3_step(stmt) == SQLITE_ROW;
    if (good)
        version = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
    if (ok)
        *ok = good;
    return version;
}

MigrationOutcome SchemaMigrations::migrate(sqlite3 *db, const QString &dbPath, const QVector<MigrationStep> &steps,
                                           int maxBackups, int busyTimeoutMs) {
    MigrationOutcome out;
    const int latest = steps.isEmpty() ? 0 : steps.last().version;
    out.toVersion = latest;

    sqlite3_busy_timeout(db, kLockTimeoutMs);
    struct RestoreTimeout {
        sqlite3 *db;
        int ms;
        ~RestoreTimeout() { sqlite3_busy_timeout(db, ms); }
    } restore{db, busyTimeoutMs};

    bool ok = false;
    out.fromVersion = userVersion(db, &ok);
    if (!ok) {
        out.error = QString::fromUtf8(sqlite3_errmsg(db));
        return out;
    }
    if (out.fromVersion > latest) {
        out.status = MigrationOutcome::Status::TooNew;
        return out;
    }
    if (out.fromVersion == latest) {
        out.status = MigrationOutcome::Status::UpToDate;
        return out;
    }

    // The backup reader must not block on the migrating writer, so switch to WAL
    // first; journal_mode can't change inside a transaction.
    if (const QString err = switchToWal(db, kLockTimeoutMs); !err.isEmpty()) {
        out.error = QStringLiteral("could not lock the database (%1); another process may be using it").arg(err);
        return out;
    }
    if (const QString err = exec(db, "BEGIN IMMEDIATE;"); !err.isEmpty()) {
        out.error = QStringLiteral("could not lock the database (%1); another process may be using it").arg(err);
        return out;
    }
    auto fail = [&](const QString &err) {
        out.status = MigrationOutcome::Status::Failed;
        out.error = err;
        out.applied.clear();
        out.skipped.clear();
        if (!sqlite3_get_autocommit(db))
            exec(db, "ROLLBACK;");
        return out;
    };

    // Another process may have finished the same migration while we waited for the lock.
    out.fromVersion = userVersion(db, &ok);
    if (!ok)
        return fail(QString::fromUtf8(sqlite3_errmsg(db)));
    if (out.fromVersion >= latest) {
        exec(db, "ROLLBACK;");
        out.status = out.fromVersion > latest ? MigrationOutcome::Status::TooNew : MigrationOutcome::Status::UpToDate;
        return out;
    }

    QString err;
    const bool hasTables = returnsRow(
        db, "SELECT 1 FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite_%' LIMIT 1;", &err);
    if (!err.isEmpty())
        return fail(err);
    if (hasTables) {
        out.backupPath = writeBackup(dbPath, out.fromVersion, maxBackups, &err);
        if (out.backupPath.isEmpty())
            return fail(QStringLiteral("could not back up the database first (%1)").arg(err));
    }

    for (const MigrationStep &step : steps) {
        if (step.version <= out.fromVersion)
            continue;
        bool skip = false;
        for (const QString &guard : step.skipIf) {
            skip = returnsRow(db, guard.toUtf8(), &err);
            if (!err.isEmpty())
                return fail(QStringLiteral("%1 failed (%2)").arg(step.fileName, err));
            if (skip)
                break;
        }
        if (!skip) {
            err = exec(db, step.sql);
            if (!err.isEmpty())
                return fail(QStringLiteral("%1 failed (%2)").arg(step.fileName, err));
        }
        err = exec(db, QByteArray("PRAGMA user_version = ") + QByteArray::number(step.version) + ';');
        if (!err.isEmpty())
            return fail(QStringLiteral("%1 failed (%2)").arg(step.fileName, err));
        (skip ? out.skipped : out.applied).push_back(step.version);
    }
    err = exec(db, "COMMIT;");
    if (!err.isEmpty())
        return fail(QStringLiteral("COMMIT failed (%1)").arg(err));
    out.status = MigrationOutcome::Status::Migrated;
    return out;
}

} // namespace chitra
