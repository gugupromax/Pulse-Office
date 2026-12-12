#pragma once

#include <array>
#include <string>
#include <vector>
#include <windows.h>

namespace pulse::office {

enum class StartupExtraSource { LogonTask, AutoService };

struct StartupExtraEntry {
    StartupExtraSource source = StartupExtraSource::LogonTask;
    std::wstring name;
    std::wstring location; // Registered task path or SCM service name.
    std::wstring command;  // Task executable path or raw service command line.
    bool enabled = false;
    std::array<BYTE, 32> configuration{}; // Used to reject stale entries.
};

struct StartupExtraIssue {
    StartupExtraSource source;
    std::wstring location;
    HRESULT error;
};

struct StartupExtraList {
    std::vector<StartupExtraEntry> items;
    std::vector<StartupExtraIssue> issues;
};

// Scans the local task scheduler and SCM at the caller's current permissions.
// Use a background thread since Windows can block these calls.
StartupExtraList ListExtraStartupEntries();

// Changes only the task's enabled flag or the service's start type.
// A caller must explicitly request each change. Refresh after the result.
HRESULT SetExtraStartupEnabled(const StartupExtraEntry& entry, bool enabled);

} // namespace pulse::office
