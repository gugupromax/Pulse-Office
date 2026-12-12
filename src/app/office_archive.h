#pragma once
namespace pulse {
struct AppState;
bool CanExtractOfficeArchive(AppState& state);
void OpenOfficeArchive(AppState& state, bool browse = false);
}
