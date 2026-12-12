#pragma once
namespace pulse {
struct AppState;
bool CanConvertTextFiles(AppState& state);
void OpenTextConversion(AppState& state);
bool CanConvertDocuments(AppState& state);
void OpenDocumentConversion(AppState& state);
}
