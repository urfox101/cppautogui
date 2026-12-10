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
#include <wincrypt.h>

#include <autogui/error.hpp>

#include <algorithm>
#include <array>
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

std::string parity_base64(const BYTE* data, std::size_t size) {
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

std::string legacy_base64(const BYTE* data, DWORD size) {
    constexpr DWORD flags = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
    DWORD string_size{};
    if (!CryptBinaryToStringA(data, size, flags, nullptr, &string_size)) {
        throw_win32(GetLastError(), "CryptBinaryToStringA size");
    }
    std::string result(string_size, '\0');
    if (!CryptBinaryToStringA(data, size, flags, result.data(), &string_size)) {
        throw_win32(GetLastError(), "CryptBinaryToStringA");
    }
    // The size-taking call includes the null terminator; the writing call excludes it.
    result.resize(string_size);
    return result;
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
    return legacy ? legacy_base64(bytes.get(), static_cast<DWORD>(size))
                  : parity_base64(bytes.get(), static_cast<std::size_t>(size));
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
        bgr.assign(rgb.begin(), rgb.end());
        for (std::size_t i = 0; i + 2 < bgr.size(); i += 3) {
            std::swap(bgr[i], bgr[i + 2]);
        }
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
