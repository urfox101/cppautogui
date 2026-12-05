// Pure-logic tests of the observation extension tools: zoom rectangle math
// and proof checks, list_apps grouping and truncation, health problem rules.
#include "../cua_observe.hpp"

#include <autogui/error.hpp>

#include <cstdio>
#include <functional>
#include <string>

namespace {

namespace obs = cppautogui::native::parity::observe;
using cppautogui::native::parity::CaptureProof;
using autogui::Rect;
using autogui::Size;
using nlohmann::json;

int failures = 0;

void expect(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "FAIL: %s\n", what);
        ++failures;
    }
}

bool throws_invalid(const std::function<void()>& fn) {
    try {
        fn();
    } catch (const autogui::Error& e) {
        return e.code() == autogui::ErrorCode::InvalidArgument;
    }
    return false;
}

void zoom_rect() {
    const Size image{800, 600};
    obs::check_zoom_rect(image, 0, 0, 800, 600);
    obs::check_zoom_rect(image, 799, 599, 1, 1);
    expect(throws_invalid([&] { obs::check_zoom_rect(image, 0, 0, 801, 600); }), "too wide");
    expect(throws_invalid([&] { obs::check_zoom_rect(image, 790, 0, 11, 1); }), "right edge");
    expect(throws_invalid([&] { obs::check_zoom_rect(image, -1, 0, 5, 5); }), "negative x");
    expect(throws_invalid([&] { obs::check_zoom_rect(image, 0, 0, 0, 5); }), "zero width");
    expect(throws_invalid([&] { obs::check_zoom_rect(image, 0, 0, 5, 0); }), "zero height");
    expect(throws_invalid([&] { obs::check_zoom_rect(image, 2147483647, 0, 2, 1); }), "overflow");

    // Image is the frame halved: pixel (10,20,30x40) covers frame (20,40,60x80).
    const auto half = obs::frame_rect({10, 20, 30, 40}, {800, 600}, {1600, 1200});
    expect(half == Rect{20, 40, 60, 80}, "2x frame mapping");
    // Same size: identity.
    expect(obs::frame_rect({3, 4, 5, 6}, {100, 100}, {100, 100}) == Rect{3, 4, 5, 6}, "identity");
    // Non-integer ratio rounds outward and stays inside the frame.
    const auto odd = obs::frame_rect({0, 0, 3, 3}, {3, 3}, {10, 10});
    expect(odd == Rect{0, 0, 10, 10}, "full image maps to full frame");
    const auto last = obs::frame_rect({2, 2, 1, 1}, {3, 3}, {10, 10});
    expect(last.left == 6 && last.left + last.width == 10, "outward rounding at the edge");
    const auto tiny = obs::frame_rect({0, 0, 1, 1}, {1000, 1000}, {10, 10});
    expect(tiny.width >= 1 && tiny.height >= 1, "at least one pixel");
}

void zoom_proof() {
    using clock = std::chrono::steady_clock;
    const auto now = clock::now();
    CaptureProof proof;
    proof.id = "c3";
    proof.target = "w1-0";
    proof.image = {100, 100};
    proof.taken = now;
    const std::optional<CaptureProof> held = proof;
    const std::optional<std::string> target = "w1-0";
    expect(!throws_invalid([&] { obs::check_zoom_proof(held, target, std::nullopt, "c3", now); }),
           "matching proof accepted");
    expect(throws_invalid([&] { obs::check_zoom_proof(std::nullopt, target, std::nullopt, "c3", now); }),
           "no proof");
    expect(throws_invalid([&] { obs::check_zoom_proof(held, target, std::nullopt, "c2", now); }),
           "stale id");
    expect(throws_invalid([&] { obs::check_zoom_proof(held, std::string("w1-1"), std::nullopt, "c3", now); }),
           "other target");
    expect(throws_invalid([&] { obs::check_zoom_proof(held, std::nullopt, std::string("d1-0"), "c3", now); }),
           "display for window proof");
    expect(throws_invalid([&] { obs::check_zoom_proof(held, std::nullopt, std::nullopt, "c3", now); }),
           "neither target nor display");
    expect(throws_invalid([&] { obs::check_zoom_proof(held, target, std::string("d1-0"), "c3", now); }),
           "both target and display");
    expect(throws_invalid([&] {
               obs::check_zoom_proof(held, target, std::nullopt, "c3", now + std::chrono::seconds{61});
           }),
           "expired");
}

void apps() {
    using obs::AppWindow;
    const std::vector<AppWindow> windows{
        {20, "zed.exe", "C:\\z\\zed.exe", "Zed", false},
        {10, "Notepad.exe", "C:\\Windows\\notepad.exe", "a.txt", false},
        {10, "Notepad.exe", "C:\\Windows\\notepad.exe", "b.txt", true},
        {30, "", std::nullopt, "Locked", false},
        {10, "Notepad.exe", "C:\\Windows\\notepad.exe", "", false},
        {15, "calc.exe", "C:\\c\\calc.exe", "Calculator", false},
    };
    const json out = obs::group_apps(windows);
    expect(out.size() == 4, "four processes");
    expect(out[0]["process"] == "" && out[0]["pid"] == 30 && out[0]["path"].is_null(),
           "empty name first, path null");
    expect(out[1]["process"] == "calc.exe", "case-insensitive order: calc");
    expect(out[2]["process"] == "Notepad.exe" && out[2]["windows"] == 3 &&
               out[2]["foreground"] == true && out[2]["titles"].size() == 2,
           "notepad grouped");
    expect(out[3]["process"] == "zed.exe", "zed last");

    std::vector<AppWindow> many;
    for (int i = 0; i < 9; ++i) many.push_back({7, "m.exe", std::nullopt, "t" + std::to_string(i), false});
    const json capped = obs::group_apps(many);
    expect(capped[0]["titles"].size() == 5 && capped[0]["windows"] == 9, "titles capped at 5");

    expect(obs::truncate_title("short") == "short", "short unchanged");
    expect(obs::truncate_title(std::string(120, 'a')) == std::string(120, 'a'), "120 unchanged");
    const auto cut = obs::truncate_title(std::string(121, 'a'));
    expect(cut.size() == 120 && cut.substr(117) == "...", "121 truncated to 120");
    std::string cjk;
    for (int i = 0; i < 130; ++i) cjk += "\xE4\xB8\xAD"; // U+4E2D
    const auto cjk_cut = obs::truncate_title(cjk);
    expect(cjk_cut.size() == 117 * 3 + 3 && cjk_cut.substr(117 * 3) == "...", "code point truncation");
}

void health() {
    obs::HealthFacts clean;
    clean.elevated = false;
    clean.uia_available = true;
    clean.dpi_awareness = "per_monitor";
    clean.screensaver_active = false;
    expect(obs::health_problems(clean).empty(), "clean system has no problems");

    obs::HealthFacts bad;
    bad.stopped = true;
    bad.uia_available = false;
    bad.dpi_awareness = "unaware";
    bad.screensaver_active = true;
    bad.session_findings = {{cppautogui::native::parity::status::Level::Blocker, "locked", "unlock"},
                            {cppautogui::native::parity::status::Level::Blocker, "locked", "again"}};
    bad.failures = {{"windows", "RtlGetVersion failed"}};
    const json problems = obs::health_problems(bad);
    std::string codes;
    for (const auto& p : problems) codes += p["code"].get<std::string>() + ",";
    expect(codes == "stopped,locked,uia-unavailable,dpi-unaware,screensaver-enabled,probe-windows-failed,",
           "problem order and dedupe");
    for (const auto& p : problems) expect(!p["hint"].get<std::string>().empty(), "hint present");
}

} // namespace

int main() {
    zoom_rect();
    zoom_proof();
    apps();
    health();
    if (failures == 0) std::puts("observe_test: all passed");
    return failures == 0 ? 0 : 1;
}
