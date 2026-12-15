#include "office_text_convert.h"
#include "office_sibling_output.h"

#include "../common/utf8_file.h"
#include "extensions/transfer_snapshot.h"

#include <objbase.h>
#include <winternl.h>

#include <algorithm>
#include <array>
#include <cstring>
#include <memory>
#include <span>
#include <utility>

namespace pulse::office {
namespace {

using Bytes = std::vector<uint8_t>;
using ByteView = std::span<const uint8_t>;
using TextStage = TextConversionStage;
namespace transfer = extensions::transfer_snapshot;

constexpr UINT kGb18030 = 54936;
constexpr uint8_t kUtf8Bom[]{0xEF, 0xBB, 0xBF};
constexpr uint8_t kLeBom[]{0xFF, 0xFE};
constexpr uint8_t kBeBom[]{0xFE, 0xFF};
constexpr uint8_t kUtf32LeBom[]{0xFF, 0xFE, 0, 0};
constexpr uint8_t kUtf32BeBom[]{0, 0, 0xFE, 0xFF};
constexpr size_t kMaxName = 255;
constexpr size_t kMaxPath = 32766;
constexpr unsigned kMaxNames = 1000;

struct CloseHandleOnExit {
    void operator()(HANDLE handle) const { CloseHandle(handle); }
};
using Handle = std::unique_ptr<void, CloseHandleOnExit>;

bool StartsWith(ByteView value, ByteView prefix) {
    return value.size() >= prefix.size() && std::ranges::equal(value.first(prefix.size()), prefix);
}

bool HighSurrogate(wchar_t value) { return value >= 0xD800 && value <= 0xDBFF; }
bool LowSurrogate(wchar_t value) { return value >= 0xDC00 && value <= 0xDFFF; }

DWORD DecodeMultibyte(ByteView bytes, UINT code_page, std::wstring& text) {
    text.clear();
    if (bytes.empty()) return ERROR_SUCCESS;
    const auto* raw = reinterpret_cast<const char*>(bytes.data());
    const int length = static_cast<int>(bytes.size());
    const int chars = MultiByteToWideChar(code_page, MB_ERR_INVALID_CHARS, raw, length, nullptr, 0);
    if (!chars) return GetLastError();
    text.resize(static_cast<size_t>(chars));
    return MultiByteToWideChar(code_page, MB_ERR_INVALID_CHARS, raw, length, text.data(), chars) == chars
        ? ERROR_SUCCESS : GetLastError();
}

DWORD DecodeUtf16(ByteView bytes, bool big_endian, std::wstring& text) {
    const ByteView bom = big_endian ? ByteView(kBeBom) : ByteView(kLeBom);
    if (!StartsWith(bytes, bom) || bytes.size() % 2 != 0) return ERROR_NO_UNICODE_TRANSLATION;
    text.clear();
    text.reserve(bytes.size() / 2 - 1);
    bool needs_low_surrogate = false;
    for (size_t i = 2; i < bytes.size(); i += 2) {
        const auto high = bytes[i + (big_endian ? 0 : 1)];
        const auto low = bytes[i + (big_endian ? 1 : 0)];
        const auto character = static_cast<wchar_t>((static_cast<unsigned>(high) << 8) | low);
        if (LowSurrogate(character) != needs_low_surrogate) return ERROR_NO_UNICODE_TRANSLATION;
        needs_low_surrogate = HighSurrogate(character);
        text.push_back(character);
    }
    return needs_low_surrogate ? ERROR_NO_UNICODE_TRANSLATION : ERROR_SUCCESS;
}

DWORD Decode(ByteView bytes, TextEncoding encoding, std::wstring& text) {
    switch (encoding) {
    case TextEncoding::Utf8:
        if (StartsWith(bytes, kUtf8Bom)) return ERROR_NO_UNICODE_TRANSLATION;
        return DecodeMultibyte(bytes, CP_UTF8, text);
    case TextEncoding::Utf8Bom:
        if (!StartsWith(bytes, kUtf8Bom)) return ERROR_NO_UNICODE_TRANSLATION;
        return DecodeMultibyte(bytes.subspan(std::size(kUtf8Bom)), CP_UTF8, text);
    case TextEncoding::Utf16Le: return DecodeUtf16(bytes, false, text);
    case TextEncoding::Utf16Be: return DecodeUtf16(bytes, true, text);
    case TextEncoding::Gb18030: return DecodeMultibyte(bytes, kGb18030, text);
    case TextEncoding::Auto: break;
    }
    return ERROR_INVALID_PARAMETER;
}

DWORD DetectEncoding(ByteView bytes, TextEncoding& source, std::wstring& text) {
    if (StartsWith(bytes, kUtf32LeBom) || StartsWith(bytes, kUtf32BeBom)) return ERROR_NOT_SUPPORTED;
    if (StartsWith(bytes, kUtf8Bom)) source = TextEncoding::Utf8Bom;
    else if (StartsWith(bytes, kLeBom)) source = TextEncoding::Utf16Le;
    else if (StartsWith(bytes, kBeBom)) source = TextEncoding::Utf16Be;
    if (source != TextEncoding::Auto) return Decode(bytes, source, text);

    const auto utf8_error = Decode(bytes, TextEncoding::Utf8, text);
    if (!utf8_error && std::ranges::all_of(bytes, [](uint8_t byte) { return byte <= 0x7f; })) {
        source = TextEncoding::Utf8;
        return ERROR_SUCCESS;
    }
    std::wstring gb;
    const auto gb_error = Decode(bytes, TextEncoding::Gb18030, gb);
    if (!utf8_error && !gb_error && text != gb) return ERROR_INVALID_DATA;
    if (!utf8_error) {
        source = TextEncoding::Utf8;
        return ERROR_SUCCESS;
    }
    if (gb_error) return gb_error;
    source = TextEncoding::Gb18030;
    text = std::move(gb);
    return ERROR_SUCCESS;
}

DWORD EncodeGb18030(const std::wstring& text, Bytes& bytes) {
    if (text.empty()) return ERROR_SUCCESS;
    const int chars = static_cast<int>(text.size());
    const int length = WideCharToMultiByte(kGb18030, WC_ERR_INVALID_CHARS, text.data(), chars,
                                            nullptr, 0, nullptr, nullptr);
    if (!length) return GetLastError();
    bytes.resize(static_cast<size_t>(length));
    if (WideCharToMultiByte(kGb18030, WC_ERR_INVALID_CHARS, text.data(), chars,
                             reinterpret_cast<char*>(bytes.data()), length, nullptr, nullptr) != length) {
        return GetLastError();
    }
    std::wstring decoded;
    if (const auto error = DecodeMultibyte(bytes, kGb18030, decoded)) return error;
    return decoded == text ? ERROR_SUCCESS : ERROR_NO_UNICODE_TRANSLATION;
}

DWORD Encode(const std::wstring& text, TextEncoding encoding, Bytes& bytes) {
    switch (encoding) {
    case TextEncoding::Utf8:
        if (!text.empty() && text.front() == L'\uFEFF') return ERROR_NO_UNICODE_TRANSLATION;
        return EncodeUtf8Bytes(text, bytes) ? ERROR_SUCCESS : ERROR_NO_UNICODE_TRANSLATION;
    case TextEncoding::Utf8Bom:
        if (!EncodeUtf8Bytes(text, bytes)) return ERROR_NO_UNICODE_TRANSLATION;
        bytes.insert(bytes.begin(), std::begin(kUtf8Bom), std::end(kUtf8Bom));
        return ERROR_SUCCESS;
    case TextEncoding::Utf16Le:
    case TextEncoding::Utf16Be: {
        const bool big_endian = encoding == TextEncoding::Utf16Be;
        const ByteView bom = big_endian ? ByteView(kBeBom) : ByteView(kLeBom);
        bytes.assign(bom.begin(), bom.end());
        bytes.reserve(2 + text.size() * 2);
        for (const auto character : text) {
            const auto high = static_cast<uint8_t>(character >> 8);
            const auto low = static_cast<uint8_t>(character & 0xff);
            bytes.push_back(big_endian ? high : low);
            bytes.push_back(big_endian ? low : high);
        }
        return ERROR_SUCCESS;
    }
    case TextEncoding::Gb18030: return EncodeGb18030(text, bytes);
    case TextEncoding::Auto: break;
    }
    return ERROR_INVALID_PARAMETER;
}

std::wstring_view Suffix(TextEncoding encoding) {
    switch (encoding) {
    case TextEncoding::Utf8: return L".UTF-8";
    case TextEncoding::Utf8Bom: return L".UTF-8-BOM";
    case TextEncoding::Utf16Le: return L".UTF-16LE";
    case TextEncoding::Utf16Be: return L".UTF-16BE";
    case TextEncoding::Gb18030: return L".GB18030";
    case TextEncoding::Auto: break;
    }
    return {};
}

bool ValidName(std::wstring_view name) {
    return !name.empty() && name.size() <= kMaxName && name.back() != L'.' && name.back() != L' ' &&
        std::ranges::none_of(name, [](wchar_t c) {
            return c < 32 || std::wstring_view(L"<>:\"/\\|?*").find(c) != std::wstring_view::npos;
        });
}

using NtCreate = NTSTATUS (NTAPI*)(PHANDLE, ACCESS_MASK, POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK,
    PLARGE_INTEGER, ULONG, ULONG, ULONG, ULONG, PVOID, ULONG);
using NtSetInformation = NTSTATUS (NTAPI*)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
using StatusToError = ULONG (NTAPI*)(NTSTATUS);

struct NativeFileApi {
    HMODULE ntdll = GetModuleHandleW(L"ntdll.dll");
    NtCreate create = ntdll ? reinterpret_cast<NtCreate>(GetProcAddress(ntdll, "NtCreateFile")) : nullptr;
    NtSetInformation set = ntdll ? reinterpret_cast<NtSetInformation>(GetProcAddress(ntdll, "NtSetInformationFile")) : nullptr;
    StatusToError error = ntdll ? reinterpret_cast<StatusToError>(GetProcAddress(ntdll, "RtlNtStatusToDosError")) : nullptr;
};

DWORD OpenRelative(const NativeFileApi& api, HANDLE parent, std::wstring_view name, bool create, Handle& output) {
    auto length = static_cast<USHORT>(name.size() * sizeof(wchar_t));
    UNICODE_STRING text{length, length, const_cast<PWSTR>(name.data())};
    OBJECT_ATTRIBUTES attributes{};
    attributes.Length = sizeof(attributes);
    attributes.RootDirectory = parent;
    attributes.ObjectName = &text;
    attributes.Attributes = OBJ_CASE_INSENSITIVE;
    IO_STATUS_BLOCK io{};
    HANDLE file = nullptr;
    constexpr ULONG kSynchronous = 0x00000020;
    constexpr ULONG kNonDirectory = 0x00000040;
    constexpr ULONG kOpenReparsePoint = 0x00200000;
    constexpr ULONG kOpenNoRecall = 0x00400000;
    constexpr ULONG kOpen = 1;
    constexpr ULONG kCreate = 2;
    const ACCESS_MASK access = FILE_READ_ATTRIBUTES | SYNCHRONIZE |
        (create ? FILE_WRITE_DATA | DELETE : FILE_READ_DATA);
    const auto status = api.create(&file, access, &attributes, &io, nullptr, FILE_ATTRIBUTE_NORMAL,
        create ? 0 : FILE_SHARE_READ, create ? kCreate : kOpen,
        kSynchronous | kNonDirectory | kOpenReparsePoint | kOpenNoRecall, nullptr, 0);
    if (status < 0) return api.error(status);
    output.reset(file);
    return ERROR_SUCCESS;
}

bool Cancelled(const std::atomic_bool& cancel) { return cancel.load(std::memory_order_relaxed); }

DWORD ReadSource(HANDLE file, const std::atomic_bool& cancel, Bytes& bytes) {
    if (GetFileType(file) != FILE_TYPE_DISK) return ERROR_NOT_SUPPORTED;
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(file, &info)) return GetLastError();
    if (info.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) return ERROR_REPARSE_TAG_INVALID;
    constexpr DWORD kUnsupported = FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_DEVICE | FILE_ATTRIBUTE_OFFLINE;
    if (info.dwFileAttributes & kUnsupported || info.nNumberOfLinks != 1) return ERROR_NOT_SUPPORTED;
    const uint64_t size = (uint64_t{info.nFileSizeHigh} << 32) | info.nFileSizeLow;
    if (size > kMaxUtf8FileBytes) return ERROR_FILE_TOO_LARGE;
    bytes.resize(static_cast<size_t>(size));
    for (size_t done = 0; done < bytes.size();) {
        if (Cancelled(cancel)) return ERROR_CANCELLED;
        const DWORD chunk = static_cast<DWORD>(std::min(bytes.size() - done, size_t{1} << 20));
        DWORD read = 0;
        if (!ReadFile(file, bytes.data() + done, chunk, &read, nullptr)) return GetLastError();
        if (!read) return ERROR_HANDLE_EOF;
        done += read;
    }
    return ERROR_SUCCESS;
}

struct StagingFile {
    Handle handle;
    ~StagingFile() { Discard(); }

    DWORD Discard() {
        if (!handle) return ERROR_SUCCESS;
        FILE_DISPOSITION_INFO disposition{TRUE};
        const DWORD error = SetFileInformationByHandle(handle.get(), FileDispositionInfo, &disposition,
            sizeof(disposition)) ? ERROR_SUCCESS : GetLastError();
        handle.reset();
        return error;
    }
};

DWORD CreateStagingFile(const NativeFileApi& api, HANDLE parent, StagingFile& staging) {
    GUID id{};
    const auto created = CoCreateGuid(&id);
    if (FAILED(created)) return HRESULT_FACILITY(created) == FACILITY_WIN32 ? HRESULT_CODE(created) : ERROR_GEN_FAILURE;
    wchar_t guid[39]{};
    if (!StringFromGUID2(id, guid, static_cast<int>(std::size(guid)))) return ERROR_GEN_FAILURE;
    const std::wstring name = std::wstring(L".pulse-encoding-") + guid + L".tmp";
    return OpenRelative(api, parent, name, true, staging.handle);
}

DWORD WriteOutput(HANDLE file, ByteView bytes, const std::atomic_bool& cancel) {
    for (size_t done = 0; done < bytes.size();) {
        if (Cancelled(cancel)) return ERROR_CANCELLED;
        const DWORD chunk = static_cast<DWORD>(std::min(bytes.size() - done, size_t{1} << 20));
        DWORD written = 0;
        if (!WriteFile(file, bytes.data() + done, chunk, &written, nullptr)) return GetLastError();
        if (!written) return ERROR_WRITE_FAULT;
        done += written;
    }
    return FlushFileBuffers(file) ? ERROR_SUCCESS : GetLastError();
}

std::wstring OutputName(std::wstring_view name, std::wstring_view suffix, unsigned ordinal, size_t limit) {
    auto dot = name.find_last_of(L'.');
    if (dot == 0 || dot == std::wstring_view::npos) dot = name.size();
    const auto extension = name.substr(dot);
    auto stem = name.substr(0, dot);
    const std::wstring number = ordinal == 1 ? L"" : L" (" + std::to_wstring(ordinal) + L")";
    const auto tail_size = suffix.size() + number.size() + extension.size();
    if (limit <= tail_size) return {};
    if (stem.size() > limit - tail_size) {
        stem = stem.substr(0, limit - tail_size);
        if (HighSurrogate(stem.back())) stem.remove_suffix(1);
        if (stem.empty()) return {};
    }
    std::wstring output(stem);
    output.append(suffix).append(number).append(extension);
    return output;
}

DWORD RenameOutput(const NativeFileApi& api, HANDLE stage, HANDLE parent, std::wstring_view name) {
    const auto bytes = static_cast<DWORD>(name.size() * sizeof(wchar_t));
    std::array<uint64_t, (sizeof(FILE_RENAME_INFO) + kMaxName * sizeof(wchar_t) + 7) / 8> buffer{};
    auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
    info->ReplaceIfExists = FALSE;
    info->RootDirectory = parent;
    info->FileNameLength = bytes;
    std::memcpy(info->FileName, name.data(), bytes);
    IO_STATUS_BLOCK io{};
    constexpr auto kRename = static_cast<FILE_INFORMATION_CLASS>(10);
    const auto status = api.set(stage, &io, info, static_cast<ULONG>(sizeof(FILE_RENAME_INFO) + bytes), kRename);
    return status < 0 ? api.error(status) : ERROR_SUCCESS;
}

DWORD PublishOutput(const NativeFileApi& api, const transfer::Target& target, HANDLE stage,
                    std::wstring_view parent_prefix, std::wstring_view name, std::wstring_view suffix,
                    const std::atomic_bool& cancel, std::wstring& result) {
    const auto parent = target.handles.Leaf();
    const size_t limit = std::min(kMaxName, kMaxPath - parent_prefix.size());
    for (unsigned ordinal = 1; ordinal <= kMaxNames; ++ordinal) {
        if (Cancelled(cancel)) return ERROR_CANCELLED;
        if (const auto error = transfer::VerifyTransferTarget(parent, target.snapshot)) return error;
        const auto output_name = OutputName(name, suffix, ordinal, limit);
        if (output_name.empty()) return ERROR_FILENAME_EXCED_RANGE;
        std::wstring output_path(parent_prefix);
        output_path.append(output_name);
        const auto error = RenameOutput(api, stage, parent, output_name);
        if (!error) {
            result = std::move(output_path);
            return ERROR_SUCCESS;
        }
        if (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS) return error;
    }
    return ERROR_ALREADY_EXISTS;
}

} // namespace

TextConversionResult ConvertTextFile(std::wstring_view source_path, TextEncoding source,
                                     TextEncoding target, const std::atomic_bool* cancel) {
    TextConversionResult result;
    result.source_encoding = source;
    result.stage = TextStage::ValidateInput;
    const auto suffix = Suffix(target);
    std::wstring path(source_path);
    std::replace(path.begin(), path.end(), L'/', L'\\');
    const auto divider = path.find_last_of(L'\\');
    const auto name = divider == std::wstring::npos ? std::wstring_view{} : std::wstring_view(path).substr(divider + 1);
    if (suffix.empty() || (source != TextEncoding::Auto && Suffix(source).empty())) {
        result.error = ERROR_INVALID_PARAMETER;
        return result;
    }
    if (!ValidName(name) || path.size() > kMaxPath) {
        result.error = ERROR_INVALID_NAME;
        return result;
    }
    const auto prefix = std::wstring_view(path).substr(0, divider + 1);
    const size_t drive_root = path.starts_with(L"\\\\?\\") ? 7 : 3;
    const std::wstring parent(prefix.size() == drive_root ? prefix : prefix.substr(0, prefix.size() - 1));
    const std::atomic_bool never_cancelled{false};
    const auto& cancelled = cancel ? *cancel : never_cancelled;

    result.stage = TextStage::OpenSource;
    static const NativeFileApi native;
    if (!native.create || !native.set || !native.error) {
        result.error = ERROR_NOT_SUPPORTED;
        return result;
    }
    auto inspected = transfer::CaptureTarget(parent, cancelled);
    if (!inspected) {
        result.error = inspected.error;
        return result;
    }
    inspected.value->handles.Reset();
    auto directory = transfer::AcquireTransferTarget(inspected.value->snapshot, cancelled);
    if (!directory) {
        result.error = directory.error;
        return result;
    }
    const auto parent_handle = directory.value->handles.Leaf();
    Handle input;
    result.error = OpenRelative(native, parent_handle, name, false, input);
    if (result.error) return result;

    Bytes encoded;
    {
        Bytes bytes;
        result.stage = TextStage::ReadSource;
        result.error = ReadSource(input.get(), cancelled, bytes);
        if (result.error) return result;
        std::wstring text;
        result.stage = source == TextEncoding::Auto ? TextStage::DetectEncoding : TextStage::Decode;
        result.error = source == TextEncoding::Auto
            ? DetectEncoding(bytes, result.source_encoding, text) : Decode(bytes, source, text);
        if (result.error) return result;
        result.stage = TextStage::Encode;
        result.error = Encode(text, target, encoded);
        if (result.error) return result;
    }
    result.stage = TextStage::CreateOutput;
    if (Cancelled(cancelled)) {
        result.error = ERROR_CANCELLED;
        return result;
    }
    StagingFile staging;
    result.error = CreateStagingFile(native, parent_handle, staging);
    if (result.error) return result;
    result.stage = TextStage::WriteOutput;
    result.error = WriteOutput(staging.handle.get(), encoded, cancelled);
    if (!result.error) {
        result.stage = TextStage::PublishOutput;
        result.error = PublishOutput(native, *directory.value, staging.handle.get(), prefix, name, suffix,
                                      cancelled, result.output_path);
    }
    if (result.error) {
        result.cleanup_error = staging.Discard();
        return result;
    }
    staging.handle.reset(); // The renamed file is now owned by the user.
    result.stage = TextStage::None;
    return result;
}

SiblingOutputResult PublishSiblingOutput(std::wstring_view source_path, std::wstring_view output_name,
                                         std::span<const uint8_t> contents, const std::atomic_bool* cancel,
                                         const extensions::transfer_plan::ObjectIdentity* expected_parent) {
    SiblingOutputResult result;
    std::wstring path(source_path);
    std::replace(path.begin(), path.end(), L'/', L'\\');
    const auto divider = path.find_last_of(L'\\');
    if (divider == std::wstring::npos || !ValidName(output_name) || path.size() > kMaxPath) {
        result.error = ERROR_INVALID_NAME;
        return result;
    }
    const auto prefix = std::wstring_view(path).substr(0, divider + 1);
    const size_t drive_root = path.starts_with(L"\\\\?\\") ? 7 : 3;
    const std::wstring parent(prefix.size() == drive_root ? prefix : prefix.substr(0, prefix.size() - 1));
    const std::atomic_bool never_cancelled{false};
    const auto& cancelled = cancel ? *cancel : never_cancelled;
    static const NativeFileApi native;
    if (!native.create || !native.set || !native.error) { result.error = ERROR_NOT_SUPPORTED; return result; }
    auto inspected = transfer::CaptureTarget(parent, cancelled);
    if (!inspected) { result.error = inspected.error; return result; }
    const auto& identity = inspected.value->snapshot.identity;
    if (expected_parent && (expected_parent->volume != identity.volume || expected_parent->file_id != identity.file_id)) {
        result.error = ERROR_FILE_INVALID;
        return result;
    }
    inspected.value->handles.Reset();
    auto directory = transfer::AcquireTransferTarget(inspected.value->snapshot, cancelled);
    if (!directory) { result.error = directory.error; return result; }
    StagingFile staging;
    result.error = CreateStagingFile(native, directory.value->handles.Leaf(), staging);
    if (!result.error) result.error = WriteOutput(staging.handle.get(), contents, cancelled);
    if (!result.error) result.error = PublishOutput(native, *directory.value, staging.handle.get(), prefix,
        output_name, L"", cancelled, result.output_path);
    if (result.error) { result.cleanup_error = staging.Discard(); return result; }
    staging.handle.reset();
    return result;
}

} // namespace pulse::office
