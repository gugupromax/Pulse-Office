#pragma once

#include <atomic>
#include <string>
#include <string_view>

namespace pulse::office {

enum class TextEncoding { Auto, Utf8, Utf8Bom, Utf16Le, Utf16Be, Gb18030 };

enum class TextConversionStage {
    None,
    ValidateInput,
    OpenSource,
    ReadSource,
    DetectEncoding,
    Decode,
    Encode,
    CreateOutput,
    WriteOutput,
    PublishOutput,
};

struct TextConversionResult {
    std::wstring output_path;
    TextEncoding source_encoding = TextEncoding::Auto;
    TextConversionStage stage = TextConversionStage::None;
    unsigned long error = 0; // Win32 error code.
    unsigned long cleanup_error = 0; // Failure removing the owned staging file.
};

// Worker-only conversion of an absolute local text file up to 64 MiB. Auto
// uses a BOM or an unambiguous UTF-8/GB18030 decoding. UTF-16 requires a BOM.
// A complete sibling file is published without replacing an existing entry.
TextConversionResult ConvertTextFile(std::wstring_view source_path, TextEncoding source,
                                     TextEncoding target, const std::atomic_bool* cancel = nullptr);

} // namespace pulse::office
