#include "indexreader.h"

#include <QByteArrayList>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QFloat16>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>
#include <QtEndian>

#include <sys/stat.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <functional>
#include <utility>

#include "cachemanager.h"
#include "sqlstatement.h"

namespace chitra {

namespace {

// What the worker writes in `meta`: its FORMAT_VERSION and Siglip2 (tests/test_index.py compares them). Its next
// build makes what differs again: for another version everything, for another model only the vectors.
constexpr const char *kFormatVersion = "1";
constexpr const char *kModel = "siglip2-base-patch16-384 99f5d40afb5331b81eecee4bb02c360fbb9cdf8a 768";

// Its Faces: the models' name, how many numbers SFace makes of a face, and the threshold: a face at least this
// similar to a reference picture, and to nobody else's more, is taken for that person. SFace's authors use 0.363,
// for pairs. With 60 people named among 13,000 press photos (LFW), one picture of each, that gave each 99% of
// their photos and 18 of strangers; 0.42 gave 98% and 5. Requiring a distance to the second-best person as well
// changed little up to 0.05; 0.1 gave 3.6 of strangers but lost more of their own. On a real library, most faces
// between 0.42 and 0.46 were too small or unclear to judge.
constexpr const char *kFaceModel = "yunet-sface-1 128 0.46";
constexpr double kWeakPerson = 0.50; // whoever's best match is below this has poor reference pictures

// When the words of a description count in the text of photos (#594), measured with questions about real photos.
// A word weighs ln(photos in the index / photos with it) and counts from kLeastWeight, so common ones never do, in
// any language. The weights of those in a photo are its evidence, which adds to its score from kLeastEvidence:
// questions about text found the photo first in 92% of cases instead of 69%, and others stayed as they were.
constexpr double kLeastWeight = 6, kLeastEvidence = 14, kScorePerEvidence = 0.01, kScoreOfEvidence = 0.0001;
constexpr size_t kPrefixLetters = 4; // a shorter word must be a whole word in the text

// When two photos are of the same moment (#595): taken at most this long apart, and this much alike. In a search by
// description one ranks lower for each better one of its moment, so that a burst doesn't fill the first results. With
// questions about real photos, the best 20 results then showed 1.41 more of the right moments on average, and one
// question of 232 was worse off. That was with the 224 px model and 0.90; with the 384 px one, 0.91 calls the same
// share of the pairs taken within two minutes one moment (#596). To be measured again if the model changes.
constexpr qint64 kMomentMs = 120000;
constexpr float kSameMoment = 0.91f, kLowerPerBetter = 0.01f;
// Only so many of the best are compared, as all pairs of them may be of one moment (scans that share a date): that
// takes under 4 ms, and 500 took 10. The others follow in the order of their scores. The window shows 200.
constexpr qsizetype kCompareAtMost = 300;

constexpr int kBusyTimeoutMs = 30000, kBusyWaitMs = 10;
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

struct FaceModel {
    QByteArray name;
    qsizetype dim = 0;
    double threshold = 0;
};

FaceModel faceModel() {
    // Those of the tests' stand-in.
    const QStringList parts = qEnvironmentVariable("CHITRA_INDEX_FACE_MODEL", QLatin1String(kFaceModel)).split(QLatin1Char(' '));
    return {parts.value(0).toUtf8(), parts.value(1).toInt(), parts.value(2).toDouble()};
}

bool isSpace(QChar c) { // as Python's str.split()
    return c.isSpace() || (c >= QChar(0x1c) && c <= QChar(0x1f));
}

// Two spellings of a name are one when these are the same.
QString plainName(QString name) {
    std::replace_if(name.begin(), name.end(), isSpace, QLatin1Char(' '));
    QString plain;
    for (const QChar c : name.simplified().normalized(QString::NormalizationForm_C).toCaseFolded()) {
        // Qt folds one letter to one, but ß is ss, too, and a ligature its letters. Those become more in another case.
        const QString upper = QString(c).toUpper(), lower = QString(c).toLower();
        plain += upper.size() > 1 ? upper.toCaseFolded() : lower.size() > 1 ? lower : QString(c);
    }
    return plain;
}

// The words as FTS5 takes them: each the start of a word, a quoted phrase as it stands. None has no letter or digit.
QStringList ftsTerms(const QString &words) {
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
    return terms;
}

QString allOf(const QStringList &terms) {
    return terms.join(QLatin1String(" AND "));
}

// All of two terms or more but at most one: it is in one half, and the other half is whole. Listing the terms that are
// left for each one missing would name each of them as often as there are terms.
QString allButOneOf(const QStringList &terms) {
    const QStringList left = terms.mid(0, terms.size() / 2), right = terms.mid(terms.size() / 2);
    const auto lacking = [](const QStringList &half, const QStringList &whole) {
        return half.size() < 2 ? allOf(whole) : allButOneOf(half) + QLatin1String(" AND ") + allOf(whole);
    };
    return QStringLiteral("((%1) OR (%2))").arg(lacking(left, right), lacking(right, left));
}

// The words FTS5's own tokenizer, set up as the worker does for `ocr_text`, splits the text into and folds.
bool tokenize(sqlite3 *db, const QByteArray &text, QByteArrayList *words) {
    fts5_api *fts = nullptr;
    SqlStatement api(db, "SELECT fts5(?)"); // how SQLite hands it out
    api.setPointer(1, &fts, "fts5_api_ptr");
    api.next();
    void *context = nullptr;
    fts5_tokenizer tokenizer;
    Fts5Tokenizer *split = nullptr;
    const char *options[] = {"remove_diacritics", "2"};
    if (!fts || fts->xFindTokenizer(fts, "unicode61", &context, &tokenizer) != SQLITE_OK
        || tokenizer.xCreate(context, options, 2, &split) != SQLITE_OK)
        return false;
    const int read = tokenizer.xTokenize(split, words, FTS5_TOKENIZE_QUERY, text.constData(), int(text.size()),
                                         [](void *words, int, const char *word, int bytes, int, int) {
        static_cast<QByteArrayList *>(words)->append(QByteArray(word, bytes));
        return SQLITE_OK;
    });
    tokenizer.xDelete(split);
    return read == SQLITE_OK;
}

// The words with their quotes taken away, each different one once: what stands between spaces is a word, also where the
// tokenizer splits it (a date, don't). Each is the start of a word, but a short one that was in quotes a whole word, or
// "i love you" would find every word with an i. Unquoted ones stay as the exact part has them, however short: so all its
// photos have all of these.
struct LooseTerms {
    QStringList terms;
    bool quoted = false; // some were in quotes
    bool phrase = false; // and two or more together
};

LooseTerms looseTerms(sqlite3 *db, const QString &words) {
    LooseTerms out;
    for (const QString &term : ftsTerms(words)) {
        const bool quoted = term.endsWith(QLatin1Char('"'));
        QString inner = term.mid(1, term.lastIndexOf(QLatin1Char('"')) - 1);
        std::replace_if(inner.begin(), inner.end(), isSpace, QLatin1Char(' '));
        int count = 0;
        for (const QString &word : inner.split(QLatin1Char(' '), Qt::SkipEmptyParts)) {
            QByteArrayList parts;
            if (!tokenize(db, word.toUtf8(), &parts))
                return {};
            if (parts.isEmpty()) // a dash
                continue;
            ++count;
            const QString whole = QLatin1Char('"') + QString::fromUtf8(parts.join(' ')) + QLatin1Char('"'), start = whole + QLatin1Char('*');
            const bool isWhole = quoted && size_t(QString::fromUtf8(parts.join()).toUcs4().size()) < kPrefixLetters;
            if (const qsizetype at = out.terms.indexOf(start); at >= 0 && isWhole)
                out.terms[at] = whole; // both: a whole word is the start of one
            else if (at < 0 && !out.terms.contains(whole))
                out.terms << (isWhole ? whole : start);
        }
        out.quoted |= quoted;
        out.phrase |= quoted && count > 1;
    }
    return out;
}

// The FTS5 query for the photos of a part; empty when the words have no such part.
QByteArray ftsQuery(sqlite3 *db, const QString &words, IndexReader::TextPart part) {
    const QString exact = allOf(ftsTerms(words));
    if (part == IndexReader::TextPart::Exact)
        return exact.toUtf8();
    const LooseTerms loose = looseTerms(db, words);
    const bool three = loose.terms.size() >= 3;
    if (part == IndexReader::TextPart::AllButOne)
        return three ? QStringLiteral("%1 NOT (%2)").arg(allButOneOf(loose.terms), allOf(loose.terms)).toUtf8() : QByteArray();
    return loose.phrase || (loose.quoted && three) ? QStringLiteral("(%1) NOT (%2)").arg(allOf(loose.terms), exact).toUtf8() : QByteArray();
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

// From IndexReader::lookColumns().
PhotoLook lookIn(const SqlStatement &row, int column) {
    if (row.isNull(column)) // not scored, or not since the photo changed
        return {};
    constexpr qint64 kMost = 10000; // far more than any, and far from what a score holds
    const auto points = [&](int at) { return qint16(std::clamp(row.integer(at), -kMost, kMost)); };
    const auto percent = [&](int at) { return row.isNull(at) ? qint8(-1) : qint8(std::clamp(row.integer(at), qint64(0), qint64(100))); };
    return {points(column), points(column + 1), percent(column + 2), percent(column + 3)};
}

std::string_view view(const QByteArray &bytes) {
    return {bytes.constData(), size_t(bytes.size())};
}

// The FTS5 queries for the words of a description that can count, each word once. They are split and folded as the text
// was, so each matches what it would with --ocr.
bool evidenceQueries(sqlite3 *db, const QString &description, QByteArrayList *queries) {
    QByteArrayList words;
    if (!tokenize(db, description.toUtf8(), &words))
        return false;
    for (const QByteArray &word : std::as_const(words)) {
        const auto letters = QString::fromUtf8(word).toUcs4();
        if (letters.size() > 1 || (letters.size() == 1 && QChar::isDigit(letters[0]))) {
            const QByteArray query = '"' + word + (size_t(letters.size()) >= kPrefixLetters ? "\"*" : "\"");
            if (!queries->contains(query))
                queries->append(query);
        }
    }
    return true;
}

} // namespace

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
    if (sqlite3_errcode(m_db) == SQLITE_INTERRUPT || (m_stop && m_stop()))
        return fail("cancelled", QStringLiteral("Stopped"));
    return fail("internal", QStringLiteral("could not read the image index: %1").arg(QString::fromUtf8(sqlite3_errmsg(m_db))));
}

bool IndexReader::isVector(qsizetype bytes) {
    return bytes == m_dim * qsizetype(sizeof(qfloat16)) || fail("internal", QStringLiteral("a vector of the image index has the wrong size"));
}

bool IndexReader::hasMeta(const char *key, bool *has) {
    SqlStatement row(m_db, "SELECT 1 FROM meta WHERE key = ?");
    row.bind(std::string_view(key));
    *has = row.next();
    return row.failed() ? failRead() : true;
}

std::optional<IndexReader::Lacking> IndexReader::lacking() {
    SqlStatement row(m_db, "SELECT CAST(l.value AS INTEGER), CAST(n.value AS INTEGER) FROM meta l, meta n "
                        "WHERE l.key = 'lacking' AND n.key = 'newest'");
    return row.next() ? std::optional(Lacking{row.integer(0), row.integer(1)}) : std::nullopt;
}

QByteArray IndexReader::cropVersion(const QString &cacheDir, const QString &crop) {
    struct stat info;
    if (::stat(QFile::encodeName(CacheManager::faceCropPath(cacheDir, crop)).constData(), &info) != 0)
        return {};
    return crop.toUtf8() + '|' + QByteArray::number(qint64(info.st_size)) + '|'
        + QByteArray::number(qint64(info.st_mtim.tv_sec) * 1'000'000'000 + info.st_mtim.tv_nsec);
}

double IndexReader::rounded(double score) {
    return std::nearbyint(score * 1e6) / 1e6;
}

bool IndexReader::open(bool needsText, bool checkEmbeddingModel) {
    if (!QFileInfo::exists(m_path))
        return fail("index_missing", QStringLiteral("There is no image index yet; build it first"));
    if (sqlite3_open_v2(m_path.toUtf8().constData(), &m_db, SQLITE_OPEN_READONLY | SQLITE_OPEN_NOMUTEX, nullptr) != SQLITE_OK)
        return failRead();
    // As sqlite3_busy_timeout, but a question nobody waits for any more doesn't wait either.
    sqlite3_busy_handler(m_db, [](void *self, int waits) {
        const auto &stop = static_cast<IndexReader *>(self)->m_stop;
        if (waits * kBusyWaitMs >= kBusyTimeoutMs || (stop && stop()))
            return 0;
        sqlite3_sleep(kBusyWaitMs);
        return 1;
    }, this);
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
    SqlStatement row(m_db, "SELECT value FROM meta WHERE key = ?");
    for (const auto &[key, value] : meta) {
        if (!checkEmbeddingModel && std::strcmp(key, "format_version") != 0)
            continue;
        row.again();
        row.bind(std::string_view(key));
        const bool same = row.next() && row.text(0) == value;
        if (row.failed() || !same) {
            // Not an index at all, or a build was killed before its first transaction.
            const int error = sqlite3_errcode(m_db) & 0xff;
            const bool other = !row.failed() || error == SQLITE_CORRUPT || error == SQLITE_NOTADB
                || QByteArray(sqlite3_errmsg(m_db)).contains("no such table");
            return other ? mismatch() : failRead();
        }
    }
    bool read = false;
    if (needsText && !hasText(&read))
        return false;
    if (needsText && !read)
        return fail("ocr_missing", QStringLiteral("The text in photos hasn't been read yet; build the index again"));
    return true;
}

QVector<IndexReader::TextPart> IndexReader::partialParts(const QString &words) {
    QVector<TextPart> parts;
    for (const TextPart part : {TextPart::WordsApart, TextPart::AllButOne}) {
        if (!ftsQuery(m_db, words, part).isEmpty())
            parts << part;
    }
    return parts;
}

bool IndexReader::findText(const QString &words, QVector<TextMatch> *matches, TextPart part) {
    const QByteArray query = ftsQuery(m_db, words, part);
    if (query.isEmpty())
        return fail("usage", QStringLiteral("--ocr needs a word to look for"));
    SqlStatement rows(m_db, "SELECT o.id, o.source_id, o.asset_id, bm25(ocr_text) FROM ocr_text JOIN ocr o ON o.id = ocr_text.rowid WHERE ocr_text MATCH ?");
    rows.bind(query);
    while (rows.next())
        matches->append({rows.integer(0), rows.text(1), rows.text(2), rows.real(3)});
    return rows.failed() ? failRead() : true;
}

bool IndexReader::textAround(const QString &words, qint64 row, QString *text, bool partial) {
    const QByteArray query = partial ? looseTerms(m_db, words).terms.join(QLatin1String(" OR ")).toUtf8() : ftsQuery(m_db, words, TextPart::Exact);
    SqlStatement match(m_db, "SELECT snippet(ocr_text, 0, '', '', '…', 16) FROM ocr_text WHERE ocr_text MATCH ? AND rowid = ?");
    match.bind(query, row);
    if (match.next()) {
        *text = match.text(0);
        std::replace_if(text->begin(), text->end(), isSpace, QLatin1Char(' '));
        *text = text->simplified();
    }
    return match.failed() ? failRead() : true;
}

bool IndexReader::evidenceAround(const QString &description, qint64 row, QString *text) {
    QByteArrayList queries;
    if (!evidenceQueries(m_db, description, &queries))
        return failRead();
    if (queries.isEmpty())
        return true;
    const QByteArray query = queries.join(" OR ");
    SqlStatement match(m_db, "SELECT snippet(ocr_text, 0, '', '', '…', 16) FROM ocr_text WHERE ocr_text MATCH ? AND rowid = ?");
    match.bind(query, row);
    if (match.next()) {
        *text = match.text(0);
        std::replace_if(text->begin(), text->end(), isSpace, QLatin1Char(' '));
        *text = text->simplified();
    }
    return match.failed() ? failRead() : true;
}

bool IndexReader::readText(const QString &source, const QString &id, PhotoText *out) {
    *out = {};
    const QByteArray s = source.toUtf8(), a = id.toUtf8();
    // skipped: not chosen for a larger image, but read all the same (#993); model says whether that was tried yet.
    SqlStatement row(m_db, "SELECT CASE WHEN o.state <> 'skipped' THEN o.state WHEN o.model IS NULL THEN 'waiting' "
                        "WHEN o.rendition IS NULL THEN 'failed' ELSE 'read' END, o.rendition, t.text "
                        "FROM ocr o LEFT JOIN ocr_text t ON t.rowid = o.id "
                        "WHERE o.source_id = ? AND o.asset_id = ?");
    row.bind(s, a);
    if (row.next()) {
        if (!row.isNull(0))
            out->state = row.text(0);
        if (!row.isNull(1))
            out->rendition = row.text(1);
        if (!row.isNull(2)) {
            out->text = row.text(2);
            out->hasText = true;
        }
    }
    return row.failed() ? failRead() : true;
}

bool IndexReader::hasFaces(bool *has) {
    return hasMeta("faces", has);
}

bool IndexReader::hasText(bool *has) {
    return hasMeta("ocr", has);
}

bool IndexReader::hasStoredNames(bool *has) {
    const FaceModel model = faceModel();
    SqlStatement stored(m_db, "SELECT value FROM meta WHERE key = 'names'");
    *has = stored.next() && stored.bytes(0) == view(model.name);
    return stored.failed() ? failRead() : true;
}

bool IndexReader::readNamedPeopleOf(const QHash<QByteArray, QString> &personNames, const QString &source,
                                    const QString &id, QVector<PhotoPerson> *out) {
    out->clear();
    PhotoFaces in;
    if (!readNamedFaces(source, id, &in))
        return false;
    QHash<QString, double> best;
    for (const NamedFace &face : std::as_const(in.faces)) {
        if (const QString name = personNames.value(face.person.toUtf8()); !name.isEmpty())
            best[name] = std::max(best.value(name, -1.0), face.score);
    }
    for (auto it = best.cbegin(); it != best.cend(); ++it)
        out->append({it.key(), rounded(it.value())});
    std::sort(out->begin(), out->end(), [](const PhotoPerson &a, const PhotoPerson &b) {
        return a.score != b.score ? a.score > b.score : a.name < b.name;
    });
    return true;
}

bool IndexReader::readNamedFaces(const QString &source, const QString &id, PhotoFaces *out) {
    *out = {};
    const FaceModel model = faceModel();
    const QByteArray s = source.toUtf8(), a = id.toUtf8();
    SqlStatement photo(m_db, "SELECT id, image_key, medium_key, width, height FROM face_photos WHERE source_id = ? AND asset_id = ? AND model = ?");
    photo.bind(s, a, model.name);
    if (!photo.next())
        return photo.failed() ? failRead() : true;
    out->imageKey = photo.integer(1);
    out->largerKey = photo.text(2);
    const QSizeF size(photo.real(3), photo.real(4)); // the box's unit
    if (!size.isEmpty())
        out->aspect = size.width() / size.height();
    SqlStatement rows(m_db, "SELECT m.person, m.score, f.x, f.y, f.width, f.height FROM face_names m "
                         "LEFT JOIN faces f ON f.photo = m.photo AND f.n = m.n WHERE m.photo = ? AND m.score >= ?");
    rows.bind(photo.integer(0), model.threshold);
    while (rows.next()) {
        NamedFace face{rows.text(0), rows.real(1), {}};
        if (!size.isEmpty() && rows.integer(4) > 0 && rows.integer(5) > 0)
            face.box = QRectF(rows.real(2) / size.width(), rows.real(3) / size.height(), rows.real(4) / size.width(), rows.real(5) / size.height());
        out->faces.append(face);
    }
    return rows.failed() ? failRead() : true;
}

bool IndexReader::eachNamedFace(const std::string &photos, const std::function<void(qint64 photo, const QString &person)> &found) {
    const FaceModel model = faceModel();
    SqlStatement rows(m_db, "SELECT p.id, m.person FROM json_each(?) k CROSS JOIN face_photos p ON p.source_id = k.value ->> 0 "
                         "AND p.asset_id = k.value ->> 1 CROSS JOIN face_names m ON m.photo = p.id WHERE p.model = ? AND m.score >= ?");
    rows.bind(photos, model.name, model.threshold);
    while (rows.next())
        found(rows.integer(0), rows.text(1));
    return rows.failed() ? failRead() : true;
}

qint64 IndexReader::imageKeyOf(QByteArrayView thumbKey) {
    return qFromBigEndian<qint64>(QCryptographicHash::hash(thumbKey, QCryptographicHash::Sha256).constData());
}

bool IndexReader::readPeople(const QVector<PersonFaces> &everyone, const QString &cacheDir, const QVector<QStringList> &names,
                             People *people) {
    people->names = names;
    for (const QStringList &any : names) {
        QStringList asked;
        for (const QString &name : any)
            asked << plainName(name);
        QVector<int> called;
        bool pets = false;
        for (int i = 0; i < everyone.size(); ++i) {
            if (!asked.contains(plainName(everyone[i].name)) && !any.contains(everyone[i].id))
                continue;
            if (everyone[i].pet) // a name it shares with a person means the person
                pets = true;
            else
                called << i;
        }
        const QString who = any.join(QLatin1String(" or "));
        if (called.isEmpty() && pets)
            return fail("pets_not_supported", QStringLiteral("%1 is a pet, and Chitra can't find pets by their faces").arg(who));
        if (called.isEmpty())
            return fail("unknown_person", QStringLiteral("iCloud Photos has no person named %1").arg(who));
        people->wanted << called;
    }
    bool hasFaces = false;
    if (!hasMeta("faces", &hasFaces))
        return false;
    if (!hasFaces)
        return fail("faces_missing", QStringLiteral("The faces in photos haven't been looked for yet; build the index again"));

    const FaceModel model = faceModel();
    std::vector<qfloat16> halves(size_t(model.dim));
    std::vector<float> vector(halves.size());
    // Of whom every picture is here and shows no face, and of whom one is here that no build has looked at.
    std::vector<bool> faceless, unread;
    SqlStatement row(m_db, "SELECT file, vector FROM face_crops WHERE crop_id = ? AND model = ?");
    for (const PersonFaces &person : everyone) {
        people->all.append({person.id, person.name, plainName(person.name), false});
        bool isUnread = false, isMissing = false; // isMissing: nothing is known of one of them
        for (const QString &crop : person.pet ? QStringList() : person.crops) {
            const QByteArray id = crop.toUtf8(), file = cropVersion(cacheDir, crop);
            row.again();
            row.bind(id, model.name);
            const bool read = row.next() && (file.isEmpty() || row.bytes(0) == view(file));
            if (row.failed())
                return failRead();
            isMissing |= !read;
            isUnread |= !read && !file.isEmpty();
            if (!read || row.size(1) == 0)
                continue;
            if (row.size(1) != model.dim * qsizetype(sizeof(qfloat16)))
                return fail("internal", QStringLiteral("a face of the image index has the wrong size"));
            unpack(row.blob(1), &halves, &vector);
            people->vectors.insert(people->vectors.end(), vector.begin(), vector.end());
            people->owners.push_back(int(people->all.size()) - 1);
            people->all.last().known = true;
        }
        unread.push_back(isUnread);
        faceless.push_back(!person.crops.isEmpty() && !person.waiting && !isMissing && !people->all.last().known);
        if (person.pet) // the stored names are of people's faces: whoever was named a pet since has none
            continue;
        for (const QString &id : person.merged)
            people->ids.insert(id.toUtf8(), int(people->all.size()) - 1);
        people->ids.insert(person.id.toUtf8(), int(people->all.size()) - 1);
    }
    // The names a build gave the faces, of those people then: whom a sync merged since is still found. Who was named
    // since has none until the next build, which a change of names starts by itself.
    SqlStatement stored(m_db, "SELECT value FROM meta WHERE key = 'names'");
    people->named = stored.next() && stored.bytes(0) == view(model.name);
    if (stored.failed())
        return failRead();
    if (people->named) {
        SqlStatement named(m_db, "SELECT DISTINCT person FROM face_names");
        while (named.next()) {
            const std::string_view id = named.bytes(0);
            if (const int person = people->ids.value(QByteArray::fromRawData(id.data(), qsizetype(id.size())), -1); person >= 0)
                people->all[person].known = true;
        }
        if (named.failed())
            return failRead();
    }
    for (qsizetype i = 0; i < names.size(); ++i) {
        const QVector<int> &who = people->wanted[i];
        if (std::any_of(who.begin(), who.end(), [&](int person) { return people->all[person].known; }))
            continue;
        const QString name = names[i].join(QLatin1String(" or "));
        if (std::all_of(who.begin(), who.end(), [&](int person) { return faceless[size_t(person)]; }))
            return fail("no_face_crops", QStringLiteral("None of iCloud's reference pictures of %1 shows a face Chitra can use").arg(name));
        if (std::any_of(who.begin(), who.end(), [&](int person) { return unread[size_t(person)]; }))
            return fail("face_crops_unread", QStringLiteral("Chitra hasn't looked at iCloud's reference pictures of %1 yet").arg(name));
        return fail("no_face_crops", QStringLiteral("There is no usable reference picture of %1 on this computer yet: "
                                                    "Chitra downloads those iCloud has when it syncs").arg(name));
    }
    return true;
}

bool IndexReader::namedFaces(const People &people, const std::vector<bool> &wanted, double least, const std::function<bool(qint64 photo)> &skips,
                             const std::function<void(qint64 photo, int person, float score)> &found) {
    SqlStatement rows(m_db, "SELECT photo, person, score FROM face_names ORDER BY photo");
    while (rows.next()) {
        const qint64 photo = rows.integer(0);
        const std::string_view id = rows.bytes(1);
        const int person = people.ids.value(QByteArray::fromRawData(id.data(), qsizetype(id.size())), -1);
        const float score = float(rows.real(2));
        if (person >= 0 && wanted[size_t(person)] && score >= float(least) && !skips(photo))
            found(photo, person, score);
    }
    return rows.failed() ? failRead() : true;
}

bool IndexReader::matchFaces(const People &people, const std::vector<bool> &wanted, double least, const std::function<bool(qint64 photo)> &skips,
                             const std::function<void(qint64 photo, int person, float score)> &found) {
    if (people.named)
        return namedFaces(people, wanted, least, skips, found);
    const qsizetype dim = faceModel().dim;
    // Those of the wanted first: most faces aren't like any of them, and needn't be compared with the others.
    std::vector<size_t> order;
    for (const bool first : {true, false}) {
        for (size_t i = 0; i < people.owners.size(); ++i) {
            if (wanted[size_t(people.owners[i])] == first)
                order.push_back(i);
        }
    }
    const size_t ofWanted = size_t(std::count_if(people.owners.begin(), people.owners.end(), [&](int person) { return wanted[size_t(person)]; }));
    if (ofWanted == 0)
        return true;
    std::vector<qfloat16> halves(static_cast<size_t>(dim));
    std::vector<float> face(halves.size());
    SqlStatement rows(m_db, "SELECT photo, vector FROM faces ORDER BY photo");
    while (rows.next()) {
        const qint64 photo = rows.integer(0);
        // Of another size: from another model, whose faces mean nothing here.
        if (rows.size(1) != dim * qsizetype(sizeof(qfloat16)) || skips(photo))
            continue;
        unpack(rows.blob(1), &halves, &face);
        float best = 0;
        int owner = -1;
        for (size_t i = 0; i < order.size(); ++i) {
            if (i == ofWanted && best < float(least))
                break;
            const int person = people.owners[order[i]];
            const float score = dot(people.vectors.data() + order[i] * size_t(dim), face.data(), dim);
            if (owner < 0 || score > best || (score == best && person < owner)) {
                best = score;
                owner = person;
                if (i >= ofWanted)
                    break; // somebody else's
            }
        }
        if (best >= float(least) && wanted[size_t(owner)])
            found(photo, owner, best);
    }
    return rows.failed() ? failRead() : true;
}

bool IndexReader::findPeople(const People &people, std::optional<double> least, FoundPeople *found) {
    const FaceModel model = faceModel();
    std::vector<bool> wanted(size_t(people.all.size()));
    for (const QVector<int> &any : people.wanted) {
        for (const int person : any)
            wanted[size_t(person)] = true;
    }
    constexpr float kNone = -2;
    std::vector<float> inPhoto(wanted.size(), kNone);                // how alike each person's best face in it is
    std::vector<float> surest(size_t(people.wanted.size()), kNone); // in the whole index
    qint64 photo = -1;
    bool read = true;
    SqlStatement row(m_db, "SELECT source_id, asset_id FROM face_photos WHERE id = ? AND model = ?"); // another model's say nothing
    const auto endPhoto = [&] {
        if (photo < 0 || !read)
            return;
        row.again();
        row.bind(photo, model.name);
        if (row.next()) {
            float leastSure = 2;
            for (qsizetype i = 0; i < people.wanted.size(); ++i) {
                float best = kNone;
                for (const int person : people.wanted[i])
                    best = std::max(best, inPhoto[size_t(person)]);
                surest[size_t(i)] = std::max(surest[size_t(i)], best);
                leastSure = std::min(leastSure, best);
            }
            if (leastSure > kNone) { // all of them are in it
                found->photos.add(row.bytes(0), row.bytes(1));
                found->scores.push_back(double(leastSure));
            }
        }
        read = !row.failed();
        std::fill(inPhoto.begin(), inPhoto.end(), kNone);
    };
    if (!matchFaces(people, wanted, least.value_or(model.threshold), [](qint64) { return false; }, [&](qint64 in, int person, float score) {
            if (in != photo) {
                endPhoto();
                photo = in;
            }
            inPhoto[size_t(person)] = std::max(inPhoto[size_t(person)], score);
        }))
        return false;
    endPhoto();
    if (!read)
        return failRead();
    for (qsizetype i = 0; i < people.wanted.size(); ++i) {
        if (surest[size_t(i)] > kNone && double(surest[size_t(i)]) < kWeakPerson)
            found->weak << people.names[i].join(QLatin1String(" or "));
    }
    return true;
}

const char *IndexReader::lookColumns() {
    SqlStatement row(m_db, "SELECT COUNT(*) FROM pragma_table_info('face_photos') WHERE name IN ('look', 'place', 'focus_x', 'focus_y')");
    return row.next() && row.integer(0) == 4 ? "look, place, focus_x, focus_y" : "NULL, NULL, NULL, NULL";
}

void IndexReader::readLooks(PhotoKeys &photos, std::vector<PhotoLook> *looks) {
    photos.index();
    looks->assign(size_t(photos.size()), {});
    SqlStatement rows(m_db, (QByteArray("SELECT source_id, asset_id, ") + lookColumns() + " FROM face_photos WHERE model = ? ORDER BY id").constData());
    const FaceModel model = faceModel();
    rows.bind(model.name);
    for (qsizetype at = -1; rows.next();) {
        const qsizetype place = photos.find(rows.bytes(0), rows.bytes(1), at + 1);
        if (place >= 0)
            (*looks)[size_t(at = place)] = lookIn(rows, 2);
    }
}

PhotoLook IndexReader::look(const QString &source, const QString &id) {
    SqlStatement row(m_db, (QByteArray("SELECT ") + lookColumns() + " FROM face_photos WHERE source_id = ? AND asset_id = ? AND model = ?").constData());
    const FaceModel model = faceModel();
    const QByteArray sourceId = source.toUtf8(), assetId = id.toUtf8();
    row.bind(sourceId, assetId, model.name);
    return row.next() ? lookIn(row, 0) : PhotoLook();
}

bool IndexReader::countPeople(const People &people, PhotoKeys &photos, const IsCurrent &current, PeopleCounts *counts,
                              const std::function<void(qsizetype at, int person)> &found, std::vector<PhotoLook> *looks) {
    const FaceModel model = faceModel();
    photos.index();
    std::vector<qint64> shown; // those of `photos` in face_photos, in the order of `faces`
    std::vector<qsizetype> places; // of each in `photos`
    if (looks)
        looks->assign(size_t(photos.size()), {});
    // Only the columns it is asked for: the shelf waits for this.
    SqlStatement rows(m_db, (QByteArray("SELECT id, source_id, asset_id, ")
                          + (current ? "state IN ('read', 'failed'), image_key, medium_key, " : "0, 0, NULL, ")
                          + (looks ? lookColumns() : "NULL") + " FROM face_photos WHERE model = ? ORDER BY id").constData());
    rows.bind(model.name);
    for (qsizetype at = -1; rows.next();) {
        const qsizetype place = photos.find(rows.bytes(1), rows.bytes(2), at + 1);
        if (place < 0)
            continue;
        at = place;
        shown.push_back(rows.integer(0));
        places.push_back(at);
        if (looks)
            (*looks)[size_t(at)] = lookIn(rows, 6);
        counts->lookedAt += current && rows.integer(3) != 0 && current(at, rows.integer(4), rows.bytes(5));
    }
    if (rows.failed())
        return failRead();

    std::vector<int> inPhotos(size_t(people.all.size()));
    std::vector<qint64> last(inPhotos.size(), -1);
    auto next = shown.cbegin();
    const auto isHidden = [&](qint64 photo) {
        while (next != shown.cend() && *next < photo)
            ++next;
        return next == shown.cend() || *next != photo;
    };
    if (!matchFaces(people, std::vector<bool>(inPhotos.size(), true), model.threshold, isHidden, [&](qint64 photo, int person, float) {
            if (std::exchange(last[size_t(person)], photo) == photo)
                return;
            ++inPhotos[size_t(person)];
            if (found)
                found(places[size_t(next - shown.cbegin())], person);
        }))
        return false;
    for (qsizetype i = 0; i < people.all.size(); ++i) {
        if (people.all[i].known)
            counts->photos.insert(people.all[i].id, inPhotos[size_t(i)]);
    }
    return true;
}

bool IndexReader::readPeopleOf(const People &people, const QString &source, const QString &id, QVector<PhotoPerson> *out) {
    out->clear();
    const FaceModel model = faceModel();
    const QByteArray s = source.toUtf8(), a = id.toUtf8();
    SqlStatement photo(m_db, "SELECT id FROM face_photos WHERE source_id = ? AND asset_id = ? AND model = ?");
    photo.bind(s, a, model.name);
    if (!photo.next())
        return photo.failed() ? failRead() : true;
    const qint64 photoId = photo.integer(0);
    QHash<int, double> best; // person index -> best score in this photo
    if (people.named) {
        SqlStatement rows(m_db, "SELECT person, score FROM face_names WHERE photo = ?");
        rows.bind(photoId);
        while (rows.next()) {
            const std::string_view pid = rows.bytes(0);
            const int person = people.ids.value(QByteArray::fromRawData(pid.data(), qsizetype(pid.size())), -1);
            const double score = rows.real(1);
            if (person >= 0 && score >= model.threshold)
                best[person] = std::max(best.value(person, -1.0), score);
        }
        if (rows.failed())
            return failRead();
    } else if (!people.owners.empty()) {
        std::vector<qfloat16> halves(size_t(model.dim));
        std::vector<float> face(halves.size());
        SqlStatement rows(m_db, "SELECT vector FROM faces WHERE photo = ?");
        rows.bind(photoId);
        while (rows.next()) {
            if (rows.size(0) != model.dim * qsizetype(sizeof(qfloat16)))
                continue;
            unpack(rows.blob(0), &halves, &face);
            float top = 0;
            int owner = -1;
            for (size_t i = 0; i < people.owners.size(); ++i) {
                const int person = people.owners[i];
                const float score = dot(people.vectors.data() + i * size_t(model.dim), face.data(), model.dim);
                if (owner < 0 || score > top || (score == top && person < owner)) {
                    top = score;
                    owner = person;
                }
            }
            if (owner >= 0 && double(top) >= model.threshold)
                best[owner] = std::max(best.value(owner, -1.0), double(top));
        }
        if (rows.failed())
            return failRead();
    }
    for (auto it = best.cbegin(); it != best.cend(); ++it)
        out->append({people.all[it.key()].name, rounded(it.value())});
    std::sort(out->begin(), out->end(), [](const PhotoPerson &a, const PhotoPerson &b) {
        return a.score != b.score ? a.score > b.score : a.name < b.name;
    });
    return true;
}

bool IndexReader::storedVector(const QString &source, const QString &id, QByteArray *vector) {
    const QByteArray sourceKey = source.toUtf8(), idKey = id.toUtf8();
    SqlStatement row(m_db, "SELECT vector FROM embeddings WHERE source_id = ? AND asset_id = ?");
    row.bind(sourceKey, idKey);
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
    return vector->size() == wanted.dim * qsizetype(sizeof(qfloat16))
        || fail("internal", QStringLiteral("the image index worker gave a vector of the wrong size for the description"));
}

bool IndexReader::findEvidence(const QString &description, PhotoKeys *photos, std::vector<double> *more, std::vector<qint64> *textRows) {
    QByteArrayList queries;
    bool hasText = false;
    if (!hasMeta("ocr", &hasText))
        return false;
    if (!hasText)
        return true;
    if (!evidenceQueries(m_db, description, &queries))
        return failRead();
    // The photos the index knows. While the vectors are made again for another model there are few of those, and
    // the text of every photo is still here: then it is the photos whose text was decided on.
    SqlStatement count(m_db, "SELECT max((SELECT COUNT(*) FROM embeddings), (SELECT COUNT(*) FROM ocr))");
    if (!count.next())
        return failRead();
    const double all = double(count.integer(0));
    // No word that counts is in more photos than this, and none weighs more than one that is in a single photo.
    const qint64 atMost = qint64(all / std::exp(kLeastWeight));
    if (atMost == 0 || double(queries.size()) * std::log(all) < kLeastEvidence)
        return true;

    QHash<qint64, double> evidence; // by ocr.id
    std::vector<qint64> with;
    SqlStatement rows(m_db, "SELECT rowid FROM ocr_text WHERE ocr_text MATCH ? LIMIT ?");
    for (const QByteArray &query : std::as_const(queries)) {
        with.clear();
        rows.again();
        rows.bind(query, atMost + 1);
        while (rows.next())
            with.push_back(rows.integer(0));
        if (rows.failed())
            return failRead();
        if (with.empty() || qint64(with.size()) > atMost)
            continue;
        const double weight = std::log(all / double(with.size()));
        for (const qint64 row : with)
            evidence[row] += weight;
    }
    SqlStatement photo(m_db, "SELECT source_id, asset_id FROM ocr WHERE id = ?");
    for (auto it = evidence.cbegin(); it != evidence.cend(); ++it) {
        if (*it < kLeastEvidence)
            continue;
        photo.again();
        photo.bind(it.key());
        if (photo.next()) {
            photos->add(photo.bytes(0), photo.bytes(1));
            more->push_back(kScorePerEvidence * (*it - kLeastEvidence) + kScoreOfEvidence);
            textRows->push_back(it.key());
        }
        if (photo.failed())
            return failRead();
    }
    return true;
}

bool IndexReader::countBetterOfMoment(const std::vector<Taken> &photos, std::vector<int> *better) {
    better->assign(photos.size(), 0);
    std::vector<size_t> byTime;
    for (size_t i = 0; i < photos.size(); ++i) {
        if (photos[i].captureMs != 0) // else nobody knows when
            byTime.push_back(i);
    }
    std::sort(byTime.begin(), byTime.end(), [&](size_t a, size_t b) { return photos[a].captureMs < photos[b].captureMs; });

    const size_t dim = size_t(m_dim);
    std::vector<qfloat16> halves(dim);
    std::vector<float> stored(dim), vectors(byTime.size() * dim); // in the order of byTime, only of those with a neighbour
    const auto areClose = [&](size_t a, size_t b) { return photos[byTime[b]].captureMs - photos[byTime[a]].captureMs <= kMomentMs; };
    SqlStatement row(m_db, "SELECT vector FROM embeddings WHERE rowid = ?");
    for (size_t i = 0; i < byTime.size(); ++i) {
        if (!(i > 0 && areClose(i - 1, i)) && !(i + 1 < byTime.size() && areClose(i, i + 1)))
            continue;
        row.again();
        row.bind(photos[byTime[i]].row);
        if (!row.next())
            return failRead();
        unpack(row.blob(0), &halves, &stored); // of the right size: rank() has read it
        std::copy(stored.cbegin(), stored.cend(), vectors.begin() + std::ptrdiff_t(i * dim));
        for (size_t j = i; j > 0 && areClose(j - 1, i); --j) {
            if (dot(&vectors[i * dim], &vectors[(j - 1) * dim], m_dim) >= kSameMoment)
                ++(*better)[std::max(byTime[i], byTime[j - 1])];
        }
    }
    return true;
}

bool IndexReader::rank(const QByteArray &vector, PhotoKeys &photos, std::optional<double> least, qsizetype most, Ranked *ranked,
                       const QString &description, const std::vector<qint64> &captureMs) {
    const qsizetype bytes = vector.size();
    std::vector<qfloat16> halves(size_t(bytes) / sizeof(qfloat16));
    std::vector<float> wanted(halves.size()), stored(halves.size());
    unpack(vector.constData(), &halves, &wanted);

    struct Scored {
        qint64 row;
        qint32 at;
        float score;
        qint64 textRow = 0;
    };
    std::vector<Scored> found;
    const auto score = [&](const SqlStatement &row, qsizetype at) {
        if (!isVector(row.size(1)))
            return false;
        unpack(row.blob(1), &halves, &stored);
        const float score = dot(wanted.data(), stored.data(), qsizetype(stored.size()));
        found.push_back({row.integer(0), qint32(at), score});
        return true;
    };

    if (photos.size() <= kLookUpAtMost) {
        SqlStatement row(m_db, "SELECT rowid, vector FROM embeddings WHERE source_id = ? AND asset_id = ?");
        for (qsizetype at = 0; at < photos.size(); ++at) {
            row.again();
            row.bind(photos.source(at), photos.id(at));
            if (row.next() && !score(row, at))
                return false;
            if (row.failed())
                return failRead();
        }
    } else {
        photos.index();
        SqlStatement rows(m_db, "SELECT rowid, vector, source_id, asset_id FROM embeddings");
        for (qsizetype at = -1; rows.next();) {
            at = photos.find(rows.bytes(2), rows.bytes(3), at + 1);
            if (at >= 0 && !score(rows, at))
                return false;
        }
        if (rows.failed())
            return failRead();
    }

    PhotoKeys withText;
    std::vector<double> more;
    std::vector<qint64> textRows;
    if (!description.isEmpty() && !findEvidence(description, &withText, &more, &textRows))
        return false;
    if (!more.empty()) {
        if (photos.size() <= kLookUpAtMost)
            photos.index();
        QHash<qsizetype, std::pair<double, qint64>> moreAt;
        for (qsizetype i = 0; i < withText.size(); ++i)
            moreAt.insert(photos.find(withText.source(i), withText.id(i)), {more[size_t(i)], textRows[size_t(i)]}); // -1: filtered out
        for (Scored &photo : found) {
            if (const auto it = moreAt.constFind(photo.at); it != moreAt.cend()) {
                photo.score = float(double(photo.score) + it->first);
                photo.textRow = it->second;
            }
        }
    }

    if (least)
        found.erase(std::remove_if(found.begin(), found.end(), [&](const Scored &photo) { return rounded(photo.score) < *least; }), found.end());
    ranked->total = qsizetype(found.size());
    ranked->aboveFloor = description.isEmpty() ? 0 : std::count_if(found.cbegin(), found.cend(), [](const Scored &photo) {
        return rounded(photo.score) >= kDescriptionFloor;
    });
    // Whatever the page, the same ones are compared, so that all pages are of one order.
    const qsizetype compared = captureMs.empty() ? 0 : std::min(kCompareAtMost, ranked->total);
    std::partial_sort(found.begin(), found.begin() + std::min(std::max(most, compared), ranked->total), found.end(), [](const Scored &a, const Scored &b) {
        return a.score != b.score ? a.score > b.score : a.row < b.row;
    });
    if (compared > 0) {
        std::vector<Taken> best;
        for (qsizetype i = 0; i < compared; ++i)
            best.push_back({found[size_t(i)].row, captureMs[size_t(found[size_t(i)].at)]});
        std::vector<int> better;
        if (!countBetterOfMoment(best, &better))
            return false;
        std::vector<std::pair<float, Scored>> lowered; // each keeps its own score, which says how well it matches
        for (size_t i = 0; i < better.size(); ++i)
            lowered.push_back({found[i].score - kLowerPerBetter * float(better[i]), found[i]});
        std::stable_sort(lowered.begin(), lowered.end(), [](const auto &a, const auto &b) { return a.first > b.first; });
        std::transform(lowered.cbegin(), lowered.cend(), found.begin(), [](const auto &photo) { return photo.second; });
    }
    const auto end = found.begin() + std::min(most, ranked->total);
    ranked->best.reserve(end - found.begin());
    for (auto photo = found.begin(); photo != end; ++photo)
        ranked->best.append({photo->at, rounded(photo->score), photo->textRow});
    return true;
}

} // namespace chitra
