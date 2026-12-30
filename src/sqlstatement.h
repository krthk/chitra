// A SQLite connection, and one statement: prepared, bound, read and finalized.

#pragma once

#include <QByteArray>
#include <QFile>
#include <QString>

#include <sqlite3.h>

#include <string_view>
#include <type_traits>

namespace chitra {

// A short-lived connection of its own beside CatalogDb's.
struct SqlConnection {
    SqlConnection(const QString &path, int flags, int busyTimeoutMs = 5000) {
        ok = sqlite3_open_v2(QFile::encodeName(path).constData(), &db, flags, nullptr) == SQLITE_OK;
        sqlite3_busy_timeout(db, busyTimeoutMs);
    }
    ~SqlConnection() { sqlite3_close_v2(db); }
    SqlConnection(const SqlConnection &) = delete;
    SqlConnection &operator=(const SqlConnection &) = delete;

    QString error() const { return QString::fromUtf8(sqlite3_errmsg(db)); }
    bool exec(const char *sql) { return sqlite3_exec(db, sql, nullptr, nullptr, nullptr) == SQLITE_OK; }

    sqlite3 *db = nullptr;
    bool ok = false;
};

class SqlStatement {
public:
    // Without a database it has no rows and run() fails, but failed() is false.
    SqlStatement(sqlite3 *db, const char *sql) : m_db(db) {
        if (db)
            m_rc = sqlite3_prepare_v2(db, sql, -1, &m_stmt, nullptr);
    }
    SqlStatement(sqlite3 *db, const QString &sql) : SqlStatement(db, sql.toUtf8().constData()) {}
    // One that is used often: it is prepared on first use, and left in *kept for the next one.
    SqlStatement(sqlite3 *db, const char *sql, sqlite3_stmt **kept) : m_db(db), m_kept(true) {
        if (db)
            m_rc = *kept ? SQLITE_OK : sqlite3_prepare_v3(db, sql, -1, SQLITE_PREPARE_PERSISTENT, kept, nullptr);
        m_stmt = *kept;
    }
    ~SqlStatement() {
        if (!m_kept) {
            sqlite3_finalize(m_stmt);
        } else if (m_stmt) {
            // Left on its row it would hold its WAL snapshot open, and chitra-sync's checkpoints with it.
            sqlite3_reset(m_stmt);
            sqlite3_clear_bindings(m_stmt);
        }
    }
    SqlStatement(const SqlStatement &) = delete;
    SqlStatement &operator=(const SqlStatement &) = delete;

    // Text other than a QString isn't copied, so it must outlive the use. One the SQL has no place for is ignored.
    template <typename Value>
    void set(int at, const Value &value) {
        if constexpr (std::is_floating_point_v<Value>) {
            sqlite3_bind_double(m_stmt, at, value);
        } else if constexpr (std::is_integral_v<Value>) {
            sqlite3_bind_int64(m_stmt, at, value);
        } else if constexpr (std::is_same_v<Value, QString>) {
            const QByteArray utf8 = value.toUtf8();
            sqlite3_bind_text(m_stmt, at, utf8.constData(), int(utf8.size()), SQLITE_TRANSIENT);
        } else {
            sqlite3_bind_text(m_stmt, at, value.data(), int(value.size()), SQLITE_STATIC);
        }
    }
    void setPointer(int at, void *pointer, const char *type) { sqlite3_bind_pointer(m_stmt, at, pointer, type, nullptr); }
    // ?1, ?2, ...
    template <typename... Values>
    SqlStatement &bind(const Values &...values) {
        int at = 0;
        (set(++at, values), ...);
        return *this;
    }

    bool next() {
        if (m_rc == SQLITE_OK || m_rc == SQLITE_ROW)
            m_rc = sqlite3_step(m_stmt);
        return m_rc == SQLITE_ROW;
    }
    // For one without rows: whether it did what it says.
    bool run() {
        next();
        return done();
    }
    // The first row's first number, 0 without one.
    qint64 number() { return next() ? integer(0) : 0; }
    // From the start, with the values it has until others are set.
    void again() {
        if (m_stmt) {
            sqlite3_reset(m_stmt); // answers with the failure of the last step, which isn't this one's
            m_rc = SQLITE_OK;
        }
    }
    bool done() const { return m_stmt && m_rc == SQLITE_DONE; } // read to the end
    bool failed() const { return m_rc != SQLITE_OK && m_rc != SQLITE_ROW && m_rc != SQLITE_DONE; }
    QString error() const { return QString::fromUtf8(sqlite3_errmsg(m_db)); }

    std::string_view bytes(int col) const { // until the next next()
        const auto *value = reinterpret_cast<const char *>(sqlite3_column_text(m_stmt, col));
        return {value ? value : "", size_t(sqlite3_column_bytes(m_stmt, col))};
    }
    QString text(int col) const {
        const std::string_view value = bytes(col);
        return QString::fromUtf8(value.data(), qsizetype(value.size()));
    }
    qint64 integer(int col) const { return sqlite3_column_int64(m_stmt, col); }
    double real(int col) const { return sqlite3_column_double(m_stmt, col); }
    const void *blob(int col) const { return sqlite3_column_blob(m_stmt, col); }
    qsizetype size(int col) const { return sqlite3_column_bytes(m_stmt, col); }
    int columns() const { return sqlite3_column_count(m_stmt); }
    bool isNull(int col) const { return sqlite3_column_type(m_stmt, col) == SQLITE_NULL; }

protected:
    sqlite3 *m_db;
    sqlite3_stmt *m_stmt = nullptr;
    int m_rc = SQLITE_DONE;

private:
    bool m_kept = false;
};

} // namespace chitra
