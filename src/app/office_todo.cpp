// office_todo.cpp — 待办 in the left sidebar. Rows are the list itself: click a
// row to tick it off, right-click for rename/delete, and + adds a new one. The
// list lives in todos.json inside the Pulse profile.
#include "office_todo.h"

#include "app_internal.h"
#include "app_commands.h"
#include "office_todo_store.h"
#include "session.h"

#include "../common/localization.h"
#include "../ui/fluent_menu.h"

#include <algorithm>
#include <commctrl.h>
#include <cmath>
#include <cwchar>
#include <functional>
#include <iterator>
#include <string>
#include <vector>
#include <windows.h>

namespace pulse::office {
namespace {

using StringId = l10n::StringId;

constexpr wchar_t kTodoPrefix[] = L"pulse:todo:";
constexpr wchar_t kTodoAddPath[] = L"pulse:todo:add";
constexpr wchar_t kPromptClass[] = L"Pulse.TodoPrompt";
constexpr int kPromptOk = IDOK;
constexpr int kPromptCancel = IDCANCEL;

std::wstring DataDir() {
    wchar_t test[32768]{};
    const DWORD length = GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", test, ARRAYSIZE(test));
    if (length > 0 && length < ARRAYSIZE(test)) {
        std::wstring dir(test, length);
        while (!dir.empty() && (dir.back() == L'\\' || dir.back() == L'/')) dir.pop_back();
        CreateDirectoryW(dir.c_str(), nullptr);
        return dir;
    }
    return app::GetPulseDataDir();
}

std::wstring TodoFilePath() {
    const std::wstring dir = DataDir();
    return dir.empty() ? std::wstring() : dir + L"\\todos.json";
}

TodoList& Todos() {
    static TodoList list;
    static bool loaded = false;
    if (!loaded) {
        loaded = true;
        list = LoadTodos(TodoFilePath());
    }
    return list;
}

std::wstring MakePath(uint64_t id) {
    return kTodoPrefix + std::to_wstring(id);
}

bool ParseId(const std::wstring& path, uint64_t& id) {
    if (!path.starts_with(kTodoPrefix)) return false;
    const std::wstring rest = path.substr(std::size(kTodoPrefix) - 1);
    if (rest.empty()) return false;
    wchar_t* end = nullptr;
    const unsigned long long value = wcstoull(rest.c_str(), &end, 10);
    if (!end || *end != L'\0' || value == 0) return false;
    id = value;
    return true;
}

std::vector<app::SidebarEntry> BuildRows() {
    const auto& list = Todos();
    std::vector<app::SidebarEntry> rows;
    rows.reserve(list.items.size() + 1);
    if (list.items.empty()) {
        app::SidebarEntry hint;
        hint.label = l10n::Get(StringId::TodoEmptyHint);
        hint.glyph = L"\xE710";
        hint.fallback = L"+";
        hint.path = kTodoAddPath;
        rows.push_back(std::move(hint));
        return rows;
    }
    for (const auto& item : list.items) {
        app::SidebarEntry entry;
        entry.label = item.text;
        entry.path = MakePath(item.id);
        entry.glyph = item.done ? L"\xE73A" : L"\xE739";
        entry.fallback = item.done ? L"\u2611" : L"\u2610";
        rows.push_back(std::move(entry));
    }
    return rows;
}

bool SameRows(const std::vector<app::SidebarEntry>& left,
              const std::vector<app::SidebarEntry>& right) {
    if (left.size() != right.size()) return false;
    for (size_t i = 0; i < left.size(); ++i) {
        if (left[i].label != right[i].label || left[i].path != right[i].path ||
            left[i].glyph != right[i].glyph || left[i].fallback != right[i].fallback)
            return false;
    }
    return true;
}

std::wstring ReadEdit(HWND edit) {
    const int size = GetWindowTextLengthW(edit);
    std::wstring value(static_cast<size_t>(size) + 1, L'\0');
    value.resize(static_cast<size_t>(GetWindowTextW(edit, value.data(), size + 1)));
    return value;
}

struct Prompt {
    HWND hwnd = nullptr;
    HWND edit = nullptr;
    HWND ok = nullptr;
    HWND cancel = nullptr;
    std::function<bool(HWND, const std::wstring&)> submit;
    float scale = 1.0f;
};

void PlacePrompt(HWND hwnd, const Prompt& prompt) {
    RECT bounds{};
    GetClientRect(hwnd, &bounds);
    const auto dip = [scale = prompt.scale](int value) {
        return static_cast<int>(std::lround(static_cast<float>(value) * scale));
    };
    const int margin = dip(14);
    const int width = (std::max)(1, static_cast<int>(bounds.right) - 2 * margin);
    const int button_top = static_cast<int>(bounds.bottom) - margin - dip(30);
    MoveWindow(prompt.edit, margin, dip(14), width, dip(28), TRUE);
    MoveWindow(prompt.ok, margin, button_top, dip(92), dip(30), TRUE);
    MoveWindow(prompt.cancel, margin + dip(100), button_top, dip(92), dip(30), TRUE);
}

LRESULT CALLBACK PromptProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* prompt = reinterpret_cast<Prompt*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!prompt) return DefWindowProcW(hwnd, message, wparam, lparam);
    switch (message) {
    case WM_SIZE:
        PlacePrompt(hwnd, *prompt);
        return 0;
    case WM_COMMAND:
        if (LOWORD(wparam) == kPromptOk) {
            const auto text = ReadEdit(prompt->edit);
            if (text.find_first_not_of(L" \t\r\n") == std::wstring::npos) {
                MessageBoxW(hwnd, l10n::Get(StringId::TodoNameRequired).c_str(),
                    l10n::Get(StringId::TodoSidebarTitle).c_str(), MB_OK | MB_ICONINFORMATION);
                SetFocus(prompt->edit);
                return 0;
            }
            if (!prompt->submit(hwnd, text)) {
                SetFocus(prompt->edit);
                return 0;
            }
            DestroyWindow(hwnd);
            return 0;
        }
        if (LOWORD(wparam) == kPromptCancel) {
            DestroyWindow(hwnd);
            return 0;
        }
        break;
    case WM_CLOSE:
        DestroyWindow(hwnd);
        return 0;
    case WM_NCDESTROY:
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        prompt->hwnd = nullptr;
        break;
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

HWND CreatePromptControl(HWND parent, const wchar_t* class_name, const std::wstring& caption,
                         DWORD style, int id = 0, DWORD extended = 0) {
    HWND control = CreateWindowExW(extended, class_name, caption.c_str(), WS_CHILD | WS_VISIBLE | style,
        0, 0, 1, 1, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
        GetModuleHandleW(nullptr), nullptr);
    if (control)
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), FALSE);
    return control;
}

void PromptText(AppState& state, StringId title, const std::wstring& initial,
                std::function<bool(HWND, const std::wstring&)> submit) {
    static const ATOM prompt_class = [] {
        WNDCLASSW wc{};
        wc.lpfnWndProc = PromptProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
        wc.lpszClassName = kPromptClass;
        return RegisterClassW(&wc);
    }();
    if (!prompt_class) return;

    RECT owner{};
    GetWindowRect(state.hwnd, &owner);
    const float scale = state.scale > 0.0f ? state.scale : 1.0f;
    const int width = static_cast<int>(std::lround(380.0f * scale));
    const int height = static_cast<int>(std::lround(116.0f * scale));
    const int x = owner.left + ((owner.right - owner.left) - width) / 2;
    const int y = owner.top + ((owner.bottom - owner.top) - height) / 2;

    Prompt prompt;
    prompt.submit = std::move(submit);
    prompt.scale = scale;
    const auto hwnd = CreateWindowExW(WS_EX_DLGMODALFRAME, kPromptClass,
        l10n::Get(title).c_str(), WS_POPUP | WS_CAPTION | WS_SYSMENU,
        x, y, width, height, state.hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!hwnd) return;
    prompt.hwnd = hwnd;
    prompt.edit = CreatePromptControl(hwnd, L"EDIT", initial,
        WS_TABSTOP | ES_AUTOHSCROLL, 0, WS_EX_CLIENTEDGE);
    prompt.ok = CreatePromptControl(hwnd, L"BUTTON", l10n::Get(StringId::ConfirmDefault),
        WS_TABSTOP | BS_DEFPUSHBUTTON, kPromptOk);
    prompt.cancel = CreatePromptControl(hwnd, L"BUTTON", l10n::Get(StringId::Cancel),
        WS_TABSTOP | BS_PUSHBUTTON, kPromptCancel);
    if (!prompt.edit || !prompt.ok || !prompt.cancel) {
        DestroyWindow(hwnd);
        return;
    }
    SendMessageW(prompt.edit, EM_SETLIMITTEXT, static_cast<WPARAM>(kMaxTodoText), 0);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&prompt));
    PlacePrompt(hwnd, prompt);
    EnableWindow(state.hwnd, FALSE);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    SetForegroundWindow(hwnd);
    SendMessageW(prompt.edit, EM_SETSEL, 0, -1);
    SetFocus(prompt.edit);

    MSG message{};
    while (prompt.hwnd && GetMessageW(&message, nullptr, 0, 0)) {
        if (message.message == WM_QUIT) {
            PostQuitMessage(static_cast<int>(message.wParam));
            break;
        }
        if (!IsDialogMessageW(prompt.hwnd, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    if (IsWindow(state.hwnd)) {
        EnableWindow(state.hwnd, TRUE);
        SetForegroundWindow(state.hwnd);
    }
}

bool SaveChange(AppState& state, TodoList&& next, HWND prompt = nullptr) {
    if (!CommitTodos(TodoFilePath(), Todos(), std::move(next))) {
        const auto& title = l10n::Get(StringId::TodoSidebarTitle);
        const auto& message = l10n::Get(StringId::TodoSaveFailed);
        if (prompt) MessageBoxW(prompt, message.c_str(), title.c_str(), MB_OK | MB_ICONERROR);
        else state.notification_toast.ShowError(state.hwnd, title, message);
        return false;
    }
    app::ForEachWindowSharingCore(state, [](AppState& window) {
        SyncTodoSidebar(window);
        InvalidateRect(window.hwnd, nullptr, FALSE);
    });
    return true;
}

bool TryAddTodo(AppState& state, const std::wstring& text, HWND prompt = nullptr) {
    auto next = Todos();
    return !AddTodo(next, text) || SaveChange(state, std::move(next), prompt);
}

} // namespace

bool SyncTodoSidebar(AppState& state) {
    auto rows = BuildRows();
    int open = 0;
    for (const auto& item : Todos().items)
        if (!item.done) ++open;
    const bool changed = !SameRows(state.sidebar.todo, rows) ||
        state.sidebar.todo_open_count != open;
    state.sidebar.todo = std::move(rows);
    state.sidebar.todo_open_count = open;
    return changed;
}

bool IsTodoPath(const std::wstring& path) {
    return path.starts_with(kTodoPrefix);
}

void AddTodoText(AppState& state, const std::wstring& text) {
    TryAddTodo(state, text);
}

void ActivateTodo(AppState& state, const std::wstring& path) {
    if (path == kTodoAddPath || path == kTodoPrefix) {
        AddTodo(state);
        return;
    }
    uint64_t id = 0;
    if (!ParseId(path, id)) return;
    auto next = Todos();
    const auto* item = FindTodo(next, id);
    if (!item) return;
    if (SetTodoDone(next, id, !item->done)) SaveChange(state, std::move(next));
}

void AddTodo(AppState& state) {
    PromptText(state, StringId::TodoAddTitle, L"", [&](HWND prompt, const std::wstring& text) {
        return TryAddTodo(state, text, prompt);
    });
}

void ShowTodoMenu(AppState& state, const std::wstring& path, POINT screen_pt) {
    if (!EnsureMenu(state)) return;
    constexpr int kAdd = 1;
    constexpr int kToggle = 2;
    constexpr int kRename = 3;
    constexpr int kRemove = 4;
    uint64_t id = 0;
    const bool has_item = path != kTodoAddPath && ParseId(path, id);
    const TodoItem* item = has_item ? FindTodo(Todos(), id) : nullptr;

    std::vector<ui::FluentMenuItem> items;
    ui::FluentMenuItem add;
    add.command = kAdd;
    add.text = l10n::Get(StringId::TodoAdd);
    add.glyph = L"\xE710";
    add.separator_after = true;
    items.push_back(std::move(add));
    if (item) {
        ui::FluentMenuItem toggle;
        toggle.command = kToggle;
        toggle.text = l10n::Get(item->done ? StringId::TodoMarkOpen : StringId::TodoMarkDone);
        toggle.glyph = item->done ? L"\xE739" : L"\xE73A";
        items.push_back(std::move(toggle));
        ui::FluentMenuItem rename;
        rename.command = kRename;
        rename.text = l10n::Get(StringId::TodoRenameTitle);
        rename.glyph = L"\xE8AC";
        items.push_back(std::move(rename));
        ui::FluentMenuItem remove;
        remove.command = kRemove;
        remove.text = l10n::Get(StringId::TodoDelete);
        remove.glyph = L"\xE74D";
        remove.separator_after = true;
        items.push_back(std::move(remove));
    }
    const int command = state.menu->TrackPopup(screen_pt, std::move(items));
    if (command == kAdd) {
        AddTodo(state);
        return;
    }
    item = FindTodo(Todos(), id);
    if (!item) return;
    if (command == kToggle) {
        ActivateTodo(state, path);
        return;
    }
    if (command == kRename) {
        PromptText(state, StringId::TodoRenameTitle, item->text, [&](HWND prompt, const std::wstring& text) {
            auto next = Todos();
            return !RenameTodo(next, id, text) || SaveChange(state, std::move(next), prompt);
        });
        return;
    }
    if (command == kRemove) {
        if (MessageBoxW(state.hwnd, l10n::Get(StringId::TodoDeleteQuestion).c_str(),
                l10n::Get(StringId::TodoSidebarTitle).c_str(),
                MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return;
        auto next = Todos();
        if (RemoveTodo(next, id)) SaveChange(state, std::move(next));
    }
}

} // namespace pulse::office
