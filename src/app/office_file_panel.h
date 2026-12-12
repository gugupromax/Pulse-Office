#pragma once

namespace pulse {
struct AppState;
enum class OfficeFileAction { Edit, Ocr };

bool CanOpenOfficeFile(AppState& state, OfficeFileAction action);
void OpenOfficeFile(AppState& state, OfficeFileAction action);
bool SyncOfficeFilePanel(AppState& state);
bool CanCloseOfficeFilePanel(AppState& state);
void CloseOfficeFilePanel(AppState& state);
}
