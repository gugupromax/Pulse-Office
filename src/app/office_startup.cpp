#include "office_startup.h"

#include "../common/path_utils.h"

#include <shlobj.h>

#include <algorithm>
#include <memory>
#include <mutex>
#include <string_view>
#include <utility>

namespace pulse::office {
namespace {

constexpr wchar_t kRunKey[] = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kRunApproval[] =
    L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run";
constexpr wchar_t kRun32Approval[] =
    L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\Run32";
constexpr wchar_t kFolderApproval[] =
    L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Explorer\\StartupApproved\\StartupFolder";

constexpr wchar_t kUserRunLocation[] = L"HKCU\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kMachineRunLocation[] = L"HKLM\\SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run";
constexpr wchar_t kMachineRun32Location[] = L"HKLM\\SOFTWARE\\WOW6432Node\\Microsoft\\Windows\\CurrentVersion\\Run";

struct RegistryKey {
    RegistryKey() = default;
    RegistryKey(const RegistryKey&) = delete;
    RegistryKey& operator=(const RegistryKey&) = delete;
    ~RegistryKey() { if (handle) RegCloseKey(handle); }
    HKEY handle = nullptr;
};

struct FindHandle {
    FindHandle() = default;
    FindHandle(const FindHandle&) = delete;
    FindHandle& operator=(const FindHandle&) = delete;
    ~FindHandle() { if (handle != INVALID_HANDLE_VALUE) FindClose(handle); }
    HANDLE handle = INVALID_HANDLE_VALUE;
};

struct StartupRoot {
    HKEY run_root = nullptr;
    REGSAM run_view = 0;
    const wchar_t* run_location = nullptr;
    const std::wstring* folder = nullptr;
    HKEY approval_root = nullptr;
    REGSAM approval_view = 0;
    const wchar_t* approval_key = nullptr;
};

StartupRoot DescribeSource(const StartupLocations& locations, StartupSource source) {
    switch (source) {
    case StartupSource::UserRun:
        return {locations.user, locations.native_view, kUserRunLocation, nullptr,
                locations.user, locations.native_view, kRunApproval};
    case StartupSource::MachineRun:
        return {locations.machine, locations.native_view, kMachineRunLocation, nullptr,
                locations.machine, locations.native_view, kRunApproval};
    case StartupSource::MachineRun32:
        return {locations.machine32, locations.machine32_view, kMachineRun32Location, nullptr,
                locations.machine, locations.native_view, kRun32Approval};
    case StartupSource::UserFolder:
        return {nullptr, 0, nullptr, &locations.user_folder,
                locations.user, locations.native_view, kFolderApproval};
    case StartupSource::MachineFolder:
        return {nullptr, 0, nullptr, &locations.machine_folder,
                locations.machine, locations.native_view, kFolderApproval};
    }
    return {};
}

StartupLocations SystemLocations() {
    SYSTEM_INFO info{};
    GetNativeSystemInfo(&info);
    const bool has_wow64 = info.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_AMD64 ||
                           info.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64;
    StartupLocations locations;
    locations.user = HKEY_CURRENT_USER;
    locations.machine = HKEY_LOCAL_MACHINE;
    if (has_wow64) {
        locations.machine32 = HKEY_LOCAL_MACHINE;
        locations.native_view = KEY_WOW64_64KEY;
        locations.machine32_view = KEY_WOW64_32KEY;
    }
    return locations;
}

bool IsMissing(LSTATUS status) {
    return status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND;
}

LSTATUS ResolveStartupFolder(StartupSource source, std::wstring& folder) {
    const auto& folder_id = source == StartupSource::UserFolder ? FOLDERID_Startup : FOLDERID_CommonStartup;
    PWSTR raw = nullptr;
    const HRESULT result = SHGetKnownFolderPath(folder_id, KF_FLAG_DONT_VERIFY, nullptr, &raw);
    const std::unique_ptr<wchar_t, decltype(&CoTaskMemFree)> path(raw, CoTaskMemFree);
    if (FAILED(result))
        return HRESULT_FACILITY(result) == FACILITY_WIN32 ? HRESULT_CODE(result) : ERROR_GEN_FAILURE;
    if (!path || !*path) return ERROR_PATH_NOT_FOUND;
    folder = path.get();
    return ERROR_SUCCESS;
}

std::wstring AppendName(const std::wstring& folder, std::wstring_view name) {
    auto path = folder;
    if (!path.ends_with(L'\\')) path += L'\\';
    path += name;
    return path;
}

std::wstring ForFilesystem(const std::wstring& path) {
    if (path.starts_with(L"\\\\?\\")) return path;
    if (path.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + path.substr(2);
    return L"\\\\?\\" + path;
}

bool IsStartupFile(std::wstring_view name, DWORD attributes) {
    return !(attributes & FILE_ATTRIBUTE_DIRECTORY) && !path::EqualInsensitive(name, L"desktop.ini");
}

bool IsFileName(std::wstring_view name) {
    return !name.empty() && name != L"." && name != L".." &&
           name.find_first_of(L"\\/:*?\"<>|") == std::wstring_view::npos &&
           name.find(L'\0') == std::wstring_view::npos;
}

uint64_t FileSize(DWORD high, DWORD low) {
    return (static_cast<uint64_t>(high) << 32) | low;
}

LSTATUS ReadRunValue(HKEY key, const std::wstring& name, std::wstring& command, DWORD& type) {
    constexpr DWORD flags = RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ | RRF_NOEXPAND;
    DWORD size = 0;
    LSTATUS status = RegGetValueW(key, nullptr, name.c_str(), flags, &type, nullptr, &size);
    if (status != ERROR_SUCCESS) return status;
    for (int tries = 0; tries < 3; ++tries) {
        if (size % sizeof(wchar_t) != 0) return ERROR_INVALID_DATA;
        // RegGetValue may add a missing terminator to an older or malformed REG_SZ.
        std::wstring buffer(size / sizeof(wchar_t) + 1, L'\0');
        size = static_cast<DWORD>(buffer.size() * sizeof(wchar_t));
        status = RegGetValueW(key, nullptr, name.c_str(), flags, &type, buffer.data(), &size);
        if (status == ERROR_MORE_DATA) continue;
        if (status != ERROR_SUCCESS) return status;
        if (size % sizeof(wchar_t) != 0) return ERROR_INVALID_DATA;
        buffer.resize(size / sizeof(wchar_t));
        if (!buffer.empty() && buffer.back() == L'\0') buffer.pop_back();
        if (buffer.find(L'\0') != std::wstring::npos) return ERROR_INVALID_DATA;
        command = std::move(buffer);
        return ERROR_SUCCESS;
    }
    return ERROR_RETRY;
}

// Task Manager uses a 12-byte REG_BINARY with flags and the disable timestamp.
// Preserve the other observed flag bits and leave unfamiliar formats untouched.
constexpr DWORD kDisabled = 1;
constexpr DWORD kKnownApprovalFlags = 7;
struct Approval {
    DWORD flags = 2;
    FILETIME disabled_time{};
};
static_assert(sizeof(Approval) == 12);

StartupState State(const Approval& approval) {
    return approval.flags & kDisabled ? StartupState::Disabled : StartupState::Enabled;
}

LSTATUS ReadApproval(HKEY key, const std::wstring& name, Approval& approval) {
    if (!key) return ERROR_SUCCESS;
    DWORD type = 0;
    DWORD size = sizeof(Approval);
    Approval data;
    const LSTATUS status = RegQueryValueExW(key, name.c_str(), nullptr, &type,
                                           reinterpret_cast<BYTE*>(&data), &size);
    if (IsMissing(status)) return ERROR_SUCCESS;
    if (status == ERROR_MORE_DATA) return ERROR_INVALID_DATA;
    if (status != ERROR_SUCCESS) return status;
    if (type != REG_BINARY || size != sizeof(Approval)) return ERROR_INVALID_DATA;
    if (data.flags & ~kKnownApprovalFlags) return ERROR_NOT_SUPPORTED;
    approval = data;
    return ERROR_SUCCESS;
}

LSTATUS OpenApproval(const StartupRoot& root, REGSAM access, RegistryKey& key) {
    if (!root.approval_root) return ERROR_INVALID_HANDLE;
    return RegOpenKeyExW(root.approval_root, root.approval_key, 0, access | root.approval_view, &key.handle);
}

void ReadEntryState(StartupEntry& item, const RegistryKey& approval_key, LSTATUS open_status) {
    Approval approval;
    item.state_error = IsMissing(open_status) ? ERROR_SUCCESS : open_status;
    if (item.state_error == ERROR_SUCCESS) item.state_error = ReadApproval(approval_key.handle, item.name, approval);
    if (item.state_error == ERROR_SUCCESS) item.state = State(approval);
}

void ListRunEntries(const StartupRoot& root, StartupSource source, StartupList& list) {
    if (!root.run_root) return;
    RegistryKey run_key;
    const LSTATUS opened = RegOpenKeyExW(root.run_root, kRunKey, 0, KEY_QUERY_VALUE | root.run_view, &run_key.handle);
    if (opened != ERROR_SUCCESS) {
        if (!IsMissing(opened)) list.issues.push_back({source, root.run_location, opened});
        return;
    }

    RegistryKey approval_key;
    const LSTATUS approval_status = OpenApproval(root, KEY_QUERY_VALUE, approval_key);
    // Registry value names are at most 16,383 characters.
    std::vector<wchar_t> name(16384);
    for (DWORD index = 0;; ++index) {
        DWORD length = static_cast<DWORD>(name.size());
        DWORD type = 0;
        const LSTATUS status = RegEnumValueW(run_key.handle, index, name.data(), &length, nullptr, &type, nullptr, nullptr);
        if (status == ERROR_NO_MORE_ITEMS) break;
        if (status != ERROR_SUCCESS) {
            list.issues.push_back({source, root.run_location, status});
            break;
        }
        if (length == 0 || (type != REG_SZ && type != REG_EXPAND_SZ)) continue;

        StartupEntry item;
        item.source = source;
        item.name.assign(name.data(), length);
        item.location = root.run_location;
        const LSTATUS read = ReadRunValue(run_key.handle, item.name, item.command, item.command_type);
        if (read != ERROR_SUCCESS) {
            list.issues.push_back({source, item.location, read});
            continue;
        }
        if (item.command.empty()) continue;
        ReadEntryState(item, approval_key, approval_status);
        list.items.push_back(std::move(item));
    }
}

void ListFolderEntries(const StartupRoot& root, StartupSource source, StartupList& list) {
    if (root.folder->empty()) return;
    const auto& folder = *root.folder;
    WIN32_FIND_DATAW data{};
    FindHandle find;
    const auto pattern = ForFilesystem(AppendName(folder, L"*"));
    find.handle = FindFirstFileExW(pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, 0);
    if (find.handle == INVALID_HANDLE_VALUE) {
        const auto error = static_cast<LSTATUS>(GetLastError());
        if (!IsMissing(error)) list.issues.push_back({source, folder, error});
        return;
    }

    RegistryKey approval_key;
    const LSTATUS approval_status = OpenApproval(root, KEY_QUERY_VALUE, approval_key);
    do {
        if (!IsStartupFile(data.cFileName, data.dwFileAttributes)) continue;
        StartupEntry item;
        item.source = source;
        item.name = data.cFileName;
        item.location = AppendName(folder, item.name);
        item.file_size = FileSize(data.nFileSizeHigh, data.nFileSizeLow);
        item.file_write_time = data.ftLastWriteTime;
        ReadEntryState(item, approval_key, approval_status);
        list.items.push_back(std::move(item));
    } while (FindNextFileW(find.handle, &data));
    const auto error = static_cast<LSTATUS>(GetLastError());
    if (error != ERROR_NO_MORE_FILES) list.issues.push_back({source, folder, error});
}

LSTATUS ValidateSource(const StartupRoot& root, const StartupEntry& entry) {
    if (entry.name.empty() || entry.name.find(L'\0') != std::wstring::npos) return ERROR_INVALID_PARAMETER;
    if (root.folder) {
        if (root.folder->empty() || !IsFileName(entry.name)) return ERROR_INVALID_PARAMETER;
        const auto path = AppendName(*root.folder, entry.name);
        if (!path::EqualInsensitive(path, entry.location)) return ERROR_RETRY;
        WIN32_FILE_ATTRIBUTE_DATA data{};
        if (!GetFileAttributesExW(ForFilesystem(path).c_str(), GetFileExInfoStandard, &data))
            return static_cast<LSTATUS>(GetLastError());
        if (!IsStartupFile(entry.name, data.dwFileAttributes) ||
            FileSize(data.nFileSizeHigh, data.nFileSizeLow) != entry.file_size ||
            CompareFileTime(&data.ftLastWriteTime, &entry.file_write_time) != 0)
            return ERROR_RETRY;
        return ERROR_SUCCESS;
    }

    if (!root.run_root) return ERROR_INVALID_PARAMETER;
    if (!path::EqualInsensitive(root.run_location, entry.location)) return ERROR_RETRY;
    RegistryKey key;
    LSTATUS status = RegOpenKeyExW(root.run_root, kRunKey, 0, KEY_QUERY_VALUE | root.run_view, &key.handle);
    if (status != ERROR_SUCCESS) return status;
    std::wstring command;
    DWORD type = 0;
    status = ReadRunValue(key.handle, entry.name, command, type);
    if (status != ERROR_SUCCESS) return status;
    return command == entry.command && type == entry.command_type && !command.empty() ? ERROR_SUCCESS : ERROR_RETRY;
}

std::mutex g_startup_writes;

} // namespace

StartupList ListStartupEntries() {
    auto locations = SystemLocations();
    const LSTATUS user_error = ResolveStartupFolder(StartupSource::UserFolder, locations.user_folder);
    const LSTATUS machine_error = ResolveStartupFolder(StartupSource::MachineFolder, locations.machine_folder);
    auto list = ListStartupEntries(locations);
    if (user_error != ERROR_SUCCESS) list.issues.push_back({StartupSource::UserFolder, {}, user_error});
    if (machine_error != ERROR_SUCCESS) list.issues.push_back({StartupSource::MachineFolder, {}, machine_error});
    return list;
}

StartupList ListStartupEntries(const StartupLocations& locations) {
    StartupList list;
    for (const auto source : {StartupSource::UserRun, StartupSource::MachineRun, StartupSource::MachineRun32,
                              StartupSource::UserFolder, StartupSource::MachineFolder}) {
        const auto root = DescribeSource(locations, source);
        if (root.folder) ListFolderEntries(root, source, list);
        else ListRunEntries(root, source, list);
    }
    std::stable_sort(list.items.begin(), list.items.end(), [](const StartupEntry& a, const StartupEntry& b) {
        return CompareStringOrdinal(a.name.c_str(), -1, b.name.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    return list;
}

LSTATUS SetStartupEnabled(const StartupEntry& entry, bool enabled) {
    auto locations = SystemLocations();
    if (entry.source == StartupSource::UserFolder || entry.source == StartupSource::MachineFolder) {
        auto& folder = entry.source == StartupSource::UserFolder ? locations.user_folder : locations.machine_folder;
        const LSTATUS status = ResolveStartupFolder(entry.source, folder);
        if (status != ERROR_SUCCESS) return status;
    }
    return SetStartupEnabled(entry, enabled, locations);
}

LSTATUS SetStartupEnabled(const StartupEntry& entry, bool enabled, const StartupLocations& locations) {
    const std::lock_guard lock(g_startup_writes);
    const auto root = DescribeSource(locations, entry.source);
    LSTATUS status = ValidateSource(root, entry);
    if (status != ERROR_SUCCESS) return status;

    RegistryKey readable;
    status = OpenApproval(root, KEY_QUERY_VALUE, readable);
    if (status != ERROR_SUCCESS && !IsMissing(status)) return status;
    Approval approval;
    status = ReadApproval(readable.handle, entry.name, approval);
    const auto target = enabled ? StartupState::Enabled : StartupState::Disabled;
    if (status != ERROR_SUCCESS || State(approval) == target) return status;

    constexpr REGSAM access = KEY_QUERY_VALUE | KEY_SET_VALUE;
    RegistryKey writable;
    status = OpenApproval(root, access, writable);
    if (IsMissing(status)) {
        status = RegCreateKeyExW(root.approval_root, root.approval_key, 0, nullptr, REG_OPTION_NON_VOLATILE,
                                 access | root.approval_view, nullptr, &writable.handle, nullptr);
    }
    if (status != ERROR_SUCCESS) return status;
    approval = {};
    status = ReadApproval(writable.handle, entry.name, approval);
    if (status != ERROR_SUCCESS || State(approval) == target) return status;

    status = ValidateSource(root, entry);
    if (status != ERROR_SUCCESS) return status;
    if (enabled) {
        approval.flags &= ~kDisabled;
        approval.disabled_time = {};
    } else {
        approval.flags |= kDisabled;
        GetSystemTimeAsFileTime(&approval.disabled_time);
    }
    return RegSetValueExW(writable.handle, entry.name.c_str(), 0, REG_BINARY,
                          reinterpret_cast<const BYTE*>(&approval), sizeof(approval));
}

} // namespace pulse::office
