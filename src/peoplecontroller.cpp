#include "peoplecontroller.h"

#include <QBrush>
#include <QImageReader>
#include <QPainter>
#include <QUrl>

#include <algorithm>
#include <utility>

#include "cachemanager.h"
#include "catalogquery.h"
#include "indexreader.h"

namespace chitra {

PeopleController::PeopleController(const IndexQuestion::Paths &paths, QObject *parent) : QObject(parent), m_paths(paths) {
    m_pool.setMaxThreadCount(1);
    m_pool.setExpiryTimeout(1000);
}

PeopleController::~PeopleController() {
    ++m_generation;
    m_pool.waitForDone();
}

void PeopleController::open() {
    if (m_answer) {
        setOpening(false);
        emit ready();
    } else if (std::exchange(m_opening, true) != true) {
        emit openingChanged();
    }
    refresh();
}

void PeopleController::cancelOpening() {
    if (!m_opening)
        return;
    ++m_generation;
    setOpening(false);
}

PeopleController::Answer PeopleController::count(const IndexQuestion::Paths &paths, Library library,
                                                 const std::function<bool()> &stop, QString *error) {
    Answer answer;
    if (paths.sampleLibrary) { // `chitra index` would index the user's own library
        answer.problem = IndexProblem::SampleLibrary;
        return answer;
    }
    IndexReader index(paths.dataDir);
    index.setStop(stop);
    query::Catalog catalog(paths.dataDir, paths.cacheDir);
    if (index.open(false) && catalog.open(error)) {
        IndexReader::PeopleCounts counts = catalog.countPhotos(library, index, error);
        answer.photos = std::move(counts.photos);
        answer.lookedAt = counts.lookedAt;
        answer.of = counts.of;
    }
    if (!index.failure().code.isEmpty()) {
        *error = index.failure().message;
        answer = {indexProblemOf(index.failure().code), {}, 0, 0};
    } else if (!error->isEmpty()) {
        answer = {IndexProblem::Failed, {}, 0, 0};
    }
    return answer;
}

void PeopleController::refresh() {
    m_pool.start([this, generation = ++m_generation, library = m_library, paths = m_paths] {
        const auto stop = [this, generation] { return generation != m_generation; };
        if (stop())
            return;
        QString error;
        const Answer answer = count(paths, library, stop, &error);
        QMetaObject::invokeMethod(this, [this, generation, answer, error] {
            if (generation != m_generation)
                return;
            if (!error.isEmpty())
                emit logged(QStringLiteral("Counting the photos of people failed: %1").arg(error));
            take(answer);
        }, Qt::QueuedConnection);
    });
}

void PeopleController::take(Answer answer) {
    m_outdated = false;
    // Numbers from a moment ago say more than that something went wrong just now.
    const bool keeps = answer.problem == IndexProblem::Failed && m_answer && m_answer->problem == IndexProblem::None;
    if (!keeps && !(m_answer && *m_answer == answer)) {
        m_answer = std::move(answer);
        rebuild();
        emit answerChanged();
    }
    if (m_opening) {
        setOpening(false);
        emit ready();
    }
}

void PeopleController::setNamed(const QVector<NamedPerson> &named) {
    if (m_named == named)
        return;
    m_named = named;
    m_outdated = true;
    rebuild();
}

void PeopleController::setLibrary(Library library, bool shown) {
    if (std::exchange(m_library, library) == library)
        return;
    m_answer.reset(); // it counted other photos
    m_outdated = true;
    if (!shown) {
        rebuild();
        emit answerChanged();
    }
    ++m_generation;
    if (m_opening)
        refresh();
}

void PeopleController::clear() {
    cancelOpening();
    ++m_generation;
    m_answer.reset();
    m_named.clear();
    m_outdated = true;
    m_focused.clear();
    m_scroll = 0;
    rebuild();
    emit answerChanged();
}

void PeopleController::rebuild() {
    struct Entry {
        const NamedPerson *person;
        int photos;
    };
    QVector<Entry> entries;
    for (const NamedPerson &person : std::as_const(m_named)) {
        if (!person.pet)
            entries.append({&person, m_answer ? m_answer->photos.value(person.id, -1) : -1});
    }
    std::stable_sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) { return a.photos > b.photos; });
    QVariantList people;
    for (const Entry &entry : std::as_const(entries)) {
        people << QVariantMap{{QStringLiteral("id"), entry.person->id},
                              {QStringLiteral("name"), entry.person->name},
                              {QStringLiteral("face"), FaceImageProvider::urlFor(*entry.person)},
                              {QStringLiteral("photos"), entry.photos}};
    }
    if (people == m_people)
        return;
    m_people = std::move(people);
    emit peopleChanged();
}

void PeopleController::setOpening(bool opening) {
    if (std::exchange(m_opening, opening) != opening)
        emit openingChanged();
}

QString FaceImageProvider::urlFor(const NamedPerson &person) {
    if (person.crop.isEmpty())
        return {};
    return QStringLiteral("image://face/%1?%2").arg(QString::fromLatin1(QUrl::toPercentEncoding(person.crop)),
                                                   QString::fromLatin1(QUrl::toPercentEncoding(person.cropVersion)));
}

QImage FaceImageProvider::requestImage(const QString &id, QSize *size, const QSize &requestedSize) {
    QImageReader reader(CacheManager::faceCropPath(m_cacheDir, QUrl::fromPercentEncoding(id.section(QLatin1Char('?'), 0, 0).toUtf8())));
    const QImage face = reader.read();
    if (face.isNull())
        return {};
    const int wanted = qMax(requestedSize.width(), requestedSize.height());
    const int side = wanted > 0 ? qMin(wanted, 512) : qMin(face.width(), face.height());
    const int square = qMin(face.width(), face.height());
    QImage out(side, side, QImage::Format_ARGB32_Premultiplied);
    out.fill(Qt::transparent);
    QPainter painter(&out);
    painter.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform);
    painter.setPen(Qt::NoPen);
    painter.setBrush(QBrush(face.copy((face.width() - square) / 2, (face.height() - square) / 2, square, square)
                                .scaled(side, side, Qt::IgnoreAspectRatio, Qt::SmoothTransformation)));
    painter.drawEllipse(0, 0, side, side);
    painter.end();
    if (size)
        *size = out.size();
    return out;
}

} // namespace chitra
