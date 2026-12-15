// office_image_convert.cpp — 图片转换: decodes the selected images with WIC and
// writes a new file beside each original. Reachable from the file context menu;
// the dialog is modeless but owns the main window while it is open.
#include "office_image_convert.h"
#include "office_image.h"
#include "app_internal.h"
#include "app_commands.h"
#include "app_navigation.h"

#include "../common/localization.h"
#include "../common/path_utils.h"

#include <algorithm>
#include <atomic>
#include <commctrl.h>
#include <cwchar>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include <windows.h>

namespace pulse {
namespace {

using StringId = l10n::StringId;

constexpr wchar_t kDialogClass[] = L"Pulse.ImageConvertDialog";
constexpr wchar_t kDialogProperty[] = L"Pulse.ImageConvertDialog.Window";
constexpr UINT_PTR kJobTimer = 1;
constexpr int kStartButton = 201;
constexpr int kCloseButton = 202;
constexpr int kFormatBase = 210;
struct FormatOption { office::ImageOutputFormat value; StringId label; };
constexpr FormatOption kFormats[] = {
    {office::ImageOutputFormat::Png, StringId::OfficeImageConvertPng},
    {office::ImageOutputFormat::Jpeg, StringId::OfficeImageConvertJpeg},
    {office::ImageOutputFormat::Webp, StringId::OfficeImageConvertWebp},
    {office::ImageOutputFormat::Tiff, StringId::OfficeImageConvertTiff},
    {office::ImageOutputFormat::Bmp, StringId::OfficeImageConvertBmp},
};

struct ConvertJob {
    std::atomic_bool cancelled{false};
    std::atomic_bool complete{false};
    std::atomic<int> processed{0};
    std::atomic<int> converted{0};
    std::atomic<int> failed{0};
    std::mutex mutex;
    std::wstring first_failure;
};

struct Dialog {
    AppState* state = nullptr;
    HWND owner = nullptr;
    HWND header = nullptr;
    HWND files = nullptr;
    HWND format_label = nullptr;
    HWND formats[std::size(kFormats)]{};
    HWND hint = nullptr;
    HWND status = nullptr;
    HWND start = nullptr;
    HWND close = nullptr;
    int format_count = 0;
    int format_index = 0;
    std::vector<FormatOption> format_values;
    std::vector<std::wstring> paths;
    std::shared_ptr<ConvertJob> job;
    float scale = 1.0f;
    bool running = false;
    bool finished = false;
};

std::vector<std::wstring> SelectedImagePaths(AppState& state) {
    const auto* tab = ActiveTab(state);
    if (!tab || !tab->snapshot || tab->loading || tab->SelectedCount() == 0) return {};
    const auto selected = tab->SelectedIndices();
    if (selected.empty()) return {};
    std::vector<std::wstring> paths;
    paths.reserve(selected.size());
    for (int index : selected) {
        if (index < 0 || static_cast<size_t>(index) >= tab->EntryCount()) return {};
        const auto& entry = tab->EntryAt(static_cast<size_t>(index));
        if (entry.is_dir || entry.is_reparse || entry.cloud_recall || entry.change_record_only ||
            entry.attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE))
            return {};
        auto path = EntryFullPath(*tab, index);
        if (path.empty()) return {};
        const auto display = pulse::path::StripExtendedPathPrefix(path);
        if (!office::IsConvertibleImage(display)) return {};
        paths.push_back(std::move(display));
    }
    return paths;
}

std::wstring FormatText(StringId id, int first, int second = -1) {
    const auto format = l10n::Get(id);
    wchar_t buffer[512]{};
    if (second >= 0) swprintf_s(buffer, format.c_str(), first, second);
    else swprintf_s(buffer, format.c_str(), first);
    return buffer;
}

std::wstring FormatName(StringId id, const std::wstring& name) {
    const auto format = l10n::Get(id);
    wchar_t buffer[512]{};
    swprintf_s(buffer, format.c_str(), name.c_str());
    return buffer;
}

std::wstring NameOf(const std::wstring& path) {
    return std::filesystem::path(path).filename().wstring();
}

HWND CreateControl(HWND parent, const wchar_t* class_name, const std::wstring& caption,
                   DWORD style, int id = 0, DWORD extended = 0) {
    HWND control = CreateWindowExW(extended, class_name, caption.c_str(), WS_CHILD | WS_VISIBLE | style,
        0, 0, 1, 1, parent, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)),
        GetModuleHandleW(nullptr), nullptr);
    if (control)
        SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(GetStockObject(DEFAULT_GUI_FONT)), FALSE);
    return control;
}

void EnableControls(Dialog& dialog, bool enable) {
    EnableWindow(dialog.start, enable);
    EnableWindow(dialog.close, enable);
    for (int i = 0; i < dialog.format_count; ++i) EnableWindow(dialog.formats[i], enable);
}

void UpdateHint(Dialog& dialog) {
    std::wstring text = l10n::Get(StringId::OfficeImageConvertHint);
    if (dialog.format_index >= 0 && dialog.format_index < dialog.format_count &&
        dialog.format_values[static_cast<size_t>(dialog.format_index)].value == office::ImageOutputFormat::Jpeg) {
        text += L"\n";
        text += l10n::Get(StringId::OfficeImageConvertJpegNote);
    }
    SetWindowTextW(dialog.hint, text.c_str());
}

void PlaceChildren(HWND hwnd, const Dialog& dialog) {
    RECT bounds{};
    GetClientRect(hwnd, &bounds);
    const auto dip = [scale = dialog.scale](int value) {
        return static_cast<int>(std::lround(static_cast<float>(value) * scale));
    };
    const int margin = dip(16);
    const int width = (std::max)(1, static_cast<int>(bounds.right) - 2 * margin);
    const int bottom = static_cast<int>(bounds.bottom);
    const int button_height = dip(30);
    const int button_width = dip(96);
    const int button_top = bottom - margin - button_height;

    MoveWindow(dialog.header, margin, dip(14), width, dip(22), TRUE);
    MoveWindow(dialog.files, margin, dip(40), width, dip(108), TRUE);
    MoveWindow(dialog.format_label, margin, dip(158), width, dip(20), TRUE);
    int x = margin;
    const int gap = dip(8);
    const int slot = dialog.format_count ? (width - (dialog.format_count - 1) * gap) / dialog.format_count : width;
    for (int i = 0; i < dialog.format_count; ++i) {
        const int item_width = (std::min)(slot, dip(i == 0 ? 128 : 96));
        MoveWindow(dialog.formats[i], x, dip(182), item_width, dip(24), TRUE);
        x += item_width + gap;
    }
    MoveWindow(dialog.hint, margin, dip(214), width, dip(44), TRUE);
    MoveWindow(dialog.status, margin, dip(266), width, (std::max)(1, button_top - dip(276)), TRUE);
    MoveWindow(dialog.start, margin, button_top, button_width, button_height, TRUE);
    MoveWindow(dialog.close, margin + button_width + dip(8), button_top, button_width, button_height, TRUE);
}

int SelectedFormat(const Dialog& dialog) {
    if (dialog.format_index >= 0 && dialog.format_index < dialog.format_count) return dialog.format_index;
    return 0;
}

void FinishJob(HWND hwnd, Dialog& dialog) {
    if (!dialog.job || !dialog.job->complete.load(std::memory_order_acquire)) return;
    KillTimer(hwnd, kJobTimer);
    const int converted = dialog.job->converted.load();
    const int failed = dialog.job->failed.load();
    std::wstring status = FormatText(StringId::OfficeImageConvertDone, converted, failed);
    std::wstring first_failure;
    {
        std::lock_guard lock(dialog.job->mutex);
        first_failure = dialog.job->first_failure;
    }
    if (!first_failure.empty()) {
        status += L"\n";
        status += FormatName(StringId::OfficeImageConvertFailedName, first_failure);
    }
    SetWindowTextW(dialog.status, status.c_str());
    dialog.job.reset();
    dialog.running = false;
    dialog.finished = true;
    EnableWindow(dialog.close, TRUE);
    SetFocus(dialog.close);
    if (converted > 0 && dialog.state) RefreshActiveTab(*dialog.state);
}

void BeginConversion(HWND hwnd, Dialog& dialog) {
    if (dialog.running || dialog.finished || dialog.job || dialog.paths.empty()) return;
    const auto format = dialog.format_values[static_cast<size_t>(SelectedFormat(dialog))].value;
    auto job = std::make_shared<ConvertJob>();
    dialog.job = job;
    dialog.running = true;
    EnableControls(dialog, false);
    SetWindowTextW(dialog.status,
        FormatText(StringId::OfficeImageConvertWorking, 0, static_cast<int>(dialog.paths.size())).c_str());
    SetTimer(hwnd, kJobTimer, 120, nullptr);
    try {
        std::thread([job, paths = dialog.paths, format] {
            for (const auto& path : paths) {
                if (job->cancelled.load(std::memory_order_acquire)) break;
                std::wstring output;
                if (office::ConvertImage(path, format, output)) {
                    job->converted.fetch_add(1, std::memory_order_relaxed);
                } else {
                    job->failed.fetch_add(1, std::memory_order_relaxed);
                    std::lock_guard lock(job->mutex);
                    if (job->first_failure.empty()) job->first_failure = NameOf(path);
                }
                job->processed.fetch_add(1, std::memory_order_release);
            }
            job->complete.store(true, std::memory_order_release);
        }).detach();
    } catch (...) {
        job->complete.store(true);
    }
}

LRESULT CALLBACK DialogProc(HWND hwnd, UINT message, WPARAM wparam, LPARAM lparam) {
    auto* dialog = reinterpret_cast<Dialog*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    if (!dialog) return DefWindowProcW(hwnd, message, wparam, lparam);
    switch (message) {
    case WM_SIZE:
        PlaceChildren(hwnd, *dialog);
        return 0;
    case WM_TIMER:
        if (wparam == kJobTimer) {
            if (dialog->job && !dialog->job->complete.load(std::memory_order_acquire)) {
                SetWindowTextW(dialog->status,
                    FormatText(StringId::OfficeImageConvertWorking,
                               dialog->job->processed.load(std::memory_order_acquire),
                               static_cast<int>(dialog->paths.size())).c_str());
            }
            FinishJob(hwnd, *dialog);
            return 0;
        }
        break;
    case WM_COMMAND: {
        const int id = LOWORD(wparam);
        if (id >= kFormatBase && id < kFormatBase + dialog->format_count) {
            dialog->format_index = id - kFormatBase;
            UpdateHint(*dialog);
            return 0;
        }
        if (id == kStartButton) {
            BeginConversion(hwnd, *dialog);
            return 0;
        }
        if (id == kCloseButton || id == IDCANCEL) {
            SendMessageW(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }
        break;
    }
    case WM_KEYDOWN:
        if (wparam == VK_ESCAPE) {
            SendMessageW(hwnd, WM_CLOSE, 0, 0);
            return 0;
        }
        if (wparam == VK_TAB) {
            const bool backwards = (GetKeyState(VK_SHIFT) & 0x8000) != 0;
            SetFocus(GetNextDlgTabItem(hwnd, GetFocus(), backwards));
            return 0;
        }
        if (wparam == VK_RETURN && !dialog->running && !dialog->finished) {
            BeginConversion(hwnd, *dialog);
            return 0;
        }
        break;
    case WM_CLOSE:
        if (dialog->running) return 0;  // wait for the batch, no half-written result
        DestroyWindow(hwnd);
        return 0;
    case WM_NCDESTROY: {
        if (dialog->job) dialog->job->cancelled.store(true);
        const HWND owner = dialog->owner;
        if (IsWindow(owner)) RemovePropW(owner, kDialogProperty);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
        delete dialog;
        if (IsWindow(owner)) {
            EnableWindow(owner, TRUE);
            SetForegroundWindow(owner);
        }
        break;
    }
    }
    return DefWindowProcW(hwnd, message, wparam, lparam);
}

} // namespace

bool CanConvertImages(AppState& state) {
    return !SelectedImagePaths(state).empty();
}

void CloseImageConversion(AppState& state) {
    if (const auto hwnd = static_cast<HWND>(GetPropW(state.hwnd, kDialogProperty))) {
        auto* dialog = reinterpret_cast<Dialog*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
        if (!dialog || !dialog->running) DestroyWindow(hwnd);
    }
}

void OpenImageConversion(AppState& state) {
    if (const auto existing = static_cast<HWND>(GetPropW(state.hwnd, kDialogProperty))) {
        SetForegroundWindow(existing);
        return;
    }
    auto paths = SelectedImagePaths(state);
    if (paths.empty()) return;

    std::vector<FormatOption> formats;
    for (const auto& option : kFormats)
        if (office::ImageOutputAvailable(option.value)) formats.push_back(option);
    if (formats.empty()) return;

    static const ATOM dialog_class = [] {
        WNDCLASSW wc{};
        wc.lpfnWndProc = DialogProc;
        wc.hInstance = GetModuleHandleW(nullptr);
        wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
        wc.hbrBackground = GetSysColorBrush(COLOR_WINDOW);
        wc.lpszClassName = kDialogClass;
        return RegisterClassW(&wc);
    }();
    if (!dialog_class) return;

    RECT owner{};
    GetWindowRect(state.hwnd, &owner);
    const float scale = state.scale > 0.0f ? state.scale : 1.0f;
    const int width = static_cast<int>(std::lround(560.0f * scale));
    const int height = static_cast<int>(std::lround(430.0f * scale));
    const int x = owner.left + ((owner.right - owner.left) - width) / 2;
    const int y = owner.top + ((owner.bottom - owner.top) - height) / 2;

    const auto hwnd = CreateWindowExW(WS_EX_DLGMODALFRAME, kDialogClass,
        l10n::Get(StringId::OfficeImageConvertTitle).c_str(),
        WS_POPUP | WS_CAPTION | WS_SYSMENU | WS_CLIPCHILDREN,
        x, y, width, height, state.hwnd, nullptr, GetModuleHandleW(nullptr), nullptr);
    if (!hwnd) return;

    auto dialog = std::make_unique<Dialog>();
    dialog->state = &state;
    dialog->owner = state.hwnd;
    dialog->scale = scale;
    dialog->paths = std::move(paths);
    dialog->format_values = std::move(formats);
    dialog->format_count = static_cast<int>(dialog->format_values.size());

    dialog->header = CreateControl(hwnd, L"STATIC",
        FormatText(StringId::OfficeImageConvertSelected, static_cast<int>(dialog->paths.size())),
        SS_LEFT);
    dialog->files = CreateControl(hwnd, L"EDIT", L"",
        WS_VSCROLL | ES_MULTILINE | ES_AUTOVSCROLL | ES_READONLY | ES_WANTRETURN, 0, WS_EX_CLIENTEDGE);
    dialog->format_label = CreateControl(hwnd, L"STATIC",
        l10n::Get(StringId::OfficeImageConvertFormat), SS_LEFT);
    for (int i = 0; i < dialog->format_count; ++i) {
        dialog->formats[i] = CreateControl(hwnd, L"BUTTON", l10n::Get(dialog->format_values[i].label),
            WS_TABSTOP | BS_AUTORADIOBUTTON | (i == 0 ? WS_GROUP : 0), kFormatBase + i);
        if (dialog->formats[i])
            SendMessageW(dialog->formats[i], BM_SETCHECK, i == 0 ? BST_CHECKED : BST_UNCHECKED, 0);
    }
    dialog->hint = CreateControl(hwnd, L"STATIC", L"", SS_LEFT);
    dialog->status = CreateControl(hwnd, L"STATIC", L"", SS_LEFT);
    dialog->start = CreateControl(hwnd, L"BUTTON", l10n::Get(StringId::OfficeImageConvertStart),
        WS_TABSTOP | BS_DEFPUSHBUTTON, kStartButton);
    dialog->close = CreateControl(hwnd, L"BUTTON", l10n::Get(StringId::Cancel),
        WS_TABSTOP | BS_PUSHBUTTON, kCloseButton);
    if (!dialog->header || !dialog->files || !dialog->format_label || !dialog->hint ||
        !dialog->status || !dialog->start || !dialog->close ||
        !SetPropW(state.hwnd, kDialogProperty, hwnd)) {
        DestroyWindow(hwnd);
        return;
    }
    std::wstring list;
    for (const auto& path : dialog->paths) {
        if (!list.empty()) list += L"\r\n";
        list += NameOf(path);
    }
    SetWindowTextW(dialog->files, list.c_str());
    UpdateHint(*dialog);
    PlaceChildren(hwnd, *dialog);
    SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(dialog.get()));
    auto* active = dialog.release();
    EnableWindow(state.hwnd, FALSE);
    ShowWindow(hwnd, SW_SHOW);
    UpdateWindow(hwnd);
    SetForegroundWindow(hwnd);
    SetFocus(active->start);
}

} // namespace pulse
