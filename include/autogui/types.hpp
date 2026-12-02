#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

namespace autogui {

struct Point {
    std::int32_t x{0};
    std::int32_t y{0};

    constexpr bool operator==(const Point&) const noexcept = default;
};

struct Size {
    std::int32_t width{0};
    std::int32_t height{0};

    constexpr bool operator==(const Size&) const noexcept = default;
};

struct Rect {
    std::int32_t left{0};
    std::int32_t top{0};
    std::int32_t width{0};
    std::int32_t height{0};

    [[nodiscard]] constexpr std::int32_t right() const noexcept { return left + width; }
    [[nodiscard]] constexpr std::int32_t bottom() const noexcept { return top + height; }
    constexpr bool operator==(const Rect&) const noexcept = default;
};

using Box = Rect;

[[nodiscard]] constexpr Point center(Rect r) noexcept {
    return Point{r.left + r.width / 2, r.top + r.height / 2};
}

struct Rgb {
    std::uint8_t r{0};
    std::uint8_t g{0};
    std::uint8_t b{0};

    constexpr bool operator==(const Rgb&) const noexcept = default;
};

enum class MouseButton {
    Left,
    Right,
    Middle,
};

enum class ScrollDirection {
    Vertical,
    Horizontal,
};

class Screenshot {
  public:
    Screenshot() = default;
    Screenshot(std::uint32_t width, std::uint32_t height, std::vector<std::uint8_t> pixels);

    [[nodiscard]] static Screenshot solid(std::uint32_t width, std::uint32_t height, Rgb color);
    [[nodiscard]] static Screenshot load_ppm(const std::filesystem::path& path);

    [[nodiscard]] std::uint32_t width() const noexcept { return width_; }
    [[nodiscard]] std::uint32_t height() const noexcept { return height_; }
    [[nodiscard]] const std::vector<std::uint8_t>& pixels() const noexcept { return pixels_; }
    [[nodiscard]] std::vector<std::uint8_t>& pixels_mut() noexcept { return pixels_; }

    [[nodiscard]] Rgb get_pixel(std::int32_t x, std::int32_t y) const;
    void set_pixel(std::int32_t x, std::int32_t y, Rgb color);
    [[nodiscard]] Screenshot region(Rect bounds) const;
    void save_ppm(const std::filesystem::path& path) const;

    bool operator==(const Screenshot&) const noexcept = default;

  private:
    std::uint32_t width_{0};
    std::uint32_t height_{0};
    std::vector<std::uint8_t> pixels_{};
};

} // namespace autogui
