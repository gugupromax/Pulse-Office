#include "office_system_panel.h"
#include "app_internal.h"
#include "office_associations.h"
#include "office_cleanup.h"
#include "office_firewall.h"
#include "office_memory.h"
#include "office_popup.h"
#include "office_startup.h"
#include "office_startup_extra.h"
#include "office_update.h"
#include "session.h"
#include "../common/localization.h"
#include <commctrl.h>
#include <commdlg.h>
#include <shellapi.h>
#include <shlobj.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace pulse::office {
namespace {
using I = l10n::StringId;
constexpr wchar_t kClass[] = L"Pulse.OfficeSystemTools";
constexpr UINT_PTR kTimer = 17421;
constexpr int kButtonBase = 501, kList = 601, kInput = 602;
enum class Mode { Startup, Memory, Cleanup, Firewall, Update, DefaultApps, Popup };
enum class Work { None, StartupList, StartupChange, MemoryRead, MemoryTrim, CleanupScan, CleanupDelete,
                  FirewallList, FirewallRead, FirewallChange, UpdateRead, UpdateChange, Association, EmptyRecycle, PopupWindows,
                  PopupRules, PopupChange };
struct Row { std::wstring name, status, location; };
struct Job {
    std::atomic_bool done{false}, cancel{false};
    Work work = Work::None;
    DWORD error = ERROR_SUCCESS;
    HRESULT hr = S_OK;
    std::wstring message;
    StartupList startup;
    StartupExtraList startup_extra;
    MemoryStatus memory;
    MemoryTrimResult trimmed;
    CleanupScan scan;
    CleanupResult cleaned;
    std::array<FirewallRuleState, 2> firewall{};
    std::array<HRESULT, 2> firewall_read{S_OK, S_OK};
    std::vector<FirewallRuleEntry> firewall_entries;
    std::vector<FirewallRuleIssue> firewall_issues;
    UpdateServiceState update;
    FileAssociations associations;
    std::vector<PopupWindow> windows;
    std::vector<PopupRule> rules;
    std::vector<Row> rows;
};
struct Panel {
    AppState* state = nullptr;
    Mode mode = Mode::Startup;
    HWND hwnd = nullptr, hint = nullptr, list = nullptr, status = nullptr, input = nullptr;
    HWND combo = nullptr, close = nullptr;
    std::array<HWND, 9> buttons{};
    std::array<I, 9> labels{};
    int button_count = 0;
    float scale = 1.0f;
    bool closing = false, popup_rules = false, firewall_list = false;
    std::shared_ptr<Job> job;
    StartupList startup;
    StartupExtraList startup_extra;
    std::array<FirewallRuleState, 2> firewall{};
    std::array<HRESULT, 2> firewall_read{E_PENDING, E_PENDING};
    std::vector<FirewallRuleEntry> firewall_entries;
    UpdateServiceState update;
    CleanupScan scan;
    std::vector<std::wstring> cleanup_roots;
    std::wstring app_path;
    std::vector<PopupWindow> windows;
    std::vector<PopupRule> rules;
    std::vector<Row> rows;
};

std::mutex popup_mutex;
std::shared_ptr<PopupMonitor> popup_monitor;
bool popup_stopping = false;
std::shared_ptr<PopupMonitor> Monitor(bool isolated) {
    const std::lock_guard lock(popup_mutex);
    if (popup_stopping) return {};
    if (!popup_monitor) {
        std::wstring dir;
        if (isolated) {
            wchar_t test[32768]{};
            const DWORD n = GetEnvironmentVariableW(L"PULSE_TEST_DATA_DIR", test, ARRAYSIZE(test));
            if (!n || n >= ARRAYSIZE(test) || n < 4 || test[1] != L':' ||
                (test[2] != L'\\' && test[2] != L'/')) return {};
            dir.assign(test, n);
        } else dir = app::GetPulseDataDir();
        if (dir.empty()) return {};
        popup_monitor = std::make_shared<PopupMonitor>(dir + L"\\popup-rules.json", !isolated);
    }
    return popup_monitor;
}
HRESULT StartMonitor(const std::shared_ptr<PopupMonitor>& monitor) {
    if (!monitor) return E_FAIL;
    const std::lock_guard lock(popup_mutex);
    if (popup_stopping) return HRESULT_FROM_WIN32(ERROR_CANCELLED);
    const HRESULT result = monitor->Start();
    return result == S_FALSE ? S_OK : result;
}
std::wstring ErrorText(DWORD error) {
    wchar_t buffer[1024]{};
    const DWORD length = FormatMessageW(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, error, 0, buffer, ARRAYSIZE(buffer), nullptr);
    std::wstring text = l10n::Get(I::OfficeSysFailed);
    if (length) text += L"\r\n" + std::wstring(buffer, length);
    else text += L" (" + std::to_wstring(error) + L")";
    if (error == ERROR_ACCESS_DENIED) text += L"\r\n" + l10n::Get(I::OfficeSysAdminRequired);
    return text;
}
std::wstring ReadText(HWND hwnd) {
    const int length = GetWindowTextLengthW(hwnd);
    std::wstring text(static_cast<size_t>(length) + 1, L'\0');
    text.resize(static_cast<size_t>(GetWindowTextW(hwnd, text.data(), length + 1)));
    return text;
}
HWND Control(HWND parent, const wchar_t* kind, const std::wstring& text, DWORD style, int id, DWORD ex = 0) {
    HWND child = CreateWindowExW(ex, kind, text.c_str(), WS_CHILD | WS_VISIBLE | style,
        0, 0, 1, 1, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    if (child) SendMessageW(child, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), FALSE);
    return child;
}
void Place(Panel& p) {
    RECT bounds{};
    GetClientRect(p.hwnd, &bounds);
    const auto px = [scale = p.scale](int n) { return static_cast<int>(std::lround(n * scale)); };
    const int margin = px(14), width = (std::max)(1, static_cast<int>(bounds.right) - 2 * margin);
    const int rows = (p.button_count + 3) / 4;
    const int buttons_y = (std::max)(px(180), static_cast<int>(bounds.bottom) - px(18) - rows * px(36) - px(32));
    const int list_top = px(88), status_h = px(42);
    MoveWindow(p.hint, margin, px(12), width, px(36), TRUE);
    MoveWindow(p.input, margin, px(52), width, px(28), TRUE);
    MoveWindow(p.combo, margin, px(52), width, px(250), TRUE);
    MoveWindow(p.list, margin, list_top, width, (std::max)(px(60), buttons_y - status_h - list_top), TRUE);
    MoveWindow(p.status, margin, buttons_y - status_h + px(3), width, status_h - px(4), TRUE);
    const int spacing = px(7), button_width = (width - 3 * spacing) / 4;
    for (int i = 0; i < p.button_count; ++i)
        MoveWindow(p.buttons[static_cast<size_t>(i)], margin + (i % 4) * (button_width + spacing),
            buttons_y + (i / 4) * px(36), button_width, px(28), TRUE);
    MoveWindow(p.close, margin, static_cast<int>(bounds.bottom) - px(34), button_width, px(28), TRUE);
}
std::wstring SourceLabel(StartupSource source) {
    switch (source) {
    case StartupSource::UserRun: return L"HKCU Run";
    case StartupSource::MachineRun: return L"HKLM Run";
    case StartupSource::MachineRun32: return L"HKLM Run (32-bit)";
    case StartupSource::UserFolder: return L"Startup";
    case StartupSource::MachineFolder: return L"Startup (all users)";
    }
    return {};
}
std::wstring StateLabel(StartupState state) {
    return l10n::Get(state == StartupState::Enabled ? I::OfficeSysEnabled
        : state == StartupState::Disabled ? I::OfficeSysDisabled : I::OfficeSysUnknown);
}
void SetButtonsEnabled(Panel& p, bool enabled) {
    for (int i = 0; i < p.button_count; ++i) EnableWindow(p.buttons[static_cast<size_t>(i)], enabled);
    EnableWindow(p.input, enabled);
    EnableWindow(p.combo, enabled);
}
void Status(Panel& p, const std::wstring& text) { SetWindowTextW(p.status, text.c_str()); }
void Start(Panel& p, Work work, std::function<void(Job&)> run) {
    if (p.job) return;
    auto job = std::make_shared<Job>();
    job->work = work;
    if (!SetTimer(p.hwnd, kTimer, 100, nullptr)) { Status(p, ErrorText(GetLastError())); return; }
    p.job = job;
    SetButtonsEnabled(p, false);
    Status(p, l10n::Get(I::OfficeSysLoading));
    try {
        std::thread([job, run = std::move(run)] {
            try { run(*job); }
            catch (...) { job->error = ERROR_NOT_ENOUGH_MEMORY; }
            job->done.store(true, std::memory_order_release);
        }).detach();
    } catch (...) {
        job->error = ERROR_NOT_ENOUGH_MEMORY;
        job->done.store(true, std::memory_order_release);
    }
}
void Populate(Panel& p, std::vector<Row> rows) {
    ListView_SetItemState(p.list, -1, 0, LVIS_SELECTED | LVIS_FOCUSED);
    p.rows = std::move(rows);
    ListView_SetItemCountEx(p.list, static_cast<int>(p.rows.size()), LVSICF_NOINVALIDATEALL | LVSICF_NOSCROLL);
    InvalidateRect(p.list, nullptr, TRUE);
}
std::wstring FormatMemory(const MemoryStatus& status) {
    wchar_t text[256]{};
    swprintf_s(text, l10n::Get(I::OfficeSysMemoryStats).c_str(),
        static_cast<unsigned long long>(status.total / 1048576),
        static_cast<unsigned long long>(status.available / 1048576), status.load);
    return text;
}
std::wstring FirewallLabel(const FirewallRuleState& rule) {
    if (!rule.exists) return l10n::Get(I::OfficeSysFirewallNone);
    auto value = l10n::Get(rule.action == FirewallAction::Allow ? I::OfficeSysAllow : I::OfficeSysBlock);
    if (!rule.enabled) value += L" · " + l10n::Get(I::OfficeSysDisabled);
    return value;
}

void Finish(Panel& p) {
    if (!p.job || !p.job->done.load(std::memory_order_acquire)) return;
    KillTimer(p.hwnd, kTimer);
    auto job = std::move(p.job);
    SetButtonsEnabled(p, true);
    if (p.closing) { DestroyWindow(p.hwnd); return; }
    if (job->work == Work::UpdateRead || job->work == Work::UpdateChange) {
        p.update = job->update;
        EnableWindow(p.buttons[2], p.update.has_backup);
    }
    if (job->error) {
        auto text = ErrorText(job->error);
        if (job->update.changed) text += L"\r\n" + l10n::Get(I::OfficeSysUpdatePartial);
        Status(p, text);
        return;
    }
    if (FAILED(job->hr)) {
        auto text = FirewallErrorMessage(job->hr);
        if (job->hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED))
            text += L"\r\n" + l10n::Get(I::OfficeSysAdminRequired);
        Status(p, text);
        return;
    }
    switch (job->work) {
    case Work::StartupList:
    case Work::StartupChange:
        p.startup = std::move(job->startup);
        p.startup_extra = std::move(job->startup_extra);
        Populate(p, std::move(job->rows));
        if (!p.startup.issues.empty())
            Status(p, l10n::Get(I::OfficeSysPartial) + L"\r\n" + p.startup.issues.front().location +
                L" · " + ErrorText(static_cast<DWORD>(p.startup.issues.front().error)));
        else if (!p.startup_extra.issues.empty())
            Status(p, l10n::Get(I::OfficeSysPartial) + L"\r\n" + p.startup_extra.issues.front().location +
                L" · " + FirewallErrorMessage(p.startup_extra.issues.front().error));
        else Status(p, job->message);
        break;
    case Work::MemoryRead: Status(p, FormatMemory(job->memory)); break;
    case Work::MemoryTrim: {
        wchar_t text[256]{};
        swprintf_s(text, l10n::Get(I::OfficeSysMemoryResult).c_str(),
            job->trimmed.trimmed, job->trimmed.failed, job->trimmed.inaccessible);
        Status(p, std::wstring(text) + L"\r\n" + FormatMemory(job->trimmed.after));
        break;
    }
    case Work::CleanupScan: {
        p.scan = std::move(job->scan);
        Populate(p, std::move(job->rows));
        wchar_t text[256]{};
        uint64_t bytes = 0;
        for (const auto& item : p.scan.candidates()) bytes += item.bytes;
        swprintf_s(text, l10n::Get(I::OfficeSysCleanupCount).c_str(),
            static_cast<unsigned long long>(p.scan.candidates().size()),
            static_cast<unsigned long long>(bytes / 1048576));
        std::wstring detail;
        if (!p.scan.issues().empty())
            detail = L"\r\n" + p.scan.issues().front().relative_path + L" · " +
                ErrorText(p.scan.issues().front().error);
        Status(p, std::wstring(text) + detail);
        break;
    }
    case Work::CleanupDelete: {
        size_t failed = 0;
        std::wstring detail;
        for (const auto& item : job->cleaned.items) {
            if (!item.error) continue;
            ++failed;
            if (detail.empty() && item.index < p.scan.candidates().size())
                detail = p.scan.candidates()[item.index].relative_path + L" · " + ErrorText(item.error);
        }
        wchar_t text[256]{};
        swprintf_s(text, l10n::Get(I::OfficeSysCleanupResult).c_str(),
            static_cast<unsigned long long>(job->cleaned.items.size() - failed),
            static_cast<unsigned long long>(job->cleaned.bytes / 1048576),
            static_cast<unsigned long long>(failed));
        p.scan = {};
        Populate(p, {});
        Status(p, std::wstring(text) + (detail.empty() ? L"" : L"\r\n" + detail));
        break;
    }
    case Work::FirewallList:
        p.firewall_list = true;
        p.firewall_entries = std::move(job->firewall_entries);
        Populate(p, std::move(job->rows));
        Status(p, job->firewall_issues.empty() ? L"" : l10n::Get(I::OfficeSysPartial));
        break;
    case Work::FirewallRead:
    case Work::FirewallChange: {
        p.firewall_list = false;
        p.firewall = job->firewall;
        p.firewall_read = job->firewall_read;
        const auto label = [&](size_t index) {
            return FAILED(p.firewall_read[index]) ? FirewallErrorMessage(p.firewall_read[index])
                : FirewallLabel(p.firewall[index]);
        };
        Populate(p, {{l10n::Get(I::OfficeSysInbound), label(0), p.app_path},
                     {l10n::Get(I::OfficeSysOutbound), label(1), p.app_path}});
        Status(p, FAILED(p.firewall_read[0]) || FAILED(p.firewall_read[1])
            ? job->message + L"\r\n" + l10n::Get(I::OfficeSysPartial) : job->message);
        break;
    }
    case Work::UpdateRead:
    case Work::UpdateChange: {
        wchar_t text[256]{};
        const auto start = l10n::Get(job->update.start_type == SERVICE_AUTO_START ? I::OfficeSysUpdateAuto
            : job->update.start_type == SERVICE_DEMAND_START ? I::OfficeSysUpdateManual
            : job->update.start_type == SERVICE_DISABLED ? I::OfficeSysDisabled : I::OfficeSysUnknown);
        const auto running = l10n::Get(job->update.state == SERVICE_RUNNING ? I::OfficeSysUpdateRunning
            : job->update.state == SERVICE_STOPPED ? I::OfficeSysUpdateStopped : I::OfficeSysUpdatePending);
        swprintf_s(text, l10n::Get(I::OfficeSysUpdateState).c_str(), start.c_str(), running.c_str());
        Status(p, std::wstring(text) + (job->message.empty() ? L"" : L"\r\n" + job->message));
        break;
    }
    case Work::Association:
        Populate(p, std::move(job->rows));
        Status(p, job->message);
        break;
    case Work::EmptyRecycle: Status(p, l10n::Get(I::OfficeSysSuccess)); break;
    case Work::PopupWindows:
        p.popup_rules = false;
        p.windows = std::move(job->windows);
        Populate(p, std::move(job->rows));
        Status(p, job->message);
        break;
    case Work::PopupRules:
    case Work::PopupChange:
        p.popup_rules = true;
        p.rules = std::move(job->rules);
        Populate(p, std::move(job->rows));
        Status(p, job->message);
        break;
    case Work::None: break;
    }
}

void PopulateStartup(Job& job) {
    job.startup = ListStartupEntries();
    for (const auto& entry : job.startup.items)
        job.rows.push_back({entry.name, StateLabel(entry.state), SourceLabel(entry.source) + L" · " + entry.location});
    job.startup_extra = ListExtraStartupEntries();
    for (const auto& entry : job.startup_extra.items)
        job.rows.push_back({entry.name,
            l10n::Get(entry.enabled ? I::OfficeSysEnabled : I::OfficeSysDisabled),
            l10n::Get(entry.source == StartupExtraSource::LogonTask ? I::OfficeSysTask : I::OfficeSysService) +
                L" · " + entry.location});
}

void PopulateFirewall(Job& job, const std::wstring& path) {
    job.firewall_read[0] = ReadFirewallRule(path, FirewallDirection::Inbound, job.firewall[0]);
    job.firewall_read[1] = ReadFirewallRule(path, FirewallDirection::Outbound, job.firewall[1]);
}

void ListFirewall(Panel& p) {
    Start(p, Work::FirewallList, [](Job& job) {
        job.hr = ListFirewallRules(job.firewall_entries, &job.firewall_issues);
        if (FAILED(job.hr)) return;
        for (const auto& entry : job.firewall_entries) {
            const auto direction = l10n::Get(entry.direction == FirewallDirection::Inbound
                ? I::OfficeSysInbound : I::OfficeSysOutbound);
            job.rows.push_back({entry.executable,
                FAILED(entry.error) ? FirewallErrorMessage(entry.error) : FirewallLabel(entry.state), direction});
        }
    });
}

void PopulatePopupRules(Job& job, const std::shared_ptr<PopupMonitor>& monitor) {
    job.hr = StartMonitor(monitor);
    if (FAILED(job.hr)) return;
    job.rules = monitor->Rules();
    for (const auto& rule : job.rules) {
        const auto action = rule.action == PopupAction::Allow ? I::OfficeSysPopupAllow
            : rule.action == PopupAction::Hide ? I::OfficeSysPopupHide : I::OfficeSysPopupClose;
        job.rows.push_back({rule.title.empty() ? l10n::Get(I::OfficeSysPopupNoTitle) : rule.title,
            l10n::Get(action) + L" · " + l10n::Get(rule.enabled ? I::OfficeSysEnabled : I::OfficeSysDisabled),
            rule.executable});
    }
}

void RefreshPopup(Panel& p, bool rules) {
    const auto monitor = Monitor(p.state->isolatedTest);
    if (rules) {
        Start(p, Work::PopupRules, [monitor](Job& job) { PopulatePopupRules(job, monitor); });
    } else {
        Start(p, Work::PopupWindows, [monitor](Job& job) {
            job.hr = StartMonitor(monitor);
            if (FAILED(job.hr)) return;
            job.hr = ListPopupWindows(job.windows);
            if (FAILED(job.hr)) return;
            for (const auto& window : job.windows)
                job.rows.push_back({window.title.empty() ? l10n::Get(I::OfficeSysPopupNoTitle) : window.title,
                    window.class_name, window.executable});
        });
    }
}

void Refresh(Panel& p) {
    switch (p.mode) {
    case Mode::Startup:
        Start(p, Work::StartupList, [](Job& job) { PopulateStartup(job); });
        break;
    case Mode::Memory:
        Start(p, Work::MemoryRead, [](Job& job) {
            if (!ReadMemoryStatus(job.memory)) job.error = GetLastError();
        });
        break;
    case Mode::Cleanup: {
        const int index = static_cast<int>(SendMessageW(p.combo, CB_GETCURSEL, 0, 0));
        if (index < 0 || static_cast<size_t>(index) >= p.cleanup_roots.size()) {
            Status(p, ErrorText(ERROR_PATH_NOT_FOUND));
            return;
        }
        const auto root = p.cleanup_roots[static_cast<size_t>(index)];
        p.scan = {};
        Populate(p, {});
        Start(p, Work::CleanupScan, [root](Job& job) {
            job.scan = ScanCleanupRoot(root, std::chrono::hours(0), &job.cancel);
            job.error = job.scan.error();
            if (job.error) return;
            for (const auto& item : job.scan.candidates())
                job.rows.push_back({item.relative_path, std::to_wstring(item.bytes), root});
        });
        break;
    }
    case Mode::Firewall:
        if (!p.app_path.empty()) {
            const auto path = p.app_path;
            Start(p, Work::FirewallRead, [path](Job& job) { PopulateFirewall(job, path); });
        } else ListFirewall(p);
        break;
    case Mode::Update:
        Start(p, Work::UpdateRead, [](Job& job) {
            job.update = QueryUpdateService();
            job.error = job.update.error;
        });
        break;
    case Mode::DefaultApps: {
        const auto extension = ReadText(p.input);
        if (extension.empty()) return;
        Start(p, Work::Association, [extension](Job& job) {
            job.associations = QueryFileAssociations(extension);
            job.hr = job.associations.error;
            if (FAILED(job.hr)) return;
            const auto& current = job.associations.default_app;
            job.rows.push_back({current.display_name.empty() ? current.id : current.display_name,
                l10n::Get(I::OpenInDefaultApp), current.executable.empty() ? current.app_user_model_id : current.executable});
            for (const auto& item : job.associations.apps)
                job.rows.push_back({item.display_name.empty() ? item.id : item.display_name,
                    item.recommended ? L"★" : L"", item.executable.empty() ? item.app_user_model_id : item.executable});
            if (FAILED(job.associations.handlers_error) || FAILED(current.error))
                job.message = l10n::Get(I::OfficeSysPartial);
        });
        break;
    }
    case Mode::Popup: {
        RefreshPopup(p, p.popup_rules);
        break;
    }
    }
}

int Selected(const Panel& p) { return ListView_GetNextItem(p.list, -1, LVNI_SELECTED); }

void ChooseProgram(Panel& p) {
    std::wstring path(32768, L'\0');
    OPENFILENAMEW dialog{};
    dialog.lStructSize = sizeof(dialog);
    dialog.hwndOwner = p.hwnd;
    dialog.lpstrFilter = L"Programs (*.exe)\0*.exe\0\0";
    dialog.lpstrFile = path.data();
    dialog.nMaxFile = static_cast<DWORD>(path.size());
    dialog.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameW(&dialog)) return;
    path.resize(wcslen(path.c_str()));
    p.app_path = std::move(path);
    p.firewall_list = false;
    p.firewall = {};
    p.firewall_read = {E_PENDING, E_PENDING};
    Populate(p, {});
    SetWindowTextW(p.input, p.app_path.c_str());
    Refresh(p);
}

void Action(Panel& p, int index) {
    if (p.job || index < 0 || index >= p.button_count) return;
    const bool changes_system =
        (p.mode == Mode::Startup && index > 0) || (p.mode == Mode::Memory && index > 0) ||
        (p.mode == Mode::Cleanup) || (p.mode == Mode::Firewall && index > 0 && index != 8) ||
        (p.mode == Mode::Update && index > 0) || (p.mode == Mode::Popup && index >= 2) ||
        (p.mode == Mode::DefaultApps && index > 0);
    if (p.state->isolatedTest && changes_system) {
        Status(p, l10n::Get(I::OfficeSysIsolatedBlocked));
        return;
    }
    if (p.mode == Mode::Startup) {
        if (index == 0) { Refresh(p); return; }
        if (index == 3) {
            SHELLEXECUTEINFOW info{};
            info.cbSize = sizeof(info);
            info.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
            info.hwnd = p.hwnd;
            info.lpVerb = L"open";
            info.lpFile = L"ms-settings:startupapps";
            info.nShow = SW_SHOWNORMAL;
            if (!ShellExecuteExW(&info)) Status(p, ErrorText(GetLastError()));
            return;
        }
        const int row = Selected(p);
        if (row < 0 || static_cast<size_t>(row) >= p.rows.size()) {
            Status(p, l10n::Get(I::OfficeSysSelectRow)); return;
        }
        if (static_cast<size_t>(row) < p.startup.items.size()) {
            const auto item = p.startup.items[static_cast<size_t>(row)];
            if (item.state == StartupState::Unknown) { Status(p, l10n::Get(I::OfficeSysUnknown)); return; }
            Start(p, Work::StartupChange, [item, enable = index == 1](Job& job) {
                job.error = static_cast<DWORD>(SetStartupEnabled(item, enable));
                if (!job.error) { PopulateStartup(job); job.message = l10n::Get(I::OfficeSysSuccess); }
            });
        } else {
            const auto extra = static_cast<size_t>(row) - p.startup.items.size();
            if (extra >= p.startup_extra.items.size()) return;
            const auto item = p.startup_extra.items[extra];
            Start(p, Work::StartupChange, [item, enable = index == 1](Job& job) {
                job.hr = SetExtraStartupEnabled(item, enable);
                if (SUCCEEDED(job.hr)) { PopulateStartup(job); job.message = l10n::Get(I::OfficeSysSuccess); }
            });
        }
    } else if (p.mode == Mode::Memory) {
        if (index == 0) { Refresh(p); return; }
        Start(p, Work::MemoryTrim, [](Job& job) {
            job.trimmed = TrimUserWorkingSets();
            job.error = job.trimmed.error;
        });
    } else if (p.mode == Mode::Cleanup) {
        if (index == 0) { Refresh(p); return; }
        if (index == 2) {
            if (MessageBoxW(p.hwnd, l10n::Get(I::OfficeSysEmptyRecycleConfirm).c_str(),
                l10n::Get(I::OfficeSystemCleanup).c_str(), MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES)
                return;
            Start(p, Work::EmptyRecycle, [](Job& job) {
                const HRESULT com = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
                if (FAILED(com)) { job.hr = com; return; }
                job.hr = SHEmptyRecycleBinW(nullptr, L"C:\\",
                    SHERB_NOCONFIRMATION | SHERB_NOPROGRESSUI | SHERB_NOSOUND);
                CoUninitialize();
            });
            return;
        }
        std::vector<size_t> selected;
        for (int row = -1; (row = ListView_GetNextItem(p.list, row, LVNI_SELECTED)) >= 0;)
            if (static_cast<size_t>(row) < p.scan.candidates().size()) selected.push_back(static_cast<size_t>(row));
        if (selected.empty()) { Status(p, l10n::Get(I::OfficeSysSelectRow)); return; }
        const auto question = l10n::Get(I::OfficeSysCleanupConfirm) + L"\r\n" +
            std::wstring(p.scan.root()) + L"\r\n" + std::to_wstring(selected.size()) + L" " +
            l10n::Get(I::OfficeSysFiles);
        if (MessageBoxW(p.hwnd, question.c_str(),
            l10n::Get(I::OfficeSystemCleanup).c_str(), MB_YESNO | MB_ICONWARNING | MB_DEFBUTTON2) != IDYES) return;
        const auto scan = p.scan;
        Start(p, Work::CleanupDelete, [scan, selected = std::move(selected)](Job& job) {
            job.cleaned = CleanCleanupSelection(scan, selected, &job.cancel);
            job.error = job.cleaned.error;
        });
    } else if (p.mode == Mode::Firewall) {
        if (index == 0) { ChooseProgram(p); return; }
        if (index == 8) { ListFirewall(p); return; }
        if (p.firewall_list) { Status(p, l10n::Get(I::OfficeSysFirewallOpenRow)); return; }
        if (p.app_path.empty()) { Status(p, l10n::Get(I::OfficeSysChooseApp)); return; }
        const int selected = index == 7 ? Selected(p) : -1;
        if (index == 7 && (selected < 0 || selected > 1 ||
            FAILED(p.firewall_read[static_cast<size_t>(selected)]) ||
            !p.firewall[static_cast<size_t>(selected)].exists)) {
            Status(p, l10n::Get(I::OfficeSysSelectRow));
            return;
        }
        const bool enable = selected >= 0 && !p.firewall[static_cast<size_t>(selected)].enabled;
        const auto path = p.app_path;
        Start(p, Work::FirewallChange, [path, index, selected, enable](Job& job) {
            const auto direction = index == 7 ? (selected == 0 ? FirewallDirection::Inbound : FirewallDirection::Outbound)
                : index <= 3 ? FirewallDirection::Inbound : FirewallDirection::Outbound;
            if (index == 3 || index == 6) job.hr = RemoveFirewallRule(path, direction);
            else if (index == 7) job.hr = SetFirewallRuleEnabled(path, direction, enable);
            else job.hr = SetFirewallRule(path, direction,
                index == 1 || index == 4 ? FirewallAction::Allow : FirewallAction::Block);
            if (SUCCEEDED(job.hr)) { PopulateFirewall(job, path); job.message = l10n::Get(I::OfficeSysSuccess); }
        });
    } else if (p.mode == Mode::Update) {
        if (index == 0) { Refresh(p); return; }
        if (index == 1 && MessageBoxW(p.hwnd, l10n::Get(I::OfficeSysUpdateConfirm).c_str(),
            l10n::Get(I::OfficeSystemUpdate).c_str(), MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) return;
        Start(p, Work::UpdateChange, [index](Job& job) {
            job.update = index == 1 ? DisableUpdateService() : RestoreUpdateService();
            job.error = job.update.error;
            if (!job.error) job.message = l10n::Get(I::OfficeSysSuccess);
        });
    } else if (p.mode == Mode::DefaultApps) {
        if (index == 0) Refresh(p);
        else {
            const HRESULT result = OpenDefaultAppsSettings(p.hwnd);
            if (FAILED(result)) Status(p, FirewallErrorMessage(result));
        }
    } else if (p.mode == Mode::Popup) {
        if (index <= 1) { RefreshPopup(p, index == 1); return; }
        const int row = Selected(p);
        if (row < 0) { Status(p, l10n::Get(I::OfficeSysSelectRow)); return; }
        const auto monitor = Monitor(p.state->isolatedTest);
        if (!p.popup_rules && index >= 2 && index <= 4 && static_cast<size_t>(row) < p.windows.size()) {
            const auto window = p.windows[static_cast<size_t>(row)];
            const auto action = index == 2 ? PopupAction::Allow : index == 3 ? PopupAction::Hide : PopupAction::Close;
            Start(p, Work::PopupChange, [monitor, window, action](Job& job) {
                job.hr = StartMonitor(monitor);
                if (SUCCEEDED(job.hr)) {
                    uint32_t id = 0;
                    job.hr = monitor->AddRule(window, action, id);
                }
                if (SUCCEEDED(job.hr)) { PopulatePopupRules(job, monitor); job.message = l10n::Get(I::OfficeSysSuccess); }
            });
        } else if (p.popup_rules && index >= 5 && static_cast<size_t>(row) < p.rules.size()) {
            const uint32_t id = p.rules[static_cast<size_t>(row)].id;
            Start(p, Work::PopupChange, [monitor, id, index](Job& job) {
                job.hr = StartMonitor(monitor);
                if (SUCCEEDED(job.hr)) job.hr = index == 7 ? monitor->RemoveRule(id)
                    : monitor->SetRuleEnabled(id, index == 5);
                if (SUCCEEDED(job.hr)) { PopulatePopupRules(job, monitor); job.message = l10n::Get(I::OfficeSysSuccess); }
            });
        }
    }
}

LRESULT CALLBACK PanelProc(HWND hwnd, UINT message, WPARAM wp, LPARAM lp) {
    auto* panel = reinterpret_cast<Panel*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!panel) return DefWindowProcW(hwnd, message, wp, lp);
    switch (message) {
    case WM_SIZE: Place(*panel); return 0;
    case WM_GETMINMAXINFO: {
        auto* limits = reinterpret_cast<MINMAXINFO*>(lp);
        limits->ptMinTrackSize.x = static_cast<LONG>(std::lround(580.0f * panel->scale));
        limits->ptMinTrackSize.y = static_cast<LONG>(std::lround(390.0f * panel->scale));
        return 0;
    }
    case WM_TIMER:
        if (wp == kTimer) { Finish(*panel); return 0; }
        break;
    case WM_NOTIFY: {
        const auto* header = reinterpret_cast<NMHDR*>(lp);
        if (header && header->hwndFrom == panel->list && header->code == NM_DBLCLK &&
            panel->mode == Mode::Firewall && panel->firewall_list && !panel->job) {
            const int row = Selected(*panel);
            if (row >= 0 && static_cast<size_t>(row) < panel->firewall_entries.size()) {
                panel->app_path = panel->firewall_entries[static_cast<size_t>(row)].executable;
                panel->firewall_list = false;
                panel->firewall = {};
                panel->firewall_read = {E_PENDING, E_PENDING};
                SetWindowTextW(panel->input, panel->app_path.c_str());
                Populate(*panel, {});
                Refresh(*panel);
            }
            return 0;
        }
        if (header && header->hwndFrom == panel->list && header->code == LVN_GETDISPINFOW) {
            auto* info = reinterpret_cast<NMLVDISPINFOW*>(lp);
            if ((info->item.mask & LVIF_TEXT) && info->item.iItem >= 0 &&
                static_cast<size_t>(info->item.iItem) < panel->rows.size()) {
                const auto& row = panel->rows[static_cast<size_t>(info->item.iItem)];
                const auto& text = info->item.iSubItem == 0 ? row.name
                    : info->item.iSubItem == 1 ? row.status : row.location;
                lstrcpynW(info->item.pszText, text.c_str(), info->item.cchTextMax);
            }
            return 0;
        }
        break;
    }
    case WM_COMMAND: {
        const int id = LOWORD(wp);
        if (id >= kButtonBase && id < kButtonBase + panel->button_count) {
            Action(*panel, id - kButtonBase);
            return 0;
        }
        if (id == kInput && HIWORD(wp) == CBN_SELCHANGE && panel->mode == Mode::Cleanup) {
            panel->scan = {};
            Populate(*panel, {});
            Status(*panel, L"");
            return 0;
        }
        if (id != IDCANCEL) break;
        [[fallthrough]];
    }
    case WM_CLOSE:
        if (panel->job) {
            panel->job->cancel.store(true, std::memory_order_relaxed);
            const auto work = panel->job->work;
            const bool read_only = work == Work::StartupList || work == Work::MemoryRead ||
                work == Work::CleanupScan || work == Work::FirewallList || work == Work::FirewallRead || work == Work::UpdateRead ||
                work == Work::Association || work == Work::PopupWindows || work == Work::PopupRules;
            if (read_only) DestroyWindow(hwnd);
            else { panel->closing = true; EnableWindow(panel->close, FALSE); }
        } else DestroyWindow(hwnd);
        return 0;
    case WM_NCDESTROY:
        if (panel->job) panel->job->cancel.store(true, std::memory_order_relaxed);
        panel->hwnd = nullptr;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        break;
    }
    return DefWindowProcW(hwnd, message, wp, lp);
}

void AddCleanupRoot(Panel& p, I label, const std::wstring& path) {
    if (path.size() < 4 || (path[0] != L'C' && path[0] != L'c') || path[1] != L':' ||
        (path[2] != L'\\' && path[2] != L'/')) return;
    const auto text = l10n::Get(label) + L" · " + path;
    SendMessageW(p.combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(text.c_str()));
    p.cleanup_roots.push_back(path);
}

void CleanupRoots(Panel& p) {
    wchar_t path[32768]{};
    wchar_t local_path[MAX_PATH]{};
    if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA | CSIDL_FLAG_DONT_VERIFY,
            nullptr, SHGFP_TYPE_CURRENT, local_path))) {
        const std::wstring local(local_path);
        AddCleanupRoot(p, I::OfficeSysCleanupUserTemp, local + L"\\Temp");
        AddCleanupRoot(p, I::OfficeSysCleanupCrash, local + L"\\CrashDumps");
        AddCleanupRoot(p, I::OfficeSysCleanupShader, local + L"\\D3DSCache");
        AddCleanupRoot(p, I::OfficeSysCleanupEdge, local + L"\\Microsoft\\Edge\\User Data\\Default\\Cache\\Cache_Data");
        AddCleanupRoot(p, I::OfficeSysCleanupChrome, local + L"\\Google\\Chrome\\User Data\\Default\\Cache\\Cache_Data");
    }
    const DWORD n = GetWindowsDirectoryW(path, ARRAYSIZE(path));
    if (n && n < ARRAYSIZE(path)) {
        const std::wstring windows(path, n);
        AddCleanupRoot(p, I::OfficeSysCleanupWinTemp, windows + L"\\Temp");
        AddCleanupRoot(p, I::OfficeSysCleanupMinidump, windows + L"\\Minidump");
        AddCleanupRoot(p, I::OfficeSysCleanupUpdate, windows + L"\\SoftwareDistribution\\Download");
    }
    if (!p.cleanup_roots.empty()) SendMessageW(p.combo, CB_SETCURSEL, 0, 0);
}

void Configure(Panel& p) {
    auto buttons = [&](std::initializer_list<I> values) {
        p.button_count = static_cast<int>(values.size());
        std::copy(values.begin(), values.end(), p.labels.begin());
    };
    switch (p.mode) {
    case Mode::Startup: buttons({I::Refresh, I::OfficeSysEnable, I::OfficeSysDisable, I::OfficeSysStartupSettings}); break;
    case Mode::Memory: buttons({I::Refresh, I::OfficeSysMemoryRun}); break;
    case Mode::Cleanup: buttons({I::OfficeSysCleanupScan, I::OfficeSysCleanupRun, I::OfficeSysEmptyRecycle}); break;
    case Mode::Firewall: buttons({I::OfficeSysChooseApp, I::OfficeSysAllowIn, I::OfficeSysBlockIn,
        I::OfficeSysRemoveIn, I::OfficeSysAllowOut, I::OfficeSysBlockOut, I::OfficeSysRemoveOut,
        I::OfficeSysFirewallToggle, I::OfficeSysFirewallList}); break;
    case Mode::Update: buttons({I::Refresh, I::OfficeSysUpdateDisable, I::OfficeSysUpdateRestore}); break;
    case Mode::DefaultApps: buttons({I::OfficeSysDefaultQuery, I::OfficeSysDefaultOpen}); break;
    case Mode::Popup: buttons({I::OfficeSysPopupWindows, I::OfficeSysPopupRules, I::OfficeSysPopupAllow,
        I::OfficeSysPopupHide, I::OfficeSysPopupClose, I::OfficeSysEnable, I::OfficeSysDisable,
        I::OfficeSysPopupRemove}); break;
    }
}

I Title(Mode mode) {
    switch (mode) {
    case Mode::Startup: return I::OfficeSystemStartup;
    case Mode::Memory: return I::OfficeSystemMemory;
    case Mode::Cleanup: return I::OfficeSystemCleanup;
    case Mode::Firewall: return I::OfficeSystemFirewall;
    case Mode::Update: return I::OfficeSystemUpdate;
    case Mode::DefaultApps: return I::OfficeSystemDefaultApps;
    case Mode::Popup: return I::OfficeSystemPopup;
    }
    return I::OfficeSystemTools;
}

I Hint(Mode mode) {
    switch (mode) {
    case Mode::Startup: return I::OfficeSysStartupHint;
    case Mode::Memory: return I::OfficeSysMemoryHint;
    case Mode::Cleanup: return I::OfficeSysCleanupHint;
    case Mode::Firewall: return I::OfficeSysFirewallHint;
    case Mode::Update: return I::OfficeSysUpdateHint;
    case Mode::DefaultApps: return I::OfficeSysDefaultHint;
    case Mode::Popup: return I::OfficeSysPopupHint;
    }
    return I::OfficeSystemTools;
}

} // namespace

void StartPopupMonitoring(bool isolated) {
    auto monitor = Monitor(isolated);
    if (!monitor) return;
    try { std::thread([monitor] { (void)StartMonitor(monitor); }).detach(); }
    catch (...) {}
}

void StopPopupMonitoring() {
    std::shared_ptr<PopupMonitor> monitor;
    {
        const std::lock_guard lock(popup_mutex);
        popup_stopping = true;
        monitor = popup_monitor;
    }
    if (monitor) monitor->Stop();
}

void ShowSystemPanel(AppState& state, const std::wstring& tool) {
    Panel panel;
    panel.state = &state;
    const HWND owner_window = state.hwnd;
    panel.scale = state.scale > 0 ? state.scale : 1.0f;
    if (tool == L"startup") panel.mode = Mode::Startup;
    else if (tool == L"memory") panel.mode = Mode::Memory;
    else if (tool == L"cleanup") panel.mode = Mode::Cleanup;
    else if (tool == L"firewall") panel.mode = Mode::Firewall;
    else if (tool == L"update") panel.mode = Mode::Update;
    else if (tool == L"default-apps" || tool == L"open-with") panel.mode = Mode::DefaultApps;
    else if (tool == L"popup") panel.mode = Mode::Popup;
    else return;
    Configure(panel);
    static const ATOM type = [] {
        WNDCLASSW wc{};
        wc.lpfnWndProc = PanelProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
        wc.lpszClassName = kClass;
        return RegisterClassW(&wc);
    }();
    if (!type) return;
    INITCOMMONCONTROLSEX controls{sizeof(controls), ICC_LISTVIEW_CLASSES};
    InitCommonControlsEx(&controls);
    RECT owner{};
    GetWindowRect(state.hwnd, &owner);
    const int width = static_cast<int>(std::lround(820.0f * panel.scale));
    const int height = static_cast<int>(std::lround(590.0f * panel.scale));
    panel.hwnd = CreateWindowExW(WS_EX_DLGMODALFRAME, kClass, l10n::Get(Title(panel.mode)).c_str(),
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_CLIPCHILDREN,
        owner.left + (owner.right - owner.left - width) / 2, owner.top + (owner.bottom - owner.top - height) / 2,
        width, height, state.hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!panel.hwnd) return;
    panel.hint = Control(panel.hwnd, L"STATIC", l10n::Get(Hint(panel.mode)), SS_LEFT | SS_NOPREFIX, 0);
    panel.input = Control(panel.hwnd, L"EDIT", L"", WS_TABSTOP | ES_AUTOHSCROLL, kInput, WS_EX_CLIENTEDGE);
    panel.combo = Control(panel.hwnd, L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL, kInput);
    panel.list = Control(panel.hwnd, WC_LISTVIEWW, L"", WS_TABSTOP | LVS_REPORT | LVS_OWNERDATA | LVS_SHOWSELALWAYS,
        kList, WS_EX_CLIENTEDGE);
    panel.status = Control(panel.hwnd, L"STATIC", L"", SS_LEFT | SS_NOPREFIX, 0);
    panel.close = Control(panel.hwnd, L"BUTTON", l10n::Get(I::Close), WS_TABSTOP | BS_PUSHBUTTON, IDCANCEL);
    for (int i = 0; i < panel.button_count; ++i)
        panel.buttons[static_cast<size_t>(i)] = Control(panel.hwnd, L"BUTTON", l10n::Get(panel.labels[static_cast<size_t>(i)]),
            WS_TABSTOP | BS_PUSHBUTTON, kButtonBase + i);
    bool ready = panel.hint && panel.input && panel.combo && panel.list && panel.status && panel.close;
    for (int i = 0; i < panel.button_count; ++i) ready = ready && panel.buttons[static_cast<size_t>(i)];
    if (!ready) { DestroyWindow(panel.hwnd); return; }
    ListView_SetExtendedListViewStyle(panel.list, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER | LVS_EX_GRIDLINES);
    const std::array headings{I::OfficeSysName, I::OfficeSysStatus, I::OfficeSysLocation};
    const std::array widths{290, 150, 550};
    for (size_t i = 0; i < headings.size(); ++i) {
        auto name = l10n::Get(headings[i]);
        LVCOLUMNW col{};
        col.mask = LVCF_TEXT | LVCF_WIDTH;
        col.pszText = name.data();
        col.cx = static_cast<int>(std::lround(widths[i] * panel.scale));
        ListView_InsertColumn(panel.list, static_cast<int>(i), &col);
    }
    ShowWindow(panel.input, panel.mode == Mode::DefaultApps || panel.mode == Mode::Firewall ? SW_SHOW : SW_HIDE);
    ShowWindow(panel.combo, panel.mode == Mode::Cleanup ? SW_SHOW : SW_HIDE);
    if (panel.mode == Mode::Firewall) SendMessageW(panel.input, EM_SETREADONLY, TRUE, 0);
    if (panel.mode == Mode::DefaultApps) SetWindowTextW(panel.input, L".txt");
    if (panel.mode == Mode::Update) EnableWindow(panel.buttons[2], FALSE);
    if (panel.mode == Mode::Cleanup) CleanupRoots(panel);
    SetWindowLongPtrW(panel.hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(&panel));
    Place(panel);
    EnableWindow(state.hwnd, FALSE);
    ShowWindow(panel.hwnd, SW_SHOW);
    UpdateWindow(panel.hwnd);
    SetForegroundWindow(panel.hwnd);
    if (panel.mode != Mode::Cleanup) Refresh(panel);
    MSG message{};
    while (panel.hwnd) {
        const BOOL result = GetMessageW(&message, nullptr, 0, 0);
        if (result <= 0) {
            if (result == 0) PostQuitMessage(static_cast<int>(message.wParam));
            break;
        }
        if (!IsDialogMessageW(panel.hwnd, &message)) {
            TranslateMessage(&message);
            DispatchMessageW(&message);
        }
    }
    if (panel.hwnd && IsWindow(panel.hwnd)) DestroyWindow(panel.hwnd);
    if (IsWindow(owner_window)) { EnableWindow(owner_window, TRUE); SetForegroundWindow(owner_window); }
}
}
