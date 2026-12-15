// office_image.cpp — WIC image conversion used by the file context menu.
// Decoding and encoding stay inside Windows Imaging Component, so no external
// image tool is needed. The first frame is converted; the original is kept and
// a new numbered name is used when the target exists.
#include "office_image.h"

#include "../common/path_utils.h"

#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cwctype>
#include <filesystem>
#include <string>
#include <vector>
#include <windows.h>

namespace pulse::office {
namespace {

using Microsoft::WRL::ComPtr;

constexpr size_t kMaxInputBytes = 64ull * 1024 * 1024;
constexpr size_t kMaxOutputBytes = 96ull * 1024 * 1024;
constexpr uint64_t kMaxPixels = 40ull * 1000 * 1000;
constexpr UINT kMaxEdge = 16384;

struct OutputSpec { const GUID* container; const wchar_t* extension; };

OutputSpec Spec(ImageOutputFormat format) {
    switch (format) {
    case ImageOutputFormat::Png: return {&GUID_ContainerFormatPng, L"png"};
    case ImageOutputFormat::Jpeg: return {&GUID_ContainerFormatJpeg, L"jpg"};
    case ImageOutputFormat::Webp: return {&GUID_ContainerFormatWebp, L"webp"};
    case ImageOutputFormat::Tiff: return {&GUID_ContainerFormatTiff, L"tiff"};
    case ImageOutputFormat::Bmp: return {&GUID_ContainerFormatBmp, L"bmp"};
    }
    return {};
}

struct ComScope {
    bool uninit = false;
    ComScope() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
        uninit = SUCCEEDED(hr);
    }
    ~ComScope() {
        if (uninit) CoUninitialize();
    }
};

std::wstring LowerExtension(const std::wstring& path) {
    const auto dot = path.find_last_of(L'.');
    const auto slash = path.find_last_of(L"\\/");
    if (dot == std::wstring::npos || (slash != std::wstring::npos && dot < slash) ||
        dot + 1 >= path.size()) return {};
    std::wstring ext = path.substr(dot);
    for (wchar_t& c : ext) c = static_cast<wchar_t>(std::towlower(c));
    return ext;
}

bool IsKnownExtension(const std::wstring& ext) {
    static constexpr const wchar_t* kInputs[] = {
        L".png", L".jpg", L".jpeg", L".bmp", L".gif", L".webp", L".tif", L".tiff"};
    for (const auto* candidate : kInputs)
        if (ext == candidate) return true;
    return false;
}

std::wstring FullPath(const std::wstring& path) {
    std::wstring normalized = path;
    for (wchar_t& c : normalized)
        if (c == L'/') c = L'\\';
    if (normalized.empty()) return normalized;
    wchar_t buffer[32768]{};
    const DWORD size = GetFullPathNameW(normalized.c_str(), ARRAYSIZE(buffer), buffer, nullptr);
    if (size > 0 && size < ARRAYSIZE(buffer)) return buffer;
    return normalized;
}

std::wstring ExtendedPath(const std::wstring& path) {
    const std::wstring full = FullPath(path);
    if (full.starts_with(L"\\\\?\\")) return full;
    if (full.starts_with(L"\\\\")) return L"\\\\?\\UNC\\" + full.substr(2);
    return L"\\\\?\\" + full;
}

bool ReadWholeFile(const std::wstring& path, std::vector<uint8_t>& bytes) {
    bytes.clear();
    const DWORD attrs = GetFileAttributesW(ExtendedPath(path).c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES ||
        (attrs & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE)))
        return false;
    const HANDLE file = CreateFileW(ExtendedPath(path).c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file, &size) || size.QuadPart <= 0 ||
        static_cast<uint64_t>(size.QuadPart) > kMaxInputBytes) {
        CloseHandle(file);
        return false;
    }
    bytes.resize(static_cast<size_t>(size.QuadPart));
    size_t done = 0;
    while (done < bytes.size()) {
        DWORD read = 0;
        const DWORD chunk = static_cast<DWORD>((std::min)(bytes.size() - done, static_cast<size_t>(1u << 20)));
        if (!ReadFile(file, bytes.data() + done, chunk, &read, nullptr) || read == 0) {
            CloseHandle(file);
            bytes.clear();
            return false;
        }
        done += read;
    }
    CloseHandle(file);
    return true;
}

bool EncodeToMemory(IWICImagingFactory* factory, IWICBitmapSource* source,
                    ImageOutputFormat format, std::vector<uint8_t>& bytes) {
    bytes.clear();
    UINT width = 0, height = 0;
    if (FAILED(source->GetSize(&width, &height)) || !width || !height ||
        width > kMaxEdge || height > kMaxEdge ||
        static_cast<uint64_t>(width) * height > kMaxPixels) return false;

    ComPtr<IWICBitmapEncoder> encoder;
    if (FAILED(factory->CreateEncoder(*Spec(format).container, nullptr, &encoder))) return false;
    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))) return false;
    if (FAILED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache))) return false;
    ComPtr<IWICBitmapFrameEncode> frame;
    ComPtr<IPropertyBag2> properties;
    if (FAILED(encoder->CreateNewFrame(&frame, &properties))) return false;
    if (format == ImageOutputFormat::Jpeg && properties) {
        PROPBAG2 option{};
        option.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT value{};
        VariantInit(&value);
        value.vt = VT_R4;
        value.fltVal = 0.92f;
        properties->Write(1, &option, &value);
    }
    if (format == ImageOutputFormat::Bmp) {
        // The V5 header lets the Windows BMP codec preserve alpha.
        if (!properties) return false;
        PROPBAG2 option{};
        option.pstrName = const_cast<LPOLESTR>(L"EnableV5Header32bppBGRA");
        VARIANT value{};
        value.vt = VT_BOOL;
        value.boolVal = VARIANT_TRUE;
        if (FAILED(properties->Write(1, &option, &value))) return false;
    }
    if (FAILED(frame->Initialize(properties.Get())) || FAILED(frame->SetSize(width, height))) return false;

    if (format == ImageOutputFormat::Jpeg) {
        // JPEG has no alpha. Composite transparent pixels onto white instead of
        // letting the codec write black, one row at a time to keep memory flat.
        ComPtr<IWICFormatConverter> converter;
        if (FAILED(factory->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(source, GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone,
                                         nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;
        ComPtr<IWICBitmap> flat;
        if (FAILED(factory->CreateBitmap(width, height, GUID_WICPixelFormat24bppBGR,
                                         WICBitmapCacheOnLoad, &flat))) return false;
        WICRect whole{0, 0, static_cast<INT>(width), static_cast<INT>(height)};
        ComPtr<IWICBitmapLock> lock;
        if (FAILED(flat->Lock(&whole, WICBitmapLockWrite, &lock))) return false;
        UINT stride = 0, buffer_size = 0;
        BYTE* pixels = nullptr;
        if (FAILED(lock->GetStride(&stride)) || FAILED(lock->GetDataPointer(&buffer_size, &pixels)) ||
            !pixels || stride < width * 3) return false;
        std::vector<uint8_t> row(static_cast<size_t>(width) * 4);
        for (UINT y = 0; y < height; ++y) {
            WICRect line{0, static_cast<INT>(y), static_cast<INT>(width), 1};
            if (FAILED(converter->CopyPixels(&line, static_cast<UINT>(row.size()),
                                             static_cast<UINT>(row.size()), row.data()))) return false;
            uint8_t* out = pixels + static_cast<size_t>(y) * stride;
            for (UINT x = 0; x < width; ++x) {
                const uint8_t* in = row.data() + static_cast<size_t>(x) * 4;
                const uint32_t alpha = in[3];
                const uint32_t keep = 255u - alpha;
                out[static_cast<size_t>(x) * 3 + 0] = static_cast<uint8_t>((in[0] * alpha + 255u * keep + 127u) / 255u);
                out[static_cast<size_t>(x) * 3 + 1] = static_cast<uint8_t>((in[1] * alpha + 255u * keep + 127u) / 255u);
                out[static_cast<size_t>(x) * 3 + 2] = static_cast<uint8_t>((in[2] * alpha + 255u * keep + 127u) / 255u);
            }
        }
        lock.Reset();
        WICPixelFormatGUID pixel_format = GUID_WICPixelFormat24bppBGR;
        if (FAILED(frame->SetPixelFormat(&pixel_format))) return false;
        if (FAILED(frame->WriteSource(flat.Get(), nullptr))) return false;
    } else {
        // Ask the encoder which pixel format it accepts before converting the frame.
        WICPixelFormatGUID pixel_format = GUID_WICPixelFormat32bppBGRA;
        if (FAILED(frame->SetPixelFormat(&pixel_format))) return false;
        ComPtr<IWICFormatConverter> converter;
        if (FAILED(factory->CreateFormatConverter(&converter)) ||
            FAILED(converter->Initialize(source, pixel_format, WICBitmapDitherTypeNone,
                                         nullptr, 0.0, WICBitmapPaletteTypeCustom))) return false;
        if (FAILED(frame->WriteSource(converter.Get(), nullptr))) return false;
    }
    if (FAILED(frame->Commit()) || FAILED(encoder->Commit())) return false;

    HGLOBAL global = nullptr;
    if (FAILED(GetHGlobalFromStream(stream.Get(), &global)) || !global) return false;
    STATSTG stat{};
    if (FAILED(stream->Stat(&stat, STATFLAG_NONAME))) return false;
    const size_t size = static_cast<size_t>(stat.cbSize.QuadPart);
    if (!size || size > kMaxOutputBytes) return false;
    const void* pointer = GlobalLock(global);
    if (!pointer) return false;
    bytes.assign(static_cast<const uint8_t*>(pointer),
                 static_cast<const uint8_t*>(pointer) + size);
    GlobalUnlock(global);
    return true;
}

bool WriteTempFile(const std::wstring& path, const std::vector<uint8_t>& bytes) {
    const HANDLE file = CreateFileW(ExtendedPath(path).c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
        FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_WRITE_THROUGH, nullptr);
    if (file == INVALID_HANDLE_VALUE) return false;
    size_t done = 0;
    while (done < bytes.size()) {
        DWORD written = 0;
        const DWORD chunk = static_cast<DWORD>((std::min)(bytes.size() - done, static_cast<size_t>(1u << 20)));
        if (!WriteFile(file, bytes.data() + done, chunk, &written, nullptr) || written == 0) {
            CloseHandle(file);
            DeleteFileW(ExtendedPath(path).c_str());
            return false;
        }
        done += written;
    }
    const bool flushed = FlushFileBuffers(file) != 0;
    CloseHandle(file);
    if (!flushed) {
        DeleteFileW(ExtendedPath(path).c_str());
        return false;
    }
    return true;
}

std::wstring MakeUniqueTarget(const std::wstring& source, const std::wstring& extension) {
    const std::filesystem::path path(source);
    const std::wstring parent = path.parent_path().wstring();
    const std::wstring stem = path.stem().wstring();
    const std::wstring separator = parent.empty() ? L"" :
        (parent.back() == L'\\' || parent.back() == L'/' ? L"" : L"\\");
    for (int index = 0; index < 10000; ++index) {
        const std::wstring suffix = index ? L" (" + std::to_wstring(index) + L")" : L"";
        const std::wstring target = parent + separator + stem + suffix + L"." + extension;
        if (GetFileAttributesW(ExtendedPath(target).c_str()) == INVALID_FILE_ATTRIBUTES)
            return target;
    }
    return {};
}

} // namespace

bool IsConvertibleImage(const std::wstring& path) {
    return IsKnownExtension(LowerExtension(path));
}

bool ImageOutputAvailable(ImageOutputFormat format) {
    const auto spec = Spec(format);
    if (!spec.container) return false;
    ComScope com;
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&factory)))) return false;
    ComPtr<IWICBitmapEncoder> encoder;
    return SUCCEEDED(factory->CreateEncoder(*spec.container, nullptr, &encoder));
}

bool ConvertImage(const std::wstring& source, ImageOutputFormat format, std::wstring& output) {
    output.clear();
    const auto spec = Spec(format);
    if (!spec.container || !IsConvertibleImage(source)) return false;
    const std::wstring display = FullPath(pulse::path::StripExtendedPathPrefix(source));
    std::vector<uint8_t> input;
    if (!ReadWholeFile(display, input)) return false;

    ComScope com;
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&factory)))) return false;

    ComPtr<IStream> stream;
    if (FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream))) return false;
    if (!input.empty() && FAILED(stream->Write(input.data(), static_cast<ULONG>(input.size()), nullptr)))
        return false;
    LARGE_INTEGER origin{};
    if (FAILED(stream->Seek(origin, STREAM_SEEK_SET, nullptr))) return false;

    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(factory->CreateDecoderFromStream(stream.Get(), nullptr,
                                                WICDecodeMetadataCacheOnDemand, &decoder))) return false;
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return false;

    std::vector<uint8_t> encoded;
    if (!EncodeToMemory(factory.Get(), frame.Get(), format, encoded)) return false;

    const std::wstring target = MakeUniqueTarget(display, spec.extension);
    if (target.empty()) return false;

    GUID nonce{};
    wchar_t tag[40]{};
    if (FAILED(CoCreateGuid(&nonce)) || !StringFromGUID2(nonce, tag, ARRAYSIZE(tag))) return false;
    const auto slash = display.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return false;
    const std::wstring temporary = display.substr(0, slash + 1) + L".pulse-convert-" + tag + L".tmp";
    if (!WriteTempFile(temporary, encoded)) return false;
    if (!MoveFileExW(ExtendedPath(temporary).c_str(), ExtendedPath(target).c_str(), MOVEFILE_WRITE_THROUGH)) {
        DeleteFileW(ExtendedPath(temporary).c_str());
        return false;
    }
    output = target;
    return true;
}

} // namespace pulse::office
