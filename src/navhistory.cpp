#include "navhistory.h"

namespace chitra {

void NavHistory::storeCurrent(NavEntry leaving) {
    if (m_index < 0) {
        m_entries = {std::move(leaving)};
        m_index = 0;
        return;
    }
    // How the place was reached stays with it; only where the user is in it changes.
    leaving.jump = m_entries.at(m_index).jump;
    m_entries[m_index] = std::move(leaving);
}

void NavHistory::navigate(NavEntry leaving, NavEntry arriving) {
    storeCurrent(std::move(leaving));
    m_entries.resize(m_index + 1);
    m_entries.push_back(std::move(arriving));
    m_index = int(m_entries.size()) - 1;
    if (m_entries.size() > kMaxEntries) {
        m_entries.remove(0, int(m_entries.size()) - kMaxEntries);
        m_index = int(m_entries.size()) - 1;
    }
}

std::optional<NavEntry> NavHistory::back(NavEntry leaving) {
    if (!canGoBack())
        return std::nullopt;
    storeCurrent(std::move(leaving));
    return m_entries.at(--m_index);
}

std::optional<NavEntry> NavHistory::forward(NavEntry leaving) {
    if (!canGoForward())
        return std::nullopt;
    storeCurrent(std::move(leaving));
    return m_entries.at(++m_index);
}

} // namespace chitra
