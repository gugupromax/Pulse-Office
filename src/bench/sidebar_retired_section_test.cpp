#include "../app/app_model.h"
#include <algorithm>
#include <cstdio>
#include <set>

int main() {
    using namespace pulse::app;
    int failed = 0;
    const auto check = [&](bool ok, const char* label) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", label);
        if (!ok) ++failed;
    };
    const auto normal = DefaultSidebarOrder();
    check(normal.size() == 9 && std::find(normal.begin(), normal.end(), 8) == normal.end(),
        "default order contains nine active sections and no retired slot");
    check(static_cast<int>(SidebarSectionId::SystemTools) == 9 && !IsSidebarSectionAvailable(8),
        "system-tools id and persisted mask positions remain stable");
    const auto old = NormalizeSidebarOrder({0,1,2,3,4,5,6,7,8});
    check(old.size() == 9 && std::find(old.begin(), old.end(), 8) == old.end() &&
        std::count(old.begin(), old.end(), 9) == 1,
        "legacy order ignores retired slot and includes system tools once");
    const auto custom = NormalizeSidebarOrder({8,9,3,8,5,99});
    check(custom.size() == 9 && custom[0] == 9 && custom[1] == 3 && custom[2] == 5 &&
        std::set<int>(custom.begin(), custom.end()).size() == 9,
        "custom active order survives duplicates and removed sections");
    check(NormalizeSidebarOrder({8,8,99}) == normal,
        "an order containing only inactive ids falls back to the active default");
    return failed ? 1 : 0;
}
