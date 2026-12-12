#include "office_todo_store.h"

#include "../common/json_value.h"
#include "../common/utf8_file.h"

#include <algorithm>
#include <cwctype>

namespace pulse::office {
namespace {

std::wstring Trim(std::wstring text) {
    const auto space = [](wchar_t c) {
        return c == L' ' || c == L'\t' || c == L'\r' || c == L'\n';
    };
    size_t first = 0;
    while (first < text.size() && space(text[first])) ++first;
    size_t last = text.size();
    while (last > first && space(text[last - 1])) --last;
    text = text.substr(first, last - first);
    if (text.size() > kMaxTodoText) text.resize(kMaxTodoText);
    return text;
}

bool ValidText(const std::wstring& text) {
    return !text.empty() && text.find(L'\0') == std::wstring::npos;
}

} // namespace

TodoList LoadTodos(const std::wstring& path) {
    TodoList list;
    std::wstring content;
    if (path.empty() || !ReadUtf8File(path, content) || content.empty()) return list;
    json::Value root;
    if (!json::Parse(json::Utf8(content), root) || !root.is_object()) return list;
    const auto* items = root.find("items");
    if (!items || !items->is_array()) return list;
    for (const auto& entry : items->items()) {
        if (!entry.is_object()) continue;
        int64_t id = 0;
        if (!entry.find("id") || !entry.find("id")->get_int(id) || id <= 0 ||
            static_cast<uint64_t>(id) < list.next_id || list.items.size() >= kMaxTodoItems)
            continue;
        std::wstring text = Trim(json::Wide(entry.get_string("text")));
        if (!ValidText(text)) continue;
        TodoItem item;
        item.id = static_cast<uint64_t>(id);
        item.text = std::move(text);
        item.done = entry.get_bool("done");
        list.items.push_back(std::move(item));
        list.next_id = static_cast<uint64_t>(id) + 1;
    }
    int64_t saved_next = 0;
    if (root.find("nextId") && root.find("nextId")->get_int(saved_next) && saved_next > 0)
        list.next_id = (std::max)(list.next_id, static_cast<uint64_t>(saved_next));
    return list;
}

bool SaveTodos(const std::wstring& path, const TodoList& list) {
    if (path.empty()) return false;
    json::Value root = json::Value::Object();
    root.set("version", 1);
    root.set("nextId", static_cast<double>(list.next_id));
    json::Value items = json::Value::Array();
    for (const auto& item : list.items) {
        json::Value entry = json::Value::Object();
        entry.set("id", static_cast<double>(item.id));
        entry.set("text", json::Utf8(item.text));
        entry.set("done", item.done);
        items.push(std::move(entry));
    }
    root.set("items", std::move(items));
    return WriteUtf8FileAtomic(path, json::Wide(json::Serialize(root)));
}

bool CommitTodos(const std::wstring& path, TodoList& list, TodoList&& next) {
    if (!SaveTodos(path, next)) return false;
    list = std::move(next);
    return true;
}

uint64_t AddTodo(TodoList& list, std::wstring text) {
    text = Trim(std::move(text));
    if (!ValidText(text) || list.items.size() >= kMaxTodoItems) return 0;
    TodoItem item;
    item.id = list.next_id++;
    item.text = std::move(text);
    list.items.push_back(std::move(item));
    return list.items.back().id;
}

const TodoItem* FindTodo(const TodoList& list, uint64_t id) {
    for (const auto& item : list.items)
        if (item.id == id) return &item;
    return nullptr;
}

bool SetTodoDone(TodoList& list, uint64_t id, bool done) {
    for (auto& item : list.items) {
        if (item.id != id || item.done == done) continue;
        item.done = done;
        return true;
    }
    return false;
}

bool RenameTodo(TodoList& list, uint64_t id, std::wstring text) {
    text = Trim(std::move(text));
    if (!ValidText(text)) return false;
    for (auto& item : list.items) {
        if (item.id != id || item.text == text) continue;
        item.text = std::move(text);
        return true;
    }
    return false;
}

bool RemoveTodo(TodoList& list, uint64_t id) {
    const auto found = std::find_if(list.items.begin(), list.items.end(),
        [&](const TodoItem& item) { return item.id == id; });
    if (found == list.items.end()) return false;
    list.items.erase(found);
    return true;
}

} // namespace pulse::office
