#pragma once

namespace pulse {
struct AppState;

bool CanOpenOfficeFile(AppState& state);
void OpenOfficeFile(AppState& state);
bool SyncOfficeFilePanel(AppState& state);
bool CanCloseOfficeFilePanel(AppState& state);
void CloseOfficeFilePanel(AppState& state);
}
