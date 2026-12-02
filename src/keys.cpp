#include "autogui/keys.hpp"

#include <algorithm>
#include <array>
#include <cctype>

namespace autogui::keys {

namespace {
constexpr std::array<std::string_view, 55> kNamedKeys = {
    "enter",      "tab",         "space",      "backspace", "delete",     "esc",
    "up",         "down",        "left",       "right",     "home",       "end",
    "pageup",     "pagedown",    "shift",      "shiftright","ctrl",       "ctrlright",
    "alt",        "altright",    "meta",       "capslock",  "numlock",    "scrolllock",
    "printscreen","insert",      "pause",      "sleep",     "volumedown", "volumeup",
    "volumemute", "f1",          "f2",         "f3",        "f4",         "f5",
    "f6",         "f7",          "f8",         "f9",        "f10",        "f11",
    "f12",        "f13",         "f14",        "f15",       "f16",        "f17",
    "f18",        "f19",         "f20",        "f21",       "f22",        "f23",
    "f24",
};
}  // namespace

bool is_known(std::string_view canonical) noexcept {
    if (canonical.size() == 1) {
        const auto ch = static_cast<unsigned char>(canonical[0]);
        return ch >= 0x21 && ch <= 0x7E;
    }
    return std::find(kNamedKeys.begin(), kNamedKeys.end(), canonical) != kNamedKeys.end();
}

std::optional<std::string> normalize(std::string_view name) {
    if (name == " ") {
        return std::string{"space"};
    }
    if (name == "\t") {
        return std::string{"tab"};
    }
    if (name == "\n" || name == "\r") {
        return std::string{"enter"};
    }
    std::size_t begin = 0;
    while (begin < name.size() && std::isspace(static_cast<unsigned char>(name[begin]))) {
        ++begin;
    }
    std::size_t end = name.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(name[end - 1]))) {
        --end;
    }
    std::string lower;
    lower.reserve(end - begin);
    for (std::size_t i = begin; i < end; ++i) {
        lower.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(name[i]))));
    }

    std::string_view mapped = lower;
    if (mapped == "return") {
        mapped = "enter";
    } else if (mapped == "escape") {
        mapped = "esc";
    } else if (mapped == "command" || mapped == "cmd" || mapped == "win" ||
               mapped == "windows" || mapped == "super") {
        mapped = "meta";
    } else if (mapped == "control") {
        mapped = "ctrl";
    } else if (mapped == "option") {
        mapped = "alt";
    } else if (mapped == "pgup") {
        mapped = "pageup";
    } else if (mapped == "pgdn" || mapped == "pgdown") {
        mapped = "pagedown";
    }

    if (is_known(mapped)) {
        return std::string{mapped};
    }
    return std::nullopt;
}

}  // namespace autogui::keys
