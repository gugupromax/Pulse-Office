#include "office_pdf_text.h"
#include "extensions/transfer_snapshot.h"
#include "../common/path_utils.h"
#include "../common/utf8_file.h"
#include "../index/document_reader.h"

#include <filesystem>

namespace pulse::office {
bool IsPdfTextExportPath(std::wstring_view path) {
    const std::filesystem::path source(pulse::path::StripExtendedPathPrefix(path));
    const auto root = source.root_name().native();
    return root.size() == 2 && root[1] == L':' && source.has_root_directory() &&
        pulse::path::EqualInsensitive(source.extension().native(), L".pdf");
}

SiblingOutputResult ExportPdfText(std::wstring_view path, const std::atomic_bool* cancel) {
    if (!IsPdfTextExportPath(path)) return {{}, ERROR_INVALID_NAME};
    std::filesystem::path source(pulse::path::StripExtendedPathPrefix(path));
    source.make_preferred();
    const std::atomic_bool never_cancelled{false};
    const auto& cancelled = cancel ? *cancel : never_cancelled;
    const auto is_cancelled = [&] { return cancelled.load(std::memory_order_relaxed); };
    auto input = extensions::transfer_snapshot::CaptureSource(source.native(), cancelled);
    if (!input) return {{}, input.error};
    DWORD error = ERROR_SUCCESS;
    std::wstring text;
    if (!index::ReadPdfTextForExport(L"\\\\?\\" + source.native(), text, error, is_cancelled)) return {{}, error};
    input.value->handles.Reset();
    std::vector<uint8_t> utf8;
    if (!EncodeUtf8Bytes(text, utf8)) return {{}, ERROR_NO_UNICODE_TRANSLATION};
    return PublishSiblingOutput(source.native(), source.stem().native() + L".txt", utf8, cancel,
        &input.value->snapshot.parent);
}
}
