#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <vector>

#include "autogui/types.hpp"

namespace autogui {

struct LocateOptions {
    bool grayscale{false};
    std::optional<double> confidence{};
    std::optional<Rect> region{};
    std::uint32_t step{1};
};

using CheckCallback = std::function<void()>;

[[nodiscard]] std::vector<Rect> locate_all_in(const Screenshot& haystack,
                                              const Screenshot& needle,
                                              const LocateOptions& options = {},
                                              const CheckCallback& check = {});

[[nodiscard]] std::optional<Rect> locate_in(const Screenshot& haystack,
                                            const Screenshot& needle,
                                            const LocateOptions& options = {},
                                            const CheckCallback& check = {});

[[nodiscard]] std::optional<Point> first_center(const std::vector<Rect>& hits) noexcept;

}  // namespace autogui
