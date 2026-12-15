#include "office_system_panel.h"
#include "app_internal.h"
#include "office_associations.h"
#include "office_cleanup.h"
#include "office_memory.h"
#include "session.h"
#include "../common/localization.h"
#include <commctrl.h>
#include <shellapi.h>
#include <shlobj.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

namespace pulse::office {
namespace {
using I = l10n::StringId;
constexpr wchar_t kClass[] = L"Pulse.OfficeSystemTools";
constexpr UINT_PTR kTimer = 17421;
constexpr int kButtonBase = 501, kList = 601, kInput = 602;
enum class Mode { Memory, Cleanup, DefaultApps };
enum class Work { None, MemoryRead, MemoryTrim, CleanupScan, CleanupDelete, Association, EmptyRecycle };
struct Row { std::wstring name, status, location; };
struct Job {
    std::atomic_bool done{false}, cancel{false};
    Work work = Work::None;
    DWORD error = ERROR_SUCCESS;
    HRESULT hr = S_OK;
    std::wstring message;
    MemoryStatus memory;
    MemoryTrimResult trimmed;
    CleanupScan scan;
    CleanupResult cleaned;
    FileAssociations associations;
    std::vector<Row> rows;
};
struct Panel {
    AppState* state = nullptr;
    Mode mode = Mode::Memory;
    HWND hwnd = nullptr, hint = nullptr, list = nullptr, status = nullptr, input = nullptr;
    HWND combo = nullptr, close = nullptr;
    std::array<HWND, 9> buttons{};
    std::array<I, 9> labels{};
    int button_count = 0;
    float scale = 1.0f;
    bool closing = false;
    std::shared_ptr<Job> job;
    CleanupScan scan;
    std::vector<std::wstring> cleanup_roots;
    std::vector<Row> rows;
};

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
void Finish(Panel& p) {
    if (!p.job || !p.job->done.load(std::memory_order_acquire)) return;
    KillTimer(p.hwnd, kTimer);
    auto job = std::move(p.job);
    SetButtonsEnabled(p, true);
    if (p.closing) { DestroyWindow(p.hwnd); return; }
    if (job->error) {
        auto text = ErrorText(job->error);
        Status(p, text);
        return;
    }
    if (FAILED(job->hr)) {
        auto text = ErrorText(HRESULT_FACILITY(job->hr) == FACILITY_WIN32
            ? HRESULT_CODE(job->hr) : static_cast<DWORD>(job->hr));
        if (job->hr == HRESULT_FROM_WIN32(ERROR_ACCESS_DENIED))
            text += L"\r\n" + l10n::Get(I::OfficeSysAdminRequired);
        Status(p, text);
        return;
    }
    switch (job->work) {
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
    case Work::Association:
        Populate(p, std::move(job->rows));
        Status(p, job->message);
        break;
    case Work::EmptyRecycle: Status(p, l10n::Get(I::OfficeSysSuccess)); break;
    case Work::None: break;
    }
}

void Refresh(Panel& p) {
    switch (p.mode) {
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
            for (const auto& item : job.associations.apps) {
                std::wstring mark = item.recommended ? L"★" : L"";
                if (IsMissingAssociationExecutable(item.executable)) {
                    if (!mark.empty()) mark += L" · ";
                    mark += l10n::Get(I::OfficeSysAssociationMissing);
                }
                job.rows.push_back({item.display_name.empty() ? item.id : item.display_name,
                    std::move(mark), item.executable.empty() ? item.app_user_model_id : item.executable});
            }
            if (FAILED(job.associations.handlers_error) || FAILED(current.error))
                job.message = l10n::Get(I::OfficeSysPartial);
        });
        break;
    }
    }
}

void Action(Panel& p, int index) {
    if (p.job || index < 0 || index >= p.button_count) return;
    const bool changes_system = (p.mode == Mode::Memory && index > 0) ||
        p.mode == Mode::Cleanup || (p.mode == Mode::DefaultApps && index > 0);
    if (p.state->isolatedTest && changes_system) {
        Status(p, l10n::Get(I::OfficeSysIsolatedBlocked));
        return;
    }
    if (p.mode == Mode::Memory) {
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
    } else if (p.mode == Mode::DefaultApps) {
        if (index == 0) Refresh(p);
        else {
            const HRESULT result = OpenDefaultAppsSettings(p.hwnd);
            if (FAILED(result)) Status(p, ErrorText(HRESULT_FACILITY(result) == FACILITY_WIN32
                ? HRESULT_CODE(result) : static_cast<DWORD>(result)));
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
            const bool read_only = work == Work::MemoryRead || work == Work::CleanupScan || work == Work::Association;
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
        AddCleanupRoot(p, I::OfficeSysCleanupNpm, local + kNpmCacheSuffix);
        AddCleanupRoot(p, I::OfficeSysCleanupPnpm, local + kPnpmCacheSuffix);
        AddCleanupRoot(p, I::OfficeSysCleanupPip, local + kPipCacheSuffix);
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
    case Mode::Memory: buttons({I::Refresh, I::OfficeSysMemoryRun}); break;
    case Mode::Cleanup: buttons({I::OfficeSysCleanupScan, I::OfficeSysCleanupRun, I::OfficeSysEmptyRecycle}); break;
    case Mode::DefaultApps: buttons({I::OfficeSysDefaultQuery, I::OfficeSysDefaultOpen}); break;
    }
}

I Title(Mode mode) {
    switch (mode) {
    case Mode::Memory: return I::OfficeSystemMemory;
    case Mode::Cleanup: return I::OfficeSystemCleanup;
    case Mode::DefaultApps: return I::OfficeSystemDefaultApps;
    }
    return I::OfficeSystemTools;
}

I Hint(Mode mode) {
    switch (mode) {
    case Mode::Memory: return I::OfficeSysMemoryHint;
    case Mode::Cleanup: return I::OfficeSysCleanupHint;
    case Mode::DefaultApps: return I::OfficeSysDefaultHint;
    }
    return I::OfficeSystemTools;
}

} // namespace

void ShowSystemPanel(AppState& state, const std::wstring& tool) {
    Panel panel;
    panel.state = &state;
    const HWND owner_window = state.hwnd;
    panel.scale = state.scale > 0 ? state.scale : 1.0f;
    if (tool == L"memory") panel.mode = Mode::Memory;
    else if (tool == L"cleanup") panel.mode = Mode::Cleanup;
    else if (tool == L"default-apps" || tool == L"open-with") panel.mode = Mode::DefaultApps;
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
    ShowWindow(panel.input, panel.mode == Mode::DefaultApps ? SW_SHOW : SW_HIDE);
    ShowWindow(panel.combo, panel.mode == Mode::Cleanup ? SW_SHOW : SW_HIDE);
    if (panel.mode == Mode::DefaultApps) SetWindowTextW(panel.input, L".txt");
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
