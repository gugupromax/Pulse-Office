#pragma once
#include <string>
namespace pulse {
struct AppState;
namespace office {
bool IsSystemToolPath(const std::wstring& path);
void OpenSystemTool(AppState& state, const std::wstring& path);
}
}
