#include "../app/office_document.h"
#include <cstdio>

int wmain(int argc, wchar_t** argv) {
    if (argc != 2) return 2;
    const auto result = pulse::office::ConvertDocumentToPdf(argv[1], nullptr);
    std::wprintf(L"error=%lu\noutput=%ls\n", result.error, result.output_path.c_str());
    return result.error ? 1 : 0;
}
