#include "office_popup.h"

#include "../common/json_value.h"
#include "../common/utf8_file.h"

#include <dwmapi.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace pulse::office {
namespace {

constexpr size_t kMaxRules = 256;
constexpr size_t kMaxRulesBytes = 1u << 20;
constexpr size_t kMaxPath = 32767;
constexpr size_t kMaxTitle = 1023;
constexpr size_t kMaxClass = 255;
constexpr auto kScanInterval = std::chrono::seconds(1);

struct Handle {
    HANDLE value = nullptr;
    ~Handle() { if (value) CloseHandle(value); }
};

bool EqualPath(std::wstring_view left, std::wstring_view right) {
    return left.size() == right.size() && (left.empty() ||
        CompareStringOrdinal(left.data(), static_cast<int>(left.size()), right.data(),
                             static_cast<int>(right.size()), TRUE) == CSTR_EQUAL);
}

bool HasObjectName(HANDLE object, std::wstring_view name) {
    wchar_t value[128]{};
    return object && GetUserObjectInformationW(object, UOI_NAME, value, sizeof(value), nullptr) &&
        EqualPath(value, name);
}

bool InputIsDefaultDesktop() {
    const HDESK input = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!input) return false;
    const bool normal = HasObjectName(input, L"Default");
    CloseDesktop(input);
    return normal;
}

bool ReadTokenData(HANDLE token, TOKEN_INFORMATION_CLASS kind, std::vector<BYTE>& data) {
    DWORD size = 0;
    GetTokenInformation(token, kind, nullptr, 0, &size);
    if (!size || size > 4096) return false;
    data.resize(size);
    return GetTokenInformation(token, kind, data.data(), size, &size) != FALSE;
}

std::wstring ProcessPath(HANDLE process) {
    std::wstring result(MAX_PATH, L'\0');
    DWORD length = static_cast<DWORD>(result.size());
    if (!QueryFullProcessImageNameW(process, 0, result.data(), &length)) {
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) return {};
        result.resize(kMaxPath + 1);
        length = static_cast<DWORD>(result.size());
        if (!QueryFullProcessImageNameW(process, 0, result.data(), &length)) return {};
    }
    result.resize(length);
    return result;
}

struct DesktopContext {
    DWORD session = 0;
    HDESK desktop = nullptr;
    std::wstring own_path;
    std::wstring windows_dir;
    std::vector<BYTE> user;

    bool Read() {
        if (!HasObjectName(GetProcessWindowStation(), L"WinSta0")) return false;
        desktop = GetThreadDesktop(GetCurrentThreadId());
        if (!HasObjectName(desktop, L"Default") ||
            !ProcessIdToSessionId(GetCurrentProcessId(), &session)) return false;
        own_path = ProcessPath(GetCurrentProcess());
        wchar_t system[MAX_PATH]{};
        const UINT length = GetWindowsDirectoryW(system, ARRAYSIZE(system));
        if (own_path.empty() || !length || length >= ARRAYSIZE(system)) return false;
        windows_dir.assign(system, length);
        if (!windows_dir.ends_with(L'\\')) windows_dir += L'\\';
        Handle token;
        return OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value) &&
            ReadTokenData(token.value, TokenUser, user);
    }
};

bool UserProcess(const DesktopContext& context, HANDLE process) {
    Handle token;
    if (!OpenProcessToken(process, TOKEN_QUERY, &token.value)) return false;
    std::vector<BYTE> user;
    if (!ReadTokenData(token.value, TokenUser, user) ||
        !EqualSid(reinterpret_cast<const TOKEN_USER*>(context.user.data())->User.Sid,
                  reinterpret_cast<const TOKEN_USER*>(user.data())->User.Sid)) return false;

    std::vector<BYTE> label;
    if (!ReadTokenData(token.value, TokenIntegrityLevel, label)) return false;
    PSID sid = reinterpret_cast<const TOKEN_MANDATORY_LABEL*>(label.data())->Label.Sid;
    const UCHAR count = *GetSidSubAuthorityCount(sid);
    if (!count || *GetSidSubAuthority(sid, count - 1) >= SECURITY_MANDATORY_HIGH_RID) return false;

    DWORD ui_access = 0;
    DWORD size = 0;
    return GetTokenInformation(token.value, TokenUIAccess, &ui_access, sizeof(ui_access), &size) && !ui_access;
}

bool ProtectedPath(const DesktopContext& context, std::wstring_view path) {
    if (EqualPath(path, context.own_path) ||
        EqualPath(path.substr(0, context.windows_dir.size()), context.windows_dir)) return true;
    for (size_t at = path.find(L'\\'); at != std::wstring_view::npos; at = path.find(L'\\', at + 1)) {
        const auto component = path.substr(at + 1);
        for (const auto prefix : {std::wstring_view(L"Microsoft.SecHealthUI_"),
                                  std::wstring_view(L"Microsoft.Windows.SecHealthUI_")}) {
            if (EqualPath(component.substr(0, prefix.size()), prefix)) return true;
        }
    }
    return false;
}

bool VisibleWindow(HWND window) {
    if (!IsWindowVisible(window) || IsIconic(window)) return false;
    DWORD cloaked = 0;
    return FAILED(DwmGetWindowAttribute(window, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) || !cloaked;
}

bool DescribeWindow(const DesktopContext& context, HWND hwnd, bool require_visible, PopupWindow& item) {
    DWORD pid = 0;
    const DWORD thread_id = GetWindowThreadProcessId(hwnd, &pid);
    if (!thread_id || pid == GetCurrentProcessId() || hwnd == GetDesktopWindow() ||
        hwnd == GetShellWindow() || GetAncestor(hwnd, GA_ROOT) != hwnd ||
        (GetWindowLongPtrW(hwnd, GWL_STYLE) & WS_CHILD) != 0 ||
        (GetWindowLongPtrW(hwnd, GWL_EXSTYLE) & WS_EX_NOACTIVATE) != 0 ||
        (require_visible && !VisibleWindow(hwnd))) return false;
    DWORD session = 0;
    if (!ProcessIdToSessionId(pid, &session) || session != context.session ||
        !HasObjectName(GetThreadDesktop(thread_id), L"Default")) return false;

    std::array<wchar_t, kMaxTitle + 2> title{};
    const int title_length = GetWindowTextW(hwnd, title.data(), static_cast<int>(title.size()));
    if ((require_visible && !title_length) || title_length > static_cast<int>(kMaxTitle)) return false;
    std::array<wchar_t, kMaxClass + 2> class_name{};
    const int class_length = GetClassNameW(hwnd, class_name.data(), static_cast<int>(class_name.size()));
    if (!class_length || class_length > static_cast<int>(kMaxClass)) return false;

    const Handle process{OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid)};
    if (!process.value) return false;
    std::wstring executable = ProcessPath(process.value);
    if (executable.empty() || ProtectedPath(context, executable) || !UserProcess(context, process.value)) return false;
    FILETIME creation{}, exit{}, kernel{}, user{};
    if (!GetProcessTimes(process.value, &creation, &exit, &kernel, &user)) return false;
    DWORD current_pid = 0;
    if (GetWindowThreadProcessId(hwnd, &current_pid) != thread_id || current_pid != pid) return false;
    item = {hwnd, pid, std::move(executable), std::wstring(title.data(), static_cast<size_t>(title_length)),
            std::wstring(class_name.data(), static_cast<size_t>(class_length)), thread_id,
            (static_cast<uint64_t>(creation.dwHighDateTime) << 32) | creation.dwLowDateTime};
    return true;
}

HRESULT CollectWindows(const DesktopContext& desktop, std::vector<PopupWindow>& windows, std::stop_token stop = {}) {
    struct Enumeration {
        const DesktopContext& desktop;
        std::vector<PopupWindow>& windows;
        std::stop_token stop;
    } scan{desktop, windows, stop};
    const BOOL ok = EnumDesktopWindows(desktop.desktop, [](HWND hwnd, LPARAM parameter) -> BOOL {
        auto& scan = *reinterpret_cast<Enumeration*>(parameter);
        if (scan.stop.stop_requested()) return FALSE;
        PopupWindow item;
        if (DescribeWindow(scan.desktop, hwnd, true, item)) scan.windows.push_back(std::move(item));
        return TRUE;
    }, reinterpret_cast<LPARAM>(&scan));
    if (stop.stop_requested()) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    if (!ok) {
        const DWORD error = GetLastError();
        return error ? HRESULT_FROM_WIN32(error) : E_FAIL;
    }
    return S_OK;
}

bool SameWindow(const PopupWindow& a, const PopupWindow& b) {
    return a.hwnd == b.hwnd && a.pid == b.pid && a.thread_id == b.thread_id &&
        a.process_creation == b.process_creation && a.class_name == b.class_name && EqualPath(a.executable, b.executable);
}

template <class A, class B>
bool ExactRuleIdentity(const A& a, const B& b) {
    return EqualPath(a.executable, b.executable) && a.title == b.title && a.class_name == b.class_name;
}

PopupAction MatchingAction(const std::vector<PopupRule>& rules, const PopupWindow& window) {
    PopupAction match = PopupAction::Allow;
    for (const auto& rule : rules) {
        if (!rule.enabled || !ExactRuleIdentity(rule, window)) continue;
        if (rule.action == PopupAction::Allow) return PopupAction::Allow;
        match = rule.action;
    }
    return match;
}

const char* ActionName(PopupAction action) {
    switch (action) {
    case PopupAction::Allow: return "allow";
    case PopupAction::Hide: return "hide";
    case PopupAction::Close: return "close";
    }
    return nullptr;
}

bool ReadAction(std::string_view name, PopupAction& action) {
    for (PopupAction candidate : {PopupAction::Allow, PopupAction::Hide, PopupAction::Close}) {
        if (name != ActionName(candidate)) continue;
        action = candidate;
        return true;
    }
    return false;
}

bool ValidField(const std::wstring& field, size_t limit) {
    return !field.empty() && field.size() <= limit && field.find(L'\0') == std::wstring::npos;
}

struct RuleFile {
    std::vector<PopupRule> rules;
    uint64_t next_id = 1;
};

HRESULT LoadRules(const std::wstring& path, RuleFile& file) {
    if (path.empty()) return E_INVALIDARG;
    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data)) {
        const DWORD error = GetLastError();
        if (error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND) return S_OK;
        return HRESULT_FROM_WIN32(error);
    }
    constexpr auto invalid = HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    if ((data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0 ||
        data.nFileSizeHigh || data.nFileSizeLow > kMaxRulesBytes) return invalid;
    std::wstring content;
    json::Value root;
    if (!ReadUtf8File(path, content) || !json::Parse(json::Utf8(content), root, nullptr, {kMaxRulesBytes, 8}) ||
        !root.is_object()) return invalid;
    int64_t version = 0;
    int64_t next = 0;
    const auto* rules = root.find("rules");
    if (!root.find("version") || !root.find("version")->get_int(version, 1, 1) ||
        !root.find("nextId") || !root.find("nextId")->get_int(next, 1, static_cast<int64_t>(UINT32_MAX) + 1) ||
        !rules || !rules->is_array() || rules->size() > kMaxRules) return invalid;

    RuleFile loaded;
    loaded.next_id = static_cast<uint64_t>(next);
    for (const auto& value : rules->items()) {
        PopupRule rule;
        int64_t id = 0;
        const auto* enabled = value.find("enabled");
        if (!value.is_object() || !value.find("id") || !value.find("id")->get_int(id, 1, next - 1) ||
            !enabled || !enabled->is_bool() || !ReadAction(value.get_string("action"), rule.action)) return invalid;
        rule.id = static_cast<uint32_t>(id);
        rule.enabled = enabled->as_bool();
        rule.executable = json::Wide(value.get_string("executable"));
        rule.title = json::Wide(value.get_string("title"));
        rule.class_name = json::Wide(value.get_string("class"));
        if (!ValidField(rule.executable, kMaxPath) || !ValidField(rule.title, kMaxTitle) ||
            !ValidField(rule.class_name, kMaxClass)) return invalid;
        for (const auto& other : loaded.rules) {
            const bool same_kind = (rule.action == PopupAction::Allow) == (other.action == PopupAction::Allow);
            if (rule.id == other.id || (same_kind && ExactRuleIdentity(rule, other))) return invalid;
        }
        loaded.rules.push_back(std::move(rule));
    }
    file = std::move(loaded);
    return S_OK;
}

HRESULT SaveRules(const std::wstring& path, const RuleFile& file) {
    json::Value rules = json::Value::Array();
    for (const auto& rule : file.rules) {
        auto executable = json::Utf8(rule.executable);
        auto title = json::Utf8(rule.title);
        auto class_name = json::Utf8(rule.class_name);
        if (executable.empty() || title.empty() || class_name.empty()) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        auto item = json::Value::Object();
        item.set("id", static_cast<uint64_t>(rule.id));
        item.set("action", ActionName(rule.action));
        item.set("enabled", rule.enabled);
        item.set("executable", std::move(executable));
        item.set("title", std::move(title));
        item.set("class", std::move(class_name));
        rules.push(std::move(item));
    }
    auto root = json::Value::Object();
    root.set("version", 1);
    root.set("nextId", file.next_id);
    root.set("rules", std::move(rules));
    const auto encoded = json::Serialize(root);
    if (encoded.size() > kMaxRulesBytes) return HRESULT_FROM_WIN32(ERROR_FILE_TOO_LARGE);
    return WriteUtf8FileAtomic(path, json::Wide(encoded)) ? S_OK : HRESULT_FROM_WIN32(ERROR_WRITE_FAULT);
}

struct HiddenWindow {
    PopupWindow window;
    bool confirmed_hidden = false;
};

template <typename Restore>
void RestoreHidden(const DesktopContext& desktop, std::vector<HiddenWindow>& hidden,
                   const std::vector<PopupRule>& rules, Restore restore) {
    std::erase_if(hidden, [&](HiddenWindow& previous) {
        if (!IsWindow(previous.window.hwnd)) return true;
        PopupWindow window;
        if (!DescribeWindow(desktop, previous.window.hwnd, false, window)) return false;
        if (!SameWindow(previous.window, window)) return true;
        if (MatchingAction(rules, window) == PopupAction::Hide) {
            if (!IsWindowVisible(window.hwnd)) previous.confirmed_hidden = true;
            return false;
        }
        // A pending hide can still be in the window's queue while it appears visible.
        return restore(window.hwnd);
    });
}

} // namespace

struct PopupMonitor::State {
    const std::wstring path;
    const bool automatic_actions;
    std::mutex edits;
    std::mutex mutex;
    std::condition_variable_any wake;
    RuleFile file;
    uint64_t generation = 0;
    bool started = false;
    std::jthread worker;

    State(std::wstring path, bool automatic_actions)
        : path(std::move(path)), automatic_actions(automatic_actions) {}

    void Update(RuleFile replacement) {
        {
            const std::lock_guard lock(mutex);
            file = std::move(replacement);
            ++generation;
        }
        wake.notify_all();
    }

    RuleFile Snapshot() {
        const std::lock_guard lock(mutex);
        return file;
    }

    HRESULT Commit(RuleFile replacement) {
        const HRESULT result = SaveRules(path, replacement);
        if (SUCCEEDED(result)) Update(std::move(replacement));
        return result;
    }

    void Monitor(std::stop_token stop) {
        DesktopContext desktop;
        if (!desktop.Read()) return;
        std::vector<HiddenWindow> hidden;
        std::vector<PopupWindow> closed;
        while (!stop.stop_requested()) {
            std::unique_lock lock(mutex);
            const auto current = generation;
            const auto rules = file.rules;
            lock.unlock();
            const bool active = std::any_of(rules.begin(), rules.end(), [](const PopupRule& rule) {
                return rule.enabled && rule.action != PopupAction::Allow;
            });

            if ((active || !hidden.empty()) && InputIsDefaultDesktop()) {
                RestoreHidden(desktop, hidden, rules, [&](HWND hwnd) {
                    const std::lock_guard commit_lock(mutex);
                    return current == generation && !stop.stop_requested() && ShowWindowAsync(hwnd, SW_SHOWNA);
                });

                std::vector<PopupWindow> windows;
                if (active && SUCCEEDED(CollectWindows(desktop, windows, stop))) {
                    std::erase_if(closed, [&](const PopupWindow& previous) {
                        return std::none_of(windows.begin(), windows.end(), [&](const PopupWindow& window) {
                            return SameWindow(previous, window) && ExactRuleIdentity(previous, window);
                        });
                    });
                    for (const auto& candidate : windows) {
                        if (stop.stop_requested()) break;
                        const auto action = MatchingAction(rules, candidate);
                        if (action == PopupAction::Allow) continue;
                        PopupWindow window;
                        if (!InputIsDefaultDesktop() || !DescribeWindow(desktop, candidate.hwnd, true, window) ||
                            !SameWindow(candidate, window) || !ExactRuleIdentity(candidate, window)) continue;
                        lock.lock();
                        if (current != generation || stop.stop_requested()) {
                            lock.unlock();
                            break;
                        }
                        if (action == PopupAction::Hide) {
                            const auto tracked = std::find_if(hidden.begin(), hidden.end(), [&](const HiddenWindow& entry) {
                                return SameWindow(entry.window, window);
                            });
                            if (tracked == hidden.end()) {
                                if (ShowWindowAsync(window.hwnd, SW_HIDE)) hidden.push_back({std::move(window)});
                            } else if (tracked->confirmed_hidden && ShowWindowAsync(window.hwnd, SW_HIDE)) {
                                tracked->confirmed_hidden = false;
                            }
                        } else {
                            const bool sent = std::any_of(closed.begin(), closed.end(), [&](const PopupWindow& entry) {
                                return SameWindow(entry, window) && ExactRuleIdentity(entry, window);
                            });
                            if (!sent && PostMessageW(window.hwnd, WM_CLOSE, 0, 0)) closed.push_back(std::move(window));
                        }
                        lock.unlock();
                    }
                } else if (!active) {
                    closed.clear();
                }
            }

            lock.lock();
            const auto changed = [&] { return generation != current; };
            if (active || !hidden.empty()) wake.wait_for(lock, stop, kScanInterval, changed);
            else wake.wait(lock, stop, changed);
        }
        RestoreHidden(desktop, hidden, {}, [](HWND hwnd) { return ShowWindowAsync(hwnd, SW_SHOWNA) != FALSE; });
    }
};

HRESULT ListPopupWindows(std::vector<PopupWindow>& windows) {
    windows.clear();
    DesktopContext desktop;
    if (!desktop.Read() || !InputIsDefaultDesktop()) return E_ACCESSDENIED;
    const HRESULT result = CollectWindows(desktop, windows);
    if (FAILED(result)) windows.clear();
    return result;
}

PopupMonitor::PopupMonitor(std::wstring rules_path, bool automatic_actions)
    : state_(std::make_unique<State>(std::move(rules_path), automatic_actions)) {}

PopupMonitor::~PopupMonitor() { Stop(); }

HRESULT PopupMonitor::Start() {
    const std::lock_guard lock(state_->edits);
    if (state_->started) return S_FALSE;
    RuleFile file;
    const HRESULT status = LoadRules(state_->path, file);
    if (FAILED(status)) return status;
    state_->Update(std::move(file));
    if (state_->automatic_actions) {
        try {
            state_->worker = std::jthread([state = state_.get()](std::stop_token stop) { state->Monitor(stop); });
        } catch (const std::system_error&) {
            return HRESULT_FROM_WIN32(ERROR_NO_SYSTEM_RESOURCES);
        }
    }
    state_->started = true;
    return S_OK;
}

void PopupMonitor::Stop() {
    const std::lock_guard lock(state_->edits);
    if (state_->worker.joinable()) {
        state_->worker.request_stop();
        state_->worker.join();
    }
    state_->started = false;
}

std::vector<PopupRule> PopupMonitor::Rules() const { return state_->Snapshot().rules; }

HRESULT PopupMonitor::AddRule(const PopupWindow& picked, PopupAction action, uint32_t& id) {
    id = 0;
    if (!picked.hwnd || !ActionName(action)) return E_INVALIDARG;
    const std::lock_guard lock(state_->edits);
    if (!state_->started) return E_UNEXPECTED;
    DesktopContext desktop;
    if (!desktop.Read() || !InputIsDefaultDesktop()) return E_ACCESSDENIED;
    PopupWindow window;
    if (!DescribeWindow(desktop, picked.hwnd, true, window) || !SameWindow(picked, window) ||
        !ExactRuleIdentity(picked, window)) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);

    auto replacement = state_->Snapshot();
    const auto existing = std::find_if(replacement.rules.begin(), replacement.rules.end(), [&](const PopupRule& entry) {
        return (action == PopupAction::Allow) == (entry.action == PopupAction::Allow) && ExactRuleIdentity(window, entry);
    });
    uint32_t added = 0;
    if (existing != replacement.rules.end()) {
        added = existing->id;
        existing->enabled = true;
        existing->action = action;
    } else {
        if (replacement.rules.size() >= kMaxRules || replacement.next_id > UINT32_MAX)
            return HRESULT_FROM_WIN32(ERROR_TOO_MANY_NAMES);
        added = static_cast<uint32_t>(replacement.next_id++);
        replacement.rules.push_back({added, action, true, std::move(window.executable),
                                     std::move(window.title), std::move(window.class_name)});
    }
    const HRESULT result = state_->Commit(std::move(replacement));
    if (SUCCEEDED(result)) id = added;
    return result;
}

HRESULT PopupMonitor::SetRuleEnabled(uint32_t id, bool enabled) {
    const std::lock_guard lock(state_->edits);
    if (!state_->started) return E_UNEXPECTED;
    auto replacement = state_->Snapshot();
    const auto found = std::find_if(replacement.rules.begin(), replacement.rules.end(),
                                    [id](const PopupRule& rule) { return rule.id == id; });
    if (found == replacement.rules.end()) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    if (found->enabled == enabled) return S_FALSE;
    found->enabled = enabled;
    return state_->Commit(std::move(replacement));
}

HRESULT PopupMonitor::RemoveRule(uint32_t id) {
    const std::lock_guard lock(state_->edits);
    if (!state_->started) return E_UNEXPECTED;
    auto replacement = state_->Snapshot();
    if (!std::erase_if(replacement.rules, [id](const PopupRule& rule) { return rule.id == id; })) return S_FALSE;
    return state_->Commit(std::move(replacement));
}

} // namespace pulse::office
