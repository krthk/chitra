#include "peoplecontroller.h"

#include <QBrush>
#include <QCryptographicHash>
#include <QDir>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QPainter>
#include <QUrl>

#include <algorithm>
#include <utility>

namespace chitra {

PeopleController::PeopleController(const IndexQuestion::Paths &paths, QObject *parent) : QObject(parent), m_paths(paths) {
    m_pool.setMaxThreadCount(1);
    m_pool.setExpiryTimeout(1000);
    connect(&m_question, &IndexQuestion::answered, this, [this](const QByteArray &json) {
        const QJsonObject result = QJsonDocument::fromJson(json).object();
        Answer answer;
        answer.lookedAt = result.value(QStringLiteral("looked_at")).toInt();
        answer.of = result.value(QStringLiteral("of")).toInt();
        for (const QJsonValue &person : result.value(QStringLiteral("people")).toArray()) {
            if (person[QStringLiteral("photos")].isDouble())
                answer.photos.insert(person[QStringLiteral("id")].toString(), person[QStringLiteral("photos")].toInt());
        }
        take(std::move(answer));
    });
    connect(&m_question, &IndexQuestion::failed, this, [this](IndexProblem problem, const QString &detail) {
        emit logged(QStringLiteral("Counting the photos of people failed: %1").arg(detail));
        Answer answer;
        answer.problem = problem == IndexProblem::None ? IndexProblem::Failed : problem;
        take(std::move(answer));
    });
}

PeopleController::~PeopleController() {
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
    m_question.stop();
    setOpening(false);
}

void PeopleController::refresh() {
    const int generation = ++m_generation;
    m_question.stop();
    QStringList arguments{QStringLiteral("people"), QStringLiteral("--json")};
    if (m_library != Library::Both)
        arguments << QStringLiteral("--library") << (m_library == Library::Shared ? QStringLiteral("shared") : QStringLiteral("personal"));
    m_pool.start([this, generation, arguments, paths = m_paths] {
        const IndexQuestion::Prepared prepared = IndexQuestion::prepare(arguments, paths);
        QMetaObject::invokeMethod(this, [this, generation, prepared] {
            if (generation != m_generation)
                return;
            if (prepared.problem == IndexProblem::None) {
                m_question.ask(prepared.command);
                return;
            }
            Answer answer;
            answer.problem = prepared.problem;
            take(std::move(answer));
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
    m_question.stop();
    if (m_opening)
        refresh();
}

void PeopleController::clear() {
    cancelOpening();
    ++m_generation;
    m_question.stop();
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
    // As face_crop_rel_path in the sidecar's db.py.
    const QString crop = QUrl::fromPercentEncoding(id.section(QLatin1Char('?'), 0, 0).toUtf8());
    const QString hash = QString::fromLatin1(
        QCryptographicHash::hash("icloud|" + crop.toUtf8(), QCryptographicHash::Sha256).toHex());
    QImageReader reader(QDir(m_cacheDir).filePath(
        QStringLiteral("faces/%1/%2/%3.jpg").arg(hash.mid(0, 2), hash.mid(2, 2), hash)));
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
