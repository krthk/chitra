#pragma once

#include <QDir>
#include <QFile>
#include <QFloat16>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QMap>
#include <QStringList>

#include <sqlite3.h>

#include <cmath>
#include <csignal>

// For every wait on the worker: a Python process, which can take long to start while other tests run.
inline constexpr int kWorkerMs = 30000;

// QtTest dumps the stack on SIGTERM. A child the app has just forked still has that handler until it
// runs its program: told to stop by then, it hung in the dump instead. That happens in the sanitizer
// build, where Qt forks (else it uses vfork: start() returns once the program runs). Chitra has no
// such handler. For initTestCase(), as QtTest installs it before that.
inline void letNewChildrenBeStopped() { std::signal(SIGTERM, SIG_DFL); }

// The search field's and People's index and worker, answering as a test says (tests/search_worker.py).
// What is to be found is also in a real index.db, which the app reads itself.
class SearchWorker {
public:
    explicit SearchWorker(const QString &dataDir) : m_dir(dataDir) {
        qputenv("CHITRA_INDEX_WORKER", "python3 \"" CHITRA_SOURCE_DIR "/tests/search_worker.py\" \"" + m_dir.path().toUtf8() + '"');
        qputenv("CHITRA_INDEX_MODEL", "fake 1 4");
        makeIndex();
    }
    ~SearchWorker() {
        hold(false);
        holdBuild(false);
        holdStop(false);
        qunsetenv("CHITRA_INDEX_WORKER");
        qunsetenv("CHITRA_INDEX_MODEL");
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
    }
    void answer(const QJsonObject &answer) {
        write(m_dir.filePath("answer.json"), QJsonDocument(answer).toJson());
        m_answer = answer;
        if (QFile::exists(m_dir.filePath("index.db")))
            makeIndex();
    }
    // How many photos each person is in, by id; -1: nothing to go by.
    void people(const QMap<QString, int> &photos, int lookedAt = 0, int of = 0) {
        QJsonArray list;
        for (auto it = photos.cbegin(); it != photos.cend(); ++it)
            list << QJsonObject{{"id", it.key()}, {"photos", *it < 0 ? QJsonValue() : QJsonValue(*it)}};
        write(m_dir.filePath("people.json"), QJsonDocument(QJsonObject{{"people", list}, {"looked_at", lookedAt}, {"of", of}}).toJson());
    }
    void failPeople(const QString &code, int exit) {
        write(m_dir.filePath("people.json"), QJsonDocument(QJsonObject{{"code", code}, {"exit", exit}}).toJson());
    }
    // What `status` says is here, and what a build (`chitra index`, or the worker's own) prints.
    void status(const QJsonObject &status) { write(m_dir.filePath("status.json"), QJsonDocument(status).toJson()); }
    // One after the other, as builds go on; the last one stays.
    void statuses(const QJsonArray &statuses) { write(m_dir.filePath("status.json"), QJsonDocument(statuses).toJson()); }
    void build(const QJsonArray &lines, int exit = 0) {
        write(m_dir.filePath("build.json"), QJsonDocument(QJsonObject{{"lines", lines}, {"exit", exit}}).toJson());
    }
    void finishesOnStop() { write(m_dir.filePath("finishes-on-stop"), ""); }
    // One after another; the last stays.
    void builds(const QList<QJsonArray> &runs) {
        QJsonArray all;
        for (const QJsonArray &lines : runs)
            all << QJsonObject{{"lines", lines}, {"exit", 0}};
        write(m_dir.filePath("build.json"), QJsonDocument(all).toJson());
    }
    void holdBuild(bool on) {
        if (on)
            write(m_dir.filePath("hold-build"), "");
        else
            QFile::remove(m_dir.filePath("hold-build"));
    }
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
                          "CREATE TABLE IF NOT EXISTS ocr (id INTEGER PRIMARY KEY, source_id TEXT NOT NULL, asset_id TEXT NOT NULL);"
                          "CREATE VIRTUAL TABLE IF NOT EXISTS ocr_text USING fts5(text, tokenize = 'unicode61 remove_diacritics 2', prefix = '2 3');"
                          "DELETE FROM meta; DELETE FROM embeddings; DELETE FROM ocr; DELETE FROM ocr_text;"
                          "INSERT INTO meta VALUES ('format_version', '1'), ('model', 'fake'), ('revision', '1'), ('dim', '4'), "
                          "('dtype', 'float16'), ('ocr', '1');";
        const QJsonArray ids = m_answer["ids"].toArray(), scores = m_answer["scores"].toArray();
        for (qsizetype i = 0; i < ids.size(); ++i) {
            const double score = scores.isEmpty() ? 1 - i / 1000. : scores[i].toDouble();
            const qfloat16 vector[4] = {qfloat16(float(score)), qfloat16(float(std::sqrt(1 - score * score))), qfloat16(0.f), qfloat16(0.f)};
            const QByteArray bytes = QByteArray(reinterpret_cast<const char *>(vector), sizeof(vector)).toHex();
            const QByteArray row = QByteArray::number(i + 1), id = ids[i].toString().toUtf8();
            fill += "INSERT INTO embeddings VALUES ('icloud', '" + id + "', 0, x'" + bytes + "');"
                    "INSERT INTO ocr VALUES (" + row + ", 'icloud', '" + id + "');"
                    "INSERT INTO ocr_text (rowid, text) VALUES (" + row + ", '" + kText + "');";
        }
        sql(fill + "COMMIT;");
    }
    // For Backend::Options::program: this stand-in, as `chitra`.
    static QStringList program(const QString &dataDir) {
        return {QStringLiteral("python3"), QStringLiteral(CHITRA_SOURCE_DIR "/tests/search_worker.py"), dataDir};
    }
    void hold(bool on) {
        if (on)
            write(m_dir.filePath("hold"), "");
        else
            QFile::remove(m_dir.filePath("hold"));
    }
    // Every question so far, as its arguments joined with spaces, without the paths. Each comes from a
    // process of its own, and one told to stop may say so after the next was asked: stopped() counts those.
    QStringList asked() const {
        return entries(false);
    }
    int stopped() const { return int(entries(true).count("stopped")); }

private:
    static constexpr const char *kText = "exit happy new dogs invoice";
    void sql(const QByteArray &statements) {
        sqlite3 *db = nullptr;
        sqlite3_open(m_dir.filePath("index.db").toUtf8().constData(), &db);
        sqlite3_busy_timeout(db, kWorkerMs);
        if (sqlite3_exec(db, statements.constData(), nullptr, nullptr, nullptr) != SQLITE_OK)
            qFatal("could not write the index: %s", sqlite3_errmsg(db));
        sqlite3_close(db);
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
};
