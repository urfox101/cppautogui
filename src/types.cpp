#include "autogui/types.hpp"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <limits>
#include <string>

#include "autogui/error.hpp"

namespace autogui {

Screenshot::Screenshot(std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> pixels)
    : width_(width), height_(height), pixels_(std::move(pixels)) {
    const std::uint64_t expected =
        static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height) * 3ULL;
    if (pixels_.size() != expected) {
        throw Error(ErrorCode::InvalidArgument, "pixel buffer length does not match dimensions");
    }
}

Screenshot Screenshot::solid(std::uint32_t width, std::uint32_t height, Rgb color) {
    const std::size_t count = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
    std::vector<std::uint8_t> buf;
    buf.reserve(count * 3);
    for (std::size_t i = 0; i < count; ++i) {
        buf.push_back(color.r);
        buf.push_back(color.g);
        buf.push_back(color.b);
    }
    return Screenshot(width, height, std::move(buf));
}

Rgb Screenshot::get_pixel(std::int32_t x, std::int32_t y) const {
    if (x < 0 || y < 0 || static_cast<std::uint32_t>(x) >= width_ ||
        static_cast<std::uint32_t>(y) >= height_) {
        throw Error(ErrorCode::InvalidArgument, "pixel coordinates out of bounds");
    }
    const std::size_t idx = (static_cast<std::size_t>(y) * static_cast<std::size_t>(width_) +
                             static_cast<std::size_t>(x)) *
                            3U;
    return Rgb{pixels_[idx], pixels_[idx + 1], pixels_[idx + 2]};
}

void Screenshot::set_pixel(std::int32_t x, std::int32_t y, Rgb color) {
    if (x < 0 || y < 0 || static_cast<std::uint32_t>(x) >= width_ ||
        static_cast<std::uint32_t>(y) >= height_) {
        throw Error(ErrorCode::InvalidArgument, "pixel coordinates out of bounds");
    }
    const std::size_t idx = (static_cast<std::size_t>(y) * static_cast<std::size_t>(width_) +
                             static_cast<std::size_t>(x)) *
                            3U;
    pixels_[idx] = color.r;
    pixels_[idx + 1] = color.g;
    pixels_[idx + 2] = color.b;
}

Screenshot Screenshot::region(Rect bounds) const {
    if (bounds.width <= 0 || bounds.height <= 0) {
        throw Error(ErrorCode::InvalidArgument, "region width and height must be positive");
    }
    const std::int32_t left = std::max<std::int32_t>(0, bounds.left);
    const std::int32_t top = std::max<std::int32_t>(0, bounds.top);
    const std::int32_t right =
        std::min<std::int32_t>(static_cast<std::int32_t>(width_), bounds.right());
    const std::int32_t bottom =
        std::min<std::int32_t>(static_cast<std::int32_t>(height_), bounds.bottom());
    if (left >= right || top >= bottom) {
        throw Error(ErrorCode::InvalidArgument, "region does not intersect screenshot");
    }
    const auto out_w = static_cast<std::uint32_t>(right - left);
    const auto out_h = static_cast<std::uint32_t>(bottom - top);
    const std::size_t row_bytes = static_cast<std::size_t>(out_w) * 3U;
    std::vector<std::uint8_t> out;
    out.reserve(row_bytes * static_cast<std::size_t>(out_h));
    for (std::int32_t y = top; y < bottom; ++y) {
        const std::size_t start = (static_cast<std::size_t>(y) * static_cast<std::size_t>(width_) +
                                   static_cast<std::size_t>(left)) *
                                  3U;
        out.insert(out.end(), pixels_.begin() + static_cast<std::ptrdiff_t>(start),
                   pixels_.begin() + static_cast<std::ptrdiff_t>(start + row_bytes));
    }
    return Screenshot(out_w, out_h, std::move(out));
}

void Screenshot::save_ppm(const std::filesystem::path& path) const {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        throw Error(ErrorCode::Io, "failed to open PPM file for writing");
    }
    out << "P6\n" << width_ << ' ' << height_ << "\n255\n";
    if (!pixels_.empty()) {
        out.write(reinterpret_cast<const char*>(pixels_.data()),
                  static_cast<std::streamsize>(pixels_.size()));
    }
    if (!out) {
        throw Error(ErrorCode::Io, "failed to write PPM payload");
    }
}

namespace {

std::string next_ppm_token(std::istream& in) {
    char ch = 0;
    while (in.get(ch)) {
        if (ch == '#') {
            std::string comment;
            std::getline(in, comment);
            continue;
        }
        if (!std::isspace(static_cast<unsigned char>(ch))) {
            std::string token(1, ch);
            while (in.peek() != std::char_traits<char>::eof() &&
                   !std::isspace(static_cast<unsigned char>(in.peek())) && in.peek() != '#') {
                token.push_back(static_cast<char>(in.get()));
            }
            return token;
        }
    }
    return {};
}

} // namespace

Screenshot Screenshot::load_ppm(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw Error(ErrorCode::Io, "failed to open PPM file for reading");
    }
    const std::string magic = next_ppm_token(in);
    if (magic != "P6") {
        throw Error(ErrorCode::Screenshot, "unsupported PPM magic; expected P6");
    }
    const std::string w_tok = next_ppm_token(in);
    const std::string h_tok = next_ppm_token(in);
    const std::string max_tok = next_ppm_token(in);
    if (w_tok.empty() || h_tok.empty() || max_tok != "255") {
        throw Error(ErrorCode::Screenshot, "invalid PPM header");
    }
    const auto width = static_cast<std::uint32_t>(std::stoul(w_tok));
    const auto height = static_cast<std::uint32_t>(std::stoul(h_tok));
    char sep = 0;
    if (!in.get(sep) || !std::isspace(static_cast<unsigned char>(sep))) {
        throw Error(ErrorCode::Screenshot, "missing whitespace before PPM pixel data");
    }
    const std::size_t bytes =
        static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * 3U;
    std::vector<std::uint8_t> buf(bytes);
    if (bytes > 0) {
        in.read(reinterpret_cast<char*>(buf.data()), static_cast<std::streamsize>(bytes));
        if (static_cast<std::size_t>(in.gcount()) != bytes) {
            throw Error(ErrorCode::Screenshot, "truncated PPM pixel data");
        }
    }
    return Screenshot(width, height, std::move(buf));
}

} // namespace autogui
