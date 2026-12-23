#include "searchquery.h"

#include "datequery.h"

#include <QHash>
#include <QMap>
#include <QRegularExpression>
#include <QSet>

#include <algorithm>
#include <iterator>
#include <optional>

namespace chitra {

namespace {

constexpr int kFirstYear = 1900; // a smaller number is more likely part of a description

struct Token {
    QString text;
    bool taken = false; // by a chip, or kept as plain text
    bool plain = false;
};

QString fold(const QString &text) {
    return text.normalized(QString::NormalizationForm_C).simplified().toCaseFolded();
}

// The word as names are compared: "Anna," and "Anna's" are Anna.
QString nameWord(const QString &token) {
    QString word = fold(token);
    while (!word.isEmpty() && word.back().isPunct())
        word.chop(1);
    while (!word.isEmpty() && word.front().isPunct())
        word.remove(0, 1);
    if (word.endsWith(QStringLiteral("'s")) || word.endsWith(QStringLiteral("\u2019s")))
        word.chop(2);
    return word;
}

QString nameKey(const QStringList &words) {
    QStringList folded;
    for (const QString &word : words)
        folded << nameWord(word);
    return folded.join(QLatin1Char(' '));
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
            "and with in from on at of or & + , ; - "
            "und mit im am von aus et avec en de du des le la les y con del e com em do da della di nel "
            "met van uit og med i fra af \u0438 \u0441 \u0432 \u0438\u0437 "
            "\u0648 \u0645\u0639 \u0641\u064a \u0645\u0646 \u0914\u0930 \u0915\u0947 \u0938\u093e\u0925 \u092e\u0947\u0902 "
            "\u3068 \u306e \u3067 \u548c \u4e0e \u8207 \u7684 \u5728 \uc640 \uacfc \uc758").split(QLatin1Char(' '));
        return QSet<QString>(list.cbegin(), list.cend());
    }();
    return words;
}

// Where a quoted part was: the words before and after it don't belong together.
constexpr QLatin1String kBreak("\n");

DateQuery readDate(QString text, const QLocale &locale, int thisYear) {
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
        text = words.join(QLatin1Char(' '));
        while (text.endsWith(QLatin1Char(',')) || text.endsWith(QLatin1Char('.')) || text.endsWith(QLatin1Char(';')))
            text.chop(1);
    }
    const DateQuery query = parseDateQuery(text, locale);
    return query.isValid() && query.year >= kFirstYear && query.year <= thisYear + 1 ? query : DateQuery{};
}

class Reader {
public:
    explicit Reader(const QString &text) {
        for (const QString &word : text.split(QLatin1Char(' '), Qt::SkipEmptyParts))
            m_tokens << Token{word, word == kBreak};
    }

    // Longest first, and within a length from the left: calls take(words) with every run of up
    // to `most` free words, which are gone when it returns true.
    template <typename Take> void scan(qsizetype most, Take take) {
        for (qsizetype n = std::min(most, m_tokens.size()); n > 0; --n) {
            for (qsizetype i = 0; i + n <= m_tokens.size(); ++i) {
                QStringList words;
                for (qsizetype k = i; k < i + n && !m_tokens[k].taken; ++k)
                    words << m_tokens[k].text;
                if (words.size() != n || !take(words))
                    continue;
                for (qsizetype k = i; k < i + n; ++k)
                    m_tokens[k].taken = true;
            }
        }
    }

    void keepPlain(const QString &phrase) {
        const QStringList words = phrase.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        for (qsizetype i = 0; !words.isEmpty() && i + words.size() <= m_tokens.size(); ++i) {
            const auto same = [&](qsizetype k) { return !m_tokens[i + k].taken && m_tokens[i + k].text == words[k]; };
            qsizetype k = 0;
            while (k < words.size() && same(k))
                ++k;
            if (k < words.size())
                continue;
            for (k = 0; k < words.size(); ++k)
                m_tokens[i + k].taken = m_tokens[i + k].plain = true;
            return;
        }
    }

    // What is left: nothing when chips were taken out and only joining words remain.
    QString rest(bool hasChips) const {
        QStringList words;
        bool meant = !hasChips;
        for (const Token &token : m_tokens) {
            if (token.taken && !token.plain)
                continue;
            words << token.text;
            meant = meant || token.plain || !joiningWords().contains(fold(token.text));
        }
        return meant ? words.join(QLatin1Char(' ')) : QString();
    }

private:
    QVector<Token> m_tokens;
};

} // namespace

const SearchChip *SearchQuery::date() const {
    for (const SearchChip &chip : chips) {
        if (chip.kind == SearchChip::Date)
            return &chip;
    }
    return nullptr;
}

SearchQuery parseSearch(const QString &typed, const QVector<SearchChip> &before, const QStringList &names,
                        const QLocale &locale, int thisYear, const QStringList &plain) {
    SearchQuery out;
    out.chips = before;
    QString text = typed.simplified();

    // Quoted words first: nothing in them is a date or a name.
    static const QRegularExpression quoted(QStringLiteral("[\"\u201c\u201d\u201e\u00ab\u00bb]([^\"\u201c\u201d\u201e\u00ab\u00bb]*)[\"\u201c\u201d\u201e\u00ab\u00bb]"));
    QVector<SearchChip> words;
    for (auto match = quoted.match(text); match.hasMatch(); match = quoted.match(text)) {
        const QString phrase = match.captured(1).simplified();
        if (std::any_of(phrase.cbegin(), phrase.cend(), [](QChar c) { return c.isLetterOrNumber() || c.isSurrogate(); }))
            words << SearchChip{SearchChip::Words, phrase, QLatin1Char('"') + phrase + QLatin1Char('"'), {}, 0, 0};
        text.replace(match.capturedStart(), match.capturedLength(), QStringLiteral(" %1 ").arg(kBreak));
    }

    // Each name by what it can be called: whole, or by a first name, which several can share.
    struct Called {
        QString label;
        QStringList people;
    };
    QHash<QString, Called> called;
    qsizetype longest = 1;
    QStringList unspaced;
    for (const QString &name : names) {
        const QString whole = name.simplified();
        const QStringList parts = whole.split(QLatin1Char(' '), Qt::SkipEmptyParts);
        if (parts.isEmpty())
            continue;
        longest = std::max(longest, parts.size());
        if (parts.size() > 1)
            called[nameKey(parts)] = {whole, {whole}};
        const QString first = nameWord(parts.first());
        // "The Smiths" and "Dr. Lee" don't go by their first word.
        static const QSet<QString> noFirstName{QStringLiteral("the"), QStringLiteral("my"), QStringLiteral("mr"),
                                               QStringLiteral("mrs"), QStringLiteral("ms"), QStringLiteral("dr")};
        if (first.isEmpty() || (parts.size() > 1 && (first.size() < 2 || noFirstName.contains(first))))
            continue;
        Called &sharing = called[first];
        if (sharing.label.isEmpty() || parts.size() == 1)
            sharing.label = parts.first();
        if (!sharing.people.contains(whole))
            sharing.people << whole;
        if (parts.size() == 1 && whole.size() > 1 && isUnspaced(whole))
            unspaced << whole;
    }
    // Such a name can be anywhere in a run of characters: set it apart.
    std::sort(unspaced.begin(), unspaced.end(), [](const QString &a, const QString &b) { return a.size() > b.size(); });
    // Longest first, and no part of one is another's: where each begins, and its length.
    QMap<qsizetype, qsizetype> apart;
    for (const QString &name : std::as_const(unspaced)) {
        for (qsizetype at = text.indexOf(name); at >= 0; at = text.indexOf(name, at + name.size())) {
            const auto after = apart.lowerBound(at);
            const bool free = (after == apart.cend() || after.key() >= at + name.size())
                && (after == apart.cbegin() || std::prev(after).key() + std::prev(after).value() <= at);
            if (free)
                apart.insert(at, name.size());
        }
    }
    for (auto it = apart.cend(); it != apart.cbegin();) { // from the end, so the places stay right
        --it;
        text.insert(it.key() + it.value(), QLatin1Char(' '));
        text.insert(it.key(), QLatin1Char(' '));
    }

    Reader reader(text);
    for (const QString &phrase : plain)
        reader.keepPlain(phrase);

    std::optional<SearchChip> date;
    reader.scan(5, [&](const QStringList &run) {
        const QString text = run.join(QLatin1Char(' '));
        const DateQuery query = date ? DateQuery{} : readDate(text, locale, thisYear);
        if (!query.isValid())
            return false;
        date = SearchChip{SearchChip::Date, describeDateQuery(query, locale), text, {}, query.firstLocalDay(), query.lastLocalDay()};
        return true;
    });
    if (date) {
        const auto old = std::find_if(out.chips.begin(), out.chips.end(), [](const SearchChip &chip) { return chip.kind == SearchChip::Date; });
        if (old != out.chips.end())
            *old = *date;
        else
            out.chips << *date;
    }
    reader.scan(longest, [&](const QStringList &run) {
        const auto found = called.constFind(nameKey(run));
        if (found == called.constEnd())
            return false;
        const auto same = [&](const SearchChip &chip) { return chip.kind == SearchChip::Person && chip.names == found->people; };
        if (std::none_of(out.chips.cbegin(), out.chips.cend(), same))
            out.chips << SearchChip{SearchChip::Person, found->label, run.join(QLatin1Char(' ')), found->people, 0, 0};
        return true;
    });
    for (const SearchChip &chip : std::as_const(words)) {
        const auto same = [&](const SearchChip &other) { return other.kind == SearchChip::Words && other.label == chip.label; };
        if (std::none_of(out.chips.cbegin(), out.chips.cend(), same))
            out.chips << chip;
    }
    out.text = reader.rest(!out.chips.isEmpty());
    return out;
}

} // namespace chitra
