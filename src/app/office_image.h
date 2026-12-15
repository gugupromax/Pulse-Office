#pragma once
// Image conversion (WIC only: no extra runtime beside Windows).
#include <string>

namespace pulse::office {

enum class ImageOutputFormat { Png, Jpeg, Webp, Tiff, Bmp };

// Decoded input formats offered in the file context menu.
bool IsConvertibleImage(const std::wstring& path);

// True when Windows has an encoder for the format. PNG and JPEG ship with the
// OS; WebP depends on the installed Windows image extension.
bool ImageOutputAvailable(ImageOutputFormat format);

// Decodes the first frame and writes a new file beside the source. Never
// overwrites an existing file; returns the new path in `output`.
bool ConvertImage(const std::wstring& source, ImageOutputFormat format, std::wstring& output);

} // namespace pulse::office
