#include "namefold.h"

#include <array>
#include <cstring>

namespace chitra {

namespace {

// Letters without a decomposition, as they are typed on a keyboard that lacks them, and the forms of a sign.
const char *plainForm(char16_t c) {
    switch (c) {
    case u'ß': return "ss";
    case u'æ': return "ae";
    case u'œ': return "oe";
    case u'þ': return "th";
    case u'ø': return "o";
    case u'ł': return "l";
    case u'đ': case u'ð': return "d";
    case u'ħ': return "h";
    case u'ı': return "i";
    case u'ŋ': return "n";
    case u'ŧ': return "t";
    case u'ə': return "a"; // Azerbaijani: Gədəbəy is Gadabay
    case u'`': case u'‘': case u'’': case u'ʻ': case u'ʼ': return "'";
    case u'‐': case u'‑': return "-";
    default: return nullptr;
    }
}

bool isAccent(QChar c) {
    return c.unicode() >= 0x300 && c.unicode() < 0x370;
}

// What a byte of a label is compared as.
constexpr char kApostrophe = '\'';
constexpr std::array<char, 256> kLabelBytes = [] {
    std::array<char, 256> bytes{};
    for (int c = 0; c < 256; ++c)
        bytes[size_t(c)] = c >= 'A' && c <= 'Z' ? char(c + ('a' - 'A')) : c == '-' ? ' ' : c == '`' ? kApostrophe : char(c);
    return bytes;
}();
char labelByte(char c) {
    return kLabelBytes[uchar(c)];
}
bool isGap(char c) {
    return c == ' ' || c == kApostrophe;
}

// Where the key ends that begins at `at` in the label; -1: it doesn't.
qsizetype endOfKey(QByteArrayView label, qsizetype at, QByteArrayView key) {
    for (const char wanted : key) {
        const qsizetype begin = at;
        if (wanted == ' ') { // for any signs between two words
            while (at < label.size() && isGap(labelByte(label[at])))
                ++at;
            if (at == begin)
                return -1;
            continue;
        }
        while (at < label.size() && labelByte(label[at]) == kApostrophe)
            ++at;
        if (at == label.size() || labelByte(label[at]) != wanted)
            return -1;
        ++at;
    }
    return at;
}

// Folded letters of the blocks that Latin names are written in: what fold() makes of each by itself, when that is ASCII.
struct FoldedLetters {
    using Letters = std::array<char, 4>; // up to three, and a 0
    static constexpr int kLatinEnd = 0x300, kMore = 0x1E00, kMoreEnd = 0x1F00, kSigns = 0x2010, kSignsEnd = 0x2020;
    std::array<Letters, kLatinEnd + (kMoreEnd - kMore) + (kSignsEnd - kSigns)> letters{};

    static int indexOf(char16_t c) {
        return c < kLatinEnd ? c
            : c >= kMore && c < kMoreEnd ? c - kMore + kLatinEnd
            : c >= kSigns && c < kSignsEnd ? c - kSigns + kLatinEnd + (kMoreEnd - kMore) : -1;
    }
    FoldedLetters() {
        for (int c = 0x80; c < kSignsEnd; ++c) {
            const int at = indexOf(char16_t(c));
            if (at < 0)
                continue;
            const QString folded = fold(QString(QChar(c)));
            if (folded.size() < 4 && std::all_of(folded.cbegin(), folded.cend(), [](QChar f) { return f.unicode() < 0x80; }))
                std::transform(folded.cbegin(), folded.cend(), letters[size_t(at)].begin(), [](QChar f) { return char(f.unicode()); });
        }
    }
};

} // namespace

QString fold(const QString &text) {
    const auto isPlain = [](QChar c) { return c.unicode() < 0x80 && c != QLatin1Char('`'); };
    if (std::all_of(text.cbegin(), text.cend(), isPlain))
        return text.simplified().toLower();
    QString out = text.normalized(QString::NormalizationForm_KD);
    out.removeIf(isAccent);
    out = out.normalized(QString::NormalizationForm_C).simplified().toCaseFolded();
    for (qsizetype i = 0; i < out.size(); ++i) {
        if (const char *plain = plainForm(out[i].unicode())) {
            const QLatin1String letters(plain);
            out.replace(i, 1, letters);
            i += letters.size() - 1;
        }
    }
    return out;
}

QString foldWords(const QString &text) {
    QString words = fold(text);
    return words.contains(QLatin1Char('-')) ? words.replace(QLatin1Char('-'), QLatin1Char(' ')).simplified() : words;
}

bool hasWordsStarting(const QString &name, const QString &typed) {
    for (qsizetype at = name.indexOf(typed); at >= 0; at = name.indexOf(typed, at + 1)) {
        if (at == 0 || name[at - 1] == QLatin1Char(' '))
            return true;
    }
    return false;
}

QString placeKey(const QString &name) {
    QString key = fold(name);
    const auto isSign = [](QChar c) { return c == QLatin1Char('-') || c == QLatin1Char('\''); };
    if (std::none_of(key.cbegin(), key.cend(), isSign))
        return key;
    std::replace_if(key.begin(), key.end(), isSign, QLatin1Char(' '));
    return key.simplified();
}

QByteArrayView foldedLabel(QByteArrayView name, FoldBuffer &buffer) {
    const char *odd = name.data(), *const end = odd + name.size();
    for (quint64 eight; end - odd >= 8; odd += 8) { // most names are ASCII
        std::memcpy(&eight, odd, 8);
        if (eight & 0x8080808080808080ull)
            break;
    }
    while (odd < end && uchar(*odd) < 0x80)
        ++odd;
    if (odd == end)
        return name;
    static const FoldedLetters folded;
    char *out = std::copy(name.data(), odd, buffer.text);
    for (const char *in = odd; in != end;) {
        const uchar c = uchar(*in);
        if (c < 0x80) {
            *out++ = *in++;
            continue;
        }
        const int bytes = c >= 0xF0 ? 4 : c >= 0xE0 ? 3 : 2;
        if (end - in < bytes)
            break;
        const auto next = [&](int i) { return uint(uchar(in[i]) & 0x3F); };
        const uint letter = bytes == 2 ? (uint(c & 0x1F) << 6) | next(1) : bytes == 3 ? (uint(c & 0x0F) << 12) | (next(1) << 6) | next(2) : 0;
        in += bytes;
        if (isAccent(QChar(char16_t(letter)))) // after a letter of these
            continue;
        const int at = FoldedLetters::indexOf(char16_t(letter));
        if (letter == 0 || at < 0 || folded.letters[size_t(at)][0] == 0) {
            buffer.spare = fold(QString::fromUtf8(name)).toUtf8();
            return buffer.spare;
        }
        for (const char *c = folded.letters[size_t(at)].data(); *c != 0; ++c)
            *out++ = *c;
    }
    return QByteArrayView(buffer.text, out - buffer.text);
}

int labelScore(QByteArrayView label, QByteArrayView key) {
    if (key.isEmpty())
        return -1;
    qsizetype first = 0;
    while (first < label.size() && isGap(labelByte(label[first])))
        ++first;
    // A letter in capitals or not; other signs that share the bit are told apart by endOfKey().
    const char begins = key[0] | 0x20;
    for (qsizetype at = first; at + key.size() <= label.size(); ++at) { // each byte of the key takes one or more
        if ((label[at] | 0x20) != begins)
            continue;
        qsizetype end = endOfKey(label, at, key);
        if (end < 0)
            continue;
        if (at > first)
            return 2;
        while (end < label.size() && isGap(labelByte(label[end])))
            ++end;
        return end == label.size() ? 0 : 1;
    }
    return -1;
}

std::optional<NearWord> nearWord(QStringView name, const QString &typed) {
    int most = typosAllowed(typed.size());
    if (most == 0)
        return std::nullopt;
    qsizetype best = -1;
    for (qsizetype at = 0; at < name.size() && most >= 0; ++at) {
        if (at > 0 && name[at - 1] != QLatin1Char(' '))
            continue;
        if (const int typos = typosIn(typed, name.sliced(at), most); typos >= 0) {
            best = at;
            most = typos - 1; // a later word has to be closer
        }
    }
    if (best < 0)
        return std::nullopt;
    const QStringView word = name.sliced(best);
    return NearWord{most + 1, word.first(word.indexOf(QLatin1Char(' ')) < 0 ? word.size() : word.indexOf(QLatin1Char(' '))).toString()};
}

int labelTypos(QByteArrayView label, QByteArrayView key, int most) {
    struct Rest {
        QByteArrayView text;
        qsizetype size() const { return text.size(); }
        char operator[](qsizetype i) const {
            const char c = labelByte(text[i]);
            return c == kApostrophe ? ' ' : c;
        }
    };
    int fewest = -1;
    if (key.size() < 2)
        return fewest;
    for (qsizetype at = 0; at + key.size() - most <= label.size(); ++at) {
        const char begins = label[at] | 0x20; // as typosIn() wants it, for most words of the map aren't like the key
        if ((begins != (key[0] | 0x20) && begins != (key[1] | 0x20)) || (at > 0 && !isGap(labelByte(label[at - 1]))))
            continue;
        if (const int typos = typosIn(key, Rest{label.sliced(at)}, most); typos >= 0 && (fewest < 0 || typos < fewest))
            fewest = most = typos;
    }
    return fewest;
}

} // namespace chitra
