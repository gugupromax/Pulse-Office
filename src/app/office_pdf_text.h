#pragma once

#include "office_sibling_output.h"

namespace pulse::office {
bool IsPdfTextExportPath(std::wstring_view path);
SiblingOutputResult ExportPdfText(std::wstring_view path, const std::atomic_bool* cancel);
}
