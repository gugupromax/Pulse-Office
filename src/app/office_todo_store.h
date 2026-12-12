#pragma once
// Local to-do list persisted in the Pulse profile (todos.json).
#include <cstdint>
#include <string>
#include <vector>

namespace pulse::office {

struct TodoItem {
    uint64_t id = 0;
    std::wstring text;
    bool done = false;
};

struct TodoList {
    std::vector<TodoItem> items;
    uint64_t next_id = 1;
};

TodoList LoadTodos(const std::wstring& path);
bool SaveTodos(const std::wstring& path, const TodoList& list);
bool CommitTodos(const std::wstring& path, TodoList& list, TodoList&& next);

inline constexpr size_t kMaxTodoItems = 200;
inline constexpr size_t kMaxTodoText = 200;

// Trimmed; returns 0 when the text is empty or the list is full.
uint64_t AddTodo(TodoList& list, std::wstring text);
const TodoItem* FindTodo(const TodoList& list, uint64_t id);
bool SetTodoDone(TodoList& list, uint64_t id, bool done);
bool RenameTodo(TodoList& list, uint64_t id, std::wstring text);
bool RemoveTodo(TodoList& list, uint64_t id);

} // namespace pulse::office
