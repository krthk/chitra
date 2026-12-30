// How names are compared: without case and accents, and with a typo.

#pragma once

#include <QByteArray>
#include <QByteArrayView>
#include <QString>
#include <QStringView>

#include <algorithm>
#include <optional>
#include <utility>

namespace chitra {

// Without regard to case, nor to accents: those on Latin, Greek and Cyrillic letters, as marks of other scripts
// (Hindi's vowels, Japanese's voiced sounds) make another word. A letter of its own is the one it is typed as without
// it: ø is o, ß is ss. Every form of an apostrophe is one, and so is that of a hyphen.
QString fold(const QString &text);

// The same with a space for each hyphen, which is typed as either: Jean-Luc is "jean luc".
QString foldWords(const QString &text);
// Whether a word of this name starts what is typed, one word or more. Both by foldWords().
bool hasWordsStarting(const QString &name, const QString &typed);

// A place's name, folded, with a space for its hyphens and apostrophes: Saint-Tropez is "saint tropez".
QString placeKey(const QString &name);

// A label's name as fold() has it, UTF-8, but maybe in capitals when it is ASCII: made in `buffer` when that isn't the
// name itself, or in `spare` when it isn't Latin. For the hundred thousands of the map, at each key.
struct FoldBuffer {
    char text[3 * 256]; // a name has at most 255 bytes, of which two become three letters at most
    QByteArray spare;
};
QByteArrayView foldedLabel(QByteArrayView name, FoldBuffer &buffer);

// How a foldedLabel() has a placeKey() in it: 0 it is the name, 1 the name starts with it, 2 it is inside, -1 not at
// all. An apostrophe can also be left out: "lihue" is Līhuʻe.
int labelScore(QByteArrayView label, QByteArrayView key);

// How many letters may be wrong in a word of so many; none in a short one, which too many others are like.
constexpr int typosAllowed(qsizetype letters) {
    return letters < 4 ? 0 : letters < 8 ? 1 : 2;
}

// How many letters are wrong, missing, too many or swapped with the next in what was typed, compared with the beginning
// of a name, as it may be unfinished; -1 for more than `most`. The first letter must be right, or swapped with the
// second. Both folded.
template <typename Typed, typename Name>
int typosIn(const Typed &typed, const Name &name, int most) {
    constexpr int kLongest = 40;
    const int n = int(typed.size()), m = int(std::min<qsizetype>(name.size(), n + most));
    if (n < 2 || n > kLongest || m < n - most || m < 2
        || (typed[0] != name[0] && (typed[0] != name[1] || typed[1] != name[0])))
        return -1;
    // Only the diagonals that `most` steps reach, with a step too many beside them.
    int rows[3][kLongest + 4];
    int *before = rows[0], *last = rows[1], *now = rows[2];
    for (int j = 0; j <= m; ++j)
        last[j] = j;
    for (int i = 1; i <= n; ++i) {
        const int from = std::max(1, i - most), to = std::min(m, i + most);
        int least = now[from - 1] = i <= most ? i : most + 1;
        for (int j = from; j <= to; ++j) {
            int steps = std::min({last[j - 1] + (typed[i - 1] != name[j - 1]), last[j] + 1, now[j - 1] + 1});
            if (i > 1 && j > 1 && typed[i - 1] == name[j - 2] && typed[i - 2] == name[j - 1])
                steps = std::min(steps, before[j - 2] + 1);
            now[j] = steps;
            least = std::min(least, steps);
        }
        now[to + 1] = most + 1;
        if (least > most)
            return -1;
        std::swap(before, last); // the row before `last` is overwritten next
        std::swap(last, now);
    }
    const int steps = *std::min_element(last + std::max(0, n - most), last + m + 1);
    return steps <= most ? steps : -1;
}

// The fewest typos in what was typed, compared with a name from any of its words on, and the word; none: more than
// typosAllowed(). Both folded.
struct NearWord {
    int typos = 0;
    QString word;
};
std::optional<NearWord> nearWord(QStringView name, const QString &typed);

// The fewest typos in a placeKey() compared with a foldedLabel() from any of its words on; -1: more than `most`.
int labelTypos(QByteArrayView label, QByteArrayView key, int most);

} // namespace chitra
