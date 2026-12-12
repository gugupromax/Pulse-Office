#pragma once
#include <atomic>
#include <cstdint>
#include <string>
#include <vector>
#include <windows.h>

namespace pulse::office {

struct Document {
    std::wstring text;
    std::vector<uint8_t> bytes;
    BY_HANDLE_FILE_INFORMATION identity{};
};

enum class SaveResult { Saved, Changed, Failed };

struct SaveOutcome {
    SaveResult result = SaveResult::Failed;
    std::wstring backup;
    std::wstring draft;
};

bool LoadDocument(const std::wstring& path, Document& document);
SaveOutcome SaveDocument(const std::wstring& path, const Document& original, const std::wstring& text);
const std::wstring& OcrWorkerPath();
bool RecognizeText(const std::wstring& path, const std::atomic_bool& cancelled, std::wstring& text);

}
