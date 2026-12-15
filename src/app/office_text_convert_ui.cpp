#include "office_text_convert_ui.h"
#include "office_text_convert.h"
#include "office_pdf_text.h"
#include "app_internal.h"
#include "app_navigation.h"
#include "../common/localization.h"
#include "../common/path_utils.h"
#include "../index/document_reader.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>

namespace pulse {
namespace {
using I = l10n::StringId;
using E = office::TextEncoding;
constexpr wchar_t kClass[] = L"Pulse.TextConvertDialog";
constexpr wchar_t kProperty[] = L"Pulse.TextConvertDialog.Window";
constexpr int kStart = 201, kClose = 202;
enum class Conversion { Encoding, PdfText };
struct Job {
    std::atomic_bool cancel{false}, done{false};
    std::atomic<int> processed{0}, converted{0}, failed{0};
    std::mutex mutex;
    std::wstring first_failure;
    std::wstring pdf_failures;
    std::vector<std::wstring> failed_paths;
};
struct Dialog {
    AppState* state = nullptr;
    HWND owner = nullptr, header = nullptr, files = nullptr, source_label = nullptr,
         source = nullptr, target_label = nullptr, target = nullptr, hint = nullptr,
         status = nullptr, start = nullptr, close = nullptr;
    float scale = 1.0f;
    bool running = false, finished = false;
    Conversion conversion = Conversion::Encoding;
    std::vector<std::wstring> paths;
    std::shared_ptr<Job> job;
};
std::vector<std::wstring> SelectedPaths(AppState& state, Conversion conversion) {
    const auto* tab = ActiveTab(state);
    if (!tab || !tab->snapshot || tab->loading || !tab->SelectedCount()) return {};
    constexpr std::wstring_view extensions[] = {L".txt", L".md", L".csv", L".tsv", L".log",
        L".json", L".xml", L".ini", L".cfg", L".yaml", L".yml", L".html", L".htm",
        L".css", L".js", L".ts", L".py", L".c", L".cpp", L".h", L".hpp", L".sql"};
    std::vector<std::wstring> paths;
    for (int index : tab->SelectedIndices()) {
        if (index < 0 || static_cast<size_t>(index) >= tab->EntryCount()) return {};
        const auto& entry = tab->EntryAt(static_cast<size_t>(index));
        if (entry.is_dir || entry.is_reparse || entry.cloud_recall || entry.change_record_only ||
            (entry.attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE))) return {};
        auto path = pulse::path::StripExtendedPathPrefix(EntryFullPath(*tab, index));
        if (path.empty()) return {};
        switch (conversion) {
        case Conversion::Encoding: {
            auto ext = std::filesystem::path(path).extension().wstring();
            std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t ch) { return static_cast<wchar_t>(towlower(ch)); });
            if (std::find(std::begin(extensions), std::end(extensions), ext) == std::end(extensions)) return {};
            break;
        }
        case Conversion::PdfText: if (!office::IsPdfTextExportPath(path)) return {}; break;
        }
        paths.push_back(std::move(path));
    }
    return paths;
}
HWND Control(HWND parent, const wchar_t* type, const std::wstring& text, DWORD style, int id = 0, DWORD ex = 0) {
    HWND h = CreateWindowExW(ex, type, text.c_str(), WS_CHILD | WS_VISIBLE | style, 0, 0, 1, 1,
        parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), GetModuleHandleW(nullptr), nullptr);
    if (h) SendMessageW(h, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), FALSE);
    return h;
}
std::wstring CountText(I id, int a, int b = -1) {
    wchar_t buf[512]{};
    const auto fmt = l10n::Get(id);
    if (b < 0) swprintf_s(buf, fmt.c_str(), a); else swprintf_s(buf, fmt.c_str(), a, b);
    return buf;
}
std::wstring ErrorMessage(unsigned long error, Conversion conversion) {
    if (conversion == Conversion::PdfText) {
        if (error == ERROR_NO_DATA) return l10n::Get(I::OfficePdfTextEmpty);
        if (error == ERROR_INVALID_PASSWORD) return l10n::Get(I::OfficePdfTextEncrypted);
        if (error == ERROR_BAD_FORMAT) return l10n::Get(I::OfficePdfTextBadFormat);
    }
    wchar_t* message = nullptr;
    const DWORD count = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
        FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, error, 0, reinterpret_cast<wchar_t*>(&message), 0, nullptr);
    std::wstring text = count && message ? std::wstring(message, count) : std::to_wstring(error);
    if (message) LocalFree(message);
    while (!text.empty() && (text.back() == L'\r' || text.back() == L'\n' || text.back() == L' ')) text.pop_back();
    return text + L" (" + std::to_wstring(error) + L")";
}
void Layout(HWND hwnd, const Dialog& d) {
    RECT r{}; GetClientRect(hwnd, &r);
    const auto px = [s = d.scale](int n) { return static_cast<int>(std::lround(n * s)); };
    const int margin = px(16), width = (std::max)(1, static_cast<int>(r.right) - 2 * margin);
    MoveWindow(d.header, margin, px(14), width, px(22), TRUE);
    MoveWindow(d.files, margin, px(40), width, px(d.conversion == Conversion::PdfText ? 167 : 100), TRUE);
    MoveWindow(d.source_label, margin, px(150), px(130), px(22), TRUE);
    MoveWindow(d.source, margin + px(135), px(147), width - px(135), px(200), TRUE);
    MoveWindow(d.target_label, margin, px(183), px(130), px(22), TRUE);
    MoveWindow(d.target, margin + px(135), px(180), width - px(135), px(200), TRUE);
    MoveWindow(d.hint, margin, px(217), width, px(50), TRUE);
    MoveWindow(d.status, margin, px(271), width, px(58), TRUE);
    MoveWindow(d.start, margin, r.bottom - px(46), px(96), px(30), TRUE);
    MoveWindow(d.close, margin + px(104), r.bottom - px(46), px(96), px(30), TRUE);
}
void Start(HWND hwnd, Dialog& d) {
    if (d.running || d.finished || d.paths.empty()) return;
    constexpr E values[] = {E::Auto, E::Utf8, E::Utf8Bom, E::Utf16Le, E::Utf16Be, E::Gb18030};
    const auto source = SendMessageW(d.source, CB_GETCURSEL, 0, 0);
    const auto target = SendMessageW(d.target, CB_GETCURSEL, 0, 0);
    const bool encoding = d.conversion == Conversion::Encoding;
    if (encoding && (source < 0 || source >= 6 || target < 0 || target >= 5)) return;
    auto job = std::make_shared<Job>(); d.job = job; d.running = true;
    EnableWindow(d.start, FALSE); EnableWindow(d.close, d.conversion == Conversion::PdfText);
    if (d.conversion == Conversion::PdfText) SetWindowTextW(d.close, l10n::Get(I::Cancel).c_str());
    EnableWindow(d.source, FALSE); EnableWindow(d.target, FALSE);
    if (!SetTimer(hwnd, 1, 120, nullptr)) {
        d.job.reset(); d.running = false;
        EnableWindow(d.start, TRUE); EnableWindow(d.close, TRUE);
        EnableWindow(d.source, TRUE); EnableWindow(d.target, TRUE);
        return;
    }
    try {
        std::thread([job, paths = d.paths, conversion = d.conversion,
                     from = values[encoding ? source : 0], to = values[encoding ? target + 1 : 1]] {
            index::DocumentReadSession pdf_session;
            for (const auto& path : paths) {
                if (job->cancel.load()) break;
                unsigned long error = ERROR_GEN_FAILURE;
                try {
                    switch (conversion) {
                    case Conversion::Encoding: error = office::ConvertTextFile(path, from, to, &job->cancel).error; break;
                    case Conversion::PdfText: error = office::ExportPdfText(path, &job->cancel).error; break;
                    }
                } catch (...) { error = ERROR_NOT_ENOUGH_MEMORY; }
                if (error == ERROR_CANCELLED && job->cancel.load()) break;
                if (error == 0) job->converted.fetch_add(1);
                else {
                    job->failed.fetch_add(1);
                    std::lock_guard lock(job->mutex);
                    job->failed_paths.push_back(path);
                    if (conversion == Conversion::PdfText) {
                        if (!job->pdf_failures.empty()) job->pdf_failures += L"\r\n";
                        job->pdf_failures += std::filesystem::path(path).filename().wstring() + L": " + ErrorMessage(error, conversion);
                    } else if (job->first_failure.empty()) {
                        job->first_failure = std::filesystem::path(path).filename().wstring() + L": " + ErrorMessage(error, conversion);
                    }
                }
                job->processed.fetch_add(1);
            }
            job->done.store(true, std::memory_order_release);
        }).detach();
    } catch (...) {
        job->failed_paths = d.paths;
        job->failed.store(static_cast<int>(d.paths.size()));
        job->done.store(true);
    }
}
LRESULT CALLBACK Proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    auto* d = reinterpret_cast<Dialog*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!d) return DefWindowProcW(hwnd, msg, wp, lp);
    switch (msg) {
    case WM_SIZE: Layout(hwnd, *d); return 0;
    case WM_TIMER:
        if (wp == 1 && d->job) {
            if (!d->job->done.load(std::memory_order_acquire)) {
                SetWindowTextW(d->status, CountText(I::OfficeImageConvertWorking, d->job->processed.load(), static_cast<int>(d->paths.size())).c_str());
            } else {
                KillTimer(hwnd, 1);
                const bool pdf = d->conversion == Conversion::PdfText;
                const bool cancelled = pdf && d->job->cancel.load() &&
                    d->job->processed.load() < static_cast<int>(d->paths.size());
                auto status = CountText(cancelled ? I::OfficePdfTextCancelled : I::OfficeFilesConvertDone,
                    d->job->converted.load(), d->job->failed.load());
                { std::lock_guard lock(d->job->mutex);
                    if (!d->job->first_failure.empty()) status += L"\n" + d->job->first_failure;
                    if (!d->job->pdf_failures.empty()) SetWindowTextW(d->files, d->job->pdf_failures.c_str());
                    d->paths = std::move(d->job->failed_paths);
                }
                SetWindowTextW(d->status, status.c_str());
                const bool changed = d->job->converted.load() > 0;
                d->job.reset(); d->running = false; d->finished = cancelled || d->paths.empty();
                EnableWindow(d->close, TRUE);
                if (pdf) SetWindowTextW(d->close, l10n::Get(I::Close).c_str());
                if (!d->finished) {
                    if (!pdf) {
                        std::wstring names;
                        for (const auto& path : d->paths) { if (!names.empty()) names += L"\r\n"; names += std::filesystem::path(path).filename().wstring(); }
                        SetWindowTextW(d->files, names.c_str());
                    }
                    SetWindowTextW(d->header, CountText(I::SelectedCountFormat, static_cast<int>(d->paths.size())).c_str());
                    EnableWindow(d->source, TRUE); EnableWindow(d->target, TRUE); EnableWindow(d->start, TRUE);
                }
                SetFocus(d->close); if (changed && d->state) RefreshActiveTab(*d->state);
            }
            return 0;
        }
        break;
    case WM_COMMAND:
        if (LOWORD(wp) == kStart) { Start(hwnd, *d); return 0; }
        if (LOWORD(wp) == kClose || LOWORD(wp) == IDCANCEL) { SendMessageW(hwnd, WM_CLOSE, 0, 0); return 0; }
        break;
    case WM_CLOSE:
        if (!d->running) DestroyWindow(hwnd);
        else if (d->conversion == Conversion::PdfText) {
            d->job->cancel.store(true);
            EnableWindow(d->close, FALSE);
        }
        return 0;
    case WM_NCDESTROY: {
        if (d->job) d->job->cancel.store(true);
        const HWND owner = d->owner;
        if (IsWindow(owner)) { RemovePropW(owner, kProperty); EnableWindow(owner, TRUE); }
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0); delete d; break;
    }
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}
}
bool CanConvertTextFiles(AppState& state) { return !SelectedPaths(state, Conversion::Encoding).empty(); }
bool CanExportPdfText(AppState& state) { return !SelectedPaths(state, Conversion::PdfText).empty(); }
static void OpenConversion(AppState& state, Conversion conversion) {
    if (const auto existing = static_cast<HWND>(GetPropW(state.hwnd, kProperty))) { SetForegroundWindow(existing); return; }
    auto paths = SelectedPaths(state, conversion); if (paths.empty()) return;
    static const ATOM atom = [] { WNDCLASSW wc{}; wc.lpfnWndProc = Proc; wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW); wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
        wc.lpszClassName = kClass; return RegisterClassW(&wc); }();
    if (!atom) return;
    RECT owner{}; GetWindowRect(state.hwnd, &owner);
    const float scale = state.scale > 0 ? state.scale : 1;
    const int width = static_cast<int>(std::lround(560 * scale)), height = static_cast<int>(std::lround(420 * scale));
    const auto title = conversion == Conversion::PdfText ? I::OfficePdfTextExport : I::OfficeTextConvert;
    const auto hint = conversion == Conversion::PdfText ? I::OfficePdfTextHint : I::OfficeTextHint;
    HWND hwnd = CreateWindowExW(WS_EX_DLGMODALFRAME, kClass, l10n::Get(title).c_str(),
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN, owner.left + (owner.right - owner.left - width) / 2,
        owner.top + (owner.bottom - owner.top - height) / 2, width, height, state.hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!hwnd) return;
    auto d = std::make_unique<Dialog>(); d->state = &state; d->owner = state.hwnd; d->scale = scale; d->conversion = conversion; d->paths = std::move(paths);
    d->header = Control(hwnd, L"STATIC", CountText(I::SelectedCountFormat, static_cast<int>(d->paths.size())), SS_LEFT);
    d->files = Control(hwnd, L"EDIT", L"", WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY, 0, WS_EX_CLIENTEDGE);
    d->source_label = Control(hwnd, L"STATIC", l10n::Get(I::OfficeTextSource), SS_LEFT);
    d->source = Control(hwnd, L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL);
    d->target_label = Control(hwnd, L"STATIC", l10n::Get(I::OfficeTextTarget), SS_LEFT);
    d->target = Control(hwnd, L"COMBOBOX", L"", WS_TABSTOP | CBS_DROPDOWNLIST | WS_VSCROLL);
    d->hint = Control(hwnd, L"STATIC", l10n::Get(hint), SS_LEFT);
    d->status = Control(hwnd, L"STATIC", L"", SS_LEFT);
    d->start = Control(hwnd, L"BUTTON", l10n::Get(I::OfficeImageConvertStart), WS_TABSTOP | BS_DEFPUSHBUTTON, kStart);
    d->close = Control(hwnd, L"BUTTON", l10n::Get(I::Cancel), WS_TABSTOP | BS_PUSHBUTTON, kClose);
    if (!d->header || !d->files || !d->source_label || !d->source || !d->target_label || !d->target ||
        !d->hint || !d->status || !d->start || !d->close || !SetPropW(state.hwnd, kProperty, hwnd)) { DestroyWindow(hwnd); return; }
    std::wstring list; for (const auto& path : d->paths) { if (!list.empty()) list += L"\r\n"; list += std::filesystem::path(path).filename().wstring(); }
    SetWindowTextW(d->files, list.c_str());
    const auto automatic = l10n::Get(I::OfficeTextAuto); SendMessageW(d->source, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(automatic.c_str()));
    constexpr const wchar_t* names[] = {L"UTF-8", L"UTF-8 BOM", L"UTF-16 LE", L"UTF-16 BE", L"GB18030"};
    for (const auto* name : names) { SendMessageW(d->source, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(name)); SendMessageW(d->target, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(name)); }
    SendMessageW(d->source, CB_SETCURSEL, 0, 0); SendMessageW(d->target, CB_SETCURSEL, 0, 0);
    if (conversion != Conversion::Encoding) { ShowWindow(d->source_label, SW_HIDE); ShowWindow(d->source, SW_HIDE);
        ShowWindow(d->target_label, SW_HIDE); ShowWindow(d->target, SW_HIDE); }
    Layout(hwnd, *d); SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(d.get()));
    d.release(); EnableWindow(state.hwnd, FALSE); ShowWindow(hwnd, SW_SHOW); UpdateWindow(hwnd); SetForegroundWindow(hwnd);
}
void OpenTextConversion(AppState& state) { OpenConversion(state, Conversion::Encoding); }
void OpenPdfTextExport(AppState& state) { OpenConversion(state, Conversion::PdfText); }
} // namespace pulse
