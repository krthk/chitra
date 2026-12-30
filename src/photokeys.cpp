#include "photokeys.h"

#include <functional>

namespace chitra {

namespace {

size_t hashOf(std::string_view source, std::string_view id) {
    return std::hash<std::string_view>()(id) ^ (std::hash<std::string_view>()(source) << 1);
}

} // namespace

void PhotoKeys::add(std::string_view source, std::string_view id) {
    m_text.append(source);
    const size_t end = m_text.size();
    m_text.append(id);
    m_ends.push_back({end, m_text.size()});
}

std::string_view PhotoKeys::text(qsizetype part) const {
    const size_t at = size_t(part / 2);
    const size_t start = at == 0 ? 0 : m_ends[at - 1].id;
    const auto [source, id] = m_ends[at];
    return part % 2 == 0 ? std::string_view(m_text).substr(start, source - start) : std::string_view(m_text).substr(source, id - source);
}

std::string PhotoKeys::json() const {
    std::string out;
    out.reserve(size_t(size()) * 48 + 2);
    const auto quoted = [&out](std::string_view text) {
        out += '"';
        for (const char c : text) {
            if (c == '"' || c == '\\') {
                out += '\\';
                out += c;
            } else if (static_cast<unsigned char>(c) < 0x20) {
                static constexpr char hex[] = "0123456789abcdef";
                out += "\\u00";
                out += hex[c >> 4];
                out += hex[c & 15];
            } else {
                out += c;
            }
        }
        out += '"';
    };
    out += '[';
    for (qsizetype at = 0; at < size(); ++at) {
        out += at == 0 ? "[" : ",[";
        quoted(source(at));
        out += ',';
        quoted(id(at));
        out += ']';
    }
    out += ']';
    return out;
}

void PhotoKeys::index() {
    m_slots = table();
}

std::vector<qint32> PhotoKeys::table() const {
    size_t count = 16;
    while (count < m_ends.size() * 2)
        count *= 2;
    std::vector<qint32> out(count, -1);
    for (qsizetype at = 0; at < size(); ++at) {
        size_t slot = hashOf(source(at), id(at)) & (count - 1);
        while (out[slot] >= 0)
            slot = (slot + 1) & (count - 1);
        out[slot] = qint32(at);
    }
    return out;
}

qsizetype PhotoKeys::find(const std::vector<qint32> &table, std::string_view source, std::string_view id, qsizetype guess) const {
    if (guess < size() && this->id(guess) == id && this->source(guess) == source)
        return guess;
    const size_t mask = table.size() - 1;
    for (size_t slot = hashOf(source, id) & mask; table[slot] >= 0; slot = (slot + 1) & mask) {
        const qsizetype at = table[slot];
        if (this->id(at) == id && this->source(at) == source)
            return at;
    }
    return -1;
}

} // namespace chitra
