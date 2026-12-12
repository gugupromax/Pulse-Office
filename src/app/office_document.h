#pragma once
#include <atomic>
#include <string>
#include <string_view>
namespace pulse::office {
struct DocumentResult { std::wstring output_path; unsigned long error = 0; };
bool IsConvertibleDocument(std::wstring_view path);
DocumentResult ConvertDocumentToPdf(std::wstring_view path, const std::atomic_bool* cancelled);
}
