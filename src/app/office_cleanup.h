#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace pulse::office {

inline constexpr wchar_t kNpmCacheSuffix[] = L"\\npm-cache\\_cacache";
inline constexpr wchar_t kPnpmCacheSuffix[] = L"\\pnpm-cache";
inline constexpr wchar_t kPipCacheSuffix[] = L"\\pip\\Cache";

struct CleanupCandidate {
    std::wstring relative_path;
    uint64_t bytes = 0;
};

struct CleanupIssue {
    std::wstring relative_path;
    unsigned long error = 0; // Win32 error code.
};

struct CleanupItemResult {
    size_t index = 0;
    uint64_t bytes = 0;
    unsigned long error = 0;
};

struct CleanupResult {
    std::vector<CleanupItemResult> items;
    uint64_t bytes = 0;
    unsigned long error = 0;
};

struct CleanupScanData;

class CleanupScan {
public:
    std::wstring_view root() const;
    std::span<const CleanupCandidate> candidates() const;
    std::span<const CleanupIssue> issues() const;
    unsigned long error() const;

private:
    std::shared_ptr<const CleanupScanData> data_;

    friend CleanupScan ScanCleanupRoot(std::wstring_view, std::chrono::hours, const std::atomic_bool*);
    friend CleanupResult CleanCleanupSelection(const CleanupScan&, std::span<const size_t>, const std::atomic_bool*);
};

// Provide an already confirmed local temporary directory. Scans and removal may
// block, so call them on a worker. Bytes are the files' logical sizes.
CleanupScan ScanCleanupRoot(std::wstring_view root, std::chrono::hours minimum_age = std::chrono::hours(0),
                            const std::atomic_bool* cancel = nullptr);

// Deletes only unchanged ordinary files selected by their zero-based scan
// indices. Reports Win32 errors on the affected selections.
CleanupResult CleanCleanupSelection(const CleanupScan& scan, std::span<const size_t> selected,
                                    const std::atomic_bool* cancel = nullptr);

} // namespace pulse::office
