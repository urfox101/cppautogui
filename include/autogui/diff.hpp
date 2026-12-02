#pragma once

#include <cstdint>
#include <optional>

#include "autogui/types.hpp"

namespace autogui {

struct FrameDiff {
    double ratio{0.0};
    std::optional<Rect> bounds{};

    bool operator==(const FrameDiff&) const noexcept = default;
};

[[nodiscard]] FrameDiff diff_frames(const Screenshot& a, const Screenshot& b,
                                    std::uint8_t tolerance = 0);

}  // namespace autogui
