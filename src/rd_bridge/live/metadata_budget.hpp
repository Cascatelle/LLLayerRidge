#pragma once

#include <algorithm>
#include <vector>

namespace horizon::rd::live {

// Reclaim a batch under pressure, so a stream of temporary descriptors does
// not turn every creation into a scan of the entire table.
template<class Map, class CanEvict, class OnErase>
bool makeMetadataRoom(Map& table, std::size_t limit, CanEvict canEvict, OnErase onErase) {
    if (table.size() < limit) return true;
    std::vector<typename Map::iterator> cold;
    for (auto it = table.begin(); it != table.end(); ++it)
        if (canEvict(it->second)) cold.push_back(it);
    if (cold.empty()) return false;
    const auto count = std::min(cold.size(), std::max<std::size_t>(1, limit / 8));
    if (count < cold.size()) std::nth_element(cold.begin(), cold.begin() + count, cold.end(),
        [](auto a, auto b) { return a->second.lastUse < b->second.lastUse; });
    for (std::size_t i = 0; i < count; ++i) {
        onErase(cold[i]->first);
        table.erase(cold[i]);
    }
    return true;
}

} // namespace horizon::rd::live
