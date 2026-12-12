#pragma once
#include <string>
#include <windows.h>

namespace pulse {
struct AppState;

namespace office {

// Fills state.sidebar.todo from todos.json. Call on the UI thread after a
// sidebar rebuild; returns true when the rows changed.
bool SyncTodoSidebar(AppState& state);

bool IsTodoPath(const std::wstring& path);
// A click on a to-do row (or the empty-list hint) from the sidebar.
void ActivateTodo(AppState& state, const std::wstring& path);

void AddTodo(AppState& state);
void AddTodoText(AppState& state, const std::wstring& text);
void ShowTodoMenu(AppState& state, const std::wstring& path, POINT screen_pt);

} // namespace office
} // namespace pulse
