#include "wic_png.hpp"

#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objidl.h>
#include <wincodec.h>

#include <tmmintrin.h>

#include <autogui/error.hpp>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <stdexcept>
#include <system_error>
#include <vector>

namespace cppautogui::native::wic_png {
namespace {

using autogui::Error;
using autogui::ErrorCode;
constexpr std::uint32_t rgb_channels = 3;
constexpr std::uint64_t max_png_bytes = 12ULL * 1024 * 1024;

void check_hresult(HRESULT result, const char* operation, Encoding encoding) {
    if (SUCCEEDED(result)) return;
    if (encoding == Encoding::legacy) {
        throw std::runtime_error(std::string(operation) + " failed (HRESULT " +
                                 std::to_string(result) + ")");
    }
    char code[16];
    wsprintfA(code, "%08lX", static_cast<unsigned long>(result));
    throw Error(ErrorCode::Screenshot, std::string(operation) + " failed (HRESULT 0x" + code + ")");
}

[[noreturn]] void throw_win32(DWORD error, const char* operation) {
    throw std::system_error(static_cast<int>(error), std::system_category(), operation);
}

class ComApartment {
  public:
    explicit ComApartment(Encoding encoding) : result_(CoInitializeEx(nullptr, COINIT_MULTITHREADED)) {
        // An existing STA is usable for WIC and belongs to the caller.
        if (result_ != RPC_E_CHANGED_MODE) {
            check_hresult(result_, "CoInitializeEx", encoding);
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

struct ReleaseCom {
    void operator()(IUnknown* object) const noexcept { object->Release(); }
};
template<class T> using ComPtr = std::unique_ptr<T, ReleaseCom>;

struct UnlockGlobal {
    HGLOBAL memory;
    void operator()(const BYTE*) const noexcept { GlobalUnlock(memory); }
};

// Copies `size` bytes, swapping the first and third byte of every complete
// three-byte pixel; trailing bytes are copied unchanged.
__attribute__((target("ssse3"))) std::size_t rgb_to_bgr_ssse3(const BYTE* rgb, BYTE* bgr,
                                                              std::size_t size) noexcept {
    // Five pixels per step; byte 15 (the next pixel's first byte) is copied
    // as is and rewritten by the following step or the scalar tail.
    const __m128i order = _mm_setr_epi8(2, 1, 0, 5, 4, 3, 8, 7, 6, 11, 10, 9, 14, 13, 12, 15);
    std::size_t i = 0;
    for (; i + 16 <= size; i += 15) {
        const __m128i in = _mm_loadu_si128(reinterpret_cast<const __m128i*>(rgb + i));
        _mm_storeu_si128(reinterpret_cast<__m128i*>(bgr + i), _mm_shuffle_epi8(in, order));
    }
    return i;
}

void rgb_to_bgr(const BYTE* rgb, BYTE* bgr, std::size_t size) noexcept {
    static const bool ssse3 = __builtin_cpu_supports("ssse3") != 0;
    std::size_t i = ssse3 ? rgb_to_bgr_ssse3(rgb, bgr, size) : 0;
    for (; i + 2 < size; i += 3) {
        bgr[i] = rgb[i + 2];
        bgr[i + 1] = rgb[i + 1];
        bgr[i + 2] = rgb[i];
    }
    for (; i < size; ++i) {
        bgr[i] = rgb[i];
    }
}

std::string parity_base64(const BYTE* data, std::size_t size) {
    static constexpr std::array<char, 65> table{
        "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/"};
    std::string out((size + 2) / 3 * 4, '\0');
    char* o = out.data();
    std::size_t i = 0;
    for (; i + 2 < size; i += 3, o += 4) {
        const auto v = (static_cast<std::uint32_t>(data[i]) << 16) |
                       (static_cast<std::uint32_t>(data[i + 1]) << 8) | data[i + 2];
        o[0] = table[(v >> 18) & 63];
        o[1] = table[(v >> 12) & 63];
        o[2] = table[(v >> 6) & 63];
        o[3] = table[v & 63];
    }
    if (i < size) {
        auto v = static_cast<std::uint32_t>(data[i]) << 16;
        if (i + 1 < size) {
            v |= static_cast<std::uint32_t>(data[i + 1]) << 8;
        }
        o[0] = table[(v >> 18) & 63];
        o[1] = table[(v >> 12) & 63];
        o[2] = i + 1 < size ? table[(v >> 6) & 63] : '=';
        o[3] = '=';
    }
    return out;
}

std::string stream_base64(IStream& stream, Encoding encoding) {
    const bool legacy = encoding == Encoding::legacy;
    STATSTG stat{};
    check_hresult(stream.Stat(&stat, STATFLAG_NONAME), "IStream::Stat", encoding);
    const auto size = stat.cbSize.QuadPart;
    if (legacy && size == 0) {
        throw std::runtime_error("WIC produced an empty PNG");
    }
    if (size > max_png_bytes) {
        if (legacy) {
            throw std::runtime_error("encoded PNG exceeds 12 MiB; use a smaller max_width or region");
        }
        throw Error(ErrorCode::InvalidArgument, "PNG exceeds 12 MiB; request a smaller region");
    }
    HGLOBAL memory{};
    check_hresult(GetHGlobalFromStream(&stream, &memory), "GetHGlobalFromStream", encoding);
    const std::unique_ptr<const BYTE, UnlockGlobal> bytes{
        static_cast<const BYTE*>(GlobalLock(memory)), UnlockGlobal{memory}};
    if (!bytes) {
        if (legacy) {
            throw_win32(GetLastError(), "GlobalLock");
        }
        throw Error(ErrorCode::Screenshot, "GlobalLock failed");
    }
    // Both encodings use padded base64 without line breaks; the legacy route
    // used CryptBinaryToStringA (BASE64 | NOCRLF), which writes the same text
    // several times slower (capture_test compares the two).
    return parity_base64(bytes.get(), static_cast<std::size_t>(size));
}

} // namespace

std::string encode(const autogui::Screenshot& frame, autogui::Size size, Encoding encoding) {
    const auto check = [encoding](HRESULT result, const char* operation) {
        check_hresult(result, operation, encoding);
    };
    const bool parity = encoding == Encoding::parity;
    const ComApartment apartment(encoding);
    IWICImagingFactory* raw_factory{};
    check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                           IID_IWICImagingFactory, reinterpret_cast<void**>(&raw_factory)),
          "CoCreateInstance(WICImagingFactory)");
    const ComPtr<IWICImagingFactory> factory{raw_factory};

    const auto& rgb = frame.pixels();
    std::vector<BYTE> bgr;
    if (parity) {
        // The parity route scales BGR to preserve its established pixel output.
        bgr.resize(rgb.size());
        rgb_to_bgr(rgb.data(), bgr.data(), rgb.size());
    }
    // WIC declares the legacy RGB buffer mutable even though it is read-only.
    BYTE* pixels = parity ? bgr.data() : const_cast<BYTE*>(rgb.data());
    const auto& input_format = parity ? GUID_WICPixelFormat24bppBGR : GUID_WICPixelFormat24bppRGB;
    IWICBitmap* raw_bitmap{};
    check(factory->CreateBitmapFromMemory(frame.width(), frame.height(), input_format,
                                          frame.width() * rgb_channels, static_cast<UINT>(rgb.size()),
                                          pixels, &raw_bitmap), "CreateBitmapFromMemory");
    const ComPtr<IWICBitmap> bitmap{raw_bitmap};
    const auto image_width = static_cast<UINT>(size.width);
    const auto image_height = static_cast<UINT>(size.height);
    IWICBitmapSource* source = bitmap.get();
    ComPtr<IWICBitmapScaler> scaler;
    if (image_width != frame.width()) {
        IWICBitmapScaler* raw_scaler{};
        check(factory->CreateBitmapScaler(&raw_scaler), "CreateBitmapScaler");
        scaler.reset(raw_scaler);
        check(scaler->Initialize(bitmap.get(), image_width, image_height, WICBitmapInterpolationModeFant),
              "IWICBitmapScaler::Initialize");
        source = scaler.get();
    }

    IStream* raw_stream{};
    check(CreateStreamOnHGlobal(nullptr, TRUE, &raw_stream), "CreateStreamOnHGlobal");
    const ComPtr<IStream> stream{raw_stream};
    IWICBitmapEncoder* raw_encoder{};
    check(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &raw_encoder), "CreateEncoder(PNG)");
    const ComPtr<IWICBitmapEncoder> encoder{raw_encoder};
    check(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache), "IWICBitmapEncoder::Initialize");
    IWICBitmapFrameEncode* raw_target{};
    check(encoder->CreateNewFrame(&raw_target, nullptr), "CreateNewFrame");
    const ComPtr<IWICBitmapFrameEncode> target{raw_target};
    check(target->Initialize(nullptr), "IWICBitmapFrameEncode::Initialize");
    check(target->SetSize(image_width, image_height), "IWICBitmapFrameEncode::SetSize");
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    check(target->SetPixelFormat(&format), "IWICBitmapFrameEncode::SetPixelFormat");
    if (parity && format != GUID_WICPixelFormat24bppBGR) {
        throw Error(ErrorCode::Screenshot, "PNG encoder refused 24bpp BGR");
    }
    check(target->WriteSource(source, nullptr), "IWICBitmapFrameEncode::WriteSource");
    check(target->Commit(), "IWICBitmapFrameEncode::Commit");
    check(encoder->Commit(), "IWICBitmapEncoder::Commit");
    return stream_base64(*stream, encoding);
}

} // namespace cppautogui::native::wic_png
