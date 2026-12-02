#include "capture.hpp"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <wincodec.h>
#include <wincrypt.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using cppautogui::native::CaptureGeometry;
using cppautogui::native::encode_capture_png;
using cppautogui::native::initialize_process_dpi;
using cppautogui::native::map_image_point;

namespace {

void check(bool condition, const char* message) {
    if (!condition) {
        throw std::runtime_error(message);
    }
}

template<class Error, class Call>
void check_rejected(Call call, const char* message) {
    try {
        call();
    } catch (const Error&) {
        return;
    }
    throw std::runtime_error(message);
}

struct UninitializeCom {
    ~UninitializeCom() { CoUninitialize(); }
};

struct ReleaseCom {
    template<class T>
    void operator()(T* object) const noexcept { object->Release(); }
};

template<class T>
using ComPtr = std::unique_ptr<T, ReleaseCom>;

autogui::Screenshot decode_png(const std::string& base64) {
    check(base64.find_first_not_of(
              "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/=") ==
              std::string::npos,
          "base64 contains non-alphabet characters");
    const auto base64_size = static_cast<DWORD>(base64.size());
    DWORD png_size{};
    constexpr DWORD flags = CRYPT_STRING_BASE64 | CRYPT_STRING_STRICT;
    check(CryptStringToBinaryA(base64.data(), base64_size, flags, nullptr, &png_size,
                               nullptr, nullptr) != FALSE,
          "base64 size decoding failed");
    std::vector<BYTE> png(png_size);
    check(CryptStringToBinaryA(base64.data(), base64_size, flags, png.data(), &png_size,
                               nullptr, nullptr) != FALSE,
          "base64 decoding failed");
    constexpr std::array<BYTE, 8> png_signature{137, 80, 78, 71, 13, 10, 26, 10};
    check(png.size() >= png_signature.size() &&
              std::equal(png_signature.begin(), png_signature.end(), png.begin()),
          "PNG signature is invalid");

    check(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "COM setup failed");
    const UninitializeCom apartment;
    IWICImagingFactory* raw_factory{};
    check(SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                                     IID_IWICImagingFactory,
                                     reinterpret_cast<void**>(&raw_factory))),
          "WIC factory creation failed");
    const ComPtr<IWICImagingFactory> factory{raw_factory};
    IWICStream* raw_stream{};
    check(SUCCEEDED(factory->CreateStream(&raw_stream)), "WIC stream creation failed");
    const ComPtr<IWICStream> stream{raw_stream};
    check(SUCCEEDED(stream->InitializeFromMemory(png.data(), png_size)),
          "WIC stream initialization failed");
    IWICBitmapDecoder* raw_decoder{};
    check(SUCCEEDED(factory->CreateDecoderFromStream(stream.get(), nullptr,
                                                     WICDecodeMetadataCacheOnDemand, &raw_decoder)),
          "WIC failed to decode PNG");
    const ComPtr<IWICBitmapDecoder> decoder{raw_decoder};
    IWICBitmapFrameDecode* raw_frame{};
    check(SUCCEEDED(decoder->GetFrame(0, &raw_frame)), "PNG frame is missing");
    const ComPtr<IWICBitmapFrameDecode> frame{raw_frame};
    UINT width{};
    UINT height{};
    check(SUCCEEDED(frame->GetSize(&width, &height)), "PNG size is missing");
    IWICFormatConverter* raw_converter{};
    check(SUCCEEDED(factory->CreateFormatConverter(&raw_converter)), "WIC converter creation failed");
    const ComPtr<IWICFormatConverter> converter{raw_converter};
    check(SUCCEEDED(converter->Initialize(frame.get(), GUID_WICPixelFormat24bppRGB,
                                          WICBitmapDitherTypeNone, nullptr, 0,
                                          WICBitmapPaletteTypeCustom)),
          "WIC RGB conversion failed");
    std::vector<std::uint8_t> rgb(static_cast<std::size_t>(width) * height * 3);
    check(SUCCEEDED(converter->CopyPixels(nullptr, width * 3, static_cast<UINT>(rgb.size()),
                                         rgb.data())),
          "WIC failed to copy RGB bytes");
    return {width, height, std::move(rgb)};
}

void test_capture_round_trip() {
    const autogui::Screenshot colors(2, 2, {255, 3, 17, 0, 211, 57, 2, 5, 255, 0, 0, 0});
    const auto encoded = encode_capture_png(colors, {-123, -456}, 256);
    check(encoded.geometry.source == autogui::Rect{-123, -456, 2, 2}, "wrong source geometry");
    check(encoded.geometry.image == autogui::Size{2, 2}, "max_width unexpectedly upscaled image");
    check(decode_png(encoded.png_base64) == colors, "PNG channel order or pixel content changed");
    check(map_image_point(encoded.geometry, {1, 0}) == autogui::Point{-122, -456},
          "unscaled mapping lost source origin");

    constexpr autogui::Rgb left{23, 75, 209};
    constexpr autogui::Rgb right{222, 57, 4};
    auto wide = autogui::Screenshot::solid(513, 9, left);
    for (int y = 0; y < 9; ++y) {
        for (int x = 256; x < 513; ++x) {
            wide.set_pixel(x, y, right);
        }
    }
    const auto thumbnail = encode_capture_png(wide, {-512, 40}, 256);
    check(thumbnail.geometry.image == autogui::Size{256, 4}, "thumbnail aspect ratio is wrong");
    const auto scaled = decode_png(thumbnail.png_base64);
    check(scaled.width() == 256 && scaled.height() == 4, "decoded thumbnail dimensions are wrong");
    check(scaled.get_pixel(0, 0) == left && scaled.get_pixel(255, 3) == right,
          "thumbnail color or orientation is wrong");

    const autogui::Screenshot narrow = autogui::Screenshot::solid(512, 1, {60, 255, 15});
    const auto one_row = encode_capture_png(narrow, {0, 0}, 256);
    check(one_row.geometry.image == autogui::Size{256, 1}, "thumbnail lost its only row");

    // Capture callers may already have initialized a single-threaded apartment.
    check(SUCCEEDED(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED)), "test STA setup failed");
    const UninitializeCom apartment;
    check(decode_png(encode_capture_png(colors, {0, 0}).png_base64) == colors,
          "PNG encoding failed when the caller already owned a COM apartment");
}

void test_capture_boundaries() {
    auto screenshot = autogui::Screenshot::solid(2, 2, {0, 0, 0});
    check_rejected<std::invalid_argument>([] { (void)encode_capture_png({}, {}); },
                                         "accepted an empty screenshot");
    for (const auto max_width : {255U, 16385U}) {
        check_rejected<std::invalid_argument>(
            [&] { (void)encode_capture_png(screenshot, {}, max_width); }, "accepted invalid width");
    }
    check_rejected<std::invalid_argument>([&] {
        (void)encode_capture_png(screenshot, {std::numeric_limits<std::int32_t>::max(), 0});
    }, "accepted overflowing source coordinates");
    screenshot.pixels_mut().pop_back();
    check_rejected<std::invalid_argument>([&] { (void)encode_capture_png(screenshot, {}); },
                                          "accepted a truncated pixel buffer");
    screenshot.pixels_mut().insert(screenshot.pixels_mut().end(), 2, 0);
    check_rejected<std::invalid_argument>([&] { (void)encode_capture_png(screenshot, {}); },
                                          "accepted a pixel buffer with trailing bytes");

    const CaptureGeometry geometry{{-100, 250, 512, 256}, {256, 128}};
    check(map_image_point(geometry, {255, 127}) == autogui::Point{411, 505},
          "last pixel mapped outside its source footprint");
    for (const auto invalid : {autogui::Point{-1, 0}, {0, -1}, {256, 0}, {0, 128}}) {
        check_rejected<std::out_of_range>([&] { (void)map_image_point(geometry, invalid); },
                                         "accepted an out-of-image point");
    }
    check_rejected<std::invalid_argument>([] { (void)map_image_point({{0, 0, 0, 1}, {1, 1}}, {}); },
                                         "accepted invalid geometry");
}

void test_capture_size_limits() {
    check_rejected<std::invalid_argument>([] {
        const auto too_many_pixels = autogui::Screenshot::solid(4097, 4096, {0, 0, 0});
        (void)encode_capture_png(too_many_pixels, {});
    }, "accepted more than 16,777,216 pixels");

    auto noise = autogui::Screenshot::solid(2304, 2048, {0, 0, 0});
    std::uint32_t random = 0x2469abdf;
    for (auto& component : noise.pixels_mut()) {
        random ^= random << 13;
        random ^= random >> 17;
        random ^= random << 5;
        component = static_cast<std::uint8_t>(random);
    }
    try {
        (void)encode_capture_png(noise, {});
        throw std::logic_error("accepted a PNG larger than 12 MiB");
    } catch (const std::runtime_error& error) {
        check(std::string{error.what()}.find("12 MiB") != std::string::npos,
              "large PNG did not produce the payload limit error");
    }
    const auto scaled = encode_capture_png(noise, {}, 256);
    const auto decoded = decode_png(scaled.png_base64);
    check(decoded.width() == 256 && decoded.height() == 228,
          "a smaller thumbnail failed after a large PNG rejection");
}

} // namespace

int main() {
    try {
        const auto awareness = initialize_process_dpi();
        check(initialize_process_dpi() == awareness, "second DPI initialization changed awareness");
        test_capture_round_trip();
        test_capture_boundaries();
        test_capture_size_limits();
        std::cout << "Capture PNG, scale, coordinates, bounds and DPI initialization passed\n";
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
