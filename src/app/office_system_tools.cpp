#include "office_system_tools.h"
#include "office_system_panel.h"
#include "app_navigation.h"
#include <string_view>

namespace pulse::office {
bool IsSystemToolPath(const std::wstring& path) {
    return path.starts_with(L"pulse:office-system:");
}
void OpenSystemTool(AppState& state, const std::wstring& path) {
    if (!IsSystemToolPath(path)) return;
    const auto tool = path.substr(std::wstring_view(L"pulse:office-system:").size());
    if (tool == L"context") OpenSettingsTab(state, 6);
    else ShowSystemPanel(state, tool);
}
}
