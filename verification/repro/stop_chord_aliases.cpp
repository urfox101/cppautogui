// Is the reserved-chord guard keyed on the same names that normalize() accepts?
//
// keyboard::is_stop_chord (native/parity/keyboard_tools.cpp:93) compares the
// *as-typed* name, after a Unicode trim and ASCII lower-casing, with fixed name
// sets. The key that is pressed is autogui::keys::normalize(name). This probe
// enumerates candidate spellings, groups them by canonical key, and reports
// every spelling that normalizes to a Ctrl-, Alt- or F12-family key but is not
// in the guard's name set (and the converse). No input is sent.
#include "keyboard_tools.hpp"

#include <autogui/keys.hpp>
#include <autogui/mcp_session.hpp>

#include <algorithm>
#include <cstdio>
#include <map>
#include <set>
#include <string>
#include <vector>

using cppautogui::native::parity::keyboard::is_stop_chord;

int main() {
    std::vector<std::string> names;
    const char* stems[] = {"ctrl", "control", "lctrl", "rctrl", "ctrlleft", "ctrlright", "leftctrl", "rightctrl",
                           "ctrl_l", "ctrl_r", "lcontrol", "rcontrol", "leftcontrol", "rightcontrol", "controlleft",
                           "controlright", "alt", "lalt", "ralt", "altleft", "altright", "leftalt", "rightalt",
                           "alt_l", "alt_r", "menu", "lmenu", "rmenu", "option", "altgr", "opt", "f12", "F12",
                           "shift", "win", "cmd", "meta", "super"};
    for (const char* s : stems) {
        names.emplace_back(s);
        std::string up = s;
        for (auto& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        names.push_back(up);
        names.push_back(std::string(" ") + s + " ");
        names.push_back(std::string("\t") + s);
    }
    std::map<std::string, std::vector<std::string>> by_canonical;
    for (const auto& n : names) {
        if (const auto c = autogui::keys::normalize(n)) by_canonical[*c].push_back(n);
    }
    std::printf("canonical keys reachable from the candidate spellings that look like Ctrl/Alt/F12:\n");
    for (const auto& [canon, spell] : by_canonical) {
        const bool interesting = canon.find("ctrl") != std::string::npos || canon.find("control") != std::string::npos ||
                                 canon.find("alt") != std::string::npos || canon.find("option") != std::string::npos ||
                                 canon.find("menu") != std::string::npos || canon == "f12";
        if (!interesting) continue;
        std::printf("  %-12s <- ", canon.c_str());
        for (const auto& s : spell) std::printf("[%s] ", s.c_str());
        std::printf("\n");
    }

    // Guard (as typed) vs. the canonical names, for every Ctrl/Alt/F12-family spelling.
    int bypass = 0;
    int sdk_disagree = 0;
    const auto family = [&](const std::string& canon) -> int {
        if (canon == "ctrl" || canon == "ctrlleft" || canon == "ctrlright" || canon == "control") return 1;
        if (canon == "alt" || canon == "altleft" || canon == "altright" || canon == "option") return 2;
        if (canon == "f12") return 3;
        return 0;
    };
    std::vector<std::string> ctrl, alt, f12;
    for (const auto& n : names) {
        const auto c = autogui::keys::normalize(n);
        if (!c) continue;
        switch (family(*c)) {
        case 1: ctrl.push_back(n); break;
        case 2: alt.push_back(n); break;
        case 3: f12.push_back(n); break;
        default: break;
        }
    }
    for (const auto& c : ctrl)
        for (const auto& a : alt)
            for (const auto& f : f12) {
                const std::vector<std::string> keys{c, a, f};
                const bool guard = is_stop_chord(keys);
                const bool sdk = autogui::McpSession::is_forbidden_stop_hotkey(keys);
                if (!guard) {
                    ++bypass;
                    if (bypass <= 10) std::printf("GUARD MISS: [%s] + [%s] + [%s] normalize to the chord\n", c.c_str(), a.c_str(), f.c_str());
                }
                if (guard != sdk) ++sdk_disagree;
            }
    std::printf("triples normalizing to Ctrl+Alt+F12: %zu, accepted by keyboard::is_stop_chord: %zu, guard misses: %d, SDK/native disagreements: %d\n",
                ctrl.size() * alt.size() * f12.size(), ctrl.size() * alt.size() * f12.size() - bypass, bypass, sdk_disagree);
    return bypass == 0 ? 0 : 1;
}
