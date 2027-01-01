// Reads the image index (index.db) for searches and People: its state, the photos with some words in
// them, those someone is in, a photo's vector, and the photos most like a vector. The worker
// (share/index/chitra_index.py) is the only one that writes it, and the only place its tables are
// defined: docs/architecture.md, "Image index". Not for the GUI thread.

#pragma once

#include <QByteArray>
#include <QHash>
#include <QRectF>
#include <QString>
#include <QStringList>
#include <QVector>

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "photokeys.h"
#include "types.h"

struct sqlite3;

namespace chitra {

// Scores below this on a description search are mostly noise (measured in #596).
constexpr double kDescriptionFloor = 0.09;

// Why the index has no answer, with the worker's own codes and messages. No code: it has one.
struct IndexFailure {
    QString code;
    QString message;
};

// Someone with a name in iCloud Photos, and those merged into them (query::Catalog).
struct PersonFaces {
    QString id;
    QString name;
    bool pet = false;     // never matched by face
    bool waiting = false; // some reference pictures aren't downloaded yet
    QStringList crops;    // face_crops.crop_id of the others
    QStringList merged;   // the ids of those merged into them
};

class IndexReader {
public:
    explicit IndexReader(const QString &dataDir);
    ~IndexReader();
    IndexReader(const IndexReader &) = delete;
    IndexReader &operator=(const IndexReader &) = delete;

    // Everything until the reader is gone sees the index as it is now, also while a build writes to it.
    // False, as from all of these, when it can't answer: failure() says why.
    bool open(bool needsText, bool checkEmbeddingModel = true);
    const IndexFailure &failure() const { return m_failure; }
    // Asked now and then during every read, which fails ("cancelled") when it says so.
    void setStop(std::function<bool()> stop);
    // The same for the reads of another connection, until this reader is gone or unwatch().
    void watch(sqlite3 *db);
    static void unwatch(sqlite3 *db);

    // How many photos its last build left out, and the catalog's highest rowid then. An index from before has neither.
    struct Lacking {
        qint64 photos = 0;
        qint64 newest = 0;
    };
    std::optional<Lacking> lacking();

    struct TextMatch {
        qint64 row = 0; // for textAround()
        QString source;
        QString id;
        double rank = 0; // FTS5 bm25(): more negative is more relevant
    };
    // Which photos to find for some words. No photo is in two of these.
    enum class TextPart {
        Exact,      // all words appear, each at the start of a word; "quoted words" as they stand
        WordsApart, // all appear at the start of a word, those in quotes too, anywhere in the text (#992); of those
                    // in quotes, one under four letters only as a whole word
        AllButOne,  // all of those but any one
    };
    // In no order.
    bool findText(const QString &words, QVector<TextMatch> *matches, TextPart part = TextPart::Exact);
    // The parts after the exact one that these words have, the closer first: for a "quoted phrase", or three different
    // words or more. Without one of two words, hardly anything is asked for.
    QVector<TextPart> partialParts(const QString &words);
    // The words of one match, with some of the text around them. partial: those it has, of the other parts.
    bool textAround(const QString &words, qint64 row, QString *text, bool partial = false);
    // The snippet around the description's words that boosted this ocr row (#594).
    bool evidenceAround(const QString &description, qint64 row, QString *text);
    // Everything the index read in one photo (for `chitra info --ocr`, without starting the worker).
    struct PhotoText {
        QString state;     // read, skipped, failed, waiting, or empty when not in ocr
        QString rendition; // medium, original, thumb, or empty
        QString text;
        bool hasText = false;
    };
    bool readText(const QString &source, const QString &id, PhotoText *out);

    // Whose faces to look for, and how to tell. A build names every face (the worker's name_faces, #679);
    // in an index from before that, or before its first build that did, a face belongs to whom its reference
    // pictures are most like.
    struct People {
        struct Person {
            QString id;
            QString name;
            QString plainName; // people are one to --person when these are the same
            bool known = false; // there is a reference picture or a named face to go by
        };
        bool named = false;         // the faces' names are stored: the vectors aren't needed
        QHash<QByteArray, int> ids; // of everyone but pets and those merged into them: their places in `all`
        QVector<Person> all;        // everyone given
        std::vector<float> vectors; // of their reference pictures, one after another
        std::vector<int> owners;    // of each vector: its place in `all`
        QVector<QStringList> names; // as they were asked for
        QVector<QVector<int>> wanted; // for each of those: who goes by one of the names, as places in `all`
    };
    // `everyone` by id. `names`: for each of the people who have to be in a photo, the names (in any case)
    // or ids of whom it may be. Fails when there is nothing to go by for one of them; without names it only
    // reads the reference pictures. Reference pictures that came or changed since the last build don't count.
    bool readPeople(const QVector<PersonFaces> &everyone, const QString &cacheDir, const QVector<QStringList> &names, People *people);
    struct FoundPeople {
        PhotoKeys photos;           // that show all of those asked for, in no order
        std::vector<double> scores; // how alike the best face of the least sure one is, for each photo
        QStringList weak;           // the names of whom even the best match in the index is a doubtful one
    };
    // least: how alike a face must be, or else as alike as the worker's threshold says.
    bool findPeople(const People &people, std::optional<double> least, FoundPeople *found);
    struct PeopleCounts {
        QHash<QString, int> photos; // by person; without those there is no reference picture of
        int lookedAt = 0;           // for faces, of `of` photos
        int of = 0;
    };
    // How many of `photos` each person is in, and lookedAt: those for which `current` says that what was read
    // is about the photo as it is now, by the key of its thumbnail and of the larger image it was read from ("": none).
    using IsCurrent = std::function<bool(qsizetype at, qint64 imageKey, std::string_view largerKey)>;
    // Without `current`, lookedAt isn't counted. `found`, if given, gets each photo a person is in, and `looks` what
    // readLooks() reads, from the rows this goes through anyway.
    bool countPeople(const People &people, PhotoKeys &photos, const IsCurrent &current, PeopleCounts *counts,
                     const std::function<void(qsizetype at, int person)> &found = {}, std::vector<PhotoLook> *looks = nullptr);
    // How each of `photos` looks as a cover (#843). Those that no build has scored stay as made: videos, new photos, and
    // all of an index from before. That is no failure, nor is one here: covers go by the catalog's facts then.
    void readLooks(PhotoKeys &photos, std::vector<PhotoLook> *looks);
    // The same for one photo.
    PhotoLook look(const QString &source, const QString &id);
    struct PhotoPerson {
        QString name;
        double score = 0;
    };
    // The named people matched in one photo, surest first (full People fallback when stored names are missing).
    bool readPeopleOf(const People &people, const QString &source, const QString &id, QVector<PhotoPerson> *out);
    // Fast path when face_names are stored: avoids loading reference crop vectors or scanning the face_names table.
    bool hasStoredNames(bool *has);
    bool readNamedPeopleOf(const QHash<QByteArray, QString> &personNames, const QString &source, const QString &id,
                           QVector<PhotoPerson> *out);
    struct NamedFace {
        QString person; // id, as the build named the face: also of somebody merged into another since
        double score = 0;
        QRectF box; // in shares of the picture, upright; null when that isn't known
    };
    struct PhotoFaces {
        QVector<NamedFace> faces; // in no order
        double aspect = 0;        // width by height of the picture; 0: unknown
        // What they were found in, for telling whether the photo changed since: as in IsCurrent.
        qint64 imageKey = 0;
        QString largerKey;
    };
    // The faces with a stored name in one photo, those of one person each by itself.
    bool readNamedFaces(const QString &source, const QString &id, PhotoFaces *out);
    // Calls `found` for each face with a stored name in `photos` (PhotoKeys::json()), by photo.
    bool eachNamedFace(const std::string &photos, const std::function<void(qint64 photo, const QString &person)> &found);
    // face_photos.image_key for the key of a photo's thumbnail: its checksum, or "source|asset".
    static qint64 imageKeyOf(QByteArrayView thumbKey);
    bool hasFaces(bool *has);
    bool hasText(bool *has); // some of the photos' text was read

    bool storedVector(const QString &source, const QString &id, QByteArray *vector);

    // What the worker calls the fingerprint of a cached reference picture: another one once it is replaced.
    // Empty when it isn't in the cache.
    static QByteArray cropVersion(const QString &cacheDir, const QString &crop);
    // A score as everyone gets to see it: to 6 decimals, halves to even, like Python's round(). It comes from
    // a float, which has few enough digits for an exact product.
    static double rounded(double score);

    struct Ranked {
        struct Photo {
            qsizetype at = 0; // in the photos given
            double score = 0; // the cosine similarity, and more for strong matches in its text; to 6 decimals
            qint64 textRow = 0; // non-zero when strong matches in the photo's OCR text boosted its score (#594)
        };
        QVector<Photo> best;
        qsizetype total = 0;      // of the photos given: in the index, and with at least the least score
        qsizetype aboveFloor = 0; // of those: scoring at least kDescriptionFloor (for description searches)
    };
    // Those of `photos` most like `vector` (from storedVector() or describedVector()), best first, at most `most`.
    // With the description it is of, photos with several of its rare words in them score higher (#594). With when
    // each photo was taken (0: unknown), one comes later for each better one of the same moment, by its unchanged
    // score (#595): then the scores don't only go down.
    bool rank(const QByteArray &vector, PhotoKeys &photos, std::optional<double> least, qsizetype most, Ranked *ranked,
              const QString &description = {}, const std::vector<qint64> &captureMs = {});

    // The vector of a description, from what the worker's `embed` printed. Needs no index: open() may not have been called.
    bool describedVector(const QByteArray &json, QByteArray *vector);

private:
    bool fail(const char *code, const QString &message);
    bool failRead(); // with SQLite's own message
    bool isVector(qsizetype bytes);
    // Calls `found` for each face of one of the people `wanted`, at least this sure, by photo: by its stored name
    // when there are those, else when it is most like one of their reference pictures.
    bool matchFaces(const People &people, const std::vector<bool> &wanted, double least, const std::function<bool(qint64 photo)> &skips,
                    const std::function<void(qint64 photo, int person, float score)> &found);
    bool namedFaces(const People &people, const std::vector<bool> &wanted, double least, const std::function<bool(qint64 photo)> &skips,
                    const std::function<void(qint64 photo, int person, float score)> &found);
    bool hasMeta(const char *key, bool *has);
    // The columns of face_photos for a PhotoLook, or as many NULLs in an index from before it had them.
    const char *lookColumns();
    // The photos whose text is strong evidence for the description, in no order, and what each scores more for it.
    // None when no text was read yet.
    bool findEvidence(const QString &description, PhotoKeys *photos, std::vector<double> *more, std::vector<qint64> *textRows);
    struct Taken {
        qint64 row = 0; // in embeddings
        qint64 captureMs = 0;
    };
    // For each of the photos, best first: how many of those before it are of the same moment.
    bool countBetterOfMoment(const std::vector<Taken> &photos, std::vector<int> *better);

    const QString m_path;
    sqlite3 *m_db = nullptr;
    qsizetype m_dim = 0;
    IndexFailure m_failure;
    std::function<bool()> m_stop;
};

} // namespace chitra
