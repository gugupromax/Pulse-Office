#pragma once
namespace pulse {
struct AppState;
bool CanConvertTextFiles(AppState& state);
void OpenTextConversion(AppState& state);
bool CanExportPdfText(AppState& state);
void OpenPdfTextExport(AppState& state);
}
