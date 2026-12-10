// Executable probes for the Z3 models in verification/check_invariants.py.
// Links against the real production objects (libparity_tools.a, libautogui.a)
// and calls the real functions. No window, input device, clipboard or
// screensaver API is touched.
//
//   probe 1  parity::scale_axis outside its caller's domain (sign flip clamp)
//   probe 2  autogui::keys::normalize is idempotent (key_down re-validates the canonical name)
//   probe 3  resize_triangle preserves a constant image (filter weights never sum to zero)
//   probe 4  autogui::next_pow2 contract used by the FFT locator (side >= needle, power of two)
//   probe 5  exact locator tiling: every tile start/span of fft_candidates covers all columns once
#include "image_file.hpp"
#include "pointer_tools.hpp"

#include <autogui/fft_locate.hpp>
#include <autogui/keys.hpp>
#include <autogui/types.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <string>
#include <vector>

using namespace cppautogui::native::parity;

namespace {
int failures = 0;
void report(const char* name, bool ok, const std::string& detail) {
    std::printf("[%s] %s %s\n", ok ? "ok  " : "FAIL", name, detail.c_str());
    if (!ok) ++failures;
}
}  // namespace

int main() {
    // ---- probe 1 --------------------------------------------------------
    {
        constexpr auto lo = std::numeric_limits<std::int32_t>::min();
        constexpr auto hi = std::numeric_limits<std::int32_t>::max();
        const auto flipped = scale_axis(lo, 1, hi);       // mapped ~ -4.6e18 < INT32_MIN
        const auto inside = scale_axis(0, 1, hi);         // legitimate domain: v in [0, image)
        char buf[160];
        std::snprintf(buf, sizeof buf, "scale_axis(INT32_MIN,1,INT32_MAX)=%d (true value ~ -4.6e18), "
                      "scale_axis(0,1,INT32_MAX)=%d", flipped, inside);
        report("probe1 negative overflow clamps to +INT32_MAX", flipped == hi, buf);
    }

    // ---- probe 2 --------------------------------------------------------
    {
        std::vector<std::string> names;
        for (char c = 'a'; c <= 'z'; ++c) names.emplace_back(1, c);
        for (char c = 'A'; c <= 'Z'; ++c) names.emplace_back(1, c);
        for (char c = '0'; c <= '9'; ++c) names.emplace_back(1, c);
        for (int i = 1; i <= 24; ++i) { names.push_back("f" + std::to_string(i)); names.push_back("F" + std::to_string(i)); }
        const char* words[] = {
            "ctrl", "control", "alt", "menu", "shift", "win", "windows", "super", "meta", "cmd", "command",
            "lctrl", "rctrl", "lalt", "ralt", "lshift", "rshift", "lwin", "rwin", "altgr", "option",
            "enter", "return", "esc", "escape", "tab", "space", "spacebar", "backspace", "bksp", "delete", "del",
            "insert", "ins", "home", "end", "pageup", "pgup", "pagedown", "pgdn", "pgdown", "up", "down", "left",
            "right", "uparrow", "downarrow", "leftarrow", "rightarrow", "capslock", "caps", "numlock", "scrolllock",
            "printscreen", "prtsc", "pause", "break", "apps", "context", "volumeup", "volumedown", "volumemute",
            "playpause", "nexttrack", "prevtrack", "stop", "num0", "num9", "numpad0", "numpad9", "add", "subtract",
            "multiply", "divide", "decimal", "plus", "minus", "comma", "period", "slash", "backslash", "semicolon",
            "quote", "grave", "backtick", "equals", "equal", "lbracket", "rbracket", "-", "=", "[", "]", ";", "'",
            ",", ".", "/", "\\", "`", "CTRL", "Alt", "Shift", "Enter", "ESC"};
        for (const char* w : words) names.emplace_back(w);

        int known = 0;
        std::vector<std::string> not_idempotent;
        std::vector<std::string> not_known;
        for (const auto& n : names) {
            const auto once = autogui::keys::normalize(n);
            if (!once) continue;
            ++known;
            const auto twice = autogui::keys::normalize(*once);
            if (!twice || *twice != *once) not_idempotent.push_back(n + " -> " + *once + " -> " + (twice ? *twice : "<rejected>"));
            if (!autogui::keys::is_known(*once)) not_known.push_back(n + " -> " + *once);
        }
        std::string detail = std::to_string(known) + " of " + std::to_string(names.size()) + " candidate names normalize";
        for (const auto& s : not_idempotent) detail += "\n       not idempotent: " + s;
        for (const auto& s : not_known) detail += "\n       canonical but !is_known: " + s;
        report("probe2 normalize(normalize(k)) == normalize(k)", not_idempotent.empty() && not_known.empty(), detail);
    }

    // ---- probe 3 --------------------------------------------------------
    {
        const std::uint32_t lengths[] = {1, 2, 3, 4, 5, 7, 8, 13, 16, 31, 64, 100, 257, 300};
        int pairs = 0;
        std::vector<std::string> bad;
        for (const auto sw : lengths) {
            for (const auto tw : lengths) {
                autogui::Screenshot img = autogui::Screenshot::solid(sw, 3, autogui::Rgb{200, 17, 99});
                const auto out = resize_triangle(img, tw, 2);
                ++pairs;
                for (std::size_t i = 0; i + 2 < out.pixels().size(); i += 3) {
                    if (out.pixels()[i] != 200 || out.pixels()[i + 1] != 17 || out.pixels()[i + 2] != 99) {
                        bad.push_back(std::to_string(sw) + "->" + std::to_string(tw));
                        break;
                    }
                }
            }
        }
        // Vertical direction too (second resample_axis instantiation).
        for (const auto sh : lengths) {
            for (const auto th : lengths) {
                autogui::Screenshot img = autogui::Screenshot::solid(2, sh, autogui::Rgb{200, 17, 99});
                const auto out = resize_triangle(img, 2, th);
                ++pairs;
                for (std::size_t i = 0; i + 2 < out.pixels().size(); i += 3) {
                    if (out.pixels()[i] != 200 || out.pixels()[i + 1] != 17 || out.pixels()[i + 2] != 99) {
                        bad.push_back("v" + std::to_string(sh) + "->" + std::to_string(th));
                        break;
                    }
                }
            }
        }
        std::string detail = std::to_string(pairs) + " (source,target) length pairs";
        for (const auto& b : bad) detail += " bad:" + b;
        report("probe3 resize_triangle keeps a constant colour", bad.empty(), detail);
    }

    // ---- probe 4 --------------------------------------------------------
    {
        std::size_t checked = 0;
        std::string bad;
        for (std::size_t n = 0; n <= 70000 && bad.empty(); ++n) {
            const auto p = autogui::next_pow2(n);
            ++checked;
            if (p < n || (p & (p - 1)) != 0 || (n > 0 && p / 2 >= n)) bad = "n=" + std::to_string(n) + " p=" + std::to_string(p);
        }
        report("probe4 next_pow2(n) is the least power of two >= n", bad.empty(),
               std::to_string(checked) + " values 0..70000 " + bad);
    }

    // ---- probe 5 --------------------------------------------------------
    {
        // Mirrors locate_tools.cpp fft_candidates lines 232-293 for every needle/haystack shape in a grid.
        std::size_t shapes = 0;
        std::string bad;
        for (std::size_t hw = 1; hw <= 40 && bad.empty(); ++hw) {
            for (std::size_t nw = 1; nw <= hw && bad.empty(); ++nw) {
                const std::size_t columns = hw - nw + 1;
                std::size_t side = autogui::next_pow2(std::max<std::size_t>(256, 2 * nw));
                side = std::min(side, autogui::next_pow2(hw));
                if (side < nw) { bad = "side<nw"; break; }
                const std::size_t step = side - nw + 1;
                std::vector<int> seen(columns, 0);
                for (std::size_t tx = 0; tx < columns; tx += step) {
                    const std::size_t span = std::min(step, columns - tx);
                    if (span + nw - 1 > side) { bad = "span wraps"; break; }
                    for (std::size_t o = 0; o < span; ++o) ++seen[tx + o];
                }
                for (const int s : seen) if (s != 1) bad = "column not covered exactly once";
                ++shapes;
            }
        }
        report("probe5 fft tiling covers every column exactly once, no wrap", bad.empty(),
               std::to_string(shapes) + " (haystack,needle) widths " + bad);
    }
    return failures == 0 ? 0 : 1;
}
