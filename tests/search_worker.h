#pragma once

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFloat16>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QRect>
#include <QSize>
#include <QStringList>
#include <QtEndian>

#include <sqlite3.h>
#include <sys/stat.h>

#include <cmath>
#include <csignal>
#include <functional>
#include <tuple>

#include "cachemanager.h"
#include "source_dir.h"

// For every wait on the worker: a Python process, which can take long to start while other tests run.
inline constexpr int kWorkerMs = 30000;

// QtTest dumps the stack on SIGTERM. A child the app has just forked still has that handler until it
// runs its program: told to stop by then, it hung in the dump instead. That happens in the sanitizer
// build, where Qt forks (else it uses vfork: start() returns once the program runs). Chitra has no
// such handler. For initTestCase(), as QtTest installs it before that.
inline void letNewChildrenBeStopped() { std::signal(SIGTERM, SIG_DFL); }

// The search field's and People's index and worker, answering as a test says (tests/search_worker.py).
// What is to be found is in a real index.db, which the app reads itself.
class SearchWorker {
public:
    explicit SearchWorker(const QString &dataDir) : m_dir(dataDir) {
        qputenv("CHITRA_INDEX_WORKER", "python3 \"" + sourcePath("tests/search_worker.py").toUtf8() + "\" \"" + m_dir.path().toUtf8() + '"');
        qputenv("CHITRA_INDEX_MODEL", "fake 1 4");
        qputenv("CHITRA_INDEX_FACE_MODEL", "fake-faces 32 0.46");
        makeIndex();
    }
    ~SearchWorker() {
        hold(false);
        holdChecks(false);
        holdStart(false);
        holdIndex(false);
        holdBuild(false);
        holdStop(false);
        holdReader(false);
        qunsetenv("CHITRA_INDEX_WORKER");
        qunsetenv("CHITRA_INDEX_MODEL");
        qunsetenv("CHITRA_INDEX_FACE_MODEL");
    }
    void find(const QStringList &ids) { answer({{"ids", QJsonArray::fromStringList(ids)}}); }
    // With the score of each, best first; without, all score close to 1.
    void find(const QStringList &ids, const QList<double> &scores) {
        QJsonArray list;
        for (double score : scores)
            list << score;
        answer({{"ids", QJsonArray::fromStringList(ids)}, {"scores", list}});
    }
    // Also what is wrong with the index itself, where the app finds that out without the worker.
    void fail(const QString &code, int exit) {
        answer({{"code", code}, {"exit", exit}});
        if (code == "ocr_missing")
            sql("DELETE FROM meta WHERE key = 'ocr';");
        else if (code == "index_mismatch")
            sql("UPDATE meta SET value = '0' WHERE key = 'format_version';");
        else if (code == "faces_missing")
            sql("DELETE FROM meta WHERE key = 'faces';");
    }
    void answer(const QJsonObject &answer) {
        write(m_dir.filePath("answer.json"), QJsonDocument(answer).toJson());
        m_answer = answer;
        if (QFile::exists(m_dir.filePath("index.db")))
            makeIndex();
    }
    // What the next checks (#994) answer, or how they fail, in place of answer().
    void checks(const QJsonObject &answer) { write(m_dir.filePath("check.json"), QJsonDocument(answer).toJson()); }
    // Checks wait, and descriptions don't.
    void holdChecks(bool on) {
        if (on)
            write(m_dir.filePath("hold-check"), "");
        else
            QFile::remove(m_dir.filePath("hold-check"));
    }
    // A helper runs, and never gets to its first question: as if its model didn't load.
    void holdStart(bool on) {
        if (on)
            write(m_dir.filePath("hold-start"), "");
        else
            QFile::remove(m_dir.filePath("hold-start"));
    }
    // How many photos each person is in, by id: the first ones of the catalog. -1: nothing to go by. Faces
    // were looked for in all photos, or the first `lookedAt`, as they are now.
    void people(const QMap<QString, int> &photos, int lookedAt = -1) {
        m_looked = true;
        QStringList ids;
        QByteArray fill = "DELETE FROM face_photos; DELETE FROM faces; DELETE FROM face_crops;";
        catalog("SELECT a.asset_id, COALESCE(NULLIF(m.thumb_checksum, ''), a.source_id || '|' || a.asset_id) FROM assets a "
                "LEFT JOIN masters m ON m.source_id = a.source_id AND m.master_id = a.master_id WHERE a.source_id = 'icloud' ORDER BY a.rowid",
                [&](sqlite3_stmt *row) {
            ids << text(row, 0);
            const QByteArray key = QCryptographicHash::hash(text(row, 1).toUtf8(), QCryptographicHash::Sha256);
            const bool looked = lookedAt < 0 || ids.size() <= lookedAt;
            fill += "INSERT INTO face_photos (id, source_id, asset_id, state, image_key, model, rendition, medium_key, width, height, "
                    "bad_medium) VALUES (" + QByteArray::number(ids.size()) + ", 'icloud', '" + ids.last().toUtf8() + "', 'read', "
                + QByteArray::number(looked ? qFromBigEndian<qint64>(key.constData()) : 0) + ", 'fake-faces', 'thumb', NULL, 1, 1, NULL);";
        });
        sql("BEGIN;" + fill + "COMMIT;");
        for (auto it = photos.cbegin(); it != photos.cend(); ++it) {
            if (*it > ids.size())
                qFatal("%d photos of %s, but the library has only %d", *it, qPrintable(it.key()), int(ids.size()));
            if (*it >= 0)
                faces(it.key(), ids.mid(0, *it));
        }
    }
    // The photos this person is in, and how alike each face is: below 0.5 they are doubtful.
    void faces(const QString &person, const QStringList &photos, double likeness = 1) {
        if (!m_looked)
            people({});
        if (!m_axes.contains(person))
            m_axes << person;
        const int axis = int(m_axes.indexOf(person));
        QString crop;
        catalog("SELECT crop_id FROM face_crops WHERE cached AND person_id = '" + person.toUtf8() + "'",
                [&](sqlite3_stmt *row) { crop = text(row, 0); });
        if (crop.isEmpty()) { // one that has left the cache since
            crop = "crop-lost-" + person;
            catalog("INSERT INTO face_crops (source_id, crop_id, person_id, checksum, cached) VALUES ('icloud', '" + crop.toUtf8() + "', '"
                    + person.toUtf8() + "', 'v', 1)");
        }
        struct stat file = {}; // there is none for that
        ::stat(chitra::CacheManager::faceCropPath(m_dir.filePath("../cache"), crop).toUtf8().constData(), &file);
        const QByteArray print = crop.toUtf8() + '|' + QByteArray::number(qint64(file.st_size)) + '|'
            + QByteArray::number(qint64(file.st_mtim.tv_sec) * 1'000'000'000 + file.st_mtim.tv_nsec);
        QByteArray fill = "INSERT OR REPLACE INTO face_crops VALUES ('" + crop.toUtf8() + "', '" + print + "', 'fake-faces', x'" + face(axis, 1)
            + "'); DELETE FROM faces WHERE n = " + QByteArray::number(axis) + ";";
        for (const QString &photo : photos) {
            fill += "INSERT INTO faces SELECT id, " + QByteArray::number(axis) + ", 0, 0, 50, 50, 0.9, x'" + face(axis, likeness)
                + "' FROM face_photos WHERE asset_id = '" + photo.toUtf8() + "';";
        }
        sql("BEGIN;" + fill + "COMMIT;");
    }
    // How a photo looks as a cover (#843), after people() and faces(); without this it has no score.
    void look(const QString &photo, int look, int place = 0, int focusX = -1, int focusY = -1) {
        if (!m_looked)
            people({});
        const auto percent = [](int focus) { return focus < 0 ? QByteArray("NULL") : QByteArray::number(focus); };
        sql("UPDATE face_photos SET look = " + QByteArray::number(look) + ", place = " + QByteArray::number(place) + ", focus_x = "
            + percent(focusX) + ", focus_y = " + percent(focusY) + " WHERE asset_id = '" + photo.toUtf8() + "';");
    }
    // As an index from before photos were scored.
    void dropLooks() {
        for (const char *column : {"look", "place", "focus_x", "focus_y"})
            sql(QByteArray("ALTER TABLE face_photos DROP COLUMN ") + column + ";");
    }
    // The names a build gave the faces (the worker's face_names): of each person, the photos and how sure. Of the
    // face model given; without any, as from before names were stored.
    void names(const QList<std::tuple<QString, QString, double>> &named, const QByteArray &model = "fake-faces") {
        if (!m_looked)
            people({});
        QByteArray fill = "DELETE FROM face_names; DELETE FROM meta WHERE key = 'names';";
        if (!model.isEmpty())
            fill += "INSERT INTO meta VALUES ('names', '" + model + "');";
        int n = 0;
        for (const auto &[person, photo, score] : named) {
            fill += "INSERT INTO face_names SELECT id, " + QByteArray::number(100 + n++) + ", '" + person.toUtf8() + "', "
                + QByteArray::number(score) + " FROM face_photos WHERE asset_id = '" + photo.toUtf8() + "';";
        }
        sql("BEGIN;" + fill + "COMMIT;");
    }
    // Names a face at this place in a picture of this size, after names({}): upright, as the index looks at them.
    // larger: the key of the larger image it was found in, if that wasn't the thumbnail.
    void nameFace(const QString &person, const QString &photo, const QRect &box, const QSize &picture, double score = 0.9,
                  const QByteArray &larger = {}) {
        const QByteArray n = QByteArray::number(200 + m_boxes++), id = "(SELECT id FROM face_photos WHERE asset_id = '" + photo.toUtf8() + "')";
        const auto number = [](int value) { return QByteArray::number(value); };
        sql("INSERT INTO faces VALUES (" + id + ", " + n + ", " + number(box.x()) + ", " + number(box.y()) + ", " + number(box.width()) + ", "
            + number(box.height()) + ", 0.9, x'" + face(0, 1) + "'); INSERT INTO face_names VALUES (" + id + ", " + n + ", '" + person.toUtf8()
            + "', " + QByteArray::number(score) + "); UPDATE face_photos SET width = " + number(picture.width()) + ", height = "
            + number(picture.height()) + ", medium_key = " + (larger.isEmpty() ? QByteArray("NULL") : '\'' + larger + '\'')
            + " WHERE asset_id = '" + photo.toUtf8() + "';");
    }
    // What the index read in a photo.
    void writeText(const QString &photo, const QString &text) {
        const QByteArray id = photo.toUtf8(), quoted = QString(text).replace('\'', "''").toUtf8();
        sql("INSERT INTO ocr (source_id, asset_id, state, rendition) VALUES ('icloud', '" + id + "', 'read', 'thumb');"
            "INSERT INTO ocr_text (rowid, text) SELECT id, '" + quoted + "' FROM ocr WHERE asset_id = '" + id + "';");
    }
    // Nobody can read the index, so that a question about people waits; nor can this class write it.
    void holdIndex(bool on) {
        sqlite3_close(m_held);
        m_held = nullptr;
        if (!on)
            return;
        sqlite3_open(m_dir.filePath("index.db").toUtf8().constData(), &m_held);
        sqlite3_busy_timeout(m_held, kWorkerMs);
        if (sqlite3_exec(m_held, "BEGIN EXCLUSIVE", nullptr, nullptr, nullptr) != SQLITE_OK)
            qFatal("could not lock the index: %s", sqlite3_errmsg(m_held));
    }
    // Without the faces: something is wrong with the index.
    void damageFaces() { sql("DROP TABLE faces;"); }
    // What `status` says is here, and what a build (`chitra index`, or the worker's own) prints.
    void status(const QJsonObject &status) { write(m_dir.filePath("status.json"), QJsonDocument(status).toJson()); }
    // One after the other, as builds go on; the last one stays.
    void statuses(const QJsonArray &statuses) { write(m_dir.filePath("status.json"), QJsonDocument(statuses).toJson()); }
    void build(const QJsonArray &lines, int exit = 0) {
        write(m_dir.filePath("build.json"), QJsonDocument(QJsonObject{{"lines", lines}, {"exit", exit}}).toJson());
    }
    // The model that checks photos (#994): what "reader status" answers, and what "reader get" prints.
    void readerStatus(const QJsonObject &status) {
        const QString model = m_dir.filePath("models/qwen3-vl-reranker-2b/revision");
        if (status["ready"].toBool() && QDir().mkpath(model)) // not ready without it
            write(model + "/ready.json", "{}");
        write(m_dir.filePath("reader-status.json"), QJsonDocument(status).toJson());
    }
    void readerIsMissing() {
        readerStatus({{"usable", true}, {"ready", false}, {"missing_bytes", qint64(4'266'562'966)}, {"runtime_downloaded", true}});
    }
    void readerIsReady() { readerStatus({{"usable", true}, {"ready", true}, {"missing_bytes", 0}, {"runtime_downloaded", true}}); }
    void readerGets(const QJsonArray &lines, int exit = 0) {
        write(m_dir.filePath("reader-get.json"), QJsonDocument(QJsonObject{{"lines", lines}, {"exit", exit}}).toJson());
    }
    // neededBytes: as no_space has it. `then`: what "reader status" says from then on.
    void readerFails(const QString &code, int exit, qint64 neededBytes = 0, const QJsonObject &then = {}) {
        QJsonObject error{{"code", code}, {"message", "as the test asked"}}, answer{{"exit", exit}};
        if (neededBytes > 0)
            error["needed_bytes"] = neededBytes;
        answer["lines"] = QJsonArray{QJsonObject{{"error", error}}};
        if (!then.isEmpty())
            answer["then"] = then;
        write(m_dir.filePath("reader-get.json"), QJsonDocument(answer).toJson());
    }
    void holdReader(bool on) {
        if (on)
            write(m_dir.filePath("hold-reader"), "");
        else
            QFile::remove(m_dir.filePath("hold-reader"));
    }
    // Before it takes the lock and writes anything.
    void holdReaderStart(bool on) {
        if (on)
            write(m_dir.filePath("hold-reader-start"), "");
        else
            QFile::remove(m_dir.filePath("hold-reader-start"));
    }
    // The process of every "reader get" so far. It may not have made a file yet.
    QList<qint64> readers() const { return pids("reader-pids"); }
    QList<qint64> readerQuestions() const { return pids("reader-status-pids"); } // of every "reader status"
    void finishesOnStop() { write(m_dir.filePath("finishes-on-stop"), ""); }
    // One after another; the last stays.
    void builds(const QList<QJsonArray> &runs) {
        QJsonArray all;
        for (const QJsonArray &lines : runs)
            all << QJsonObject{{"lines", lines}, {"exit", 0}};
        write(m_dir.filePath("build.json"), QJsonDocument(all).toJson());
    }
    void holdBuild(bool on) {
        QFile::remove(m_dir.filePath("held-build"));
        if (on)
            write(m_dir.filePath("hold-build"), "");
        else
            QFile::remove(m_dir.filePath("hold-build"));
    }
    // Since then one has printed its lines and waits: it reads nothing more, and no other one starts.
    bool isBuildHeld() const { return QFile::exists(m_dir.filePath("held-build")); }
    // Told to stop, it says "stopping", and "stopped" when it does.
    void holdStop(bool on) {
        if (on)
            write(m_dir.filePath("hold-stop"), "");
        else
            QFile::remove(m_dir.filePath("hold-stop"));
    }
    void removeIndex() { QFile::remove(m_dir.filePath("index.db")); }
    // As the worker makes it, with the photos to find: search_worker.py says that every description is
    // (1, 0, 0, 0), and kText is what is written in each.
    void makeIndex() {
        QByteArray fill = "BEGIN; CREATE TABLE IF NOT EXISTS meta (key TEXT PRIMARY KEY, value TEXT NOT NULL);"
                          "CREATE TABLE IF NOT EXISTS embeddings (source_id TEXT NOT NULL, asset_id TEXT NOT NULL, image_key INTEGER NOT NULL, "
                          "vector BLOB NOT NULL, PRIMARY KEY (source_id, asset_id));"
                          "CREATE TABLE IF NOT EXISTS ocr (id INTEGER PRIMARY KEY, source_id TEXT NOT NULL, asset_id TEXT NOT NULL, state TEXT, rendition TEXT, model TEXT);"
                          "CREATE VIRTUAL TABLE IF NOT EXISTS ocr_text USING fts5(text, tokenize = 'unicode61 remove_diacritics 2', prefix = '2 3');"
                          "CREATE TABLE IF NOT EXISTS face_photos (id INTEGER PRIMARY KEY, source_id TEXT NOT NULL, asset_id TEXT NOT NULL, "
                          "state TEXT NOT NULL, image_key INTEGER NOT NULL, model TEXT NOT NULL, rendition TEXT, medium_key TEXT, "
                          "width INTEGER, height INTEGER, bad_medium TEXT, look INTEGER, place INTEGER, focus_x INTEGER, focus_y INTEGER, "
                          "UNIQUE (source_id, asset_id));"
                          "CREATE TABLE IF NOT EXISTS faces (photo INTEGER NOT NULL, n INTEGER NOT NULL, x INTEGER NOT NULL, y INTEGER NOT NULL, "
                          "width INTEGER NOT NULL, height INTEGER NOT NULL, score REAL NOT NULL, vector BLOB NOT NULL, PRIMARY KEY (photo, n)) WITHOUT ROWID;"
                          "CREATE TABLE IF NOT EXISTS face_crops (crop_id TEXT PRIMARY KEY, file TEXT NOT NULL, model TEXT NOT NULL, vector BLOB) WITHOUT ROWID;"
                          "CREATE TABLE IF NOT EXISTS face_names (photo INTEGER NOT NULL, n INTEGER NOT NULL, person TEXT NOT NULL, "
                          "score REAL NOT NULL, PRIMARY KEY (photo, n)) WITHOUT ROWID;"
                          "DELETE FROM meta; DELETE FROM embeddings; DELETE FROM ocr; DELETE FROM ocr_text;"
                          "INSERT INTO meta VALUES ('format_version', '1'), ('model', 'fake'), ('revision', '1'), ('dim', '4'), "
                          "('dtype', 'float16'), ('ocr', '1'), ('faces', '1');";
        const QJsonArray ids = m_answer["ids"].toArray(), scores = m_answer["scores"].toArray();
        for (qsizetype i = 0; i < ids.size(); ++i) {
            const double score = scores.isEmpty() ? 1 - i / 1000. : scores[i].toDouble();
            const qfloat16 vector[4] = {qfloat16(float(score)), qfloat16(float(std::sqrt(1 - score * score))), qfloat16(0.f), qfloat16(0.f)};
            const QByteArray bytes = QByteArray(reinterpret_cast<const char *>(vector), sizeof(vector)).toHex();
            const QByteArray row = QByteArray::number(i + 1), id = ids[i].toString().toUtf8();
            fill += "INSERT INTO embeddings (source_id, asset_id, image_key, vector) VALUES ('icloud', '" + id + "', 0, x'" + bytes + "');"
                    "INSERT INTO ocr VALUES (" + row + ", 'icloud', '" + id + "', 'read', 'thumb', 'fake-ocr');"
                    "INSERT INTO ocr_text (rowid, text) VALUES (" + row + ", '" + kText + "');";
        }
        sql(fill + "COMMIT;");
    }
    // For Backend::Options::program: this stand-in, as `chitra`.
    static QStringList program(const QString &dataDir) {
        return {QStringLiteral("python3"), sourcePath("tests/search_worker.py"), dataDir};
    }
    void hold(bool on) {
        if (on)
            write(m_dir.filePath("hold"), "");
        else
            QFile::remove(m_dir.filePath("hold"));
    }
    // Every question so far, as its arguments joined with spaces, without the paths. Each comes from a
    // process of its own, and one told to stop may say so after the next was asked: stopped() counts those.
    // Descriptions ("describe dogs"), and checks ("check dogs icloud:a icloud:b"), are all asked of one helper, one at a time: the next waits for answered().
    QStringList asked() const {
        return entries(false);
    }
    int stopped() const { return int(entries(true).count("stopped")); }
    int answered() const { return int(entries(true).count("answered")); }
    // The process of every helper started so far.
    QList<qint64> helpers() const { return pids("helper-pids"); }
    void helperIdlesFor(double seconds) { write(m_dir.filePath("idle"), QByteArray::number(seconds)); }
    static qint64 parentOf(qint64 pid) {
        const QByteArray stat = readAll(QStringLiteral("/proc/%1/stat").arg(pid));
        return stat.mid(stat.lastIndexOf(')') + 2).split(' ').value(1).toLongLong();
    }
    // Not a zombie either: when its parent was killed, whoever adopts it may never ask how it ended.
    static bool lives(qint64 pid) {
        const QByteArray stat = readAll(QStringLiteral("/proc/%1/stat").arg(pid));
        const QByteArray state = stat.mid(stat.lastIndexOf(')') + 2, 1);
        return !state.isEmpty() && state != "Z" && state != "X";
    }

private:
    static constexpr const char *kText = "exit happy new dogs invoice";
    // Along the axis of a person, and the rest of it along that of nobody.
    static QByteArray face(int axis, double likeness) {
        qfloat16 vector[32] = {};
        Q_ASSERT(axis < 31);
        vector[axis] = qfloat16(float(likeness));
        vector[31] = qfloat16(float(std::sqrt(1 - likeness * likeness)));
        return QByteArray(reinterpret_cast<const char *>(vector), sizeof(vector)).toHex();
    }
    static QString text(sqlite3_stmt *row, int column) {
        return QString::fromUtf8(reinterpret_cast<const char *>(sqlite3_column_text(row, column)));
    }
    void catalog(const QByteArray &statement, const std::function<void(sqlite3_stmt *)> &row = {}) {
        sqlite3 *db = nullptr;
        sqlite3_stmt *rows = nullptr;
        sqlite3_open(m_dir.filePath("catalog.db").toUtf8().constData(), &db);
        sqlite3_busy_timeout(db, kWorkerMs);
        sqlite3_prepare_v2(db, statement.constData(), -1, &rows, nullptr);
        int step = SQLITE_ERROR;
        while (rows && (step = sqlite3_step(rows)) == SQLITE_ROW)
            row(rows);
        if (step != SQLITE_DONE)
            qFatal("could not use the catalog: %s", sqlite3_errmsg(db));
        sqlite3_finalize(rows);
        sqlite3_close(db);
    }
    void sql(const QByteArray &statements) {
        sqlite3 *db = nullptr;
        sqlite3_open(m_dir.filePath("index.db").toUtf8().constData(), &db);
        sqlite3_busy_timeout(db, kWorkerMs);
        if (sqlite3_exec(db, statements.constData(), nullptr, nullptr, nullptr) != SQLITE_OK)
            qFatal("could not write the index: %s", sqlite3_errmsg(db));
        sqlite3_close(db);
    }
    QList<qint64> pids(const QString &file) const {
        QList<qint64> out;
        for (const QByteArray &line : readAll(m_dir.filePath(file)).split('\n')) {
            if (!line.isEmpty())
                out << line.toLongLong();
        }
        return out;
    }
    QStringList entries(bool stops) const {
        QStringList out;
        for (const QByteArray &line : readAll(m_dir.filePath("asked.jsonl")).split('\n')) {
            if (line.isEmpty() || line.startsWith('"') != stops)
                continue;
            const QJsonValue entry = QJsonDocument::fromJson('[' + line + ']').array().first();
            QStringList words;
            for (const QJsonValue &word : entry.toArray())
                words << word.toString();
            out << (entry.isString() ? entry.toString() : words.join(' '));
        }
        return out;
    }
    static void write(const QString &path, const QByteArray &contents) {
        QFile file(path);
        if (!file.open(QIODevice::WriteOnly) || file.write(contents) != contents.size())
            qFatal("could not write %s", qPrintable(path));
    }
    static QByteArray readAll(const QString &path) {
        QFile file(path);
        return file.open(QIODevice::ReadOnly) ? file.readAll() : QByteArray();
    }
    QDir m_dir;
    QJsonObject m_answer;
    QStringList m_axes; // whose faces lie along each
    int m_boxes = 0;
    bool m_looked = false; // face_photos is filled
    sqlite3 *m_held = nullptr;
};
