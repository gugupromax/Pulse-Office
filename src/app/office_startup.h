#pragma once

#include <cstdint>
#include <string>
#include <vector>
#include <windows.h>

namespace pulse::office {

enum class StartupSource { UserRun, MachineRun, MachineRun32, UserFolder, MachineFolder };
enum class StartupState { Enabled, Disabled, Unknown };

struct StartupEntry {
    StartupSource source = StartupSource::UserRun;
    std::wstring name;
    std::wstring location; // Registry key or full path of the startup file.
    std::wstring command;  // Unexpanded command line for registry entries.
    StartupState state = StartupState::Unknown;
    LSTATUS state_error = ERROR_SUCCESS;

    // Used to check that the source still matches when applying a change.
    DWORD command_type = REG_NONE;
    uint64_t file_size = 0;
    FILETIME file_write_time{};
};

struct StartupIssue {
    StartupSource source;
    std::wstring location;
    LSTATUS error;
};

struct StartupList {
    std::vector<StartupEntry> items;
    std::vector<StartupIssue> issues;
};

// Alternate roots and Startup directories for isolated verification. Handles
// are borrowed. A null handle or empty directory omits that source.
struct StartupLocations {
    HKEY user = nullptr;
    HKEY machine = nullptr;
    HKEY machine32 = nullptr;
    REGSAM native_view = 0;
    REGSAM machine32_view = 0;
    std::wstring user_folder;
    std::wstring machine_folder;
};

// Windows desktop logon sources (Run and Startup directories). Both operations
// may block on the registry or a redirected folder. Use a background thread.
StartupList ListStartupEntries();
StartupList ListStartupEntries(const StartupLocations& locations);

// Writes only the StartupApproved status value. Returns a Win32 error on
// failure, including ERROR_RETRY when the registration has been changed.
LSTATUS SetStartupEnabled(const StartupEntry& entry, bool enabled);
LSTATUS SetStartupEnabled(const StartupEntry& entry, bool enabled, const StartupLocations& locations);

} // namespace pulse::office
