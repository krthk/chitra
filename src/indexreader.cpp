#include "indexreader.h"

#include <QDir>
#include <QFileInfo>
#include <QFloat16>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>

#include <sqlite3.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>

namespace chitra {

namespace {

// What the worker writes in `meta`, and builds the index again for when it differs: its FORMAT_VERSION
// and Siglip2 (tests/test_index.py compares them).
constexpr const char *kFormatVersion = "1";
constexpr const char *kModel = "siglip2-base-patch16-224 dedd1e35000301332db9d8d769b3c0f9d5af72ad 768";

constexpr int kBusyTimeoutMs = 30000;
// Up to this many photos are looked up one by one; for more, reading every vector in order is faster.
constexpr qsizetype kLookUpAtMost = 10000;
constexpr int kStopEvery = 1000; // steps of SQLite's, about a hundred rows

struct Model {
    QString name, revision;
    qsizetype dim = 0;
};

Model model() {
    // The name, revision and dimension of the tests' stand-in for the model.
    const QStringList parts = qEnvironmentVariable("CHITRA_INDEX_MODEL", QLatin1String(kModel)).split(QLatin1Char(' '));
    return {parts.value(0), parts.value(1), parts.value(2).toInt()};
}

bool isSpace(QChar c) { // as Python's str.split()
    return c.isSpace() || (c >= QChar(0x1c) && c <= QChar(0x1f));
}

// The FTS5 query for the words; empty when there is no letter or digit in them.
QByteArray ftsQuery(const QString &words) {
    QStringList terms;
    const auto add = [&terms](const QString &term, QLatin1String end) {
        for (qsizetype i = 0; i < term.size(); ++i) {
            const bool pair = term[i].isHighSurrogate() && i + 1 < term.size();
            if (QChar::isLetterOrNumber(pair ? QChar::surrogateToUcs4(term[i], term[i + 1]) : term[i].unicode())) {
                terms << QLatin1Char('"') + term + end;
                return;
            }
            i += pair;
        }
    };
    for (qsizetype at = 0; at < words.size();) {
        qsizetype end = at;
        if (words[at] == QLatin1Char('"')) {
            end = words.indexOf(QLatin1Char('"'), ++at);
            if (end < 0)
                end = words.size();
            add(words.mid(at, end - at), QLatin1String("\""));
            at = end + 1;
        } else if (isSpace(words[at])) {
            ++at;
        } else {
            while (end < words.size() && words[end] != QLatin1Char('"') && !isSpace(words[end]))
                ++end;
            add(words.mid(at, end - at), QLatin1String("\"*"));
            at = end;
        }
    }
    return terms.join(QLatin1String(" AND ")).toUtf8();
}

// Eight sums side by side, which the compiler turns into vector instructions: it may not change the order
// of a single one's additions.
float dot(const float *a, const float *b, qsizetype size) {
    float sums[8] = {};
    qsizetype i = 0;
    for (; i + 8 <= size; i += 8) {
        for (int lane = 0; lane < 8; ++lane)
            sums[lane] += a[i + lane] * b[i + lane];
    }
    float sum = 0;
    for (; i < size; ++i)
        sum += a[i] * b[i];
    for (const float lane : sums)
        sum += lane;
    return sum;
}

// Its float16 numbers, which SQLite and QByteArray don't align.
void unpack(const void *stored, std::vector<qfloat16> *halves, std::vector<float> *vector) {
    std::memcpy(halves->data(), stored, halves->size() * sizeof(qfloat16));
    qFloatFromFloat16(vector->data(), halves->data(), qsizetype(halves->size()));
}

class Statement {
public:
    Statement(sqlite3 *db, const char *sql) { m_rc = sqlite3_prepare_v2(db, sql, -1, &m_stmt, nullptr); }
    ~Statement() { sqlite3_finalize(m_stmt); }
    Statement(const Statement &) = delete;
    Statement &operator=(const Statement &) = delete;

    // The text must outlive the statement's use.
    void bind(int at, std::string_view text) { sqlite3_bind_text(m_stmt, at, text.data(), int(text.size()), SQLITE_STATIC); }
    void bind(int at, qint64 value) { sqlite3_bind_int64(m_stmt, at, value); }
    bool next() {
        if (m_rc == SQLITE_OK || m_rc == SQLITE_ROW)
            m_rc = sqlite3_step(m_stmt);
        return m_rc == SQLITE_ROW;
    }
    void again() {
        if (m_stmt)
            m_rc = sqlite3_reset(m_stmt);
    }
    bool failed() const { return m_rc != SQLITE_OK && m_rc != SQLITE_ROW && m_rc != SQLITE_DONE; }

    std::string_view text(int column) const {
        const auto *text = reinterpret_cast<const char *>(sqlite3_column_text(m_stmt, column));
        return {text ? text : "", size_t(sqlite3_column_bytes(m_stmt, column))};
    }
    QString string(int column) const {
        const std::string_view value = text(column);
        return QString::fromUtf8(value.data(), qsizetype(value.size()));
    }
    qint64 integer(int column) const { return sqlite3_column_int64(m_stmt, column); }
    const void *blob(int column) const { return sqlite3_column_blob(m_stmt, column); }
    qsizetype size(int column) const { return sqlite3_column_bytes(m_stmt, column); }

private:
    sqlite3_stmt *m_stmt = nullptr;
    int m_rc = SQLITE_ERROR;
};

std::string_view view(const QByteArray &bytes) {
    return {bytes.constData(), size_t(bytes.size())};
}

size_t hashOf(std::string_view source, std::string_view id) {
    return std::hash<std::string_view>()(id) ^ (std::hash<std::string_view>()(source) << 1);
}

} // namespace

void PhotoKeys::add(std::string_view source, std::string_view id) {
    m_text.append(source);
    const size_t end = m_text.size();
    m_text.append(id);
    m_ends.push_back({end, m_text.size()});
}

std::string_view PhotoKeys::text(qsizetype part) const {
    const size_t at = size_t(part / 2);
    const size_t start = at == 0 ? 0 : m_ends[at - 1].id;
    const auto [source, id] = m_ends[at];
    return part % 2 == 0 ? std::string_view(m_text).substr(start, source - start) : std::string_view(m_text).substr(source, id - source);
}

void PhotoKeys::index() {
    size_t count = 16;
    while (count < m_ends.size() * 2)
        count *= 2;
    m_slots.assign(count, -1);
    for (qsizetype at = 0; at < size(); ++at) {
        size_t slot = hashOf(source(at), id(at)) & (count - 1);
        while (m_slots[slot] >= 0)
            slot = (slot + 1) & (count - 1);
        m_slots[slot] = qint32(at);
    }
}

qsizetype PhotoKeys::find(std::string_view source, std::string_view id, qsizetype guess) const {
    if (guess < size() && this->id(guess) == id && this->source(guess) == source)
        return guess;
    const size_t mask = m_slots.size() - 1;
    for (size_t slot = hashOf(source, id) & mask; m_slots[slot] >= 0; slot = (slot + 1) & mask) {
        const qsizetype at = m_slots[slot];
        if (this->id(at) == id && this->source(at) == source)
            return at;
    }
    return -1;
}

IndexReader::IndexReader(const QString &dataDir) : m_path(QDir(dataDir).filePath(QStringLiteral("index.db"))) {}

IndexReader::~IndexReader() {
    sqlite3_close(m_db);
}

bool IndexReader::fail(const char *code, const QString &message) {
    m_failure = {QLatin1String(code), message};
    return false;
}

void IndexReader::setStop(std::function<bool()> stop) {
    m_stop = std::move(stop);
    if (m_db)
        watch(m_db);
}

void IndexReader::watch(sqlite3 *db) {
    sqlite3_progress_handler(db, kStopEvery, [](void *self) {
        const auto &stop = static_cast<IndexReader *>(self)->m_stop;
        return int(stop && stop());
    }, this);
}

void IndexReader::unwatch(sqlite3 *db) {
    sqlite3_progress_handler(db, 0, nullptr, nullptr);
}

bool IndexReader::failRead() {
    if (sqlite3_errcode(m_db) == SQLITE_INTERRUPT)
        return fail("cancelled", QStringLiteral("Stopped"));
    return fail("internal", QStringLiteral("could not read the image index: %1").arg(QString::fromUtf8(sqlite3_errmsg(m_db))));
}

bool IndexReader::isVector(qsizetype bytes) {
    return bytes == m_dim * qsizetype(sizeof(qfloat16)) || fail("internal", QStringLiteral("a vector of the image index has the wrong size"));
}

bool IndexReader::hasMeta(const char *key, bool *has) {
    Statement row(m_db, "SELECT 1 FROM meta WHERE key = ?");
    row.bind(1, std::string_view(key));
    *has = row.next();
    return row.failed() ? failRead() : true;
}

bool IndexReader::open(bool needsText) {
    if (!QFileInfo::exists(m_path))
        return fail("index_missing", QStringLiteral("There is no image index yet; build it first"));
    if (sqlite3_open_v2(m_path.toUtf8().constData(), &m_db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, nullptr) != SQLITE_OK)
        return failRead();
    sqlite3_busy_timeout(m_db, kBusyTimeoutMs);
    watch(m_db);
    sqlite3_exec(m_db, "BEGIN", nullptr, nullptr, nullptr); // the first read takes the snapshot

    const auto mismatch = [this] {
        return fail("index_mismatch", QStringLiteral("The image index is from another version; build it again"));
    };
    const Model wanted = model();
    m_dim = wanted.dim;
    const std::pair<const char *, QString> meta[] = {
        {"format_version", QLatin1String(kFormatVersion)}, {"model", wanted.name}, {"revision", wanted.revision},
        {"dim", QString::number(wanted.dim)}, {"dtype", QStringLiteral("float16")},
    };
    Statement row(m_db, "SELECT value FROM meta WHERE key = ?");
    for (const auto &[key, value] : meta) {
        row.again();
        row.bind(1, std::string_view(key));
        const bool same = row.next() && row.string(0) == value;
        if (row.failed() || !same) {
            // Not an index at all, or a build was killed before its first transaction.
            const int error = sqlite3_errcode(m_db) & 0xff;
            const bool other = !row.failed() || error == SQLITE_CORRUPT || error == SQLITE_NOTADB
                || QByteArray(sqlite3_errmsg(m_db)).contains("no such table");
            return other ? mismatch() : failRead();
        }
    }
    bool hasText = false;
    if (needsText && !hasMeta("ocr", &hasText))
        return false;
    if (needsText && !hasText)
        return fail("ocr_missing", QStringLiteral("The text in photos hasn't been read yet; build the index again"));
    return true;
}

bool IndexReader::findText(const QString &words, QVector<TextMatch> *matches) {
    const QByteArray query = ftsQuery(words);
    if (query.isEmpty())
        return fail("usage", QStringLiteral("--ocr needs a word to look for"));
    Statement rows(m_db, "SELECT o.id, o.source_id, o.asset_id FROM ocr_text JOIN ocr o ON o.id = ocr_text.rowid WHERE ocr_text MATCH ?");
    rows.bind(1, view(query));
    while (rows.next())
        matches->append({rows.integer(0), rows.string(1), rows.string(2)});
    return rows.failed() ? failRead() : true;
}

bool IndexReader::textAround(const QString &words, qint64 row, QString *text) {
    const QByteArray query = ftsQuery(words);
    Statement match(m_db, "SELECT snippet(ocr_text, 0, '', '', '…', 16) FROM ocr_text WHERE ocr_text MATCH ? AND rowid = ?");
    match.bind(1, view(query));
    match.bind(2, row);
    if (match.next()) {
        *text = match.string(0);
        std::replace_if(text->begin(), text->end(), isSpace, QLatin1Char(' '));
        *text = text->simplified();
    }
    return match.failed() ? failRead() : true;
}

bool IndexReader::storedVector(const QString &source, const QString &id, QByteArray *vector) {
    const QByteArray sourceKey = source.toUtf8(), idKey = id.toUtf8();
    Statement row(m_db, "SELECT vector FROM embeddings WHERE source_id = ? AND asset_id = ?");
    row.bind(1, view(sourceKey));
    row.bind(2, view(idKey));
    if (row.next()) {
        *vector = QByteArray(static_cast<const char *>(row.blob(0)), row.size(0));
        return isVector(vector->size());
    }
    return row.failed() ? failRead() : fail("not_indexed", QStringLiteral("%1 is not in the image index").arg(id));
}

bool IndexReader::describedVector(const QByteArray &json, QByteArray *vector) {
    const QJsonObject answer = QJsonDocument::fromJson(json).object();
    if (answer.isEmpty())
        return fail("internal", QStringLiteral("the image index worker gave no vector for the description"));
    const Model wanted = model(); // the index's too: open() compared them
    if (answer.value(QStringLiteral("model")).toString() != wanted.name || answer.value(QStringLiteral("revision")).toString() != wanted.revision)
        return fail("index_mismatch", QStringLiteral("The image index is from another version; build it again"));
    *vector = QByteArray::fromBase64(answer.value(QStringLiteral("vector")).toString().toLatin1());
    return isVector(vector->size());
}

bool IndexReader::rank(const QByteArray &vector, PhotoKeys &photos, std::optional<double> least, qsizetype most, Ranked *ranked) {
    const qsizetype bytes = vector.size();
    std::vector<qfloat16> halves(size_t(bytes) / sizeof(qfloat16));
    std::vector<float> wanted(halves.size()), stored(halves.size());
    unpack(vector.constData(), &halves, &wanted);

    struct Scored {
        qint64 row;
        qint32 at;
        float score;
    };
    std::vector<Scored> found;
    const auto score = [&](const Statement &row, qsizetype at) {
        if (!isVector(row.size(1)))
            return false;
        unpack(row.blob(1), &halves, &stored);
        const float score = dot(wanted.data(), stored.data(), qsizetype(stored.size()));
        found.push_back({row.integer(0), qint32(at), score});
        return true;
    };
    // As Python's round(score, 6), halves to even: a float has few enough digits for an exact product.
    const auto rounded = [](float score) { return std::nearbyint(double(score) * 1e6) / 1e6; };

    if (photos.size() <= kLookUpAtMost) {
        Statement row(m_db, "SELECT rowid, vector FROM embeddings WHERE source_id = ? AND asset_id = ?");
        for (qsizetype at = 0; at < photos.size(); ++at) {
            row.again();
            row.bind(1, photos.source(at));
            row.bind(2, photos.id(at));
            if (row.next() && !score(row, at))
                return false;
            if (row.failed())
                return failRead();
        }
    } else {
        photos.index();
        Statement rows(m_db, "SELECT rowid, vector, source_id, asset_id FROM embeddings");
        for (qsizetype at = -1; rows.next();) {
            at = photos.find(rows.text(2), rows.text(3), at + 1);
            if (at >= 0 && !score(rows, at))
                return false;
        }
        if (rows.failed())
            return failRead();
    }

    if (least)
        found.erase(std::remove_if(found.begin(), found.end(), [&](const Scored &photo) { return rounded(photo.score) < *least; }), found.end());
    ranked->total = qsizetype(found.size());
    const auto end = found.begin() + std::min(most, ranked->total);
    std::partial_sort(found.begin(), end, found.end(), [](const Scored &a, const Scored &b) {
        return a.score != b.score ? a.score > b.score : a.row < b.row;
    });
    ranked->best.reserve(end - found.begin());
    for (auto photo = found.begin(); photo != end; ++photo)
        ranked->best.append({photo->at, rounded(photo->score)});
    return true;
}

} // namespace chitra
