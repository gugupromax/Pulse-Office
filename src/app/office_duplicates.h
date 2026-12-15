#pragma once
#include <windows.h>
#include <atomic>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace pulse::office::duplicates {
struct Identity {
    DWORD volume = 0, high = 0, low = 0;
    bool operator==(const Identity&) const = default;
};
struct File {
    std::wstring path;
    Identity identity, parent;
    uint64_t size = 0, modified = 0;
    DWORD links = 0;
    std::array<unsigned char, 32> hash{};
    std::vector<std::wstring> aliases;
};
struct Group { std::vector<File> files; };
bool IsCrossVolume(const Group& group);
uint64_t Reclaimable(const Group& group);
struct Issue { std::wstring path; DWORD error = 0; };
struct Scan {
    std::vector<Group> groups;
    std::vector<Issue> issues;
    uint64_t skipped = 0, hardlinks = 0, reclaimable = 0;
    bool cancelled = false, limited = false;
};
struct Progress { std::atomic<uint64_t> files{0}, hashed{0}; };
// Local folders only, no drive roots. Every component is opened without
// following reparse points; directory handles prevent ancestor replacement.
Scan Find(const std::vector<std::wstring>& roots, std::atomic_bool& cancel, Progress& progress);
struct Selection { size_t group = 0, file = 0; };
struct CleanItem { std::wstring path, payload; DWORD error = 0; bool recycled = false; };
struct CleanResult {
    size_t recycled = 0;
    DWORD error = 0;
    std::vector<CleanItem> items;
};
// Explicit selections only. Retains an unchecked physical copy in every group.
// Revalidates identities and bytes under locks and uses the existing native
// Recycle Bin writer with handle-based rename, without fallback or compaction.
CleanResult Recycle(const Scan& scan, const std::vector<Selection>& selected, std::atomic_bool& cancel);
}
