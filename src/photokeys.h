// Many photos' keys (source_id, asset_id) in one buffer, and a hash table to find one among them.

#pragma once

#include <QtGlobal>

#include <string>
#include <string_view>
#include <vector>

namespace chitra {

// The photos a ranking is held to, or a search found. A library can have 300,000 of them, so their keys share one buffer.
class PhotoKeys {
public:
    void add(std::string_view source, std::string_view id);
    qsizetype size() const { return qsizetype(m_ends.size()); }
    std::string_view source(qsizetype at) const { return text(2 * at); }
    std::string_view id(qsizetype at) const { return text(2 * at + 1); }
    // As SQLite's json_each() reads them: [["source_id","asset_id"],...]. Written directly, so that a search's read of
    // 174,000 photos spends 7 ms on it rather than 100 with QJsonDocument (#864), and nothing is kept between reads.
    std::string json() const;
    // Its position, -1: not one of them. index() first, and again after more were added. The guess is
    // looked at first: the worker goes by date too, so it is mostly the one after the last.
    void index();
    qsizetype find(std::string_view source, std::string_view id, qsizetype guess = 0) const { return find(m_slots, source, id, guess); }

    // A table of its own, for keys that are shared and no longer change: built where they're looked up, and gone
    // after, so the keys a search keeps in its history hold none.
    class Lookup {
    public:
        explicit Lookup(const PhotoKeys &keys) : m_keys(keys), m_slots(keys.table()) {}
        qsizetype find(std::string_view source, std::string_view id, qsizetype guess = 0) const {
            return m_keys.find(m_slots, source, id, guess);
        }

    private:
        const PhotoKeys &m_keys;
        std::vector<qint32> m_slots;
    };

private:
    struct Ends {
        size_t source, id;
    };
    std::string_view text(qsizetype part) const;
    std::vector<qint32> table() const;
    qsizetype find(const std::vector<qint32> &table, std::string_view source, std::string_view id, qsizetype guess) const;

    std::string m_text;
    std::vector<Ends> m_ends;
    std::vector<qint32> m_slots; // open addressing, a power of two; -1: free
};

} // namespace chitra
