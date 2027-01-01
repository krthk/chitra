#include "searchquery.h"

#include "datequery.h"
#include "translator.h"

#include <QCoreApplication>
#include <QDate>
#include <QHash>
#include <QMap>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <iterator>
#include <optional>
#include <tuple>

namespace chitra {

namespace {

constexpr int kFirstYear = 1900; // a smaller number is more likely part of a description
// Words: two whole dates and the one between them, in the language that needs most for them,
// "12 de septiembre de 2025 a 8 de noviembre de 2025".
constexpr qsizetype kLongestDate = 2 * 5 + 1;

struct Text {
    Q_DECLARE_TR_FUNCTIONS(SearchQuery)
};


// Of words by nameWord().
QString joinedKey(const QStringList &words) {
    const QString key = words.join(QLatin1Char(' '));
    return key.contains(QLatin1Char('-')) ? foldWords(key) : key;
}

QString nameKey(const QStringList &words) {
    QStringList folded;
    for (const QString &word : words)
        folded << nameWord(word);
    return joinedKey(folded);
}

// As relativeDates() has them: l’année and l'année are one word.
QString relativeKey(QString key) {
    return key.replace(QChar(0x2019), QLatin1Char('\''));
}

// Written without spaces between words.
bool isUnspaced(const QString &text) {
    return std::any_of(text.cbegin(), text.cend(), [](QChar c) {
        return c.script() == QChar::Script_Han || c.script() == QChar::Script_Hiragana || c.script() == QChar::Script_Katakana;
    });
}

// Words that only join the chips ("Anna and Ben in 2021"), in the languages Chitra speaks:
// left alone, they describe nothing.
const QSet<QString> &joiningWords() {
    static const QSet<QString> words = [] {
        const auto list = QStringLiteral(
            "and with in from near around on at to of or & + , ; - "
            "und mit im am von aus et avec en de du des le la les y con del e com em do da della di nel "
            "met van uit og med i fra af \u0438 \u0441 \u0432 \u0438\u0437 "
            "\u0648 \u0645\u0639 \u0641\u064a \u0645\u0646 \u0914\u0930 \u0915\u0947 \u0938\u093e\u0925 \u092e\u0947\u0902 "
            "\u3068 \u306e \u3067 \u548c \u4e0e \u8207 \u7684 \u5728 \uc640 \uacfc \uc758").split(QLatin1Char(' '));
        return QSet<QString>(list.cbegin(), list.cend());
    }();
    return words;
}

// Prepositions that introduce a place ("photos in Monterey", "from San Jose"), in the languages Chitra speaks.
const QSet<QString> &placePrepositions() {
    static const QSet<QString> words = [] {
        const auto list = QStringLiteral(
            "in from near around at to "
            "im am von aus en de du au aux da di nel nella em no na i fra "
            "\u0432 \u0438\u0437 \u0641\u064a \u0645\u0646 \u092e\u0947\u0902 \u0938\u0947 \u3067 \u5728")
            .split(QLatin1Char(' '));
        return QSet<QString>(list.cbegin(), list.cend());
    }();
    return words;
}

const QSet<QString> &placeDeterminers() {
    static const QSet<QString> words{QStringLiteral("the"), QStringLiteral("our"), QStringLiteral("my"), QStringLiteral("a")};
    return words;
}

const QSet<QString> &travelWords() {
    static const QSet<QString> words{QStringLiteral("trip"), QStringLiteral("trips"), QStringLiteral("vacation"),
                                     QStringLiteral("vacations"), QStringLiteral("holiday"), QStringLiteral("holidays"),
                                     QStringLiteral("visit"), QStringLiteral("visits")};
    return words;
}

bool needsContext(const SearchChip &chip) {
    // Towns (#744) frequently collide with ordinary descriptive words ("orange", "marina",
    // "temple", "mountain view"): only read them as Place chips by default when the query
    // context says so; otherwise keep them as plain text with the Place chip one turn away.
    // One that no photo is named after (#894) isn't read so by itself at all.
    return chip.kind == SearchChip::Place && (chip.id == SearchChip::kTown || chip.isNearTown());
}

bool joins(const QString &word) {
    const QString folded = fold(word);
    return joiningWords().contains(folded) || placePrepositions().contains(folded);
}

// Where a quoted part was: the words before and after it don't belong together.
constexpr QLatin1String kBreak("\n");

DateQuery readDate(QString text, const QLocale &locale, int thisYear) {
    // A month or day as ISO 8601 writes it ("9999-12", "1850-01-31") is a date whatever its year: what a date chip
    // turns back into (dateChip()), also of a camera's clock in 9999. A year alone keeps to the years photos have.
    static const QRegularExpression isoDay(QStringLiteral("^\\d{4}-\\d{1,2}(?:-\\d{1,2})?$"));
    const bool iso = isoDay.match(text).hasMatch();
    // 2021年6月14日 and 2021년 6월, then "junio de 2021".
    static const QRegularExpression eastAsian(
        QStringLiteral("^(\\d{4})\\s*[\u5e74\ub144](?:\\s*(\\d{1,2})\\s*[\u6708\uc6d4](?:\\s*(\\d{1,2})\\s*[\u65e5\u53f7\u865f\uc77c])?)?$"));
    if (const auto match = eastAsian.match(text); match.hasMatch()) {
        text = match.captured(1);
        for (int i = 2; i <= match.lastCapturedIndex(); ++i)
            text += QLatin1Char('-') + match.captured(i);
    } else {
        QStringList words = text.split(QLatin1Char(' '));
        for (qsizetype i = words.size() - 2; i > 0; --i) {
            const QString word = fold(words[i]);
            if (word == QLatin1String("de") || word == QLatin1String("of") || word == QLatin1String("del"))
                words.removeAt(i);
        }
        // What the language writes after a year, as the app shows dates: Russian's "2025 г.".
        static const QRegularExpression afterYear(QStringLiteral("y+\\s*'([^']+)'(\\.?)"), QRegularExpression::UseUnicodePropertiesOption);
        if (const auto after = afterYear.match(locale.dateFormat(QLocale::LongFormat)); after.hasMatch() && words.size() > 1
            && fold(words.last()) == fold(after.captured(1) + after.captured(2)))
            words.removeLast();
        text = words.join(QLatin1Char(' '));
        while (text.endsWith(QLatin1Char(',')) || text.endsWith(QLatin1Char('.')) || text.endsWith(QLatin1Char(';')))
            text.chop(1);
    }
    const DateQuery query = parseDateQuery(text, locale);
    return query.isValid() && (iso || (query.year >= kFirstYear && query.year <= thisYear + 1)) ? query : DateQuery{};
}

// A day, month or year, or a stretch from one to another: "sep – nov 2025", "2019 to 2021".
std::optional<SearchChip> readDates(const QString &text, const QLocale &locale, int thisYear) {
    if (const DateQuery one = readDate(text, locale, thisYear); one.isValid())
        return SearchChip{SearchChip::Date, describeDateQuery(one, locale), {}, {}, one.firstLocalDay(), one.lastLocalDay()};
    // Two years joined by a hyphen: "2023-2025" (one with a month, "2023-11", was read above).
    static const QRegularExpression yearToYear(QStringLiteral("^(\\d{4})\\s*-\\s*(\\d{4})$"), QRegularExpression::UseUnicodePropertiesOption);
    if (const auto match = yearToYear.match(text); match.hasMatch()) {
        const DateQuery start = readDate(match.captured(1), locale, thisYear), end = readDate(match.captured(2), locale, thisYear);
        if (!start.isValid() || !end.isValid())
            return std::nullopt;
        return dateChip(std::min(start.firstLocalDay(), end.firstLocalDay()), std::max(start.lastLocalDay(), end.lastLocalDay()), locale);
    }
    // What joins the ends: one of these, once.
    QStringList joints{QStringLiteral("\u2013"), QStringLiteral("\u2014"), QStringLiteral(".."), QStringLiteral(" - "), QStringLiteral(" to ")};
    const QString to = Text::tr("to", "between two dates in a search");
    const bool spaced = std::any_of(to.cbegin(), to.cend(), [](QChar c) { return c.isLetter(); }) && !isUnspaced(to);
    if (to != QLatin1String("to"))
        joints << (spaced ? QLatin1Char(' ') + to + QLatin1Char(' ') : to);
    qsizetype at = -1, length = 0;
    for (const QString &joint : std::as_const(joints)) {
        const qsizetype found = text.indexOf(joint, 0, Qt::CaseInsensitive);
        if (found < 0)
            continue;
        if (at >= 0 || text.indexOf(joint, found + 1, Qt::CaseInsensitive) >= 0)
            return std::nullopt;
        at = found;
        length = joint.size();
    }
    if (at <= 0)
        return std::nullopt;
    const QString left = text.left(at).trimmed(), right = text.mid(at + length).trimmed();
    if (left.isEmpty() || right.isEmpty())
        return std::nullopt;
    DateQuery start = readDate(left, locale, thisYear), end = readDate(right, locale, thisYear);
    // A year in front, and how it is written there: "2025年", "2025년 ", "2025 ".
    static const QRegularExpression leadingYear(QStringLiteral("^\\d{4}(\\s*[\u5e74\ub144]?\\s*)"), QRegularExpression::UseUnicodePropertiesOption);
    if (!start.isValid() && end.isValid()) {
        // The first end has the year of the second: "sep – nov 2025", or "dec – jan 2026" the one before; in front, as
        // the second has it, where a sign says it is the year: "9月12日 – 2025年11月8日".
        const auto lead = leadingYear.match(right);
        const bool marked = lead.hasMatch() && !lead.captured(1).trimmed().isEmpty();
        const auto inYear = [&](int year) {
            return readDate(marked ? QString::number(year) + lead.captured(1) + left : left + QLatin1Char(' ') + QString::number(year),
                            locale, thisYear);
        };
        start = inYear(end.year);
        if (!start.isValid() || start.firstLocalDay() > end.lastLocalDay()) // or a leap day: "feb 29 – jan 2025"
            start = inYear(end.year - 1);
    } else if (start.isValid() && !end.isValid()) {
        // The second has the year of the first, where the year comes first: "2025年9月 – 11月", "2025 sep – nov"; or else
        // "sep 2025 – nov". "2025年12月 – 1月" ends in the year after.
        const auto lead = leadingYear.match(left);
        const auto inYear = [&](int year) {
            return readDate(lead.hasMatch() ? QString::number(year) + lead.captured(1) + right : right + QLatin1Char(' ') + QString::number(year),
                            locale, thisYear);
        };
        end = inYear(start.year);
        if (!end.isValid() || end.lastLocalDay() < start.firstLocalDay()) // or a leap day: "dec 2023 – feb 29"
            end = inYear(start.year + 1);
    }
    if (!start.isValid() || !end.isValid())
        return std::nullopt;
    // Either way round.
    return dateChip(std::min(start.firstLocalDay(), end.firstLocalDay()), std::max(start.lastLocalDay(), end.lastLocalDay()), locale);
}

// "yesterday" and the like: the days they mean on `today`, by each way the app's language and English have to say
// them. A week begins as it does where the user lives.
struct RelativeDate {
    QString words; // as the language writes it
    QDate first, last;
};
QHash<QString, RelativeDate> relativeDates(const QDate &today, const QLocale &locale) {
    const QDate week = today.addDays(-((today.dayOfWeek() - locale.firstDayOfWeek() + 7) % 7));
    const QDate month(today.year(), today.month(), 1), year(today.year(), 1, 1);
    const std::tuple<const char *, QString, QDate, QDate> all[] = {
        // Translators: every usual way to write it, with commas between them.
        {"today", Text::tr("today", "typed in a search"), today, today},
        {"yesterday", Text::tr("yesterday", "typed in a search"), today.addDays(-1), today.addDays(-1)},
        {"this week", Text::tr("this week", "typed in a search"), week, week.addDays(6)},
        {"last week", Text::tr("last week", "typed in a search"), week.addDays(-7), week.addDays(-1)},
        {"this month", Text::tr("this month", "typed in a search"), month, month.addMonths(1).addDays(-1)},
        {"last month", Text::tr("last month", "typed in a search"), month.addMonths(-1), month.addDays(-1)},
        {"this year", Text::tr("this year", "typed in a search"), year, year.addYears(1).addDays(-1)},
        {"last year", Text::tr("last year", "typed in a search"), year.addYears(-1), year.addDays(-1)},
    };
    QHash<QString, RelativeDate> dates;
    for (const auto &[english, translated, first, last] : all) {
        for (const QString &way : (translated + QLatin1Char(',') + QLatin1String(english)).split(QLatin1Char(','), Qt::SkipEmptyParts))
            dates.insert(relativeKey(nameKey(way.simplified().split(QLatin1Char(' ')))), {way.simplified(), first, last});
    }
    return dates;
}

// Which group of the bar a chip is in, in its order.
int groupOf(SearchChip::Kind kind) {
    switch (kind) {
    case SearchChip::Similar:
        return 0;
    case SearchChip::Person:
        return 1;
    case SearchChip::Place:
        return 2;
    case SearchChip::Date:
        return 3;
    case SearchChip::Album:
    case SearchChip::MediaType:
    case SearchChip::Camera:
        return 4;
    case SearchChip::FileName: // side by side, as a photo with any of them is found
        return 5;
    case SearchChip::Words:
        break;
    }
    return 6;
}

// Whether this ends as the files of photos and videos do.
bool endsAsFile(const QString &name) {
    static const QRegularExpression ending(
        QStringLiteral(".\\.(?:heic|heif|jpe?g|png|gif|webp|avif|jxl|jp2|j2k|jpf|jpx|tiff?|bmp|psd|dng|cr[23]|nef|arw|raf|orf|rw2"
                       "|mov|mp4|m4v|avi|3gp)$"),
        QRegularExpression::CaseInsensitiveOption);
    return ending.match(name).hasMatch();
}

// The file name that a word is, or nothing (#929). By its shape alone: it ends as photos and videos do, or is what cameras
// and apps call them: IMG_1234, DSC01234, IMG-20240101-WA0001. Not "nye2019".
QString fileNameOf(QString word) {
    static const QRegularExpression shape(
        QStringLiteral("^(?:(?=.*\\d).*_.*"
                       "|[a-z]{1,4}-?(?!(?:19|20)\\d\\d$)\\d{4,}(?:-[a-z\\d-]+)?)$"),
        QRegularExpression::CaseInsensitiveOption);
    while (word.endsWith(QLatin1Char(',')) || word.endsWith(QLatin1Char(';')))
        word.chop(1);
    return endsAsFile(word) || shape.match(word).hasMatch() ? word : QString();
}

struct Token {
    explicit Token(const QString &word)
        : text(word), key(nameWord(word)), digit(std::any_of(word.cbegin(), word.cend(), [](QChar c) { return c.isDigit(); })),
          taken(word == kBreak) {}
    QString text;
    QString key;
    bool digit;
    bool taken; // by a chip, or kept as plain text
    bool plain = false;
};

// Whether the words from `from` are meant as a place's name: a travel word follows, or a preposition that introduces
// a place precedes and the phrase ends with them; or there is nothing `alone` doesn't allow beside them. `ends`: a
// chip or quoted words stand there.
bool meantAsPlace(const QVector<Token> &tokens, const QVector<bool> &ends, qsizetype from, qsizetype count, bool alone) {
    if (alone)
        return true;
    const qsizetype after = from + count;
    if (after < tokens.size() && travelWords().contains(tokens[after].key))
        return true;
    const auto endsPhrase = [&] {
        if (after >= tokens.size())
            return true;
        const QString last = tokens[after - 1].text;
        return last.endsWith(QLatin1Char(',')) || last.endsWith(QLatin1Char(';')) || ends[after] || joins(tokens[after].text);
    };
    if (from > 0 && endsPhrase()) {
        const QString prev = fold(tokens[from - 1].text);
        if (placePrepositions().contains(prev))
            return true;
        if (from > 1 && placeDeterminers().contains(prev) && placePrepositions().contains(fold(tokens[from - 2].text)))
            return true;
    }
    return false;
}

} // namespace

QString nameWord(const QString &token) {
    QString word = fold(token);
    while (!word.isEmpty() && word.back().isPunct())
        word.chop(1);
    while (!word.isEmpty() && word.front().isPunct())
        word.remove(0, 1);
    if (word.endsWith(QStringLiteral("'s")))
        word.chop(2);
    return word;
}

void groupChips(QVector<SearchChip> *chips) {
    std::stable_sort(chips->begin(), chips->end(), [](const SearchChip &a, const SearchChip &b) { return groupOf(a.kind) < groupOf(b.kind); });
}

SearchChip dateChip(int firstDay, int lastDay, const QLocale &locale) {
    if (firstDay > lastDay)
        std::swap(firstDay, lastDay);
    const QDate first(firstDay / 10000, firstDay / 100 % 100, firstDay % 100), last(lastDay / 10000, lastDay / 100 % 100, lastDay % 100);
    // The largest of a year, a month and a day that both ends fit.
    const bool years = first.month() == 1 && first.day() == 1 && last.month() == 12 && last.day() == 31;
    const bool months = first.day() == 1 && last.day() == last.daysInMonth();
    const auto end = [&](QDate day) {
        return years ? DateQuery{DateQuery::Year, day.year()} : months ? DateQuery{DateQuery::Month, day.year(), day.month()}
                                                                       : DateQuery{DateQuery::Day, day.year(), day.month(), day.day()};
    };
    // What it turns back into, as readDate() reads it: years as such, but one it wouldn't read as a year (a camera's
    // clock in 9999) as its months.
    const bool typedYears = years && first.year() >= kFirstYear && last.year() <= QDate::currentDate().year() + 1;
    const auto typed = [&](QDate day) {
        return typedYears ? QString::number(day.year())
            : years || months ? QString::asprintf("%04d-%02d", day.year(), day.month())
                              : QString::asprintf("%04d-%02d-%02d", day.year(), day.month(), day.day());
    };
    const DateQuery from = end(first), to = end(last);
    const bool stretch = from.year != to.year || from.month != to.month || from.day != to.day;
    SearchChip chip{SearchChip::Date, describeDateQuery(from, locale), typed(first), {}, firstDay, lastDay};
    if (typed(first) != typed(last))
        chip.typed = typed(first) + QStringLiteral(" \u2013 ") + typed(last);
    if (stretch) {
        // Months and days with short names, and the year once where both ends share it: "Sep 12 – Nov 8, 2025".
        const bool oneYear = first.year() == last.year(), yearFirst = Translator::yearPrecedesMonth(locale);
        QString a, b;
        if (years) {
            a = describeDateQuery(from, locale);
            b = describeDateQuery(to, locale);
        } else if (months) {
            a = oneYear && !yearFirst ? locale.standaloneMonthName(first.month(), QLocale::ShortFormat) : Translator::formatYearMonth(locale, first);
            b = oneYear && yearFirst ? locale.standaloneMonthName(last.month(), QLocale::ShortFormat) : Translator::formatYearMonth(locale, last);
        } else {
            a = Translator::formatShortDay(locale, first, !oneYear || yearFirst);
            b = Translator::formatShortDay(locale, last, !oneYear || !yearFirst);
        }
        chip.label = Text::tr("%1 \u2013 %2").arg(a, b);
    }
    return chip;
}

SearchChip nearTownChip(const MapTown &town, const QString &where) {
    const QString name = where.isEmpty() ? town.name : town.name + QStringLiteral(", ") + where;
    return {SearchChip::Place, Text::tr("Near %1", "a town: photos taken around it").arg(name), town.name, {name}, 0, 0, SearchChip::kNearTown,
            {{}, town.lat, town.lon, town.reachKm}};
}

NearTowns::NearTowns(const QVector<Town> &towns) {
    std::vector<std::pair<QString, int>> keys; // each town's, and which it is
    keys.reserve(size_t(towns.size()));
    for (qsizetype i = 0; i < towns.size(); ++i) {
        const QStringList words = towns[i].town.name.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        const QString key = nameKey(words);
        if (key.trimmed().isEmpty())
            continue;
        m_longest = std::max(m_longest, key.count(QLatin1Char(' ')) + 1);
        keys.push_back({key, int(i)});
    }
    std::sort(keys.begin(), keys.end(), [&](const auto &a, const auto &b) {
        const double x = towns[a.second].town.reachKm, y = towns[b.second].town.reachKm;
        return a.first != b.first ? a.first < b.first : x != y ? x > y : a.second < b.second;
    });
    m_entries.reserve(keys.size());
    QHash<QString, int> wheres;
    for (const auto &[key, i] : keys) {
        const auto &[town, where] = towns[i];
        int place = -1;
        if (!where.isEmpty()) {
            place = wheres.value(where, int(m_wheres.size()));
            if (place == m_wheres.size()) {
                wheres.insert(where, place);
                m_wheres << where;
            }
        }
        m_keys += QLatin1Char('\n');
        m_entries.push_back({town.lat, town.lon, int(m_keys.size()), int(m_names.size()), float(town.reachKm), place});
        m_keys += key;
        m_names += town.name.toUtf8() + '\n';
    }
    m_keys += QLatin1Char('\n');
    m_keys.squeeze();
    m_names.squeeze();
}

QStringView NearTowns::keyOf(const Entry &entry) const {
    return QStringView(m_keys).sliced(entry.key, m_keys.indexOf(QLatin1Char('\n'), entry.key) - entry.key);
}

SearchChip NearTowns::chip(const Entry &entry) const {
    const QString name = QString::fromUtf8(QByteArrayView(m_names).sliced(entry.name, m_names.indexOf('\n', entry.name) - entry.name));
    return nearTownChip({name, entry.lat, entry.lon, double(entry.reachKm)}, entry.where < 0 ? QString() : m_wheres[entry.where]);
}

QVector<SearchChip> NearTowns::called(const QString &key) const {
    QVector<SearchChip> found;
    auto entry = std::lower_bound(m_entries.cbegin(), m_entries.cend(), key, [this](const Entry &one, const QString &wanted) { return keyOf(one) < wanted; });
    for (; entry != m_entries.cend() && keyOf(*entry) == key; ++entry)
        found << chip(*entry);
    return found;
}

QVector<SearchChip> NearTowns::starting(const QString &word, qsizetype most) const {
    std::vector<const Entry *> found;
    for (qsizetype at = word.isEmpty() ? -1 : m_keys.indexOf(word); at >= 0;) {
        if (const QChar before = m_keys[at - 1]; before != QLatin1Char('\n') && before != QLatin1Char(' ')) { // the text begins with a line break
            at = m_keys.indexOf(word, at + 1);
            continue;
        }
        const auto next = std::upper_bound(m_entries.cbegin(), m_entries.cend(), at, [](qsizetype place, const Entry &one) { return place < one.key; });
        found.push_back(&*std::prev(next));
        at = next == m_entries.cend() ? -1 : m_keys.indexOf(word, next->key); // each once
    }
    const auto end = found.begin() + std::min<qsizetype>(most, qsizetype(found.size()));
    std::partial_sort(found.begin(), end, found.end(), [](const Entry *a, const Entry *b) {
        return a->reachKm != b->reachKm ? a->reachKm > b->reachKm : a < b; // which is by name
    });
    QVector<SearchChip> chips;
    for (auto entry = found.begin(); entry != end; ++entry)
        chips << chip(**entry);
    return chips;
}

QVector<std::pair<SearchChip, QString>> NearTowns::nearly(const QString &word, qsizetype most) const {
    std::vector<std::pair<NearWord, const Entry *>> found;
    for (const Entry &entry : m_entries) {
        if (std::optional<NearWord> like = nearWord(keyOf(entry), word))
            found.push_back({std::move(*like), &entry});
    }
    std::stable_sort(found.begin(), found.end(), [](const auto &a, const auto &b) {
        return a.first.typos != b.first.typos ? a.first.typos < b.first.typos : a.second->reachKm > b.second->reachKm;
    });
    QVector<std::pair<SearchChip, QString>> chips;
    for (qsizetype i = 0; i < std::min<qsizetype>(most, qsizetype(found.size())); ++i)
        chips.append({chip(*found[size_t(i)].second), found[size_t(i)].first.word});
    return chips;
}

std::optional<SearchChip> NearTowns::at(const QString &name, double lat, double lon) const {
    for (const Entry &one : m_entries) {
        if (one.lat != lat || one.lon != lon)
            continue;
        if (const SearchChip found = chip(one); found.typed == name) // two towns can be in one spot
            return found;
    }
    return std::nullopt;
}

bool SearchNames::hasPlace(const QString &name) const {
    const QVector<SearchChip> found = meanings(nameKey(name.split(QLatin1Char(' '), Qt::SkipEmptyParts)));
    return std::any_of(found.cbegin(), found.cend(), [](const SearchChip &chip) { return chip.kind == SearchChip::Place; });
}

std::optional<SearchChip> SearchNames::place(int region) const {
    const auto found = m_places.constFind(region);
    return found == m_places.cend() ? std::nullopt : std::optional(*found);
}

std::optional<SearchChip> SearchNames::town(const QString &name) const {
    const auto found = m_towns.constFind(name);
    return found == m_towns.cend() ? std::nullopt : std::optional(*found);
}

bool SearchNames::anyStarts(const QString &word) const {
    if (word.isEmpty() || !m_near.starting(word, 1).isEmpty())
        return !word.isEmpty();
    return std::any_of(m_called.keyBegin(), m_called.keyEnd(), [&](const QString &key) { return hasWordsStarting(key, word); });
}

const SearchChip *SearchQuery::first(SearchChip::Kind kind) const {
    const auto found = std::find_if(chips.cbegin(), chips.cend(), [kind](const SearchChip &chip) { return chip.kind == kind; });
    return found == chips.cend() ? nullptr : &*found;
}

SearchQuery SearchQuery::settled() const {
    SearchQuery query = *this;
    if (std::any_of(chips.cbegin(), chips.cend(), [](const SearchChip &chip) { return chip.kind == SearchChip::Place && !chip.isNoLocation(); }))
        query.chips.removeIf([](const SearchChip &chip) { return chip.isNoLocation(); });
    if (!text.isEmpty())
        query.chips.removeIf([](const SearchChip &chip) { return chip.kind == SearchChip::Similar; });
    return query;
}

bool SearchQuery::isViewFilter() const {
    int kinds = 0;
    for (const SearchChip &chip : chips) {
        if (chip.kind != SearchChip::Date && chip.kind != SearchChip::MediaType)
            return false;
        kinds += chip.kind == SearchChip::MediaType && chip.id != SearchChip::kFavorites;
    }
    return text.isEmpty() && kinds <= 1;
}

void SearchNames::addUnspaced(const QString &name) {
    if (name.size() < 2 || name.contains(QLatin1Char(' ')) || !isUnspaced(name) || m_unspaced.contains(name))
        return;
    const auto shorter = std::find_if(m_unspaced.cbegin(), m_unspaced.cend(), [&](const QString &other) { return other.size() < name.size(); });
    m_unspaced.insert(shorter, name);
}

void SearchNames::addPerson(const QString &name) {
    const QString whole = name.simplified();
    const QStringList parts = whole.split(QLatin1Char(' '), Qt::SkipEmptyParts);
    if (parts.isEmpty())
        return;
    if (parts.size() > 1)
        add({whole}, {SearchChip::Person, whole, {}, {whole}});
    const QString first = nameWord(parts.first());
    // "The Smiths" and "Dr. Lee" don't go by their first word.
    static const QSet<QString> noFirstName{QStringLiteral("the"), QStringLiteral("my"), QStringLiteral("mr"),
                                           QStringLiteral("mrs"), QStringLiteral("ms"), QStringLiteral("dr")};
    if (first.isEmpty() || (parts.size() > 1 && (first.size() < 2 || noFirstName.contains(first))))
        return;
    const QString key = nameKey({parts.first()});
    m_longest = std::max(m_longest, key.count(QLatin1Char(' ')) + 1);
    QVector<SearchChip> &called = m_called[key];
    auto sharing = std::find_if(called.begin(), called.end(), [](const SearchChip &chip) { return chip.kind == SearchChip::Person; });
    if (sharing == called.end())
        sharing = called.insert(called.begin(), SearchChip{SearchChip::Person, parts.first(), {}, {}});
    else if (parts.size() == 1)
        sharing->label = whole;
    if (!sharing->names.contains(whole))
        sharing->names << whole;
    if (parts.size() == 1)
        addUnspaced(whole);
}

void SearchNames::add(const QStringList &names, const SearchChip &meaning) {
    for (const QString &name : names) {
        const QStringList parts = name.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        const QString key = nameKey(parts);
        if (key.trimmed().isEmpty()) // punctuation only, which stands between words
            continue;
        QVector<SearchChip> &called = m_called[key];
        const auto same = std::find_if(called.begin(), called.end(), [&](const SearchChip &chip) {
            return chip.kind == meaning.kind && (chip.kind == SearchChip::Album || chip.sameAs(meaning));
        });
        if (same == called.end())
            called << meaning;
        else if (meaning.kind == SearchChip::Album && same->names != meaning.names)
            same->names << meaning.names; // the title says no more than that it is one of these
        m_longest = std::max(m_longest, key.count(QLatin1Char(' ')) + 1);
        addUnspaced(name.simplified());
    }
    if (meaning.kind == SearchChip::Place && meaning.id == SearchChip::kTown)
        m_towns.insert(meaning.names.value(0), meaning);
    else if (meaning.kind == SearchChip::Place)
        m_places.insert(meaning.id, meaning);
}

QVector<SearchTurn> SearchReading::turned(int index, QVector<SearchTurn> turns) const {
    if (index < 0 || index >= parts.size())
        return turns;
    const Part &part = parts[index];
    turns.removeIf([&](const SearchTurn &turn) { return turn.words == part.words && turn.nth == part.nth; });
    const qsizetype next = (part.now + 1) % (part.meanings.size() + 1);
    if (next != part.initial) {
        if (next == part.meanings.size())
            turns << SearchTurn{part.words, part.nth, true, {}};
        else
            turns << SearchTurn{part.words, part.nth, false, part.meanings[next]};
    }
    return turns;
}

QStringList placeNamesIn(const QString &description) {
    constexpr qsizetype kLongestName = 8; // "Democratic Republic of the Congo", and then some
    QVector<Token> tokens;
    for (const QString &word : description.split(QLatin1Char(' '), Qt::SkipEmptyParts))
        tokens << Token(word);
    const QVector<bool> ends(tokens.size(), false);
    QStringList names;
    for (qsizetype count = std::min(kLongestName, tokens.size()); count > 0; --count) {
        for (qsizetype from = 0; from + count <= tokens.size(); ++from) {
            QStringList words;
            bool alone = true, says = false;
            for (qsizetype i = 0; i < tokens.size(); ++i) {
                if (i >= from && i < from + count) {
                    words << tokens[i].text;
                    says = says || !joins(tokens[i].text);
                } else {
                    alone = alone && joins(tokens[i].text);
                }
            }
            if (!says || !meantAsPlace(tokens, ends, from, count, alone))
                continue;
            QString name = words.join(QLatin1Char(' '));
            while (!name.isEmpty() && name.back().isPunct()) // as nameWord()
                name.chop(1);
            while (!name.isEmpty() && name.front().isPunct())
                name.remove(0, 1);
            names << name;
        }
    }
    return names;
}

SearchReading readSearch(const QString &typed, const QVector<SearchChip> &before, const SearchNames &names,
                         const QLocale &locale, const QDate &today, const QVector<SearchTurn> &turns) {
    SearchReading out;
    out.query.chips = before;
    QString text = typed.simplified();
    const QHash<QString, RelativeDate> relative = relativeDates(today, locale);

    // Quoted words first: nothing in them is a date or a name. With a file's ending they are one's name, which may have spaces.
    static const QRegularExpression quoted(QStringLiteral("[\"\u201c\u201d\u201e\u00ab\u00bb]([^\"\u201c\u201d\u201e\u00ab\u00bb]*)[\"\u201c\u201d\u201e\u00ab\u00bb]"));
    QVector<SearchChip> phrases; // for each break
    for (auto match = quoted.match(text); match.hasMatch(); match = quoted.match(text)) {
        const QString phrase = match.captured(1).simplified();
        const bool file = endsAsFile(phrase);
        phrases << SearchChip{file ? SearchChip::FileName : SearchChip::Words, phrase, QLatin1Char('"') + phrase + QLatin1Char('"'),
                              file ? QStringList{phrase} : QStringList()};
        text.replace(match.capturedStart(), match.capturedLength(), QStringLiteral(" %1 ").arg(kBreak));
    }

    // Set names and "yesterday" in scripts without spaces apart, but not in a file's name. Longest first, and no part of one is another's:
    // where each begins, and its length.
    QMap<qsizetype, qsizetype> apart;
    if (isUnspaced(text)) {
        QStringList known = names.unspaced();
        for (const RelativeDate &date : relative) {
            if (isUnspaced(date.words))
                known << date.words;
        }
        std::stable_sort(known.begin(), known.end(), [](const QString &a, const QString &b) { return a.size() > b.size(); });
        const auto inFileName = [&](qsizetype at) {
            const qsizetype begin = text.lastIndexOf(QLatin1Char(' '), at) + 1, end = text.indexOf(QLatin1Char(' '), at);
            return endsAsFile(text.mid(begin, end < 0 ? -1 : end - begin));
        };
        for (const QString &name : std::as_const(known)) {
            for (qsizetype at = text.indexOf(name, 0, Qt::CaseInsensitive); at >= 0; at = text.indexOf(name, at + name.size(), Qt::CaseInsensitive)) {
                const auto after = apart.lowerBound(at);
                const bool free = (after == apart.cend() || after.key() >= at + name.size())
                    && (after == apart.cbegin() || std::prev(after).key() + std::prev(after).value() <= at);
                if (free && !inFileName(at))
                    apart.insert(at, name.size());
            }
        }
    }
    for (auto it = apart.cend(); it != apart.cbegin();) { // from the end, so the places stay right
        --it;
        text.insert(it.key() + it.value(), QLatin1Char(' '));
        text.insert(it.key(), QLatin1Char(' '));
    }

    QVector<Token> tokens;
    for (const QString &word : text.split(QLatin1Char(' '), Qt::SkipEmptyParts))
        tokens << Token(word);

    const auto wordsAt = [&](qsizetype from, qsizetype count) {
        QStringList words;
        for (qsizetype k = from; k < from + count; ++k)
            words << tokens[k].text;
        return words.join(QLatin1Char(' '));
    };
    const auto standsAt = [&](const QStringList &words, qsizetype from) {
        for (qsizetype k = 0; k < words.size(); ++k) {
            if (tokens[from + k].text != words[k])
                return false;
        }
        return true;
    };
    const auto nthOf = [&](qsizetype from, qsizetype count) {
        const QStringList words = wordsAt(from, count).split(QLatin1Char(' '));
        int nth = 0;
        for (qsizetype i = 0; i < from; ++i)
            nth += standsAt(words, i);
        return nth;
    };
    bool dated = false; // one date at most
    const auto meaningsAt = [&](qsizetype from, qsizetype count) {
        QVector<SearchChip> meanings;
        QStringList keys;
        bool digit = false;
        for (qsizetype k = from; k < from + count; ++k) {
            keys << tokens[k].key;
            digit = digit || tokens[k].digit;
        }
        const QString words = wordsAt(from, count);
        if (!dated && digit && count <= kLongestDate) {
            if (const std::optional<SearchChip> date = readDates(words, locale, today.year()))
                meanings << *date;
        } else if (const auto date = relative.constFind(relativeKey(joinedKey(keys))); !dated && date != relative.cend()) {
            meanings << dateChip(date->first.year() * 10000 + date->first.month() * 100 + date->first.day(),
                                 date->last.year() * 10000 + date->last.month() * 100 + date->last.day(), locale);
        }
        meanings += names.meanings(joinedKey(keys));
        if (const QString file = count == 1 ? fileNameOf(words) : QString(); !file.isEmpty())
            meanings << SearchChip{SearchChip::FileName, file, {}, {file}};
        for (SearchChip &meaning : meanings)
            meaning.typed = words;
        return meanings;
    };
    struct Found {
        qsizetype from, count;
        SearchReading::Part part;
    };
    QVector<Found> found;
    const auto take = [&](qsizetype from, qsizetype count, bool plain) {
        for (qsizetype k = from; k < from + count; ++k) {
            tokens[k].taken = true;
            tokens[k].plain = plain;
        }
    };

    // Plain turns for non-town spans reserve their tokens first (so e.g. turning a year plain frees another date).
    // Plain turns for context-guarded towns are applied after town defaults are computed without overrides.
    for (const SearchTurn &turn : turns) {
        const QStringList words = turn.words.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        if (!turn.plain || words.isEmpty()) // nothing to keep as it is
            continue;
        int nth = 0;
        for (qsizetype i = 0; i + words.size() <= tokens.size(); ++i) {
            if (!standsAt(words, i) || nth++ != turn.nth)
                continue;
            const QVector<SearchChip> probe = meaningsAt(i, words.size());
            if (!probe.isEmpty() && needsContext(probe.first()))
                break; // handled after town defaults so one town's turn cannot alter another town's default
            if (std::none_of(tokens.cbegin() + i, tokens.cbegin() + i + words.size(), [](const Token &token) { return token.taken; })) {
                take(i, words.size(), true);
                found.append({i, words.size(), {turn.words, turn.nth, {}, 0, 0}});
            }
            break;
        }
    }

    // Track non-town chips (plus quote placeholders) separately from provisional town candidates so
    // unresolved adjacent towns never act as phrase boundaries for each other.
    QVector<bool> fixedTaken(tokens.size(), false);
    QVector<bool> townSpan(tokens.size(), false);
    for (qsizetype i = 0; i < tokens.size(); ++i) {
        if (tokens[i].text == kBreak)
            fixedTaken[i] = true;
    }

    // Longest first, and within a length from the left.
    QVector<SearchChip> read;
    QVector<Found> candidates;
    for (qsizetype count = std::min(std::max(kLongestDate, names.longest()), tokens.size()); count > 0; --count) {
        for (qsizetype from = 0; from + count <= tokens.size(); ++from) {
            if (std::any_of(tokens.cbegin() + from, tokens.cbegin() + from + count, [](const Token &token) { return token.taken; }))
                continue;
            const QVector<SearchChip> meanings = meaningsAt(from, count);
            if (meanings.isEmpty() || meanings.first().isNearTown()) // the latter below
                continue;
            SearchReading::Part part{wordsAt(from, count), nthOf(from, count), meanings, 0, 0};
            if (needsContext(meanings.first())) {
                take(from, count, false); // reserve span against shorter sub-matches until context is checked
                for (qsizetype k = from; k < from + count; ++k)
                    townSpan[k] = true;
                candidates.append({from, count, part});
                continue;
            }
            for (const SearchTurn &turn : turns) {
                if (turn.plain || turn.words != part.words || turn.nth != part.nth)
                    continue;
                for (qsizetype i = 0; i < meanings.size(); ++i) {
                    if (meanings[i].sameAs(turn.meaning))
                        part.now = i;
                }
            }
            const SearchChip &meant = meanings[part.now];
            dated = dated || meant.kind == SearchChip::Date;
            read << meant;
            take(from, count, false);
            for (qsizetype k = from; k < from + count; ++k)
                fixedTaken[k] = true;
            found.append({from, count, part});
        }
    }

    // Decide each town's pure default reading (independent of any town SearchTurn overrides and of
    // unresolved adjacent towns), then apply any explicit turn on top of that default.
    bool defaultChipOnly = true;
    for (qsizetype i = 0; i < tokens.size(); ++i) {
        if (fixedTaken[i] || townSpan[i])
            continue;
        if (!joins(tokens[i].text)) {
            defaultChipOnly = false;
            break;
        }
    }
    for (Found &one : candidates) {
        one.part.initial = meantAsPlace(tokens, fixedTaken, one.from, one.count, defaultChipOnly) ? 0 : one.part.meanings.size();
        one.part.now = one.part.initial;
        for (const SearchTurn &turn : turns) {
            if (turn.words != one.part.words || turn.nth != one.part.nth)
                continue;
            if (turn.plain) {
                one.part.now = one.part.meanings.size();
            } else {
                for (qsizetype i = 0; i < one.part.meanings.size(); ++i) {
                    if (one.part.meanings[i].sameAs(turn.meaning))
                        one.part.now = i;
                }
            }
        }
        if (one.part.now < one.part.meanings.size()) {
            read << one.part.meanings[one.part.now];
            take(one.from, one.count, false);
        } else {
            take(one.from, one.count, true);
        }
        found.append(one);
    }

    // What is left are words, and stays so: that a town near some photos has their name (#894) is another meaning of
    // them, which changes nothing about how the others are read. Not of words that only join.
    QVector<bool> hasMeaning(tokens.size(), false);
    for (qsizetype count = std::min(names.near().longest(), tokens.size()); count > 0; --count) {
        for (qsizetype from = 0; from + count <= tokens.size(); ++from) {
            bool free = true, says = false;
            for (qsizetype k = from; k < from + count; ++k) {
                const QString word = fold(tokens[k].text);
                free = free && !tokens[k].taken && !hasMeaning[k];
                says = says || (!joiningWords().contains(word) && !placePrepositions().contains(word));
            }
            const QVector<SearchChip> meanings = free && says ? meaningsAt(from, count) : QVector<SearchChip>();
            if (meanings.isEmpty())
                continue;
            Found one{from, count, {wordsAt(from, count), nthOf(from, count), meanings, meanings.size(), meanings.size()}};
            for (const SearchTurn &turn : turns) {
                for (qsizetype i = 0; !turn.plain && turn.words == one.part.words && turn.nth == one.part.nth && i < meanings.size(); ++i) {
                    if (meanings[i].sameAs(turn.meaning))
                        one.part.now = i;
                }
            }
            std::fill_n(hasMeaning.begin() + from, count, true);
            if (one.part.now < meanings.size()) {
                read << meanings[one.part.now];
                take(from, count, false);
            }
            found.append(one);
        }
    }

    dated = false; // a date made a plain word can be the date again, in place of another
    for (Found &one : found) {
        if (tokens[one.from].plain && one.part.meanings.isEmpty()) {
            one.part.meanings = meaningsAt(one.from, one.count);
            one.part.now = one.part.meanings.size();
        }
    }
    found.removeIf([](const Found &one) { return one.part.meanings.isEmpty(); });
    std::sort(found.begin(), found.end(), [](const Found &a, const Found &b) { return a.from < b.from; });

    // The chips: a new date in the place of the old, then names, then quoted words.
    QVector<SearchChip> &chips = out.query.chips;
    const auto isDate = [](const SearchChip &chip) { return chip.kind == SearchChip::Date; };
    if (const auto date = std::find_if(read.begin(), read.end(), isDate); date != read.end()) {
        if (const auto old = std::find_if(chips.begin(), chips.end(), isDate); old != chips.end())
            *old = *date;
        else
            chips << *date;
        read.erase(date);
    }
    const auto addOnce = [&](const SearchChip &chip) {
        if (std::none_of(chips.cbegin(), chips.cend(), [&](const SearchChip &other) { return other.sameAs(chip); }))
            chips << chip;
    };
    for (const SearchChip &chip : std::as_const(read))
        addOnce(chip);
    const auto says = [](const SearchChip &phrase) {
        return std::any_of(phrase.label.cbegin(), phrase.label.cend(), [](QChar c) { return c.isLetterOrNumber() || c.isSurrogate(); });
    };
    for (const SearchChip &phrase : std::as_const(phrases)) {
        if (says(phrase))
            addOnce(phrase);
    }

    // What is left describes the picture: nothing when only joining words remain between chips.
    QStringList words;
    bool meant = chips.isEmpty();
    for (const Token &token : std::as_const(tokens)) {
        if (token.taken && !token.plain)
            continue;
        words << token.text;
        meant = meant || token.plain || !joiningWords().contains(fold(token.text));
    }
    if (meant)
        out.query.text = words.join(QLatin1Char(' '));

    qsizetype phrase = 0, next = 0, described = -1;
    for (qsizetype at = 0; at < tokens.size(); ++at) {
        const bool begins = next < found.size() && found[next].from == at;
        if (tokens[at].text == kBreak) {
            const SearchChip &chip = phrases[phrase++];
            if (says(chip))
                out.pieces.append({chip, {}, -1});
        } else if (!tokens[at].taken || tokens[at].plain) {
            if (described < 0 && !out.query.text.isEmpty()) {
                described = out.pieces.size();
                out.pieces.append({std::nullopt, out.query.text, -1});
            }
            if (begins && described >= 0)
                out.pieces[described].part = int(next);
        } else if (begins) {
            out.pieces.append({found[next].part.meanings[found[next].part.now], {}, int(next)});
        }
        if (begins) {
            out.parts << found[next].part;
            ++next;
        }
    }
    return out;
}

} // namespace chitra
