#pragma once

#include <windows.h>

namespace pulse::office {

enum class UpdateServiceStage {
    None, Lock, ReadService, ReadBackup, Access, SaveBackup, ChangeConfig, Stop, Start, Verify, ClearBackup
};

struct UpdateServiceState {
    DWORD start_type = SERVICE_NO_CHANGE;
    DWORD state = 0;
    bool has_backup = false;
    DWORD error = ERROR_SUCCESS;
    UpdateServiceStage stage = UpdateServiceStage::None;
    // A service change was accepted in this call, possibly before a later error.
    bool changed = false;
};

// These calls can block. The query only reads the SCM and the recovery record.
UpdateServiceState QueryUpdateService();
UpdateServiceState DisableUpdateService();
UpdateServiceState RestoreUpdateService();

} // namespace pulse::office
