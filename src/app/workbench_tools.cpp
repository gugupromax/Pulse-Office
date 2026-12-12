#include "../common/installed_tools.h"
#include "workbench_tools.h"
#include "../common/command_line.h"
#include <shellapi.h>
#include <objbase.h>
#include <filesystem>
#include <thread>

namespace pulse::workbench {
namespace {
namespace fs = std::filesystem;
using installed_tools::File;
using installed_tools::Registry;
std::wstring Running(HWND window) {
    DWORD pid = 0;
    GetWindowThreadProcessId(window, &pid);
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return {};
    wchar_t path[32768]{};
    DWORD count = ARRAYSIZE(path);
    const bool ok = QueryFullProcessImageNameW(process, 0, path, &count) != FALSE;
    CloseHandle(process);
    return ok ? path : L"";
}
struct Installation { std::wstring path; bool alpha = false; };
Installation Everything() {
    wchar_t preferred[32768]{};
    const DWORD override_length = GetEnvironmentVariableW(L"PULSE_WORKBENCH_EVERYTHING_EXE", preferred, ARRAYSIZE(preferred));
    if (override_length) {
        if (override_length >= ARRAYSIZE(preferred) || !File(preferred)) return {};
        const auto name = fs::path(preferred).filename().wstring();
        if (_wcsicmp(name.c_str(), L"Everything.exe") && _wcsicmp(name.c_str(), L"Everything64.exe")) return {};
        // A portable installation may use a custom instance. Use switches supported by 1.4 and 1.5.
        return {preferred, false};
    }
    for (bool alpha : {true, false}) {
        if (auto w = FindWindowW(alpha ? L"EVERYTHING_TASKBAR_NOTIFICATION_(1.5a)" :
                                         L"EVERYTHING_TASKBAR_NOTIFICATION", nullptr)) {
            const auto image = Running(w);
            const auto leaf = fs::path(image).filename().wstring();
            if ((!_wcsicmp(leaf.c_str(), L"Everything64.exe") || !_wcsicmp(leaf.c_str(), L"Everything.exe")) && File(image))
                return {image, alpha};
        }
    }
    for (bool alpha : {true, false}) {
        const std::wstring key = std::wstring(L"SYSTEM\\CurrentControlSet\\Services\\") +
            (alpha ? L"Everything (1.5a)" : L"Everything");
        const auto command = Registry(HKEY_LOCAL_MACHINE, key, L"ImagePath", 0);
        if (command.empty()) continue;
        int count = 0;
        auto args = CommandLineToArgvW(command.c_str(), &count);
        if (!args) continue;
        std::wstring path = count ? args[0] : L"";
        LocalFree(args);
        if (File(path)) return {path, alpha};
    }
    for (auto root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        for (auto view : {KEY_WOW64_64KEY, KEY_WOW64_32KEY}) {
            for (const auto* exe : {L"Everything64.exe", L"Everything.exe"}) {
                const auto path = Registry(root, std::wstring(L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\App Paths\\")+exe, nullptr, view);
                if (File(path)) return {path, fs::path(path).parent_path().filename() == L"Everything 1.5a"};
            }
        }
    }
    wchar_t programs[32768]{};
    if (GetEnvironmentVariableW(L"ProgramFiles", programs, ARRAYSIZE(programs)) < ARRAYSIZE(programs)) {
        for (const auto* folder : {L"Everything 1.5a", L"Everything"}) {
            for (const auto* exe : {L"Everything64.exe", L"Everything.exe"}) {
                const auto p = fs::path(programs) / folder / exe;
                if (File(p)) return {p.wstring(), !wcscmp(folder, L"Everything 1.5a")};
            }
        }
    }
    return {};
}
DWORD Launch(const std::wstring& exe, const std::wstring& args, HANDLE* wait = nullptr, const wchar_t* cwd = nullptr, DWORD flags = 0) {
    if (exe.empty()) return ERROR_FILE_NOT_FOUND;
    std::wstring cmd = QuoteWindowsArgument(exe) + L" " + args;
    if (cmd.size() >= 32767) return ERROR_FILENAME_EXCED_RANGE;
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, flags, nullptr, cwd, &si, &pi))
        return GetLastError();
    CloseHandle(pi.hThread);
    if (wait) *wait = pi.hProcess;
    else CloseHandle(pi.hProcess);
    return ERROR_SUCCESS;
}
// 7-Zip uses its own quote parser. Quotes are forbidden in Windows path names.
std::wstring Quoted(const std::wstring& path) { return L"\"" + path + L"\""; }
}

std::wstring Executable(Tool tool) {
    if (tool == Tool::Everything) return Everything().path;
    const wchar_t* leaf = tool == Tool::SevenZipGui ? L"7zG.exe" : tool == Tool::SevenZipManager ? L"7zFM.exe" : L"7z.exe";
    return installed_tools::SevenZip(leaf);
}
DWORD Search(const std::wstring& query) {
    auto app = Everything();
    wchar_t instance[128]{};
    const DWORD n = GetEnvironmentVariableW(L"PULSE_WORKBENCH_EVERYTHING_INSTANCE", instance, ARRAYSIZE(instance));
    if (n >= ARRAYSIZE(instance)) return ERROR_INVALID_PARAMETER;
    std::wstring args = n ? L"-instance " + QuoteWindowsArgument(instance) + L" " : app.alpha ? L"-instance 1.5a " : L"";
    args += app.alpha ? L"-no-new-window -focus-search-edit" : L"-no-new-window";
    if (!query.empty()) args += app.alpha ? L" -s* " + query : L" -search " + QuoteWindowsArgument(query);
    return Launch(app.path, args);
}
DWORD Browse(const std::wstring& archive) {
    return Launch(Executable(Tool::SevenZipManager), Quoted(archive));
}
DWORD Extract(const std::wstring& archive) {
    auto target = fs::path(archive);
    target.replace_extension();
    if (target == fs::path(archive)) target += L"-out";
    return Launch(Executable(Tool::SevenZipGui), L"x -ad -spd " + Quoted(L"-o" + target.wstring()) + L" -- " + Quoted(archive));
}
static DWORD WriteList(const std::vector<std::wstring>& paths, fs::path& list, fs::path& parent) {
    if (paths.empty()) return ERROR_INVALID_PARAMETER;
    wchar_t temp[32768]{}, id[40]{};
    const DWORD length = GetTempPathW(ARRAYSIZE(temp), temp);
    GUID guid{};
    if (!length || length >= ARRAYSIZE(temp) || FAILED(CoCreateGuid(&guid)) || !StringFromGUID2(guid,id,ARRAYSIZE(id)))
        return ERROR_CANNOT_MAKE;
    list = fs::path(temp) / (std::wstring(L"PulseWorkbench-") + id + L".lst");
    HANDLE file = CreateFileW(list.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_TEMPORARY, nullptr);
    if (file == INVALID_HANDLE_VALUE) return GetLastError();
    parent = fs::path(paths.front()).parent_path();
    std::wstring text;
    for (const auto& path : paths) {
        auto p = fs::path(path);
        text += Quoted(p.parent_path()==parent ? p.filename().wstring() : p.wstring()) + L"\r\n";
    }
    int size = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string utf8(size, '\0');
    DWORD written = 0;
    DWORD error = ERROR_NO_UNICODE_TRANSLATION;
    if (size && WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), utf8.data(), size, nullptr, nullptr)) {
        error = WriteFile(file, utf8.data(), size, &written, nullptr) && written == static_cast<DWORD>(size) ? ERROR_SUCCESS : ERROR_WRITE_FAULT;
    }
    CloseHandle(file);
    if (error) DeleteFileW(list.c_str());
    return error;
}
DWORD Create(const std::vector<std::wstring>& paths, const std::wstring& suggested) {
    auto exe = Executable(Tool::SevenZipGui);
    if (exe.empty()) return ERROR_FILE_NOT_FOUND;
    fs::path list, parent;
    DWORD error = WriteList(paths, list, parent);
    if (error) return error;
    HANDLE child = nullptr;
    if (!error) {
        auto seed = fs::path(suggested);
        seed.replace_extension();
        error = Launch(exe, L"a -ad -saa -tzip -spd -scsUTF-8 " + Quoted(L"-i@" + list.wstring()) + L" -- " + Quoted(seed.wstring()), &child, parent.c_str());
    }
    if (error) DeleteFileW(list.c_str());
    else std::thread([child, list] { WaitForSingleObject(child, INFINITE); CloseHandle(child); DeleteFileW(list.c_str()); }).detach();
    return error;
}
DWORD WriteZip(const std::vector<std::wstring>& paths, const std::wstring& target, const std::atomic<bool>* cancel) {
    auto exe = Executable(Tool::SevenZipCli);
    if (exe.empty()) return ERROR_FILE_NOT_FOUND;
    fs::path list, parent;
    DWORD error = WriteList(paths, list, parent);
    if (error) return error;
    const auto stage = fs::path(target).parent_path() / list.stem();
    if (!CreateDirectoryW(stage.c_str(), nullptr)) {
        error = GetLastError();
        DeleteFileW(list.c_str());
        return error;
    }
    const auto output = stage / L"output.zip";
    HANDLE child = nullptr;
    if (cancel && cancel->load()) error = ERROR_CANCELLED;
    if (!error) error = Launch(exe, L"a -tzip -mx=5 -bd -spd -scsUTF-8 " + Quoted(L"-i@" + list.wstring()) +
                               L" -- " + Quoted(output.wstring()), &child, parent.c_str(), CREATE_NO_WINDOW);
    if (child) {
        while (WaitForSingleObject(child, 100) == WAIT_TIMEOUT) {
            if (cancel && cancel->load()) {
                TerminateProcess(child, ERROR_CANCELLED);
                WaitForSingleObject(child, INFINITE);
                break;
            }
        }
        DWORD code = 0;
        error = !GetExitCodeProcess(child, &code) ? GetLastError() : code == 0 ? ERROR_SUCCESS :
            code == 255 || (cancel && cancel->load()) ? ERROR_CANCELLED : ERROR_WRITE_FAULT;
        CloseHandle(child);
    }
    if (!error && cancel && cancel->load()) error = ERROR_CANCELLED;
    if (!error && !MoveFileExW(output.c_str(),target.c_str(),0)) error = GetLastError();
    if (error) DeleteFileW(output.c_str());
    RemoveDirectoryW(stage.c_str());
    DeleteFileW(list.c_str());
    return error;
}
}
