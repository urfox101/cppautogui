#include "image_file.hpp"

#include "display.hpp"

#include <autogui/error.hpp>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>
#include <utility>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <objbase.h>
#include <wincodec.h>

namespace cppautogui::native::parity {

namespace {

using autogui::Error;
using autogui::ErrorCode;
using autogui::Screenshot;

[[noreturn]] void screenshot_error(const std::string& message) {
    throw Error(ErrorCode::Screenshot, message);
}

// Owning COM interface pointer.
template <typename T> class ComPtr {
  public:
    ComPtr() = default;
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ComPtr(ComPtr&& other) noexcept : ptr_(std::exchange(other.ptr_, nullptr)) {}
    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            reset();
            ptr_ = std::exchange(other.ptr_, nullptr);
        }
        return *this;
    }
    ~ComPtr() { reset(); }

    [[nodiscard]] T* get() const noexcept { return ptr_; }
    [[nodiscard]] T* operator->() const noexcept { return ptr_; }
    [[nodiscard]] T** put() noexcept {
        reset();
        return &ptr_;
    }

  private:
    void reset() noexcept {
        if (ptr_ != nullptr) {
            ptr_->Release();
            ptr_ = nullptr;
        }
    }
    T* ptr_{nullptr};
};

// Initialises COM on this thread; tolerates a thread already initialised
// with another apartment model.
class ComScope {
  public:
    ComScope() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        owned_ = SUCCEEDED(hr);
        if (FAILED(hr) && hr != RPC_E_CHANGED_MODE) {
            screenshot_error("COM initialisation failed");
        }
    }
    ~ComScope() {
        if (owned_) {
            CoUninitialize();
        }
    }
    ComScope(const ComScope&) = delete;
    ComScope& operator=(const ComScope&) = delete;

  private:
    bool owned_{false};
};

void check(HRESULT hr, const char* step) {
    if (FAILED(hr)) {
        screenshot_error(std::string("image decoding failed at ") + step);
    }
}

[[nodiscard]] bool starts_with(std::span<const std::uint8_t> bytes,
                               std::initializer_list<std::uint8_t> prefix) noexcept {
    return bytes.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), bytes.begin());
}

// Name the `image` crate would report for a format it was built without.
[[nodiscard]] const char* unsupported_format_name(std::span<const std::uint8_t> bytes) noexcept {
    if (starts_with(bytes, {'G', 'I', 'F', '8'})) {
        return "Gif";
    }
    if (starts_with(bytes, {'I', 'I', 0x2A, 0x00}) || starts_with(bytes, {'M', 'M', 0x00, 0x2A})) {
        return "Tiff";
    }
    if (starts_with(bytes, {'R', 'I', 'F', 'F'}) && bytes.size() >= 12 && bytes[8] == 'W' &&
        bytes[9] == 'E' && bytes[10] == 'B' && bytes[11] == 'P') {
        return "WebP";
    }
    if (starts_with(bytes, {0x00, 0x00, 0x01, 0x00})) {
        return "Ico";
    }
    if (bytes.size() >= 2 && bytes[0] == 'P' && bytes[1] >= '1' && bytes[1] <= '6') {
        return "Pnm";
    }
    return nullptr;
}

[[nodiscard]] bool is_ppm_path(const std::filesystem::path& path) {
    std::string extension = path.extension().string();
    std::ranges::transform(extension, extension.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return extension == ".ppm";
}

[[nodiscard]] bool same_format(const GUID& a, const GUID& b) noexcept {
    return IsEqualGUID(a, b) != 0;
}

[[nodiscard]] bool is_sixteen_bit_colour(const GUID& format) noexcept {
    const std::array<const GUID*, 6> wide{&GUID_WICPixelFormat48bppRGB,  &GUID_WICPixelFormat48bppBGR,
                                          &GUID_WICPixelFormat64bppRGBA, &GUID_WICPixelFormat64bppBGRA,
                                          &GUID_WICPixelFormat64bppPRGBA, &GUID_WICPixelFormat64bppPBGRA};
    return std::ranges::any_of(wide, [&](const GUID* g) { return same_format(*g, format); });
}

// image's u16 -> u8 channel conversion.
[[nodiscard]] std::uint8_t narrow16(std::uint16_t v) noexcept {
    return static_cast<std::uint8_t>((static_cast<std::uint32_t>(v) + 128U) / 257U);
}

// image's f32 triangle kernel.
[[nodiscard]] float triangle_kernel(float x) noexcept {
    const float a = std::fabs(x);
    return a < 1.0F ? 1.0F - a : 0.0F;
}

// One axis of image::imageops::sample. `get(i, line)` reads the source,
// `put(o, line, value)` writes the destination.
template <typename Get, typename Put>
void resample_axis(std::uint32_t source_len, std::uint32_t target_len, std::uint32_t lines,
                   Get get, Put put) {
    const float ratio = static_cast<float>(source_len) / static_cast<float>(target_len);
    const float sratio = ratio < 1.0F ? 1.0F : ratio;
    const float support = 1.0F * sratio;
    std::vector<float> weights;
    for (std::uint32_t out = 0; out < target_len; ++out) {
        const float center = (static_cast<float>(out) + 0.5F) * ratio;
        auto left = static_cast<std::int64_t>(std::floor(center - support));
        left = std::clamp<std::int64_t>(left, 0, static_cast<std::int64_t>(source_len) - 1);
        auto right = static_cast<std::int64_t>(std::ceil(center + support));
        right = std::clamp<std::int64_t>(right, left + 1, static_cast<std::int64_t>(source_len));
        const float origin = center - 0.5F;
        weights.clear();
        float sum = 0.0F;
        for (std::int64_t i = left; i < right; ++i) {
            const float w = triangle_kernel((static_cast<float>(i) - origin) / sratio);
            weights.push_back(w);
            sum += w;
        }
        for (float& w : weights) {
            w /= sum;
        }
        for (std::uint32_t line = 0; line < lines; ++line) {
            std::array<float, 3> t{0.0F, 0.0F, 0.0F};
            for (std::size_t i = 0; i < weights.size(); ++i) {
                const auto p =
                    get(static_cast<std::uint32_t>(left) + static_cast<std::uint32_t>(i), line);
                t[0] += p[0] * weights[i];
                t[1] += p[1] * weights[i];
                t[2] += p[2] * weights[i];
            }
            put(out, line, t);
        }
    }
}

} // namespace

ImageFormat sniff_image_format(std::span<const std::uint8_t> bytes) noexcept {
    if (starts_with(bytes, {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A})) {
        return ImageFormat::Png;
    }
    if (starts_with(bytes, {0xFF, 0xD8, 0xFF})) {
        return ImageFormat::Jpeg;
    }
    if (starts_with(bytes, {'B', 'M'})) {
        return ImageFormat::Bmp;
    }
    return ImageFormat::Unknown;
}

namespace {

// CRC-32 (polynomial 0xEDB88320) tables for slicing by eight: table[0] is the
// byte-at-a-time table, table[k][b] the CRC of b followed by k zero bytes.
constexpr auto kCrcTables = [] {
    std::array<std::array<std::uint32_t, 256>, 8> table{};
    for (std::uint32_t b = 0; b < 256; ++b) {
        std::uint32_t crc = b;
        for (int k = 0; k < 8; ++k) {
            crc = (crc >> 1) ^ (0xEDB88320U & (0U - (crc & 1U)));
        }
        table[0][b] = crc;
    }
    for (std::size_t k = 1; k < 8; ++k) {
        for (std::size_t b = 0; b < 256; ++b) {
            const std::uint32_t previous = table[k - 1][b];
            table[k][b] = (previous >> 8) ^ table[0][previous & 0xFFU];
        }
    }
    return table;
}();

[[nodiscard]] std::uint32_t crc32(std::span<const std::uint8_t> data) noexcept {
    const auto& t = kCrcTables;
    std::uint32_t crc = 0xFFFFFFFFU;
    const std::uint8_t* p = data.data();
    std::size_t n = data.size();
    for (; n >= 8; n -= 8, p += 8) {
        const std::uint32_t low = crc ^ (static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
                                         (static_cast<std::uint32_t>(p[2]) << 16) |
                                         (static_cast<std::uint32_t>(p[3]) << 24));
        crc = t[7][low & 0xFFU] ^ t[6][(low >> 8) & 0xFFU] ^ t[5][(low >> 16) & 0xFFU] ^ t[4][low >> 24] ^
              t[3][p[4]] ^ t[2][p[5]] ^ t[1][p[6]] ^ t[0][p[7]];
    }
    for (; n > 0; --n, ++p) {
        crc = (crc >> 8) ^ t[0][(crc ^ *p) & 0xFFU];
    }
    return ~crc;
}

// The png decoder behind `image` rejects truncated or corrupt critical
// chunks, while WIC may return a partly gray image; check the chunk framing
// and CRCs (up to and including the last IDAT) first.
void validate_png_chunks(std::span<const std::uint8_t> bytes) {
    std::size_t pos = 8;
    bool header = false;
    bool data = false;
    while (pos < bytes.size()) {
        if (bytes.size() - pos < 12) {
            screenshot_error("unexpected end of file in PNG data");
        }
        const auto length = (static_cast<std::uint32_t>(bytes[pos]) << 24) |
                            (static_cast<std::uint32_t>(bytes[pos + 1]) << 16) |
                            (static_cast<std::uint32_t>(bytes[pos + 2]) << 8) | bytes[pos + 3];
        if (length > bytes.size() - pos - 12) {
            screenshot_error("unexpected end of file in PNG data");
        }
        const std::string type(reinterpret_cast<const char*>(&bytes[pos + 4]), 4);
        const std::span<const std::uint8_t> body = bytes.subspan(pos + 4, length + 4U);
        const std::size_t crc_at = pos + 8 + length;
        const auto stored = (static_cast<std::uint32_t>(bytes[crc_at]) << 24) |
                            (static_cast<std::uint32_t>(bytes[crc_at + 1]) << 16) |
                            (static_cast<std::uint32_t>(bytes[crc_at + 2]) << 8) | bytes[crc_at + 3];
        if (crc32(body) != stored) {
            screenshot_error("CRC error in PNG chunk " + type);
        }
        header = header || type == "IHDR";
        data = data || type == "IDAT";
        pos = crc_at + 4;
        if (type == "IEND") {
            break;
        }
    }
    if (!header || !data) {
        screenshot_error("PNG data is incomplete");
    }
}

} // namespace

Screenshot decode_image_bytes(std::span<const std::uint8_t> bytes) {
    if (sniff_image_format(bytes) == ImageFormat::Unknown) {
        if (const char* name = unsupported_format_name(bytes)) {
            screenshot_error(std::string("The image format ") + name + " is not supported");
        }
        screenshot_error("The image format could not be determined");
    }
    if (sniff_image_format(bytes) == ImageFormat::Png) {
        validate_png_chunks(bytes);
    }
    const ComScope com;
    ComPtr<IWICImagingFactory> factory;
    check(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                           IID_PPV_ARGS(factory.put())),
          "factory creation");
    ComPtr<IWICStream> stream;
    check(factory->CreateStream(stream.put()), "stream creation");
    // WIC only reads the buffer; the const_cast satisfies the C signature.
    check(stream->InitializeFromMemory(const_cast<BYTE*>(bytes.data()),
                                       static_cast<DWORD>(bytes.size())),
          "stream initialisation");
    ComPtr<IWICBitmapDecoder> decoder;
    check(factory->CreateDecoderFromStream(stream.get(), nullptr, WICDecodeMetadataCacheOnDemand,
                                           decoder.put()),
          "decoder selection");
    ComPtr<IWICBitmapFrameDecode> frame;
    check(decoder->GetFrame(0, frame.put()), "frame read");
    WICPixelFormatGUID native{};
    check(frame->GetPixelFormat(&native), "pixel format query");
    UINT width = 0;
    UINT height = 0;
    check(frame->GetSize(&width, &height), "size query");
    if (width == 0 || height == 0) {
        screenshot_error("image has no pixels");
    }
    // 16-bit sources are read at 16 bits and narrowed like image::to_rgb8
    // (WIC's own gray16 -> RGB conversion rounds differently).
    enum class Layout { Bgra8, Rgba16, Gray16 };
    const Layout layout = same_format(native, GUID_WICPixelFormat16bppGray) ? Layout::Gray16
                          : is_sixteen_bit_colour(native)                  ? Layout::Rgba16
                                                                           : Layout::Bgra8;
    const GUID& target = layout == Layout::Gray16    ? GUID_WICPixelFormat16bppGray
                         : layout == Layout::Rgba16 ? GUID_WICPixelFormat64bppRGBA
                                                    : GUID_WICPixelFormat32bppBGRA;
    const std::size_t bytes_per_pixel = layout == Layout::Gray16 ? 2 : layout == Layout::Rgba16 ? 8 : 4;
    ComPtr<IWICFormatConverter> converter;
    check(factory->CreateFormatConverter(converter.put()), "converter creation");
    check(converter->Initialize(frame.get(), target, WICBitmapDitherTypeNone, nullptr, 0.0,
                                WICBitmapPaletteTypeCustom),
          "pixel conversion");
    const std::size_t pixel_count = static_cast<std::size_t>(width) * height;
    std::vector<std::uint8_t> raw(pixel_count * bytes_per_pixel);
    check(converter->CopyPixels(nullptr, static_cast<UINT>(width * bytes_per_pixel),
                                static_cast<UINT>(raw.size()), raw.data()),
          "pixel copy");
    std::vector<std::uint8_t> rgb(pixel_count * 3);
    if (layout == Layout::Bgra8) {
        bgra_to_rgb(raw.data(), pixel_count, rgb.data());
        return Screenshot(width, height, std::move(rgb));
    }
    for (std::size_t i = 0; i < pixel_count; ++i) {
        switch (layout) {
        case Layout::Rgba16: {
            std::array<std::uint16_t, 4> p{};
            std::memcpy(p.data(), &raw[i * 8], 8);
            rgb[i * 3] = narrow16(p[0]);
            rgb[i * 3 + 1] = narrow16(p[1]);
            rgb[i * 3 + 2] = narrow16(p[2]);
            break;
        }
        case Layout::Gray16: {
            std::uint16_t g = 0;
            std::memcpy(&g, &raw[i * 2], 2);
            rgb[i * 3] = rgb[i * 3 + 1] = rgb[i * 3 + 2] = narrow16(g);
            break;
        }
        case Layout::Bgra8:
            rgb[i * 3] = raw[i * 4 + 2];
            rgb[i * 3 + 1] = raw[i * 4 + 1];
            rgb[i * 3 + 2] = raw[i * 4];
            break;
        }
    }
    return Screenshot(width, height, std::move(rgb));
}

Screenshot load_image_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        throw Error(ErrorCode::Io, "failed to open image file");
    }
    // Reads to the end of the stream like an istreambuf_iterator copy, in
    // blocks instead of a character at a time.
    std::vector<std::uint8_t> bytes;
    std::streambuf* source = file.rdbuf();
    for (;;) {
        const std::size_t at = bytes.size();
        bytes.resize(at + 65536);
        const std::streamsize got =
            source->sgetn(reinterpret_cast<char*>(bytes.data() + at), static_cast<std::streamsize>(65536));
        bytes.resize(at + static_cast<std::size_t>(std::max<std::streamsize>(got, 0)));
        if (got < 65536) {
            break;
        }
    }
    try {
        return decode_image_bytes(bytes);
    } catch (const Error& error) {
        if (error.code() == ErrorCode::Screenshot && is_ppm_path(path)) {
            return Screenshot::load_ppm(path);
        }
        throw;
    }
}

Screenshot resize_triangle(const Screenshot& source, std::uint32_t width, std::uint32_t height) {
    if (width == 0 || height == 0 || source.width() == 0 || source.height() == 0) {
        return Screenshot{};
    }
    if (width == source.width() && height == source.height()) {
        return source;
    }
    const std::uint32_t sw = source.width();
    const std::uint32_t sh = source.height();
    const auto& src = source.pixels();
    // Vertical pass first (f32, unclamped), then horizontal with rounding,
    // as in image 0.25 `resize`.
    std::vector<float> tmp(static_cast<std::size_t>(sw) * height * 3);
    resample_axis(
        sh, height, sw,
        [&](std::uint32_t y, std::uint32_t x) {
            const std::size_t i = (static_cast<std::size_t>(y) * sw + x) * 3;
            return std::array<float, 3>{static_cast<float>(src[i]), static_cast<float>(src[i + 1]),
                                        static_cast<float>(src[i + 2])};
        },
        [&](std::uint32_t y, std::uint32_t x, const std::array<float, 3>& t) {
            const std::size_t i = (static_cast<std::size_t>(y) * sw + x) * 3;
            tmp[i] = t[0];
            tmp[i + 1] = t[1];
            tmp[i + 2] = t[2];
        });
    std::vector<std::uint8_t> out(static_cast<std::size_t>(width) * height * 3);
    resample_axis(
        sw, width, height,
        [&](std::uint32_t x, std::uint32_t y) {
            const std::size_t i = (static_cast<std::size_t>(y) * sw + x) * 3;
            return std::array<float, 3>{tmp[i], tmp[i + 1], tmp[i + 2]};
        },
        [&](std::uint32_t x, std::uint32_t y, const std::array<float, 3>& t) {
            const std::size_t i = (static_cast<std::size_t>(y) * width + x) * 3;
            for (std::size_t c = 0; c < 3; ++c) {
                out[i + c] =
                    static_cast<std::uint8_t>(std::round(std::clamp(t[c], 0.0F, 255.0F)));
            }
        });
    return Screenshot(width, height, std::move(out));
}

Screenshot scale_image(const Screenshot& image, double scale) {
    if (!(scale >= 0.1 && scale <= 4.0)) {
        throw Error(ErrorCode::InvalidArgument, "scale must be between 0.1 and 4.0");
    }
    if (scale == 1.0) {
        return image;
    }
    const auto target = [scale](std::uint32_t length) {
        return static_cast<std::uint32_t>(
            std::max(std::round(static_cast<double>(length) * scale), 1.0));
    };
    return resize_triangle(image, target(image.width()), target(image.height()));
}

Screenshot scaled_template(const std::filesystem::path& path, double scale) {
    if (!(scale >= 0.1 && scale <= 4.0)) {
        throw Error(ErrorCode::InvalidArgument, "scale must be between 0.1 and 4.0");
    }
    return scale_image(load_image_file(path), scale);
}

} // namespace cppautogui::native::parity
