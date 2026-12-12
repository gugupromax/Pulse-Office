#pragma once
#include <windows.h>
#include <filesystem>
#include <string>

namespace pulse::installed_tools {
namespace fs = std::filesystem;
inline bool File(const fs::path& p) {
    if (!p.is_absolute()) return false;
    const auto a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
inline std::wstring Registry(HKEY root, const std::wstring& key, const wchar_t* name, REGSAM view) {
    wchar_t data[32768]{};
    DWORD bytes = sizeof(data);
    HKEY opened{};
    if (RegOpenKeyExW(root, key.c_str(), 0, KEY_QUERY_VALUE | view, &opened) != ERROR_SUCCESS) return {};
    const LONG result = RegGetValueW(opened, nullptr, name, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ,
                                     nullptr, data, &bytes);
    RegCloseKey(opened);
    if (result != ERROR_SUCCESS) return {};
    std::wstring value(data);
    if (value.size() >= 2 && value.front() == L'"' && value.back() == L'"')
        return value.substr(1, value.size() - 2);
    return value;
}
inline std::wstring SevenZip(const wchar_t* leaf) {
    for (auto root : {HKEY_CURRENT_USER, HKEY_LOCAL_MACHINE}) {
        for (auto view : {KEY_WOW64_64KEY, KEY_WOW64_32KEY}) {
            for (const auto* key : {L"Path64", L"Path"}) {
                auto folder = Registry(root, L"SOFTWARE\\7-Zip", key, view);
                if (!folder.empty() && File(fs::path(folder) / leaf)) return (fs::path(folder) / leaf).wstring();
            }
        }
    }
    for (auto var : {L"ProgramFiles", L"ProgramFiles(x86)"}) {
        wchar_t folder[32768]{};
        DWORD n = GetEnvironmentVariableW(var, folder, ARRAYSIZE(folder));
        if (n && n < ARRAYSIZE(folder)) {
            auto path = fs::path(folder) / L"7-Zip" / leaf;
            if (File(path)) return path.wstring();
        }
    }
    return {};
}
}
