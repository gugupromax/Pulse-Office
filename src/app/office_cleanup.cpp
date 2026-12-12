#include "office_cleanup.h"

#include <windows.h>
#include <winternl.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <unordered_set>
#include <utility>

namespace pulse::office {
namespace {

struct CloseHandleOnExit {
    void operator()(HANDLE handle) const { CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, CloseHandleOnExit>;

struct ObjectId {
    uint64_t volume = 0;
    std::array<unsigned char, 16> file{};
    int64_t created = 0;
    bool operator==(const ObjectId&) const = default;
};

struct FileSnapshot {
    ObjectId id;
    uint64_t bytes = 0;
    int64_t modified = 0;
    int64_t changed = 0;
    bool operator==(const FileSnapshot&) const = default;
};

constexpr size_t kRoot = std::numeric_limits<size_t>::max();

struct DirectorySnapshot {
    size_t parent = kRoot;
    std::wstring name;
    ObjectId id;
};

struct FileEntry {
    size_t directory = kRoot;
    FileSnapshot snapshot;
};

struct RootLease {
    std::vector<Handle> handles;
    std::vector<ObjectId> ids;
};

bool Cancelled(const std::atomic_bool* cancel) {
    return cancel && cancel->load(std::memory_order_relaxed);
}

bool ValidComponent(std::wstring_view component) {
    if (component.empty() || component.size() > 255 ||
        component.back() == L'.' || component.back() == L' ') {
        return false;
    }
    return std::none_of(component.begin(), component.end(), [](wchar_t c) {
        return c < 32 || std::wstring_view(L"<>:\"/\\|?*").find(c) != std::wstring_view::npos;
    });
}

DWORD ParseRoot(std::wstring& path, std::vector<std::wstring_view>& parts) {
    std::replace(path.begin(), path.end(), L'/', L'\\');
    if (path.starts_with(L"\\\\?\\")) path.erase(0, 4);
    if (path.size() < 3 || path.size() >= 32767 ||
        !((path[0] >= L'A' && path[0] <= L'Z') || (path[0] >= L'a' && path[0] <= L'z')) ||
        path[1] != L':' || path[2] != L'\\') {
        return ERROR_INVALID_NAME;
    }
    if (path.size() > 3 && path.back() == L'\\') path.pop_back();
    if (path.size() == 3) return ERROR_ACCESS_DENIED;
    for (size_t start = 3; start < path.size();) {
        const auto end = path.find(L'\\', start);
        const auto part = std::wstring_view(path).substr(start,
            end == std::wstring::npos ? std::wstring_view::npos : end - start);
        if (!ValidComponent(part)) return ERROR_INVALID_NAME;
        parts.push_back(part);
        if (end == std::wstring::npos) break;
        start = end + 1;
        if (start == path.size()) return ERROR_INVALID_NAME;
    }
    return ERROR_SUCCESS;
}

DWORD OpenChild(HANDLE directory, std::wstring_view component, ACCESS_MASK access,
                ULONG sharing, bool ignore_case, Handle& output) {
    using Open = NTSTATUS (NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, ULONG, ULONG);
    using Convert = ULONG (NTAPI*)(NTSTATUS);
    static const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    static const auto open = ntdll ? reinterpret_cast<Open>(GetProcAddress(ntdll, "NtOpenFile")) : nullptr;
    static const auto convert = ntdll ? reinterpret_cast<Convert>(GetProcAddress(ntdll, "RtlNtStatusToDosError")) : nullptr;
    if (!open || !convert) return ERROR_NOT_SUPPORTED;
    if (!ValidComponent(component)) return ERROR_INVALID_NAME;

    const auto bytes = static_cast<USHORT>(component.size() * sizeof(wchar_t));
    UNICODE_STRING name{bytes, bytes, const_cast<PWSTR>(component.data())};
    OBJECT_ATTRIBUTES attributes{};
    attributes.Length = sizeof(attributes);
    attributes.RootDirectory = directory;
    attributes.ObjectName = &name;
    attributes.Attributes = ignore_case ? OBJ_CASE_INSENSITIVE : 0;
    IO_STATUS_BLOCK io{};
    HANDLE handle = nullptr;
    constexpr ULONG kSynchronous = 0x00000020;
    constexpr ULONG kOpenReparsePoint = 0x00200000;
    constexpr ULONG kOpenNoRecall = 0x00400000;
    const auto status = open(&handle, access | SYNCHRONIZE, &attributes, &io,
                             sharing, kSynchronous | kOpenReparsePoint | kOpenNoRecall);
    if (status < 0) return convert(status);
    output.reset(handle);
    return ERROR_SUCCESS;
}

DWORD ReadSnapshot(HANDLE handle, bool directory, FileSnapshot& snapshot) {
    if (GetFileType(handle) != FILE_TYPE_DISK) return ERROR_NOT_SUPPORTED;
    FILE_BASIC_INFO basic{};
    if (!GetFileInformationByHandleEx(handle, FileBasicInfo, &basic, sizeof(basic))) return GetLastError();
    if (basic.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return ERROR_REPARSE_TAG_INVALID;
    if (basic.FileAttributes & (FILE_ATTRIBUTE_DEVICE | FILE_ATTRIBUTE_OFFLINE)) return ERROR_NOT_SUPPORTED;
    if (((basic.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) != directory) return ERROR_FILE_INVALID;

    FILE_ID_INFO id{};
    FILE_STANDARD_INFO standard{};
    if (!GetFileInformationByHandleEx(handle, FileIdInfo, &id, sizeof(id)) ||
        !GetFileInformationByHandleEx(handle, FileStandardInfo, &standard, sizeof(standard))) {
        return GetLastError();
    }
    if (standard.DeletePending || standard.EndOfFile.QuadPart < 0 ||
        (!directory && standard.NumberOfLinks != 1)) {
        return ERROR_FILE_INVALID;
    }
    snapshot.id.volume = id.VolumeSerialNumber;
    std::memcpy(snapshot.id.file.data(), id.FileId.Identifier, snapshot.id.file.size());
    snapshot.id.created = basic.CreationTime.QuadPart;
    snapshot.bytes = static_cast<uint64_t>(standard.EndOfFile.QuadPart);
    snapshot.modified = basic.LastWriteTime.QuadPart;
    snapshot.changed = basic.ChangeTime.QuadPart;
    return ERROR_SUCCESS;
}

constexpr ACCESS_MASK kTraverse = FILE_TRAVERSE | FILE_READ_ATTRIBUTES;
constexpr ACCESS_MASK kList = kTraverse | FILE_LIST_DIRECTORY;

DWORD OpenRoot(std::wstring& path, RootLease& lease, bool scan, const std::atomic_bool* cancel) {
    std::vector<std::wstring_view> parts;
    if (const auto error = ParseRoot(path, parts)) return error;
    if (Cancelled(cancel)) return ERROR_CANCELLED;
    const std::wstring drive = path.substr(0, 3);
    if (GetDriveTypeW(drive.c_str()) != DRIVE_FIXED) return ERROR_NOT_SUPPORTED;

    const std::wstring extended = L"\\\\?\\" + drive;
    HANDLE raw = CreateFileW(extended.c_str(), kTraverse, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                             FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (raw == INVALID_HANDLE_VALUE) return GetLastError();
    Handle root(raw);
    wchar_t final_path[64]{};
    const DWORD length = GetFinalPathNameByHandleW(root.get(), final_path,
        static_cast<DWORD>(std::size(final_path)), VOLUME_NAME_GUID | FILE_NAME_OPENED);
    if (!length || length >= std::size(final_path)) return ERROR_NOT_SUPPORTED;
    const std::wstring_view volume_root(final_path, length);
    if (!volume_root.starts_with(L"\\\\?\\Volume{") ||
        volume_root.find(L"}\\") != volume_root.size() - 2) {
        return ERROR_NOT_SUPPORTED;
    }

    FileSnapshot snapshot;
    if (const auto error = ReadSnapshot(root.get(), true, snapshot)) return error;
    lease.ids.push_back(snapshot.id);
    lease.handles.push_back(std::move(root));

    // Keep the whole chain open without write or delete sharing. Subsequent
    // operations use one component at a time relative to these handles.
    for (size_t i = 0; i < parts.size(); ++i) {
        if (Cancelled(cancel)) return ERROR_CANCELLED;
        Handle directory;
        const ACCESS_MASK access = scan && i + 1 == parts.size() ? kList : kTraverse;
        if (const auto error = OpenChild(lease.handles.back().get(), parts[i], access,
                                         FILE_SHARE_READ, true, directory)) {
            return error;
        }
        if (const auto error = ReadSnapshot(directory.get(), true, snapshot)) return error;
        if (snapshot.id.volume != lease.ids.front().volume) return ERROR_NOT_SAME_DEVICE;
        lease.ids.push_back(snapshot.id);
        lease.handles.push_back(std::move(directory));
    }
    return ERROR_SUCCESS;
}

std::wstring RelativePath(std::wstring_view parent, std::wstring_view name) {
    if (parent.empty()) return std::wstring(name);
    return std::wstring(parent) + L'\\' + std::wstring(name);
}

int64_t AgeCutoff(std::chrono::hours minimum_age) {
    if (minimum_age.count() == 0) return std::numeric_limits<int64_t>::max();
    FILETIME file_time{};
    GetSystemTimeAsFileTime(&file_time);
    const int64_t now = static_cast<int64_t>((uint64_t{file_time.dwHighDateTime} << 32) | file_time.dwLowDateTime);
    constexpr int64_t ticks_per_hour = 3600LL * 10'000'000;
    if (minimum_age.count() > now / ticks_per_hour) return 0;
    return now - minimum_age.count() * ticks_per_hour;
}

} // namespace

struct CleanupScanData {
    std::wstring root;
    std::vector<ObjectId> root_ids;
    std::vector<DirectorySnapshot> directories;
    std::vector<FileEntry> files;
    std::vector<CleanupCandidate> candidates;
    std::vector<CleanupIssue> issues;
    DWORD error = ERROR_SUCCESS;
};

namespace {

struct ScanFrame {
    Handle handle;
    std::wstring relative_path;
    size_t directory = kRoot;
    std::vector<std::wstring> children;
    size_t next_child = 0;
    bool enumerated = false;
};

using DirectoryPage = std::array<uint64_t, 8192>;

void ScanEntry(CleanupScanData& data, ScanFrame& frame, HANDLE directory,
               const FILE_ID_BOTH_DIR_INFO& entry, int64_t cutoff) {
    const std::wstring_view name(entry.FileName, entry.FileNameLength / sizeof(wchar_t));
    if (name == L"." || name == L"..") return;
    auto path = RelativePath(frame.relative_path, name);
    if (!ValidComponent(name) || data.root.size() + 1 + path.size() >= 32767) {
        data.issues.push_back({std::move(path), ERROR_INVALID_NAME});
        return;
    }
    if (entry.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
        data.issues.push_back({std::move(path), ERROR_REPARSE_TAG_INVALID});
        return;
    }
    if (entry.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
        frame.children.emplace_back(name);
        return;
    }
    if (entry.LastWriteTime.QuadPart > cutoff) return;

    Handle file;
    FileSnapshot snapshot;
    DWORD error = OpenChild(directory, name, FILE_READ_ATTRIBUTES,
                            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, false, file);
    if (!error) error = ReadSnapshot(file.get(), false, snapshot);
    if (!error && snapshot.id.volume != data.root_ids.back().volume) error = ERROR_NOT_SAME_DEVICE;
    if (error) {
        data.issues.push_back({std::move(path), error});
    } else if (snapshot.modified <= cutoff) {
        data.candidates.push_back({std::move(path), snapshot.bytes});
        data.files.push_back({frame.directory, snapshot});
    }
}

DWORD ScanDirectory(CleanupScanData& data, ScanFrame& frame, HANDLE directory,
                    DirectoryPage& page, int64_t cutoff, const std::atomic_bool* cancel) {
    auto info_class = FileIdBothDirectoryRestartInfo;
    const auto* buffer = reinterpret_cast<const unsigned char*>(page.data());
    constexpr size_t name_offset = offsetof(FILE_ID_BOTH_DIR_INFO, FileName);
    constexpr size_t capacity = sizeof(DirectoryPage);
    while (!Cancelled(cancel)) {
        if (!GetFileInformationByHandleEx(directory, info_class, page.data(), static_cast<DWORD>(capacity))) {
            const DWORD error = GetLastError();
            return error == ERROR_NO_MORE_FILES || error == ERROR_FILE_NOT_FOUND ? ERROR_SUCCESS : error;
        }
        info_class = FileIdBothDirectoryInfo;
        for (size_t offset = 0; !Cancelled(cancel);) {
            if (offset > capacity - name_offset) return ERROR_INVALID_DATA;
            const auto& entry = *reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(buffer + offset);
            if (entry.FileNameLength % sizeof(wchar_t) ||
                entry.FileNameLength > capacity - offset - name_offset) {
                return ERROR_INVALID_DATA;
            }
            ScanEntry(data, frame, directory, entry, cutoff);
            if (!entry.NextEntryOffset) break;
            if (entry.NextEntryOffset % alignof(FILE_ID_BOTH_DIR_INFO) ||
                entry.NextEntryOffset < name_offset + entry.FileNameLength ||
                entry.NextEntryOffset > capacity - offset) {
                return ERROR_INVALID_DATA;
            }
            offset += entry.NextEntryOffset;
        }
    }
    return ERROR_CANCELLED;
}

void ScanTree(CleanupScanData& data, HANDLE root, int64_t cutoff, const std::atomic_bool* cancel) {
    DirectoryPage page{};
    std::vector<ScanFrame> stack(1);
    while (!stack.empty() && !Cancelled(cancel)) {
        auto& frame = stack.back();
        const HANDLE directory = frame.handle ? frame.handle.get() : root;
        if (!frame.enumerated) {
            frame.enumerated = true;
            if (const auto error = ScanDirectory(data, frame, directory, page, cutoff, cancel)) {
                if (error == ERROR_CANCELLED) break;
                data.issues.push_back({frame.relative_path, error});
            }
        }
        if (frame.next_child == frame.children.size()) {
            stack.pop_back();
            continue;
        }
        auto name = std::move(frame.children[frame.next_child++]);
        auto path = RelativePath(frame.relative_path, name);
        Handle child;
        FileSnapshot snapshot;
        DWORD error = OpenChild(directory, name, kList, FILE_SHARE_READ, false, child);
        if (!error) error = ReadSnapshot(child.get(), true, snapshot);
        if (!error && snapshot.id.volume != data.root_ids.back().volume) error = ERROR_NOT_SAME_DEVICE;
        if (error) {
            data.issues.push_back({std::move(path), error});
            continue;
        }
        const size_t index = data.directories.size();
        data.directories.push_back({frame.directory, std::move(name), snapshot.id});
        stack.push_back({std::move(child), std::move(path), index, {}, 0, false});
    }
    if (Cancelled(cancel)) data.error = ERROR_CANCELLED;
}

DWORD DeleteSelection(const CleanupScanData& data, size_t index, HANDLE root, const std::atomic_bool* cancel) {
    const auto& candidate = data.candidates[index];
    const auto& stored = data.files[index];
    std::vector<size_t> ancestors;
    for (size_t directory = stored.directory; directory != kRoot; directory = data.directories[directory].parent) {
        ancestors.push_back(directory);
    }
    std::vector<Handle> leases;
    HANDLE parent = root;
    for (auto it = ancestors.rbegin(); it != ancestors.rend(); ++it) {
        if (Cancelled(cancel)) return ERROR_CANCELLED;
        const auto& expected = data.directories[*it];
        Handle directory;
        if (const auto error = OpenChild(parent, expected.name, kTraverse, FILE_SHARE_READ, false, directory)) {
            return error;
        }
        FileSnapshot actual;
        if (const auto error = ReadSnapshot(directory.get(), true, actual)) return error;
        if (actual.id != expected.id) return ERROR_FILE_INVALID;
        parent = directory.get();
        leases.push_back(std::move(directory));
    }

    Handle file;
    const std::wstring_view path(candidate.relative_path);
    const auto name = path.substr(path.find_last_of(L'\\') + 1);
    if (const auto error = OpenChild(parent, name, FILE_READ_ATTRIBUTES | DELETE, 0, false, file)) return error;
    FileSnapshot actual;
    if (const auto error = ReadSnapshot(file.get(), false, actual)) return error;
    if (actual != stored.snapshot) return ERROR_FILE_INVALID;
    if (Cancelled(cancel)) return ERROR_CANCELLED;

    // Only mark the verified handle. A later lookup by name could see a replacement.
    FILE_DISPOSITION_INFO disposition{TRUE};
    return SetFileInformationByHandle(file.get(), FileDispositionInfo, &disposition, sizeof(disposition))
        ? ERROR_SUCCESS : GetLastError();
}

} // namespace

std::wstring_view CleanupScan::root() const {
    return data_ ? std::wstring_view(data_->root) : std::wstring_view{};
}

std::span<const CleanupCandidate> CleanupScan::candidates() const {
    return data_ ? std::span<const CleanupCandidate>(data_->candidates) : std::span<const CleanupCandidate>{};
}

std::span<const CleanupIssue> CleanupScan::issues() const {
    return data_ ? std::span<const CleanupIssue>(data_->issues) : std::span<const CleanupIssue>{};
}

unsigned long CleanupScan::error() const {
    return data_ ? data_->error : ERROR_INVALID_STATE;
}

CleanupScan ScanCleanupRoot(std::wstring_view root, std::chrono::hours minimum_age, const std::atomic_bool* cancel) {
    auto data = std::make_shared<CleanupScanData>();
    data->root = root;
    RootLease lease;
    data->error = minimum_age.count() < 0 ? ERROR_INVALID_PARAMETER : OpenRoot(data->root, lease, true, cancel);
    if (!data->error) {
        data->root_ids = std::move(lease.ids);
        ScanTree(*data, lease.handles.back().get(), AgeCutoff(minimum_age), cancel);
    }
    CleanupScan result;
    result.data_ = std::move(data);
    return result;
}

CleanupResult CleanCleanupSelection(const CleanupScan& scan, std::span<const size_t> selected,
                                    const std::atomic_bool* cancel) {
    CleanupResult result;
    result.error = scan.error();
    if (selected.empty()) return result;
    RootLease lease;
    if (!result.error) {
        std::wstring path(scan.root());
        result.error = OpenRoot(path, lease, false, cancel);
        if (!result.error && lease.ids != scan.data_->root_ids) result.error = ERROR_FILE_INVALID;
    }

    std::unordered_set<size_t> seen;
    result.items.reserve(selected.size());
    for (const auto index : selected) {
        if (!seen.insert(index).second) continue;
        CleanupItemResult item{index, 0, result.error};
        if (!item.error && Cancelled(cancel)) result.error = item.error = ERROR_CANCELLED;
        if (!item.error) {
            item.error = index < scan.data_->files.size()
                ? DeleteSelection(*scan.data_, index, lease.handles.back().get(), cancel)
                : ERROR_INVALID_INDEX;
        }
        if (item.error == ERROR_CANCELLED) result.error = ERROR_CANCELLED;
        if (!item.error) {
            item.bytes = scan.data_->candidates[index].bytes;
            result.bytes += item.bytes;
        }
        result.items.push_back(item);
    }
    return result;
}

} // namespace pulse::office
