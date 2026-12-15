#include "office_duplicates_ui.h"
#include "office_duplicates.h"
#include "native_explorer.h"
#include "app_internal.h"
#include "../common/localization.h"
#include <commctrl.h>
#include <shlobj.h>
#include <algorithm>
#include <cmath>
#include <memory>
#include <thread>

namespace pulse {
namespace {
using I = l10n::StringId;
namespace dup = office::duplicates;
constexpr wchar_t kClass[] = L"Pulse.OfficeDuplicates";
constexpr wchar_t kProperty[] = L"Pulse.OfficeDuplicates.Window";
constexpr int kRecycle = 101, kReveal = 102, kClose = 103;
struct Work {
    std::atomic_bool cancel{false}, done{false};
    dup::Progress progress;
    dup::Scan scan;
    dup::CleanResult cleaned;
    bool cleaning = false, failed = false;
};
struct Row { size_t group, file; std::wstring path; bool read_only = false; };
struct Dialog {
    HWND owner = nullptr, list = nullptr, hint = nullptr, status = nullptr, detail = nullptr;
    HWND recycle = nullptr, reveal = nullptr, close = nullptr;
    float scale = 1;
    bool cleaning = false, populated = false, consumed = false;
    std::shared_ptr<Work> work;
    std::shared_ptr<dup::Scan> scan;
    std::vector<Row> rows;
};
std::wstring Text(I id) { return l10n::Get(id); }
std::wstring Fill(std::wstring text, const wchar_t* key, uint64_t value) {
    const auto at = text.find(key);
    if (at != std::wstring::npos) text.replace(at, wcslen(key), std::to_wstring(value));
    return text;
}
std::vector<std::wstring> Roots(AppState& state) {
    const auto* tab = ActiveTab(state);
    if (!tab || !tab->snapshot || tab->loading || !tab->SelectedCount()) return {};
    std::vector<std::wstring> roots;
    for (const auto index : tab->SelectedIndices()) {
        if (index < 0 || static_cast<size_t>(index) >= tab->EntryCount()) return {};
        const auto& e = tab->EntryAt(static_cast<size_t>(index));
        if (!e.is_dir || e.is_reparse || e.cloud_recall || e.change_record_only ||
            (e.attrs & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE))) return {};
        auto path = EntryFullPath(*tab, index);
        if (path.starts_with(L"\\\\?\\")) path.erase(0, 4);
        while (path.size() > 3 && path.back() == L'\\') path.pop_back();
        if (path.size() <= 3 || path[1] != L':' || path[2] != L'\\') return {};
        roots.push_back(std::move(path));
    }
    return roots;
}
HWND Control(HWND parent, const wchar_t* cls, const std::wstring& caption, DWORD style, int id = 0, DWORD extended = 0) {
    HWND h = CreateWindowExW(extended, cls, caption.c_str(), WS_CHILD | WS_VISIBLE | style,
        0, 0, 1, 1, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), FALSE);
    return h;
}
void Layout(HWND hwnd, Dialog& d) {
    RECT r{}; GetClientRect(hwnd, &r);
    const auto dip = [&](int n) { return static_cast<int>(std::lround(n * d.scale)); };
    const int margin = dip(12), width = (std::max)(1, static_cast<int>(r.right) - 2 * margin);
    const int bottom = (std::max)(dip(280), static_cast<int>(r.bottom));
    MoveWindow(d.hint, margin, margin, width, dip(46), TRUE);
    MoveWindow(d.list, margin, dip(64), width, (std::max)(dip(60), bottom - dip(260)), TRUE);
    MoveWindow(d.detail, margin, bottom - dip(188), width, dip(84), TRUE);
    MoveWindow(d.status, margin, bottom - dip(96), width, dip(44), TRUE);
    MoveWindow(d.recycle, margin, bottom - dip(40), dip(186), dip(28), TRUE);
    MoveWindow(d.reveal, margin + dip(196), bottom - dip(40), dip(168), dip(28), TRUE);
    MoveWindow(d.close, r.right - margin - dip(90), bottom - dip(40), dip(90), dip(28), TRUE);
}
void RevealError(HWND hwnd, DWORD error) {
    wchar_t* message = nullptr;
    FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, error, 0, reinterpret_cast<wchar_t*>(&message), 0, nullptr);
    const auto text = message ? std::wstring(message) : std::to_wstring(error);
    if (message) LocalFree(message);
    MessageBoxW(hwnd, text.c_str(), Text(I::OpenPath).c_str(), MB_OK | MB_ICONERROR);
}
void Reveal(HWND hwnd, const std::wstring& path) {
    const DWORD error = app::native_explorer::OpenAsync({path, app::native_explorer::Intent::SelectFile}, hwnd);
    if (error) RevealError(hwnd, error);
}
std::vector<dup::Selection> Selected(const Dialog& d) {
    std::vector<dup::Selection> result;
    if (!d.populated || !d.scan || d.work || d.consumed) return result;
    std::vector<size_t> counts(d.scan->groups.size());
    for (size_t i = 0; i < d.rows.size(); ++i) if (ListView_GetCheckState(d.list, static_cast<int>(i))) {
        const auto& row = d.rows[i];
        if (row.read_only || ++counts[row.group] >= d.scan->groups[row.group].files.size()) return {};
        result.push_back({row.group, row.file});
    }
    return result;
}
void UpdateSelection(Dialog& d) {
    EnableWindow(d.recycle, !Selected(d).empty());
    const int row = ListView_GetNextItem(d.list, -1, LVNI_SELECTED);
    EnableWindow(d.reveal, row >= 0 && static_cast<size_t>(row) < d.rows.size());
    if (!d.consumed && row >= 0 && static_cast<size_t>(row) < d.rows.size())
        SetWindowTextW(d.detail, d.rows[static_cast<size_t>(row)].path.c_str());
}
void Populate(Dialog& d) {
    SendMessageW(d.list, WM_SETREDRAW, FALSE, 0);
    ListView_DeleteAllItems(d.list);
    ListView_EnableGroupView(d.list, TRUE);
    for (size_t gi = 0; gi < d.scan->groups.size(); ++gi) {
        const auto& group = d.scan->groups[gi];
        const bool cross_volume = dup::IsCrossVolume(group);
        auto header = Fill(Text(I::OfficeDupGroup), L"{n}", gi + 1);
        header = Fill(std::move(header), L"{bytes}", group.files.front().size);
        header += L" · " + Fill(Text(I::OfficeDupGroupSpace), L"{bytes}", dup::Reclaimable(group));
        if (cross_volume) header += L" · " + Text(I::OfficeDupCrossVolume);
        LVGROUP g{}; g.cbSize = sizeof(g); g.mask = LVGF_GROUPID | LVGF_HEADER; g.iGroupId = static_cast<int>(gi); g.pszHeader = header.data();
        ListView_InsertGroup(d.list, -1, &g);
        for (size_t fi = 0; fi < group.files.size(); ++fi) {
            const auto& file = group.files[fi];
            auto add = [&](const std::wstring& path, bool alias) {
                const int row = static_cast<int>(d.rows.size()); d.rows.push_back({gi, fi, path, cross_volume || alias || file.links != 1});
                std::wstring name = path;
                LVITEMW item{}; item.mask = LVIF_TEXT | LVIF_GROUPID; item.iItem = row; item.iGroupId = static_cast<int>(gi); item.pszText = name.data();
                ListView_InsertItem(d.list, &item);
                auto size = std::to_wstring(file.size); ListView_SetItemText(d.list, row, 1, size.data());
                auto kind = Text(file.links > 1 || alias ? I::OfficeDupHardlink : I::OfficeDupCopy);
                ListView_SetItemText(d.list, row, 2, kind.data());
            };
            add(file.path, false);
            for (const auto& alias : file.aliases) add(alias, true);
        }
    }
    SendMessageW(d.list, WM_SETREDRAW, TRUE, 0);
    InvalidateRect(d.list, nullptr, TRUE);
    d.populated = true;
    auto status = Fill(Text(d.scan->cancelled ? I::OfficeDupCancelled : I::OfficeDupSummary), L"{groups}", d.scan->groups.size());
    status = Fill(std::move(status), L"{bytes}", d.scan->reclaimable);
    status = Fill(std::move(status), L"{skip}", d.scan->skipped);
    status = Fill(std::move(status), L"{links}", d.scan->hardlinks);
    if (d.scan->limited) status += L" " + Text(I::OfficeDupLimited);
    SetWindowTextW(d.status, status.c_str());
    std::wstring issues = Text(I::OfficeDupSkipHint);
    for (const auto& issue : d.scan->issues) issues += L"\r\n" + issue.path + L" (" + std::to_wstring(issue.error) + L")";
    SetWindowTextW(d.detail, issues.c_str());
    SetWindowTextW(d.close, Text(I::Close).c_str());
}
void StartRecycle(HWND hwnd, Dialog& d) {
    if (!d.scan || d.work || d.consumed) return;
    const auto selected = Selected(d);
    if (selected.empty()) return;
    std::wstring message = Text(I::OfficeDupConfirm);
    for (const auto& item : selected) message += L"\n" + d.scan->groups[item.group].files[item.file].path;
    if (MessageBoxW(hwnd, message.c_str(), Text(I::OfficeDupTitle).c_str(), MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) != IDOK) return;
    auto work = std::make_shared<Work>(); work->cleaning = true; d.work = work; d.cleaning = true;
    EnableWindow(d.recycle, FALSE); EnableWindow(d.list, FALSE);
    SetWindowTextW(d.status, Text(I::OfficeDupChecking).c_str());
    SetWindowTextW(d.close, Text(I::Cancel).c_str());
    try {
        std::thread([work, scan = d.scan, selected] {
            try { work->cleaned = dup::Recycle(*scan, selected, work->cancel); }
            catch (...) { work->failed = true; work->cleaned.error = ERROR_NOT_ENOUGH_MEMORY; }
            work->done.store(true, std::memory_order_release);
        }).detach();
    } catch (...) { work->failed = true; work->cleaned.error = ERROR_NOT_ENOUGH_MEMORY; work->done.store(true); }
}
LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* d = reinterpret_cast<Dialog*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!d) return DefWindowProcW(hwnd, msg, wp, lp);
    switch (msg) {
    case WM_SIZE: Layout(hwnd, *d); return 0;
    case WM_GETMINMAXINFO: {
        auto* limits = reinterpret_cast<MINMAXINFO*>(lp);
        limits->ptMinTrackSize = {static_cast<LONG>(620 * d->scale), static_cast<LONG>(440 * d->scale)}; return 0;
    }
    case WM_DPICHANGED: {
        d->scale = static_cast<float>(HIWORD(wp)) / 96;
        const auto* r = reinterpret_cast<RECT*>(lp);
        SetWindowPos(hwnd, nullptr, r->left, r->top, r->right-r->left, r->bottom-r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        Layout(hwnd, *d); return 0;
    }
    case app::native_explorer::kCompletedMessage:
        if (app::native_explorer::IsCompletionFor(hwnd, lp) && wp) RevealError(hwnd, static_cast<DWORD>(wp));
        return 0;
    case WM_TIMER:
        if (d->work) {
            if (!d->work->done.load(std::memory_order_acquire)) {
                if (!d->cleaning) {
                    auto status = Fill(Text(I::OfficeDupWorking), L"{files}", d->work->progress.files.load());
                    status = Fill(std::move(status), L"{hashes}", d->work->progress.hashed.load()); SetWindowTextW(d->status, status.c_str());
                }
            } else {
                const auto work = std::move(d->work);
                if (work->cleaning) {
                    d->cleaning = false; d->consumed = true;
                    auto text = Fill(Text(I::OfficeDupCleaned), L"{n}", work->cleaned.recycled);
                    if (work->cleaned.error || work->failed) text += L" " + Text(I::OfficeDupRefused) + L" (" + std::to_wstring(work->cleaned.error) + L")";
                    SetWindowTextW(d->status, text.c_str());
                    SetWindowTextW(d->close, Text(I::Close).c_str()); EnableWindow(d->close, TRUE);
                    EnableWindow(d->list, TRUE);
                    std::wstring detail = Text(I::OfficeDupRescan);
                    for (const auto& item : work->cleaned.items) {
                        detail += L"\r\n" + std::wstring(item.recycled ? L"✓ " : L"— ") + item.path;
                        if (item.recycled) detail += L" → " + item.payload;
                        else detail += L" (" + std::to_wstring(item.error) + L")";
                    }
                    SetWindowTextW(d->detail, detail.c_str());
                } else if (work->failed) {
                    SetWindowTextW(d->status, Text(I::OfficeDupRefused).c_str()); SetWindowTextW(d->close, Text(I::Close).c_str());
                } else { d->scan = std::make_shared<dup::Scan>(std::move(work->scan)); Populate(*d); }
            }
        }
        return 0;
    case WM_NOTIFY: {
        const auto* header = reinterpret_cast<NMHDR*>(lp);
        if (header->hwndFrom != d->list) break;
        if (header->code == LVN_ITEMCHANGING) {
            const auto* change = reinterpret_cast<NMLISTVIEW*>(lp);
            if ((change->uChanged & LVIF_STATE) && ((change->uNewState & LVIS_STATEIMAGEMASK) == INDEXTOSTATEIMAGEMASK(2))) {
                if (change->iItem < 0 || static_cast<size_t>(change->iItem) >= d->rows.size() || !d->scan || d->work || d->consumed) return TRUE;
                const auto& row = d->rows[static_cast<size_t>(change->iItem)];
                if (row.read_only) return TRUE;
            }
        }
        if (header->code == LVN_ITEMCHANGED) UpdateSelection(*d);
        if (header->code == NM_DBLCLK) {
            const int row = ListView_GetNextItem(d->list, -1, LVNI_SELECTED);
            if (row >= 0 && static_cast<size_t>(row) < d->rows.size()) Reveal(hwnd, d->rows[static_cast<size_t>(row)].path);
        }
        return 0;
    }
    case WM_COMMAND:
        if (LOWORD(wp) == kRecycle) { StartRecycle(hwnd, *d); return 0; }
        if (LOWORD(wp) == kReveal) {
            const int row = ListView_GetNextItem(d->list, -1, LVNI_SELECTED);
            if (row >= 0 && static_cast<size_t>(row) < d->rows.size()) Reveal(hwnd, d->rows[static_cast<size_t>(row)].path);
            return 0;
        }
        if (LOWORD(wp) == kClose || LOWORD(wp) == IDCANCEL) { SendMessageW(hwnd, WM_CLOSE, 0, 0); return 0; }
        break;
    case WM_CLOSE:
        if (d->work) d->work->cancel.store(true);
        if (d->cleaning) { EnableWindow(d->close, FALSE); return 0; }
        DestroyWindow(hwnd); return 0;
    case WM_NCDESTROY:
        if (d->work) d->work->cancel.store(true);
        KillTimer(hwnd, 1);
        if (IsWindow(d->owner)) { RemovePropW(d->owner, kProperty); EnableWindow(d->owner, TRUE); SetActiveWindow(d->owner); }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0); delete d; break;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
}
bool CanFindOfficeDuplicates(AppState& state) { return !Roots(state).empty(); }
void OpenOfficeDuplicates(AppState& state) {
    if (const auto existing = static_cast<HWND>(GetPropW(state.hwnd, kProperty))) { SetForegroundWindow(existing); return; }
    auto roots = Roots(state); if (roots.empty()) return;
    static const ATOM atom = [] {
        WNDCLASSW c{}; c.lpfnWndProc = Proc; c.hInstance = GetModuleHandleW(nullptr); c.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        c.hbrBackground = GetSysColorBrush(COLOR_WINDOW); c.lpszClassName = kClass; return RegisterClassW(&c);
    }();
    if (!atom) return;
    RECT r{}; GetWindowRect(state.hwnd, &r);
    const float scale = state.scale > 0 ? state.scale : 1;
    const int width = static_cast<int>(840 * scale), height = static_cast<int>(600 * scale);
    HWND hwnd = CreateWindowExW(WS_EX_DLGMODALFRAME, kClass, Text(I::OfficeDupTitle).c_str(),
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_CLIPCHILDREN,
        r.left + (r.right-r.left-width)/2, r.top + (r.bottom-r.top-height)/2, width, height,
        state.hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!hwnd) return;
    auto d = std::make_unique<Dialog>(); d->owner = state.hwnd; d->scale = scale;
    d->hint = Control(hwnd, L"STATIC", Text(I::OfficeDupHint), SS_LEFT);
    d->list = Control(hwnd, WC_LISTVIEWW, L"", WS_TABSTOP | WS_VSCROLL | WS_HSCROLL | LVS_REPORT | LVS_SHOWSELALWAYS | LVS_SINGLESEL, 0, WS_EX_CLIENTEDGE);
    d->detail = Control(hwnd, L"EDIT", L"", WS_TABSTOP | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL, 0, WS_EX_CLIENTEDGE);
    d->status = Control(hwnd, L"STATIC", Fill(Fill(Text(I::OfficeDupWorking), L"{files}", 0), L"{hashes}", 0), SS_LEFT);
    d->recycle = Control(hwnd, L"BUTTON", Text(I::OfficeDupRecycle), WS_TABSTOP | BS_PUSHBUTTON, kRecycle);
    d->reveal = Control(hwnd, L"BUTTON", Text(I::OpenPath), WS_TABSTOP | BS_PUSHBUTTON, kReveal);
    d->close = Control(hwnd, L"BUTTON", Text(I::Cancel), WS_TABSTOP | BS_PUSHBUTTON, kClose);
    if (!d->hint || !d->list || !d->detail || !d->status || !d->recycle || !d->reveal || !d->close || !SetPropW(state.hwnd, kProperty, hwnd)) { DestroyWindow(hwnd); return; }
    ListView_SetExtendedListViewStyle(d->list, LVS_EX_CHECKBOXES | LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
    const I names[] = {I::OfficeDupPath, I::ColumnSize, I::ColumnType};
    const int widths[] = {540, 110, 145};
    for (int i = 0; i < 3; ++i) {
        auto name = Text(names[i]); LVCOLUMNW column{}; column.mask = LVCF_TEXT | LVCF_WIDTH; column.pszText = name.data(); column.cx = static_cast<int>(widths[i]*scale);
        ListView_InsertColumn(d->list, i, &column);
    }
    EnableWindow(d->recycle, FALSE); EnableWindow(d->reveal, FALSE);
    auto work = std::make_shared<Work>(); d->work = work;
    try {
        std::thread([work, roots = std::move(roots)] {
            try { work->scan = dup::Find(roots, work->cancel, work->progress); }
            catch (...) { work->failed = true; }
            work->done.store(true, std::memory_order_release);
        }).detach();
    } catch (...) { work->failed = true; work->done.store(true); }
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(d.get())); Layout(hwnd, *d); d.release();
    SetTimer(hwnd, 1, 80, nullptr); EnableWindow(state.hwnd, FALSE); ShowWindow(hwnd, SW_SHOW); UpdateWindow(hwnd); SetForegroundWindow(hwnd);
}
}
