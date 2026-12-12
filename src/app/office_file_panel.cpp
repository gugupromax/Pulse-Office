#include "office_file_panel.h"
#include "office_file_data.h"
#include "app_internal.h"
#include "../common/localization.h"
#include "../common/path_utils.h"
#include "../ops/clipboard.h"
#include "../ui/ui_renderer.h"

#include <algorithm>
#include <cmath>
#include <commctrl.h>
#include <filesystem>
#include <memory>
#include <thread>

namespace pulse {
namespace {

using StringId = l10n::StringId;
constexpr wchar_t kPanelClass[] = L"Pulse.OfficeFilePanel";
constexpr wchar_t kPanelProperty[] = L"Pulse.OfficeFilePanel.Window";
constexpr UINT_PTR kJobTimer = 1;
constexpr int kPrimaryButton = 101;
constexpr int kCloseButton = 102;

enum class JobKind { Read, Save, Ocr };

struct Job {
    std::atomic_bool cancelled{false};
    std::atomic_bool complete{false};
    JobKind kind;
    office::SaveOutcome saved;
    bool read = false;
    office::Document document;
    std::wstring recognized;
};

struct Panel {
    HWND owner = nullptr;
    HWND header = nullptr;
    HWND text = nullptr;
    HWND status = nullptr;
    HWND primary = nullptr;
    HWND close = nullptr;
    std::wstring path;
    OfficeFileAction action = OfficeFileAction::Edit;
    office::Document document;
    std::shared_ptr<Job> job;
    RECT bounds{};
    float scale = 1.0f;
    bool ready = false;
};

std::wstring Candidate(AppState& s, OfficeFileAction action) {
    const auto* tab = ActiveTab(s);
    if (!tab || !tab->snapshot || tab->loading || tab->SelectedCount() != 1) return {};
    const auto selected = tab->SelectedIndices();
    if (selected.size() != 1 || selected.front() < 0 ||
        static_cast<size_t>(selected.front()) >= tab->EntryCount()) return {};
    const int index = selected.front();
    const auto& entry = tab->EntryAt(static_cast<size_t>(index));
    if (entry.is_dir || entry.is_reparse || entry.cloud_recall || entry.change_record_only ||
        entry.attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE))
        return {};
    auto path = EntryFullPath(*tab, index);
    const auto display = pulse::path::StripExtendedPathPrefix(path);
    if (display.size() < 4 || display[1] != L':' || display[2] != L'\\') return {};
    const auto ext = std::filesystem::path(entry.name).extension().wstring();
    const auto is = [&](const wchar_t* expected) { return _wcsicmp(ext.c_str(), expected) == 0; };
    if (action == OfficeFileAction::Edit) {
        if ((entry.attrs & FILE_ATTRIBUTE_READONLY) || entry.size > 1024 * 1024 ||
            !(is(L".txt") || is(L".md") || is(L".markdown"))) return {};
    } else {
        if (office::OcrWorkerPath().empty() ||
            !(is(L".pdf") || is(L".png") || is(L".jpg") || is(L".jpeg") ||
              is(L".bmp") || is(L".tif") || is(L".tiff"))) return {};
    }
    return path;
}

std::wstring EditText(HWND edit) {
    const int size = GetWindowTextLengthW(edit);
    std::wstring result(static_cast<size_t>(size) + 1, L'\0');
    result.resize(static_cast<size_t>(GetWindowTextW(edit, result.data(), size + 1)));
    return result;
}

bool CloseAllowed(const Panel& panel) {
    if (panel.job && panel.job->kind == JobKind::Save) return false;
    if (panel.action != OfficeFileAction::Edit || !panel.ready ||
        EditText(panel.text) == panel.document.text) return true;
    const auto caption = l10n::Get(StringId::OfficeEditFile);
    const auto message = l10n::Get(StringId::OfficeDiscardEdit);
    return MessageBoxW(panel.owner, message.c_str(), caption.c_str(),
        MB_OKCANCEL | MB_ICONWARNING | MB_DEFBUTTON2) == IDOK;
}

void Status(Panel& panel, StringId message) {
    SetWindowTextW(panel.status, l10n::Get(message).c_str());
}

void FinishJob(HWND hwnd, Panel& panel) {
    if (!panel.job || !panel.job->complete.load(std::memory_order_acquire)) return;
    KillTimer(hwnd, kJobTimer);
    const auto job = std::move(panel.job);
    switch (job->kind) {
    case JobKind::Read:
        if (!job->read) {
            Status(panel, StringId::OfficeReadFailed);
            return;
        }
        panel.document = std::move(job->document);
        SetWindowTextW(panel.text, panel.document.text.c_str());
        SendMessageW(panel.text, EM_SETREADONLY, FALSE, 0);
        SetWindowTextW(panel.status, L"");
        panel.ready = true;
        EnableWindow(panel.primary, TRUE);
        if (IsWindowVisible(hwnd) && GetActiveWindow() == panel.owner) SetFocus(panel.text);
        return;
    case JobKind::Save:
        if (job->saved.result == office::SaveResult::Saved) {
            DestroyWindow(hwnd);
            return;
        }
        Status(panel, job->saved.result == office::SaveResult::Changed
            ? StringId::OfficeFileChanged : StringId::OfficeSaveFailed);
        SendMessageW(panel.text, EM_SETREADONLY, FALSE, 0);
        EnableWindow(panel.primary, TRUE);
        EnableWindow(panel.close, TRUE);
        if (!job->saved.backup.empty()) {
            const auto message = l10n::Get(StringId::OfficeSaveVersionsKept) + L"\n\n" +
                pulse::path::StripExtendedPathPrefix(job->saved.backup) + L"\n" +
                pulse::path::StripExtendedPathPrefix(job->saved.draft);
            MessageBoxW(panel.owner, message.c_str(), l10n::Get(StringId::OfficeEditFile).c_str(),
                MB_OK | MB_ICONWARNING);
        }
        return;
    case JobKind::Ocr:
        if (!job->read) {
            Status(panel, StringId::OfficeOcrFailed);
            return;
        }
        if (job->recognized.empty()) {
            Status(panel, StringId::OfficeNoText);
            return;
        }
        SetWindowTextW(panel.text, job->recognized.c_str());
        SetWindowTextW(panel.status, L"");
        panel.ready = true;
        EnableWindow(panel.primary, TRUE);
        return;
    }
}

void BeginJob(HWND hwnd, Panel& panel, JobKind kind, std::wstring text = {}) {
    auto job = std::make_shared<Job>();
    job->kind = kind;
    if (kind == JobKind::Save) job->document = panel.document;
    panel.job = job;
    EnableWindow(panel.primary, FALSE);
    SendMessageW(panel.text, EM_SETREADONLY, TRUE, 0);
    EnableWindow(panel.close, kind != JobKind::Save);
    Status(panel, kind == JobKind::Ocr ? StringId::OfficeOcrWorking : StringId::PickerLoading);
    SetTimer(hwnd, kJobTimer, 40, nullptr);
    try {
        std::thread([job, path = panel.path, text = std::move(text)] {
            try {
                switch (job->kind) {
                case JobKind::Read: job->read = office::LoadDocument(path, job->document); break;
                case JobKind::Save: job->saved = office::SaveDocument(path, job->document, text); break;
                case JobKind::Ocr: job->read = office::RecognizeText(path, job->cancelled, job->recognized); break;
                }
            } catch (...) {
                job->read = false;
                job->saved = {};
            }
            job->complete.store(true, std::memory_order_release);
        }).detach();
    } catch (...) {
        job->complete.store(true, std::memory_order_release);
    }
}

void DoPrimary(HWND hwnd, Panel& panel) {
    if (!panel.ready || panel.job) return;
    auto text = EditText(panel.text);
    if (panel.action == OfficeFileAction::Ocr) {
        ops::WriteClipboardText(text);
    } else if (text == panel.document.text) {
        DestroyWindow(hwnd);
    } else {
        BeginJob(hwnd, panel, JobKind::Save, std::move(text));
    }
}

void PlaceChildren(HWND hwnd, const Panel& panel) {
    RECT bounds{};
    GetClientRect(hwnd, &bounds);
    const auto dip = [scale = panel.scale](int value) {
        return static_cast<int>(std::lround(static_cast<float>(value) * scale));
    };
    const int margin = dip(10);
    const int width = (std::max)(1, static_cast<int>(bounds.right) - 2 * margin);
    const int button_height = dip(28);
    const int button_width = (std::min)(dip(88), width / 2);
    const int bar = (std::max)(dip(56), static_cast<int>(bounds.bottom) - margin - button_height);
    const int status_top = (std::max)(dip(49), bar - dip(45));
    MoveWindow(panel.header, margin, margin, width, dip(21), TRUE);
    MoveWindow(panel.text, margin, dip(36), width, (std::max)(1, status_top - dip(40)), TRUE);
    MoveWindow(panel.status, margin, status_top, width, (std::max)(1, bar - status_top - dip(3)), TRUE);
    MoveWindow(panel.primary, margin, bar, button_width, button_height, TRUE);
    MoveWindow(panel.close, margin + button_width + dip(7), bar, button_width, button_height, TRUE);
}

LRESULT CALLBACK EditKeys(HWND edit, UINT message, WPARAM key, LPARAM args, UINT_PTR id, DWORD_PTR context) {
    if (message == WM_NCDESTROY) RemoveWindowSubclass(edit, EditKeys, id);
    const auto panel = reinterpret_cast<HWND>(context);
    if (message == WM_KEYDOWN && key == VK_ESCAPE) {
        SendMessageW(panel, WM_CLOSE, 0, 0);
        return 0;
    }
    if (message == WM_KEYDOWN && key == 'S' && (GetKeyState(VK_CONTROL) < 0)) {
        const auto* state = reinterpret_cast<Panel*>(GetWindowLongPtrW(panel, GWLP_USERDATA));
        if (state && state->action == OfficeFileAction::Edit) {
            SendMessageW(panel, WM_COMMAND, kPrimaryButton, 0);
            return 0;
        }
    }
    return DefSubclassProc(edit, message, key, args);
}

LRESULT CALLBACK PanelProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* panel = reinterpret_cast<Panel*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!panel) return DefWindowProcW(hwnd, message, wparam, lparam);
    switch (message) {
    case WM_SIZE: PlaceChildren(hwnd, *panel); return 0;
    case WM_TIMER:
        if (wparam == kJobTimer) { FinishJob(hwnd, *panel); return 0; }
        break;
    case WM_COMMAND:
        if (LOWORD(wparam) == kPrimaryButton) { DoPrimary(hwnd, *panel); return 0; }
        if (LOWORD(wparam) != kCloseButton) break;
        [[fallthrough]];
    case WM_CLOSE:
        if (CloseAllowed(*panel)) DestroyWindow(hwnd);
        return 0;
    case WM_NCDESTROY: {
        if (panel->job) panel->job->cancelled.store(true);
        const HWND owner = panel->owner;
        RemovePropW(owner, kPanelProperty);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        delete panel;
        InvalidateRect(owner, nullptr, FALSE);
        break;
    }
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

HWND CreateControl(HWND parent, const wchar_t* class_name, const std::wstring& caption,
                   DWORD style, int id = 0, DWORD extended = 0) {
    HWND control = CreateWindowExW(extended, class_name, caption.c_str(), WS_CHILD | WS_VISIBLE | style,
        0, 0, 1, 1, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    if (control)
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), FALSE);
    return control;
}

}

bool CanOpenOfficeFile(AppState& s, OfficeFileAction action) {
    return !Candidate(s, action).empty();
}

bool CanCloseOfficeFilePanel(AppState& s) {
    const auto hwnd = static_cast<HWND>(GetPropW(s.hwnd, kPanelProperty));
    const auto* panel = hwnd ? reinterpret_cast<Panel*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA)) : nullptr;
    return !panel || CloseAllowed(*panel);
}

void CloseOfficeFilePanel(AppState& s) {
    if (const auto hwnd = static_cast<HWND>(GetPropW(s.hwnd, kPanelProperty))) DestroyWindow(hwnd);
}

void OpenOfficeFile(AppState& s, OfficeFileAction action) {
    auto path = Candidate(s, action);
    if (path.empty() || !CanCloseOfficeFilePanel(s)) return;
    CloseOfficeFilePanel(s);

    static const ATOM panel_class = [] {
        WNDCLASSW wc{};
        wc.lpfnWndProc = PanelProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
        wc.lpszClassName = kPanelClass;
        return RegisterClassW(&wc);
    }();
    if (!panel_class) return;
    HWND hwnd = CreateWindowExW(WS_EX_LAYERED, kPanelClass, L"", WS_CHILD | WS_CLIPCHILDREN | WS_CLIPSIBLINGS,
        0, 0, 0, 0, s.hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!hwnd) return;
    auto panel = std::make_unique<Panel>();
    panel->owner = s.hwnd;
    panel->scale = s.scale;
    panel->path = std::move(path);
    panel->action = action;
    panel->header = CreateControl(hwnd, L"STATIC", std::filesystem::path(panel->path).filename().wstring(), SS_ENDELLIPSIS);
    panel->status = CreateControl(hwnd, L"STATIC", L"", SS_LEFT);
    panel->text = CreateControl(hwnd, L"EDIT", L"",
        WS_TABSTOP | WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_WANTRETURN | ES_READONLY, 0, WS_EX_CLIENTEDGE);
    panel->primary = CreateControl(hwnd, L"BUTTON",
        l10n::Get(action == OfficeFileAction::Edit ? StringId::Save : StringId::Copy),
        WS_TABSTOP | BS_PUSHBUTTON, kPrimaryButton);
    panel->close = CreateControl(hwnd, L"BUTTON", l10n::Get(StringId::Close), WS_TABSTOP | BS_PUSHBUTTON, kCloseButton);
    if (!panel->header || !panel->status || !panel->text || !panel->primary || !panel->close ||
        !SetLayeredWindowAttributes(hwnd, 0, 255, LWA_ALPHA) || !SetPropW(s.hwnd, kPanelProperty, hwnd)) {
        DestroyWindow(hwnd);
        return;
    }
    SendMessageW(panel->text, EM_SETLIMITTEXT, 1024 * 1024, 0);
    SetWindowSubclass(panel->text, EditKeys, 1, reinterpret_cast<DWORD_PTR>(hwnd));
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(panel.get()));
    auto* active = panel.release();
    s.quickPreview->Close();
    s.showDetailsPanel = true;
    s.renderer.SetDetailsPanelVisible(true);
    InvalidateRect(s.hwnd, nullptr, FALSE);
    BeginJob(hwnd, *active, action == OfficeFileAction::Edit ? JobKind::Read : JobKind::Ocr);
}

bool SyncOfficeFilePanel(AppState& s) {
    const auto hwnd = static_cast<HWND>(GetPropW(s.hwnd, kPanelProperty));
    if (!hwnd) return false;
    RECT client{};
    GetClientRect(s.hwnd, &client);
    const auto bounds = s.renderer.DetailsPanelRect(static_cast<float>(client.right), static_cast<float>(client.bottom));
    const bool show = s.showDetailsPanel && !s.hidden_to_tray && !IsIconic(s.hwnd) &&
        !s.quickPreview->visible() && (!s.menu || !s.menu->IsOpen()) &&
        bounds.right - bounds.left > 2.0f && bounds.bottom - bounds.top > 2.0f;
    if (show) {
        auto* panel = reinterpret_cast<Panel*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!panel) return false;
        const bool scale_changed = panel->scale != s.scale;
        if (scale_changed) panel->scale = s.scale;
        const RECT position{static_cast<LONG>(bounds.left) + 1, static_cast<LONG>(bounds.top) + 1,
            static_cast<LONG>(bounds.right) - 1, static_cast<LONG>(bounds.bottom) - 1};
        if (!IsWindowVisible(hwnd) || !EqualRect(&panel->bounds, &position)) {
            panel->bounds = position;
            SetWindowPos(hwnd, HWND_TOP, position.left, position.top, position.right - position.left,
                position.bottom - position.top, SWP_NOACTIVATE | SWP_SHOWWINDOW);
        }
        if (scale_changed) PlaceChildren(hwnd, *panel);
    } else if (IsWindowVisible(hwnd)) ShowWindow(hwnd, SW_HIDE);
    return true;
}
}
