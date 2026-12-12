#pragma once
#include <windows.h>
#include <atomic>
#include <string>
#include <vector>

namespace pulse::workbench {
enum class Tool { Everything, SevenZipGui, SevenZipManager, SevenZipCli };
std::wstring Executable(Tool tool);
DWORD Search(const std::wstring& query);
DWORD Browse(const std::wstring& archive);
DWORD Extract(const std::wstring& archive);
DWORD Create(const std::vector<std::wstring>& paths, const std::wstring& suggested);
DWORD WriteZip(const std::vector<std::wstring>& paths, const std::wstring& target, const std::atomic<bool>* cancel);
}
