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

void NavHistory::pruneAsset(const QString &compositeKey) {
    if (compositeKey.isEmpty())
        return;
    for (NavEntry &entry : m_entries) {
        if (entry.viewerAssets.isEmpty())
            continue;
        const QString curKey = (entry.viewerIndex >= 0 && entry.viewerIndex < entry.viewerAssets.size())
            ? entry.viewerAssets.at(entry.viewerIndex).compositeKey()
            : entry.viewer.key;
        bool removed = false;
        for (int i = entry.viewerAssets.size() - 1; i >= 0; --i) {
            if (entry.viewerAssets.at(i).compositeKey() == compositeKey) {
                entry.viewerAssets.removeAt(i);
                removed = true;
            }
        }
        if (!removed)
            continue;
        if (entry.viewerAssets.isEmpty()) {
            entry.viewerIndex = -1;
            entry.viewer = {};
            entry.viewerInGrid = false;
            continue;
        }
        int nextIdx = -1;
        if (!curKey.isEmpty() && curKey != compositeKey) {
            for (int i = 0; i < entry.viewerAssets.size(); ++i) {
                if (entry.viewerAssets.at(i).compositeKey() == curKey) {
                    nextIdx = i;
                    break;
                }
            }
        }
        entry.viewerIndex = (nextIdx >= 0) ? nextIdx : qBound(0, entry.viewerIndex, int(entry.viewerAssets.size()) - 1);
        const LightAsset &a = entry.viewerAssets.at(entry.viewerIndex);
        entry.viewer = AssetLocator{a.compositeKey(), a.localDay, a.captureEpochMs};
    }
}

} // namespace chitra
