#include "autogui/diff.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>

#include "autogui/error.hpp"

namespace autogui {

FrameDiff diff_frames(const Screenshot& a, const Screenshot& b, std::uint8_t tolerance) {
    if (a.width() != b.width() || a.height() != b.height()) {
        throw Error(ErrorCode::InvalidArgument, "frames differ in size");
    }
    const std::size_t width = a.width();
    const std::size_t height = a.height();
    const std::size_t total = width * height;
    if (total == 0) {
        return FrameDiff{0.0, std::nullopt};
    }

    const auto& pa = a.pixels();
    const auto& pb = b.pixels();
    const std::size_t row_bytes = width * 3U;
    const int tol = static_cast<int>(tolerance);

    std::size_t count = 0;
    std::size_t min_x = std::numeric_limits<std::size_t>::max();
    std::size_t max_x = 0;
    std::size_t min_y = std::numeric_limits<std::size_t>::max();
    std::size_t max_y = 0;

    for (std::size_t y = 0; y < height; ++y) {
        const std::uint8_t* ra = pa.data() + y * row_bytes;
        const std::uint8_t* rb = pb.data() + y * row_bytes;
        if (std::memcmp(ra, rb, row_bytes) == 0) {
            continue;
        }
        for (std::size_t x = 0; x < width; ++x) {
            const std::size_t off = x * 3U;
            const bool differs =
                std::abs(static_cast<int>(ra[off]) - static_cast<int>(rb[off])) > tol ||
                std::abs(static_cast<int>(ra[off + 1]) - static_cast<int>(rb[off + 1])) > tol ||
                std::abs(static_cast<int>(ra[off + 2]) - static_cast<int>(rb[off + 2])) > tol;
            if (differs) {
                ++count;
                min_x = std::min(min_x, x);
                max_x = std::max(max_x, x);
                min_y = std::min(min_y, y);
                max_y = std::max(max_y, y);
            }
        }
    }

    std::optional<Rect> bounds;
    if (count > 0) {
        bounds = Rect{
            static_cast<std::int32_t>(min_x),
            static_cast<std::int32_t>(min_y),
            static_cast<std::int32_t>(max_x - min_x + 1U),
            static_cast<std::int32_t>(max_y - min_y + 1U),
        };
    }
    return FrameDiff{static_cast<double>(count) / static_cast<double>(total), bounds};
}

}  // namespace autogui
