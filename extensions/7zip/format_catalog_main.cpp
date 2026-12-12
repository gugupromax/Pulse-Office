#include "engine.h"
#include <cstdio>

// Record the capabilities of the exact codec shipped with this build.
// Opening the settings page then needs neither the DLL nor a worker process.
int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 2;
    const auto formats = engine::SupportedFormats();
    if (formats.empty()) return 1;
    FILE* output = nullptr;
    if (_wfopen_s(&output, argv[1], L"wb") != 0) return 1;
    for (const auto& format : formats) {
        std::fputs("L\"", output);
        for (wchar_t c : format) std::fprintf(output, "\\x%04x", static_cast<unsigned>(c));
        std::fputs("\",\n", output);
    }
    const bool failed = std::ferror(output) != 0;
    return (std::fclose(output) || failed) ? 1 : 0;
}
