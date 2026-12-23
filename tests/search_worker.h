#pragma once

#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStringList>

// The search field's worker, answering as a test says (tests/search_worker.py).
class SearchWorker {
public:
    explicit SearchWorker(const QString &dataDir) : m_dir(dataDir) {
        qputenv("CHITRA_INDEX_WORKER", "python3 \"" CHITRA_SOURCE_DIR "/tests/search_worker.py\" \"" + m_dir.path().toUtf8() + '"');
        write(m_dir.filePath("index.db"), "");
    }
    ~SearchWorker() {
        hold(false);
        qunsetenv("CHITRA_INDEX_WORKER");
    }
    void find(const QStringList &ids) { answer({{"ids", QJsonArray::fromStringList(ids)}}); }
    void fail(const QString &code, int exit) { answer({{"code", code}, {"exit", exit}}); }
    void answer(const QJsonObject &answer) { write(m_dir.filePath("answer.json"), QJsonDocument(answer).toJson()); }
    void hold(bool on) {
        if (on)
            write(m_dir.filePath("hold"), "");
        else
            QFile::remove(m_dir.filePath("hold"));
    }
    // Every question so far, as its arguments joined with spaces, without the paths.
    QStringList asked() const {
        QStringList out;
        for (const QByteArray &line : readAll(m_dir.filePath("asked.jsonl")).split('\n')) {
            if (line.isEmpty())
                continue;
            const QJsonValue entry = QJsonDocument::fromJson('[' + line + ']').array().first();
            QStringList words;
            for (const QJsonValue &word : entry.toArray())
                words << word.toString();
            out << (entry.isString() ? entry.toString() : words.join(' '));
        }
        return out;
    }

private:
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
};
