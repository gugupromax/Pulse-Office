#include "office_document.h"
#include "office_sibling_output.h"
#include <windows.h>
#include <objbase.h>
#include <shlwapi.h>
#include <algorithm>
#include <array>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <memory>
#include <vector>

namespace pulse::office {
namespace {
struct CloseHandleGuard { void operator()(void* h) const { if (h && h != INVALID_HANDLE_VALUE) CloseHandle(h); } };
using Handle = std::unique_ptr<void, CloseHandleGuard>;
struct Scratch {
    std::filesystem::path path;
    ~Scratch() { if (!path.empty()) { std::error_code ec; std::filesystem::remove_all(path, ec); } }
};
bool Cancelled(const std::atomic_bool* cancel) { return cancel && cancel->load(std::memory_order_relaxed); }
std::filesystem::path Runtime() {
    std::wstring exe(32768, L'\0');
    const DWORD count = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
    if (!count || count >= exe.size()) return {};
    exe.resize(count);
    auto directory = std::filesystem::path(exe).parent_path();
    for (int i = 0; i < 4 && !directory.empty(); ++i) {
        const auto candidate = directory / L"libreoffice" / L"program" / L"soffice.com";
        if (GetFileAttributesW(candidate.c_str()) != INVALID_FILE_ATTRIBUTES) return candidate;
        const auto parent = directory.parent_path(); if (parent == directory) break; directory = parent;
    }
    return {};
}
DWORD CopyInput(HANDLE input, const std::filesystem::path& destination, const std::atomic_bool* cancel) {
    Handle output(CreateFileW(destination.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!output || output.get() == INVALID_HANDLE_VALUE) return GetLastError();
    std::array<char, 65536> buffer{};
    for (;;) {
        if (Cancelled(cancel)) return ERROR_CANCELLED;
        DWORD read = 0;
        if (!ReadFile(input, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr)) return GetLastError();
        if (!read) return ERROR_SUCCESS;
        DWORD written = 0;
        if (!WriteFile(output.get(), buffer.data(), read, &written, nullptr)) return GetLastError();
        if (written != read) return ERROR_WRITE_FAULT;
    }
}
DWORD Run(const std::filesystem::path& runtime, const std::filesystem::path& root,
          const std::filesystem::path& input, const std::atomic_bool* cancel) {
    const auto profile = root / L"profile";
    wchar_t url[32768]{}; DWORD size = static_cast<DWORD>(std::size(url));
    const HRESULT hr = UrlCreateFromPathW(profile.c_str(), url, &size, 0);
    if (FAILED(hr)) return HRESULT_FACILITY(hr) == FACILITY_WIN32 ? HRESULT_CODE(hr) : ERROR_INVALID_NAME;
    std::wstring command = L"\"" + runtime.wstring() + L"\" \"-env:UserInstallation=" + url +
        L"\" --headless --nologo --nodefault --norestore --convert-to pdf:writer_pdf_Export --outdir \"" +
        (root / L"output").wstring() + L"\" \"" + input.wstring() + L"\"";
    Handle job(CreateJobObjectW(nullptr, nullptr));
    if (!job) return GetLastError();
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits))) return GetLastError();
    STARTUPINFOW startup{}; startup.cb = sizeof(startup);
    PROCESS_INFORMATION pi{};
    const auto workdir = runtime.parent_path();
    if (!CreateProcessW(runtime.c_str(), command.data(), nullptr, nullptr, FALSE,
        CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, workdir.c_str(), &startup, &pi)) return GetLastError();
    Handle process(pi.hProcess), thread(pi.hThread);
    if (!AssignProcessToJobObject(job.get(), process.get())) { const DWORD e = GetLastError(); TerminateProcess(process.get(), 1); return e; }
    if (ResumeThread(thread.get()) == DWORD(-1)) { const DWORD e = GetLastError(); TerminateProcess(process.get(), 1); return e; }
    const auto deadline = GetTickCount64() + 180000;
    for (;;) {
        if (Cancelled(cancel)) {
            TerminateJobObject(job.get(), ERROR_CANCELLED);
            WaitForSingleObject(process.get(), 5000);
            return ERROR_CANCELLED;
        }
        const DWORD wait = WaitForSingleObject(process.get(), 100);
        if (wait == WAIT_OBJECT_0) break;
        if (wait == WAIT_FAILED) return GetLastError();
        if (GetTickCount64() >= deadline) {
            TerminateJobObject(job.get(), ERROR_TIMEOUT);
            WaitForSingleObject(process.get(), 5000);
            return ERROR_TIMEOUT;
        }
    }
    DWORD exit_code = 1;
    if (!GetExitCodeProcess(process.get(), &exit_code)) return GetLastError();
    return exit_code ? ERROR_INVALID_DATA : ERROR_SUCCESS;
}
}
bool IsConvertibleDocument(std::wstring_view path) {
    auto ext = std::filesystem::path(path).extension().wstring();
    std::transform(ext.begin(), ext.end(), ext.begin(), [](wchar_t ch) { return static_cast<wchar_t>(towlower(ch)); });
    return ext == L".doc" || ext == L".docx";
}
DocumentResult ConvertDocumentToPdf(std::wstring_view path, const std::atomic_bool* cancel) {
    DocumentResult result;
    if (!IsConvertibleDocument(path)) { result.error = ERROR_NOT_SUPPORTED; return result; }
    const auto runtime = Runtime();
    if (runtime.empty()) { result.error = ERROR_MOD_NOT_FOUND; return result; }
    const std::wstring source(path);
    Handle input(CreateFileW(source.c_str(), GENERIC_READ | FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!input || input.get() == INVALID_HANDLE_VALUE) { result.error = GetLastError(); return result; }
    BY_HANDLE_FILE_INFORMATION info{};
    if (!GetFileInformationByHandle(input.get(), &info)) { result.error = GetLastError(); return result; }
    if (GetFileType(input.get()) != FILE_TYPE_DISK || info.nNumberOfLinks != 1 ||
        (info.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_OFFLINE))) {
        result.error = ERROR_NOT_SUPPORTED; return result;
    }
    if (((uint64_t(info.nFileSizeHigh) << 32) | info.nFileSizeLow) > 128ull * 1024 * 1024) {
        result.error = ERROR_FILE_TOO_LARGE; return result;
    }
    wchar_t temp[32768]{}; const DWORD length = GetTempPathW(static_cast<DWORD>(std::size(temp)), temp);
    if (!length || length >= std::size(temp)) { result.error = GetLastError(); return result; }
    GUID guid{}; if (FAILED(CoCreateGuid(&guid))) { result.error = ERROR_GEN_FAILURE; return result; }
    wchar_t id[39]{}; if (!StringFromGUID2(guid, id, static_cast<int>(std::size(id)))) { result.error = ERROR_GEN_FAILURE; return result; }
    Scratch scratch;
    scratch.path = std::filesystem::path(temp) / (std::wstring(L"Pulse-document-") + id);
    if (!CreateDirectoryW(scratch.path.c_str(), nullptr)) { result.error = GetLastError(); scratch.path.clear(); return result; }
    const auto output = scratch.path / L"output";
    const auto profile_user = scratch.path / L"profile" / L"user";
    std::error_code ec;
    std::filesystem::create_directories(output, ec);
    if (!ec) std::filesystem::create_directories(profile_user, ec);
    if (ec) { result.error = static_cast<DWORD>(ec.value()); return result; }
    // A private profile disables document macros, active content and untrusted links.
    std::ofstream config(profile_user / L"registrymodifications.xcu", std::ios::binary | std::ios::trunc);
    config << "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
        "<oor:items xmlns:oor=\"http://openoffice.org/2001/registry\">"
        "<item oor:path=\"/org.openoffice.Office.Common/Security/Scripting\">"
        "<prop oor:name=\"DisableMacrosExecution\" oor:op=\"fuse\"><value>true</value></prop>"
        "<prop oor:name=\"DisableActiveContent\" oor:op=\"fuse\"><value>true</value></prop>"
        "<prop oor:name=\"BlockUntrustedRefererLinks\" oor:op=\"fuse\"><value>true</value></prop>"
        "</item></oor:items>";
    config.close(); if (!config) { result.error = ERROR_WRITE_FAULT; return result; }
    auto extension = std::filesystem::path(source).extension().wstring();
    std::transform(extension.begin(), extension.end(), extension.begin(), [](wchar_t ch) { return static_cast<wchar_t>(towlower(ch)); });
    const auto copy = scratch.path / (std::wstring(L"input") + extension);
    result.error = CopyInput(input.get(), copy, cancel);
    if (result.error) return result;
    input.reset();
    result.error = Run(runtime, scratch.path, copy, cancel);
    if (result.error) return result;
    const auto pdf = output / L"input.pdf";
    const auto bytes = std::filesystem::file_size(pdf, ec);
    if (ec || bytes < 5 || bytes > 256ull * 1024 * 1024) { result.error = ERROR_INVALID_DATA; return result; }
    std::ifstream stream(pdf, std::ios::binary);
    std::vector<uint8_t> data(static_cast<size_t>(bytes));
    stream.read(reinterpret_cast<char*>(data.data()), static_cast<std::streamsize>(data.size()));
    if (!stream || !std::equal(data.begin(), data.begin() + 5, "%PDF-")) { result.error = ERROR_INVALID_DATA; return result; }
    auto name = std::filesystem::path(source).stem().wstring() + L".pdf";
    auto published = PublishSiblingOutput(source, name, data, cancel);
    result.error = published.error;
    result.output_path = std::move(published.output_path);
    return result;
}
}
