#include "../app/office_image.h"

#include <array>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <objbase.h>
#include <wincodec.h>
#include <wrl/client.h>

namespace {
using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

bool Decode(IWICImagingFactory& factory, const fs::path& path, const GUID& expected) {
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> converter;
    GUID container{};
    UINT width = 0, height = 0;
    std::array<BYTE, 8> pixels{};
    return SUCCEEDED(factory.CreateDecoderFromFilename(path.c_str(), nullptr,
               GENERIC_READ, WICDecodeMetadataCacheOnDemand, &decoder)) &&
        SUCCEEDED(decoder->GetContainerFormat(&container)) && IsEqualGUID(container, expected) &&
        SUCCEEDED(decoder->GetFrame(0, &frame)) && SUCCEEDED(frame->GetSize(&width, &height)) &&
        width == 2 && height == 1 && SUCCEEDED(factory.CreateFormatConverter(&converter)) &&
        SUCCEEDED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA,
            WICBitmapDitherTypeNone, nullptr, 0, WICBitmapPaletteTypeCustom)) &&
        SUCCEEDED(converter->CopyPixels(nullptr, 8, 8, pixels.data())) &&
        pixels[3] == 128 && pixels[4] == 3 && pixels[5] == 2 && pixels[6] == 1 && pixels[7] == 255;
}
}

int wmain(int argc, wchar_t** argv) {
    if (argc != 2 || FAILED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED))) return 2;
    const fs::path root(argv[1]);
    const auto png = root / L"alpha.png";
    const auto occupied = root / L"alpha.tiff";
    if (!fs::is_empty(root)) return 2;
    // A 2x1 RGBA PNG, with one partial-alpha pixel and one opaque pixel.
    const unsigned char data[] = {
        0x89,0x50,0x4e,0x47,0x0d,0x0a,0x1a,0x0a,0x00,0x00,0x00,0x0d,
        0x49,0x48,0x44,0x52,0x00,0x00,0x00,0x02,0x00,0x00,0x00,0x01,
        0x08,0x06,0x00,0x00,0x00,0xf4,0x22,0x7f,0x8a,0x00,0x00,0x00,
        0x11,0x49,0x44,0x41,0x54,0x78,0x9c,0x63,0x38,0x91,0x62,0xd4,
        0xc0,0xc8,0xc4,0xfc,0x1f,0x00,0x0d,0xc0,0x02,0xe4,0xb5,0xb6,
        0x15,0xc3,0x00,0x00,0x00,0x00,0x49,0x45,0x4e,0x44,0xae,0x42,0x60,0x82
    };
    std::ofstream(png, std::ios::binary).write(reinterpret_cast<const char*>(data), sizeof(data));
    std::ofstream(occupied, std::ios::binary) << "keep";
    ComPtr<IWICImagingFactory> factory;
    if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                IID_PPV_ARGS(&factory)))) return 2;
    using pulse::office::ConvertImage;
    using pulse::office::ImageOutputFormat;
    std::wstring bmp, tiff;
    const bool bmp_ok = ConvertImage(png.native(), ImageOutputFormat::Bmp, bmp) &&
        fs::path(bmp).filename() == L"alpha.bmp" && Decode(*factory.Get(), bmp, GUID_ContainerFormatBmp);
    const bool tiff_ok = ConvertImage(png.native(), ImageOutputFormat::Tiff, tiff) &&
        fs::path(tiff).filename() == L"alpha (1).tiff" && Decode(*factory.Get(), tiff, GUID_ContainerFormatTiff);
    std::ifstream original(png, std::ios::binary), existing(occupied, std::ios::binary);
    const bool originals_ok = std::string(std::istreambuf_iterator<char>(original), {}) ==
        std::string(reinterpret_cast<const char*>(data), sizeof(data)) &&
        std::string(std::istreambuf_iterator<char>(existing), {}) == "keep";
    std::printf("[%s] BMP container, dimensions, color and alpha\n", bmp_ok ? "PASS" : "FAIL");
    std::printf("[%s] TIFF container, dimensions, color and alpha\n", tiff_ok ? "PASS" : "FAIL");
    std::printf("[%s] original and occupied destination preserved\n", originals_ok ? "PASS" : "FAIL");
    factory.Reset();
    CoUninitialize();
    return bmp_ok && tiff_ok && originals_ok ? 0 : 1;
}
