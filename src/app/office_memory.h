#pragma once
#include <cstdint>
#include <windows.h>

namespace pulse::office {
struct MemoryStatus {
    uint64_t total = 0;
    uint64_t available = 0;
    unsigned load = 0;
};
struct MemoryTrimResult {
    MemoryStatus before;
    MemoryStatus after;
    unsigned trimmed = 0;
    unsigned failed = 0;
    unsigned inaccessible = 0;
    DWORD error = ERROR_SUCCESS;
};
bool ReadMemoryStatus(MemoryStatus& status);
// Limits the operation to processes owned by the current account and session.
MemoryTrimResult TrimUserWorkingSets();
}
