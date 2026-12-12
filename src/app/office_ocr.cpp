#include "office_file_data.h"
#include "../common/json_value.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <type_traits>

namespace pulse::office {
namespace {

using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;
constexpr size_t kOutputLimit = 12 * 1024 * 1024;
constexpr ULONGLONG kTimeoutMs = 180000;

bool CollectText(std::string_view output, std::wstring& text) {
    bool done = false;
    while (!output.empty()) {
        const auto end = output.find('\n');
        const auto line = output.substr(0, end);
        output.remove_prefix(end == std::string_view::npos ? output.size() : end + 1);
        json::Value message;
        if (!json::Parse(line, message) || message.get_string("id") != "pulse-office-ocr") return false;
        const auto* version = message.find("version");
        if (!version || version->as_number() != 1.0 || done) return false;
        const auto kind = message.get_string("kind");
        if (kind == "error") return false;
        if (kind == "done") done = true;
        else if (kind == "page") {
            const auto* lines = message.find("lines");
            if (!lines || !lines->is_array()) return false;
            if (!text.empty()) text += L"\r\n";
            for (const auto& entry : lines->items()) {
                const auto value = entry.get_string("text");
                if (!value.empty()) {
                    text += json::Wide(value);
                    text += L"\r\n";
                }
                if (text.size() > 1024 * 1024) return false;
            }
        } else if (kind != "ready") {
            return false;
        }
    }
    return done;
}

}

const std::wstring& OcrWorkerPath() {
    static const std::wstring path = []() -> std::wstring {
        wchar_t module[32768]{};
        const DWORD size = GetModuleFileNameW(nullptr, module, ARRAYSIZE(module));
        if (!size || size >= ARRAYSIZE(module)) return {};
        const auto module_dir = std::filesystem::path(module).parent_path();
        // Installed builds keep the app runtime versioned under
        // AppRuntime/<hash>; the package places the worker beside pulse.exe at
        // the app root. Prefer a sibling worker for build-tree runs, then the
        // root copy used by the installer.
        const std::filesystem::path candidates[] = {
            module_dir / L"ocr-worker" / L"ocr-worker.exe",
            module_dir.parent_path() / L"ocr-worker" / L"ocr-worker.exe",
            module_dir.parent_path().parent_path() / L"ocr-worker" / L"ocr-worker.exe",
        };
        for (const auto& candidate : candidates) {
            const DWORD attrs = GetFileAttributesW(candidate.c_str());
            if (attrs != INVALID_FILE_ATTRIBUTES &&
                !(attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
                return candidate.wstring();
        }
        return {};
    }();
    return path;
}

bool RecognizeText(const std::wstring& path, const std::atomic_bool& cancelled, std::wstring& text) {
    const auto& worker = OcrWorkerPath();
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (worker.empty() || cancelled || attrs == INVALID_FILE_ATTRIBUTES ||
        (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE))) return false;

    json::Value request = json::Value::Object();
    request.set("version", 1);
    request.set("op", "recognize");
    request.set("id", "pulse-office-ocr");
    request.set("path", json::Utf8(path));
    request.set("pages", "all");
    request.set("dpi", 200);
    const auto input = json::Serialize(request) + "\n";
    if (input.size() > 48 * 1024) return false;

    SECURITY_ATTRIBUTES inherit{sizeof(inherit), nullptr, TRUE};
    HANDLE read = nullptr;
    HANDLE write = nullptr;
    if (!CreatePipe(&read, &write, &inherit, 64 * 1024)) return false;
    Handle child_input(read, CloseHandle), parent_input(write, CloseHandle);
    if (!CreatePipe(&read, &write, &inherit, 0)) return false;
    Handle parent_output(read, CloseHandle), child_output(write, CloseHandle);
    const auto nul = CreateFileW(L"NUL", GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
        &inherit, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (nul == INVALID_HANDLE_VALUE) return false;
    Handle child_error(nul, CloseHandle);
    const std::array child_handles{child_input.get(), child_output.get(), child_error.get()};

    SIZE_T attributes_size = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributes_size);
    if (!attributes_size) return false;
    auto attributes_storage = std::make_unique<std::byte[]>(attributes_size);
    auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes_storage.get());
    if (!InitializeProcThreadAttributeList(attributes, 1, 0, &attributes_size)) return false;
    const std::unique_ptr<std::remove_pointer_t<LPPROC_THREAD_ATTRIBUTE_LIST>,
        decltype(&DeleteProcThreadAttributeList)> attribute_guard(attributes, DeleteProcThreadAttributeList);
    auto inherited_handles = child_handles;
    if (!UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
            inherited_handles.data(), sizeof(inherited_handles), nullptr, nullptr)) return false;

    Handle job(CreateJobObjectW(nullptr, nullptr), CloseHandle);
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
    limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!job || !SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof(limits)))
        return false;

    STARTUPINFOEXW start{};
    start.StartupInfo.cb = sizeof(start);
    start.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
    start.StartupInfo.hStdInput = child_input.get();
    start.StartupInfo.hStdOutput = child_output.get();
    start.StartupInfo.hStdError = child_error.get();
    start.lpAttributeList = attributes;
    PROCESS_INFORMATION pi{};
    std::wstring command = L"\"" + worker + L"\"";
    const auto working_dir = std::filesystem::path(worker).parent_path();
    if (!CreateProcessW(worker.c_str(), command.data(), nullptr, nullptr, TRUE,
            CREATE_NO_WINDOW | CREATE_SUSPENDED | EXTENDED_STARTUPINFO_PRESENT, nullptr,
            working_dir.c_str(), &start.StartupInfo, &pi)) return false;
    Handle process(pi.hProcess, CloseHandle), thread(pi.hThread, CloseHandle);
    if (!AssignProcessToJobObject(job.get(), process.get()) || ResumeThread(thread.get()) == DWORD(-1)) {
        TerminateProcess(process.get(), 1);
        return false;
    }
    child_input.reset();
    child_output.reset();
    child_error.reset();
    DWORD written = 0;
    if (!WriteFile(parent_input.get(), input.data(), static_cast<DWORD>(input.size()), &written, nullptr) ||
        written != input.size()) return false;
    parent_input.reset();

    std::string output;
    std::array<char, 8192> buffer{};
    const auto deadline = GetTickCount64() + kTimeoutMs;
    while (!cancelled && GetTickCount64() < deadline) {
        DWORD available = 0;
        if (!PeekNamedPipe(parent_output.get(), nullptr, 0, nullptr, &available, nullptr)) {
            if (GetLastError() != ERROR_BROKEN_PIPE || WaitForSingleObject(process.get(), 3000) != WAIT_OBJECT_0)
                return false;
            DWORD exit_code = 1;
            return GetExitCodeProcess(process.get(), &exit_code) && exit_code == 0 && CollectText(output, text);
        }
        if (available == 0) {
            Sleep(20);
            continue;
        }
        DWORD count = 0;
        if (!ReadFile(parent_output.get(), buffer.data(),
                (std::min)(available, static_cast<DWORD>(buffer.size())), &count, nullptr) ||
            output.size() + count > kOutputLimit) return false;
        output.append(buffer.data(), count);
    }
    return false;
}
}
