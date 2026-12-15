#include "../app/office_cleanup.h"

#include <algorithm>
#include <cstdio>
#include <filesystem>
#include <fstream>

int wmain(int argc, wchar_t** argv) {
    if (argc != 2 || !std::filesystem::is_empty(argv[1])) return 2;
    namespace fs = std::filesystem;
    using namespace pulse::office;
    const std::wstring base = argv[1];
    std::ofstream(fs::path(base) / L"outside.txt", std::ios::binary) << "keep";
    bool passed = true;
    for (const auto* suffix : {kNpmCacheSuffix, kPnpmCacheSuffix, kPipCacheSuffix}) {
        const fs::path root(base + suffix);
        fs::create_directories(root);
        std::ofstream(root / L"selected.cache", std::ios::binary) << "clear this";
        std::ofstream(root / L"unselected.cache", std::ios::binary) << "keep";
        const auto scan = ScanCleanupRoot(root.native());
        const auto candidates = scan.candidates();
        const auto selected = std::ranges::find(candidates, L"selected.cache", &CleanupCandidate::relative_path);
        bool ok = !scan.error() && candidates.size() == 2 && selected != candidates.end() && selected->bytes == 10;
        if (ok) {
            const size_t index = static_cast<size_t>(selected - candidates.begin());
            const auto result = CleanCleanupSelection(scan, {&index, 1});
            ok = !result.error && result.items.size() == 1 && !result.items[0].error && result.bytes == 10 &&
                !fs::exists(root / L"selected.cache") && fs::exists(root / L"unselected.cache") &&
                fs::exists(fs::path(base) / L"outside.txt");
        }
        std::wprintf(L"[%ls] selective cleanup: %ls\n", ok ? L"PASS" : L"FAIL", suffix);
        passed = passed && ok;
    }
    return passed ? 0 : 1;
}
