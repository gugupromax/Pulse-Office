#include "office_file_data.h"
#include "../common/utf8_file.h"

#include <memory>
#include <objbase.h>
#include <string_view>

namespace pulse::office {
namespace {

using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;
constexpr size_t kMaxDocumentBytes = 1024 * 1024;

Handle OpenRegularFile(const std::wstring& path, DWORD access, DWORD sharing) {
    const HANDLE file = CreateFileW(path.c_str(), access, sharing, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    return Handle(file == INVALID_HANDLE_VALUE ? nullptr : file, CloseHandle);
}

bool ReadSnapshot(HANDLE file, Document& document) {
    BY_HANDLE_FILE_INFORMATION info{};
    if (!file || !GetFileInformationByHandle(file, &info) || info.nFileSizeHigh ||
        info.nFileSizeLow > kMaxDocumentBytes ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE))
        || GetFileType(file) != FILE_TYPE_DISK) return false;
    document.identity = info;
    document.bytes.resize(info.nFileSizeLow);
    DWORD received = 0;
    return document.bytes.empty() ||
        (ReadFile(file, document.bytes.data(), info.nFileSizeLow, &received, nullptr) &&
            received == info.nFileSizeLow);
}

bool SameSnapshot(const Document& left, const Document& right) {
    const auto& a = left.identity;
    const auto& b = right.identity;
    return (a.nFileIndexHigh || a.nFileIndexLow) && a.dwVolumeSerialNumber == b.dwVolumeSerialNumber &&
        a.nFileIndexHigh == b.nFileIndexHigh && a.nFileIndexLow == b.nFileIndexLow &&
        CompareFileTime(&a.ftLastWriteTime, &b.ftLastWriteTime) == 0 &&
        left.bytes == right.bytes;
}

std::wstring WithLineEndings(std::wstring_view text, bool crlf) {
    std::wstring result;
    result.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        const wchar_t ch = text[i];
        if (ch == L'\r' || ch == L'\n') {
            if (ch == L'\r' && i + 1 < text.size() && text[i + 1] == L'\n') ++i;
            if (crlf) result += L'\r';
            result += L'\n';
        } else {
            result += ch;
        }
    }
    return result;
}

}

bool LoadDocument(const std::wstring& path, Document& document) {
    auto file = OpenRegularFile(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE);
    if (!ReadSnapshot(file.get(), document) || !DecodeUtf8Bytes(document.bytes, document.text) ||
        document.text.find(L'\0') != std::wstring::npos) return false;
    // Native multiline EDIT uses CRLF internally.
    document.text = WithLineEndings(document.text, true);
    return true;
}

SaveOutcome SaveDocument(const std::wstring& path, const Document& original, const std::wstring& text) {
    std::vector<uint8_t> bytes;
    const std::string_view original_bytes = original.bytes.empty() ? std::string_view{}
        : std::string_view(reinterpret_cast<const char*>(original.bytes.data()), original.bytes.size());
    if (!EncodeUtf8Bytes(WithLineEndings(text, original_bytes.find("\r\n") != std::string_view::npos), bytes) ||
        bytes.size() > kMaxDocumentBytes) return {};
    if (original_bytes.starts_with("\xEF\xBB\xBF")) bytes.insert(bytes.begin(), {0xEF, 0xBB, 0xBF});
    if (bytes.size() > kMaxDocumentBytes) return {};

    GUID nonce{};
    wchar_t tag[40]{};
    if (FAILED(CoCreateGuid(&nonce)) || !StringFromGUID2(nonce, tag, ARRAYSIZE(tag))) return {};
    const auto separator = path.find_last_of(L"\\/");
    if (separator == std::wstring::npos) return {};
    const std::wstring sibling = path.substr(0, separator + 1) + L".pulse-edit-" + tag;
    const std::wstring temporary = sibling + L".tmp";
    const std::wstring backup = sibling + L".bak";
    {
        const HANDLE raw = CreateFileW(temporary.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, nullptr);
        if (raw == INVALID_HANDLE_VALUE) return {};
        Handle file(raw, CloseHandle);
        DWORD written = 0;
        if ((!bytes.empty() && (!WriteFile(file.get(), bytes.data(), static_cast<DWORD>(bytes.size()),
                &written, nullptr) || written != bytes.size())) || !FlushFileBuffers(file.get())) {
            file.reset();
            DeleteFileW(temporary.c_str());
            return {};
        }
    }

    auto current = OpenRegularFile(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE);
    Document current_version;
    if (!ReadSnapshot(current.get(), current_version) || !SameSnapshot(current_version, original)) {
        DeleteFileW(temporary.c_str());
        return {SaveResult::Changed, {}, {}};
    }
    // ReplaceFileW may displace a new occupant even while the checked handle is open.
    if (!ReplaceFileW(path.c_str(), temporary.c_str(), backup.c_str(), 0, nullptr, nullptr)) {
        if (GetLastError() == ERROR_UNABLE_TO_MOVE_REPLACEMENT_2)
            return {SaveResult::Failed, backup, temporary};
        DeleteFileW(temporary.c_str());
        return {};
    }
    auto displaced = OpenRegularFile(backup, GENERIC_READ | DELETE, FILE_SHARE_READ);
    Document displaced_version;
    if (!ReadSnapshot(displaced.get(), displaced_version) || !SameSnapshot(displaced_version, original))
        return {SaveResult::Changed, backup, path};
    FILE_DISPOSITION_INFO remove{TRUE};
    SetFileInformationByHandle(displaced.get(), FileDispositionInfo, &remove, sizeof(remove));
    return {SaveResult::Saved, {}, {}};
}
}
