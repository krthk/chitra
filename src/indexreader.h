// Reads the image index (index.db) for searches that name no person: its state, the photos with some
// words in them, a photo's vector, and the photos most like a vector. The worker
// (share/index/chitra_index.py) is the only one that writes it, and the only place its tables are
// defined: docs/architecture.md, "Image index". Not for the GUI thread.

#pragma once

#include <QByteArray>
#include <QString>
#include <QVector>

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace chitra {

// Why the index has no answer, with the worker's own codes and messages. No code: it has one.
struct IndexFailure {
    QString code;
    QString message;
};

// The photos a ranking is held to. A library can have 300,000 of them, so their keys share one buffer.
class PhotoKeys {
public:
    void add(std::string_view source, std::string_view id);
    qsizetype size() const { return qsizetype(m_ends.size()); }
    std::string_view source(qsizetype at) const { return text(2 * at); }
    std::string_view id(qsizetype at) const { return text(2 * at + 1); }
    // Its position, -1: not one of them. index() first, and again after more were added. The guess is
    // looked at first: the worker goes by date too, so it is mostly the one after the last.
    void index();
    qsizetype find(std::string_view source, std::string_view id, qsizetype guess = 0) const;

private:
    struct Ends {
        size_t source, id;
    };
    std::string_view text(qsizetype part) const;

    std::string m_text;
    std::vector<Ends> m_ends;
    std::vector<qint32> m_slots; // open addressing, a power of two; -1: free
};

class IndexReader {
public:
    explicit IndexReader(const QString &dataDir);
    ~IndexReader();
    IndexReader(const IndexReader &) = delete;
    IndexReader &operator=(const IndexReader &) = delete;

    // Everything until the reader is gone sees the index as it is now, also while a build writes to it.
    // False, as from all of these, when it can't answer: failure() says why.
    bool open(bool needsText);
    const IndexFailure &failure() const { return m_failure; }
    // Asked now and then during every read, which fails ("cancelled") when it says so.
    void setStop(std::function<bool()> stop);
    // The same for the reads of another connection, until this reader is gone or unwatch().
    void watch(sqlite3 *db);
    static void unwatch(sqlite3 *db);

    struct TextMatch {
        qint64 row = 0; // for textAround()
        QString source;
        QString id;
    };
    // All words must appear, each at the start of a word; "quoted words" as they stand. In no order.
    bool findText(const QString &words, QVector<TextMatch> *matches);
    // The words of one match, with some of the text around them.
    bool textAround(const QString &words, qint64 row, QString *text);

    bool storedVector(const QString &source, const QString &id, QByteArray *vector);

    struct Ranked {
        struct Photo {
            qsizetype at = 0; // in the photos given
            double score = 0; // the cosine similarity, to 6 decimals
        };
        QVector<Photo> best;
        qsizetype total = 0; // of the photos given: in the index, and with at least the least score
    };
    // Those of `photos` most like `vector` (from storedVector() or describedVector()), best first, at most `most`.
    bool rank(const QByteArray &vector, PhotoKeys &photos, std::optional<double> least, qsizetype most, Ranked *ranked);

    // The vector of a description, from what the worker's `embed` printed.
    bool describedVector(const QByteArray &json, QByteArray *vector);

private:
    bool fail(const char *code, const QString &message);
    bool failRead(); // with SQLite's own message
    bool isVector(qsizetype bytes);
    bool hasMeta(const char *key, bool *has);

    const QString m_path;
    sqlite3 *m_db = nullptr;
    qsizetype m_dim = 0;
    IndexFailure m_failure;
    std::function<bool()> m_stop;
};

} // namespace chitra
