#include "office_archive.h"
#include "app_internal.h"
#include "app_navigation.h"
#include "workbench_tools.h"
#include "../common/localization.h"
#include <algorithm>
#include <cwctype>

namespace pulse {
namespace {
std::wstring SelectedArchive(AppState& s) {
    const auto* tab = ActiveTab(s);
    if (!tab || !tab->snapshot || tab->loading || tab->SelectedCount() != 1) return {};
    const auto selected = tab->SelectedIndices();
    if (selected.size() != 1 || selected[0] < 0 || static_cast<size_t>(selected[0]) >= tab->EntryCount()) return {};
    const auto& entry = tab->EntryAt(static_cast<size_t>(selected[0]));
    if (entry.is_dir || entry.is_reparse || entry.cloud_recall || entry.change_record_only ||
        (entry.attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE))) return {};
    std::wstring name = entry.name;
    std::transform(name.begin(), name.end(), name.begin(),
        [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    bool supported = false;
    for (const wchar_t* suffix : {L".zip", L".7z", L".rar", L".tar", L".tar.gz", L".tgz", L".gz", L".bz2", L".xz", L".iso", L".cab", L".001"})
        if (name.size() > wcslen(suffix) && name.ends_with(suffix)) supported = true;
    if (!supported) return {};
    auto selected_path = EntryFullPath(*tab, selected[0]);
    return selected_path;
}
}

bool CanExtractOfficeArchive(AppState& state) { return !SelectedArchive(state).empty(); }
void OpenOfficeArchive(AppState& state, bool browse) {
    const auto archive = SelectedArchive(state);
    if (archive.empty()) return;
    const auto error = browse ? workbench::Browse(archive) : workbench::Extract(archive);
    if (error) state.notification_toast.ShowError(state.hwnd, L"7-Zip",
        l10n::Get(error == ERROR_FILE_NOT_FOUND ? l10n::StringId::WorkbenchSevenZip : l10n::StringId::OfficeExtractFailed));
}
}
