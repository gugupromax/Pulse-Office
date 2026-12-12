#pragma once
namespace pulse {
struct AppState;

// File context menu: all selected items are images this build can decode.
bool CanConvertImages(AppState& state);
void OpenImageConversion(AppState& state);
void CloseImageConversion(AppState& state);
}
