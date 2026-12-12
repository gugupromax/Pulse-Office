#pragma once
#include <windows.h>
#include <cstdint>
#include <cstring>
#include <string>

namespace pulse::ops {

struct MoveSourceVersion {
    FILE_ID_INFO identity{};
    bool extended_id = false;
    uint64_t bytes = 0;
    LONGLONG modified = 0, changed = 0;
    DWORD attributes = 0;
    DWORD error = ERROR_FILE_INVALID;
};

inline MoveSourceVersion ReadMoveSourceVersion(HANDLE file) {
    MoveSourceVersion version;
    BY_HANDLE_FILE_INFORMATION info{};
    FILE_BASIC_INFO basic{};
    if (!GetFileInformationByHandle(file, &info) ||
        !GetFileInformationByHandleEx(file, FileBasicInfo, &basic, sizeof(basic))) {
        version.error = GetLastError();
        return version;
    }
    if (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
        return version;
    version.extended_id = GetFileInformationByHandleEx(file, FileIdInfo, &version.identity,
                                                        sizeof(version.identity)) != FALSE;
    if (!version.extended_id) {
        const DWORD error = GetLastError();
        if (error != ERROR_INVALID_PARAMETER && error != ERROR_NOT_SUPPORTED && error != ERROR_INVALID_FUNCTION) {
            version.error = error;
            return version;
        }
        const uint64_t index = (static_cast<uint64_t>(info.nFileIndexHigh) << 32) | info.nFileIndexLow;
        version.identity = {};
        version.identity.VolumeSerialNumber = info.dwVolumeSerialNumber;
        std::memcpy(version.identity.FileId.Identifier, &index, sizeof(index));
    }
    const FILE_ID_128 empty{};
    if (std::memcmp(&version.identity.FileId, &empty, sizeof(empty)) == 0) return version;
    version.bytes = (static_cast<uint64_t>(info.nFileSizeHigh) << 32) | info.nFileSizeLow;
    version.modified = basic.LastWriteTime.QuadPart;
    version.changed = basic.ChangeTime.QuadPart;
    version.attributes = info.dwFileAttributes;
    version.error = ERROR_SUCCESS;
    return version;
}

inline DWORD RemoveCopiedMoveSource(const std::wstring& path, const MoveSourceVersion& expected) {
    if (expected.error) return expected.error;
    const bool readonly = (expected.attributes & FILE_ATTRIBUTE_READONLY) != 0;
    // Keep this exact object closed to writers and renames from validation through disposition.
    HANDLE file = CreateFileW(path.c_str(), DELETE | FILE_READ_ATTRIBUTES | (readonly ? FILE_WRITE_ATTRIBUTES : 0),
        FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (file == INVALID_HANDLE_VALUE) return GetLastError();
    struct Close { HANDLE file; ~Close() { CloseHandle(file); } } close{file};
    const auto actual = ReadMoveSourceVersion(file);
    if (actual.error) return actual.error;
    // Unlinking a different hard link can change this version, so keep the source on mismatch.
    if (expected.extended_id != actual.extended_id ||
        expected.identity.VolumeSerialNumber != actual.identity.VolumeSerialNumber ||
        std::memcmp(&expected.identity.FileId, &actual.identity.FileId, sizeof(FILE_ID_128)) != 0 ||
        expected.bytes != actual.bytes || expected.modified != actual.modified ||
        expected.changed != actual.changed || expected.attributes != actual.attributes)
        return ERROR_FILE_INVALID;

    if (readonly) {
        FILE_BASIC_INFO basic{};
        basic.FileAttributes = actual.attributes & ~FILE_ATTRIBUTE_READONLY;
        if (!basic.FileAttributes) basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
        if (!SetFileInformationByHandle(file, FileBasicInfo, &basic, sizeof(basic))) return GetLastError();
    }
    FILE_DISPOSITION_INFO disposition{TRUE};
    if (SetFileInformationByHandle(file, FileDispositionInfo, &disposition, sizeof(disposition))) return ERROR_SUCCESS;
    const DWORD error = GetLastError();
    if (readonly) {
        FILE_BASIC_INFO basic{};
        basic.FileAttributes = actual.attributes;
        SetFileInformationByHandle(file, FileBasicInfo, &basic, sizeof(basic));
    }
    return error;
}

}  // namespace pulse::ops
