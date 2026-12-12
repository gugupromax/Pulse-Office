#pragma once
#include <string>
namespace pulse {
struct AppState;
namespace office {
void ShowSystemPanel(AppState& state, const std::wstring& tool);
void StartPopupMonitoring(bool isolated);
void StopPopupMonitoring();
}
}
