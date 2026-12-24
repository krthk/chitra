// People (#466): who is named in iCloud Photos, their face pictures, and how many photos each is
// in. Names and pictures come with every catalog read (CatalogCounts.people); the photos are counted from
// the image index, on a thread of its own: a moment in a large library. The last answer is kept for the
// session: People then opens at once, and changes only if a new answer differs. Main thread.

#pragma once

#include <QHash>
#include <QObject>
#include <QQuickImageProvider>
#include <QThreadPool>
#include <QVariantList>

#include <atomic>
#include <functional>
#include <optional>

#include "indexquestion.h"
#include "types.h"

namespace chitra {

class PeopleController : public QObject {
    Q_OBJECT
    // [{"id", "name", "face": URL or "", "photos": number, or -1 when that isn't known}], most
    // photos first.
    Q_PROPERTY(QVariantList people READ people NOTIFY peopleChanged)
    // Why there are no numbers (indexProblemKey), and otherwise in how many photos faces were
    // looked for, of how many.
    Q_PROPERTY(QString problem READ problem NOTIFY answerChanged)
    Q_PROPERTY(int lookedAt READ lookedAt NOTIFY answerChanged)
    Q_PROPERTY(int lookedAtOf READ lookedAtOf NOTIFY answerChanged)
    // Where the user was, for the view to come back to.
    Q_PROPERTY(QString focused MEMBER m_focused)
    Q_PROPERTY(double scroll MEMBER m_scroll)

public:
    explicit PeopleController(const IndexQuestion::Paths &paths, QObject *parent = nullptr);
    ~PeopleController() override;

    QVariantList people() const { return m_people; }
    QString problem() const { return m_answer ? indexProblemKey(m_answer->problem) : QString(); }
    int lookedAt() const { return m_answer ? m_answer->lookedAt : 0; }
    int lookedAtOf() const { return m_answer ? m_answer->of : 0; }
    bool isOutdated() const { return m_outdated; } // the people or the library changed since they were counted
    bool isOpening() const { return m_opening; } // asked for, and not on screen yet

    // ready() follows: at once if the numbers are known, and then they are asked for again.
    void open();
    void cancelOpening();
    // Counts again without a word, for People on screen.
    void refresh();
    void setNamed(const QVector<NamedPerson> &named); // those in the catalog now
    // Shown: they stay as they are until the new numbers are there, rather than change twice.
    void setLibrary(Library library, bool shown = false);
    void clear(); // the library is gone

signals:
    void peopleChanged();
    void answerChanged();
    void openingChanged();
    void ready();
    void logged(const QString &line);

private:
    struct Answer {
        IndexProblem problem = IndexProblem::None;
        QHash<QString, int> photos; // by person; without those there is no usable picture of
        int lookedAt = 0;
        int of = 0;
        bool operator==(const Answer &o) const {
            return problem == o.problem && photos == o.photos && lookedAt == o.lookedAt && of == o.of;
        }
    };
    static Answer count(const IndexQuestion::Paths &paths, Library library, const std::function<bool()> &stop, QString *error);
    void take(Answer answer);
    void rebuild();
    void setOpening(bool opening);

    const IndexQuestion::Paths m_paths;
    Library m_library = Library::Both;
    QVector<NamedPerson> m_named;
    std::optional<Answer> m_answer;
    QVariantList m_people;
    QString m_focused;
    double m_scroll = 0;
    bool m_opening = false;
    bool m_outdated = true;
    std::atomic<int> m_generation = 0; // changed on the main thread only
    QThreadPool m_pool; // one thread
};

// image://face/<crop id>?<version>: iCloud's picture of a face, cut to a circle. Decoded on the
// engine's image thread; the version changes with the picture.
class FaceImageProvider : public QQuickImageProvider {
public:
    explicit FaceImageProvider(const QString &cacheDir)
        : QQuickImageProvider(QQuickImageProvider::Image, QQmlImageProviderBase::ForceAsynchronousImageLoading),
          m_cacheDir(cacheDir) {}
    QImage requestImage(const QString &id, QSize *size, const QSize &requestedSize) override;
    static QString urlFor(const NamedPerson &person);

private:
    const QString m_cacheDir;
};

} // namespace chitra
