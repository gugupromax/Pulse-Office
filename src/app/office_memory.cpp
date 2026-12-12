#include "office_memory.h"

#include <psapi.h>
#include <tlhelp32.h>
#include <memory>
#include <vector>

namespace pulse::office {
namespace {
using Handle = std::unique_ptr<void, decltype(&CloseHandle)>;

bool UserSid(HANDLE process, std::vector<unsigned char>& buffer) {
    HANDLE raw = nullptr;
    if (!OpenProcessToken(process, TOKEN_QUERY, &raw)) return false;
    Handle token(raw, CloseHandle);
    DWORD size = 0;
    GetTokenInformation(token.get(), TokenUser, nullptr, 0, &size);
    if (!size) return false;
    buffer.resize(size);
    return GetTokenInformation(token.get(), TokenUser, buffer.data(), size, &size) != FALSE;
}
}

bool ReadMemoryStatus(MemoryStatus& status) {
    MEMORYSTATUSEX info{};
    info.dwLength = sizeof(info);
    if (!GlobalMemoryStatusEx(&info)) return false;
    status = {info.ullTotalPhys, info.ullAvailPhys, info.dwMemoryLoad};
    return true;
}

MemoryTrimResult TrimUserWorkingSets() {
    MemoryTrimResult result;
    if (!ReadMemoryStatus(result.before)) { result.error = GetLastError(); return result; }
    std::vector<unsigned char> current_user;
    if (!UserSid(GetCurrentProcess(), current_user)) { result.error = GetLastError(); return result; }
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) { result.error = GetLastError(); return result; }
    HANDLE raw = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (raw == INVALID_HANDLE_VALUE) { result.error = GetLastError(); return result; }
    Handle snapshot(raw, CloseHandle);
    PROCESSENTRY32W entry{};
    entry.dwSize = sizeof(entry);
    if (!Process32FirstW(snapshot.get(), &entry)) { result.error = GetLastError(); return result; }
    do {
        DWORD process_session = 0;
        if (!entry.th32ProcessID || !ProcessIdToSessionId(entry.th32ProcessID, &process_session) ||
            process_session != session) continue;
        Handle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | PROCESS_SET_QUOTA, FALSE, entry.th32ProcessID),
            CloseHandle);
        if (!process) { ++result.inaccessible; continue; }
        std::vector<unsigned char> process_user;
        if (!UserSid(process.get(), process_user)) { ++result.inaccessible; continue; }
        if (!EqualSid(reinterpret_cast<TOKEN_USER*>(current_user.data())->User.Sid,
                      reinterpret_cast<TOKEN_USER*>(process_user.data())->User.Sid)) continue;
        if (EmptyWorkingSet(process.get())) ++result.trimmed;
        else ++result.failed;
    } while (Process32NextW(snapshot.get(), &entry));
    if (GetLastError() != ERROR_NO_MORE_FILES) result.error = GetLastError();
    if (!ReadMemoryStatus(result.after)) result.error = GetLastError();
    return result;
}
}
