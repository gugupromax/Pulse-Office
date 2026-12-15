#include "app_model.h"
#include <algorithm>
#include <array>

namespace pulse::app {

std::vector<int> DefaultSidebarOrder() {
    // Mirrors Explorer's navigation pane: the OneDrive accounts lead, the starred
    // root follows next to quick access, and the drive list sits near the bottom
    // ("This PC") with network locations below it. Ids, not positions: the masks
    // and menus key off them.
    return { static_cast<int>(SidebarSectionId::Cloud),
             static_cast<int>(SidebarSectionId::Starred),
             static_cast<int>(SidebarSectionId::SystemTools),
             static_cast<int>(SidebarSectionId::QuickAccess),
             static_cast<int>(SidebarSectionId::Workspaces),
             static_cast<int>(SidebarSectionId::SavedSearches),
             static_cast<int>(SidebarSectionId::Tags),
             static_cast<int>(SidebarSectionId::Drives),
             static_cast<int>(SidebarSectionId::Networks) };
}

std::vector<int> NormalizeSidebarOrder(const std::vector<int>& order) {
    std::vector<int> out;
    out.reserve(static_cast<size_t>(kSidebarSectionCount));
    std::array<bool, static_cast<size_t>(kSidebarSectionCount)> seen{};
    for (int id : order) {
        if (!IsSidebarSectionAvailable(id)) continue;
        if (seen[static_cast<size_t>(id)]) continue;
        seen[static_cast<size_t>(id)] = true;
        out.push_back(id);
    }
    if (out.empty()) return DefaultSidebarOrder();
    const bool had_system_tools = seen[static_cast<size_t>(SidebarSectionId::SystemTools)];
    for (int id = 0; id < kSidebarSectionCount; ++id) {
        if (IsSidebarSectionAvailable(id) && !seen[static_cast<size_t>(id)]) out.push_back(id);
    }
    if (!had_system_tools) {
        const auto anchor = std::find(out.begin(), out.end(), static_cast<int>(SidebarSectionId::Starred));
        const auto tools = std::find(out.begin(), out.end(), static_cast<int>(SidebarSectionId::SystemTools));
        if (anchor != out.end() && tools != out.end()) {
            ptrdiff_t index = std::distance(out.begin(), anchor);
            if (tools < anchor) --index;
            out.erase(tools);
            out.insert(out.begin() + index + 1, static_cast<int>(SidebarSectionId::SystemTools));
        }
    }
    return out;
}

} // namespace pulse::app
