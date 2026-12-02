// WIC implementation of the png_encoder.hpp seam.
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objidl.h>
#include <wincodec.h>

#include "png_encoder.hpp"

#include <autogui/error.hpp>

#include <array>
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

namespace cppautogui::native::parity {
namespace {

using autogui::Error;
using autogui::ErrorCode;

constexpr std::uint64_t max_png_bytes = 12ULL * 1024 * 1024;

void check(HRESULT result, const char* operation) {
    if (FAILED(result)) {
        char code[16];
        wsprintfA(code, "%08lX", static_cast<unsigned long>(result));
        throw Error(ErrorCode::Screenshot, std::string(operation) + " failed (HRESULT 0x" + code + ")");
    }
}

class ComApartment {
  public:
    ComApartment() : result_(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {
        // An apartment the caller already entered (STA) is usable for WIC.
        if (result_ != RPC_E_CHANGED_MODE) {
            check(result_, "CoInitializeEx");
        }
    }
    ~ComApartment() {
        if (SUCCEEDED(result_)) {
            CoUninitialize();
        }
    }
    ComApartment(const ComApartment&) = delete;
    ComApartment& operator=(const ComApartment&) = delete;

  private:
    HRESULT result_;
};

struct Release {
    void operator()(IUnknown* object) const noexcept { object->Release(); }
};
template <class T> using Com = std::unique_ptr<T, Release>;

struct UnlockGlobal {
    HGLOBAL memory;
    void operator()(const BYTE*) const noexcept { GlobalUnlock(memory); }
};

std::string base64(const BYTE* data, std::size_t size) {
    static constexpr std::array<char, 65> table{
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"};
    std::string out;
    out.reserve((size + 2) / 3 * 4);
    std::size_t i = 0;
    for (; i + 2 < size; i += 3) {
        const auto v = (static_cast<std::uint32_t>(data[i]) << 16) |
                       (static_cast<std::uint32_t>(data[i + 1]) << 8) | data[i + 2];
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += table[(v >> 6) & 63];
        out += table[v & 63];
    }
    if (i < size) {
        auto v = static_cast<std::uint32_t>(data[i]) << 16;
        if (i + 1 < size) {
            v |= static_cast<std::uint32_t>(data[i + 1]) << 8;
        }
        out += table[(v >> 18) & 63];
        out += table[(v >> 12) & 63];
        out += i + 1 < size ? table[(v >> 6) & 63] : '=';
        out += '=';
    }
    return out;
}

} // namespace

EncodedPng encode_png(const autogui::Screenshot& frame, std::optional<std::uint32_t> max_width) {
    const auto width = frame.width();
    const auto height = frame.height();
    if (width == 0 || height == 0 ||
        frame.pixels().size() != static_cast<std::size_t>(width) * height * 3) {
        throw Error(ErrorCode::InvalidArgument, "invalid frame");
    }
    const auto size = agent_image_size(width, height, max_width);
    const ComApartment apartment;
    IWICImagingFactory* raw_factory = nullptr;
    check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                           IID_IWICImagingFactory, reinterpret_cast<void**>(&raw_factory)),
          "CoCreateInstance(WICImagingFactory)");
    const Com<IWICImagingFactory> factory{raw_factory};

    // WIC's 24bpp PNG path is BGR; swizzle once instead of a format converter.
    std::vector<BYTE> bgr(frame.pixels().begin(), frame.pixels().end());
    for (std::size_t i = 0; i + 2 < bgr.size(); i += 3) {
        std::swap(bgr[i], bgr[i + 2]);
    }
    IWICBitmap* raw_bitmap = nullptr;
    check(factory->CreateBitmapFromMemory(width, height, GUID_WICPixelFormat24bppBGR, width * 3,
                                          static_cast<UINT>(bgr.size()), bgr.data(), &raw_bitmap),
          "CreateBitmapFromMemory");
    const Com<IWICBitmap> bitmap{raw_bitmap};
    IWICBitmapSource* source = bitmap.get();
    Com<IWICBitmapScaler> scaler;
    if (static_cast<std::uint32_t>(size.width) != width) {
        IWICBitmapScaler* raw_scaler = nullptr;
        check(factory->CreateBitmapScaler(&raw_scaler), "CreateBitmapScaler");
        scaler.reset(raw_scaler);
        // Fant is an area-averaging downscale, like image::imageops::thumbnail.
        check(scaler->Initialize(bitmap.get(), static_cast<UINT>(size.width),
                                 static_cast<UINT>(size.height), WICBitmapInterpolationModeFant),
              "IWICBitmapScaler::Initialize");
        source = scaler.get();
    }

    IStream* raw_stream = nullptr;
    check(CreateStreamOnHGlobal(nullptr, TRUE, &raw_stream), "CreateStreamOnHGlobal");
    const Com<IStream> stream{raw_stream};
    IWICBitmapEncoder* raw_encoder = nullptr;
    check(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &raw_encoder),
          "CreateEncoder(PNG)");
    const Com<IWICBitmapEncoder> encoder{raw_encoder};
    check(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache), "IWICBitmapEncoder::Initialize");
    IWICBitmapFrameEncode* raw_frame = nullptr;
    check(encoder->CreateNewFrame(&raw_frame, nullptr), "CreateNewFrame");
    const Com<IWICBitmapFrameEncode> target{raw_frame};
    check(target->Initialize(nullptr), "IWICBitmapFrameEncode::Initialize");
    check(target->SetSize(static_cast<UINT>(size.width), static_cast<UINT>(size.height)),
          "IWICBitmapFrameEncode::SetSize");
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    check(target->SetPixelFormat(&format), "IWICBitmapFrameEncode::SetPixelFormat");
    if (format != GUID_WICPixelFormat24bppBGR) {
        throw Error(ErrorCode::Screenshot, "PNG encoder refused 24bpp BGR");
    }
    check(target->WriteSource(source, nullptr), "IWICBitmapFrameEncode::WriteSource");
    check(target->Commit(), "IWICBitmapFrameEncode::Commit");
    check(encoder->Commit(), "IWICBitmapEncoder::Commit");

    STATSTG stat{};
    check(stream->Stat(&stat, STATFLAG_NONAME), "IStream::Stat");
    if (stat.cbSize.QuadPart > max_png_bytes) {
        throw Error(ErrorCode::InvalidArgument, "PNG exceeds 12 MiB; request a smaller region");
    }
    HGLOBAL memory = nullptr;
    check(GetHGlobalFromStream(stream.get(), &memory), "GetHGlobalFromStream");
    const std::unique_ptr<const BYTE, UnlockGlobal> bytes{
        static_cast<const BYTE*>(GlobalLock(memory)), UnlockGlobal{memory}};
    if (!bytes) {
        throw Error(ErrorCode::Screenshot, "GlobalLock failed");
    }
    return EncodedPng{size, base64(bytes.get(), static_cast<std::size_t>(stat.cbSize.QuadPart))};
}

} // namespace cppautogui::native::parity
