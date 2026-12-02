// Tests for the ui_* tools: ports of the rsautogui unit tests in src/uia.rs,
// src/uia_win.rs, crates/control/src/commands/ui.rs and mcp/ui.rs (commit
// 3e52013), plus worker/wait timing tests and one read-only live probe that
// snapshots the taskbar window. Nothing here invokes, toggles, sets a value,
// clicks or takes focus.
#include "errors.hpp"
#include "ui_state.hpp"

#include <autogui/gui.hpp>
#include <autogui/stop.hpp>

#include <atomic>
#include <cstdio>
#include <functional>
#include <string>
#include <thread>
#include <vector>

using namespace cppautogui::native::parity; // test file, not a header
using autogui::Error;
using autogui::ErrorCode;
using uia::NameMatch;
using uia::UiAction;
using uia::UiNode;
using uia::UiSelector;
using uia::UiSnapshot;
using uia::UiSnapshotOptions;

namespace {

int failures = 0;

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            ++failures;                                                                            \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                            \
        }                                                                                          \
    } while (0)

// The autogui::Error `f` throws, or nullopt.
std::optional<Error> error_of(const std::function<void()>& f) {
    try {
        f();
    } catch (const Error& e) {
        return e;
    }
    return std::nullopt;
}

bool throws_code(const std::function<void()>& f, ErrorCode code) {
    const auto e = error_of(f);
    return e && e->code() == code;
}

bool throws(const std::function<void()>& f, ErrorCode code, std::string_view message) {
    const auto e = error_of(f);
    if (e && !(e->code() == code && e->what() == message)) {
        std::printf("  got %s: %s\n", autogui::error_code_name(e->code()), e->what());
    }
    return e && e->code() == code && e->what() == message;
}

// The std::invalid_argument text `f` throws, or "".
std::string bad_args(const std::function<void()>& f) {
    try {
        f();
    } catch (const std::invalid_argument& e) {
        return e.what();
    } catch (...) {
        return "";
    }
    return "";
}

// uia.rs tests::node
UiNode node(std::size_t index, std::size_t depth, std::string role, std::string name,
            std::string id) {
    UiNode n;
    n.index = index;
    n.depth = depth;
    n.role = std::move(role);
    n.name = std::move(name);
    n.automation_id = std::move(id);
    n.rect = autogui::Rect{10, 20, 80, 24};
    n.enabled = true;
    n.patterns = {std::string{uia::kPatternInvoke}};
    n.runtime_id = {42, static_cast<std::int32_t>(index)};
    return n;
}

// commands/ui.rs tests::node
UiNode cnode(std::size_t index, std::string role, std::string name,
             std::vector<std::string> patterns) {
    UiNode n;
    n.index = index;
    n.depth = 1;
    n.role = std::move(role);
    n.name = std::move(name);
    n.rect = autogui::Rect{10, 10, 20, 10};
    n.enabled = true;
    n.patterns = std::move(patterns);
    return n;
}

std::vector<UiNode> tree() {
    return {
        node(0, 0, "Window", "Untitled - Notepad", ""), node(1, 1, "Button", "Save", "SaveBtn"),
        node(2, 1, "Button", "Save As", "SaveAsBtn"),   node(3, 1, "MenuItem", "File", "FileMenu"),
        node(4, 2, "Edit", "Text editor", "Editor"),     node(7, 2, "Button", "Open", ""),
        node(8, 2, "Text", "Open", ""),
    };
}

UiSelector by_name(std::string name, NameMatch how) {
    UiSelector s;
    s.name = std::move(name);
    s.name_match = how;
    return s;
}

// ---- src/uia.rs ----------------------------------------------------------------

void select_exact_and_case_insensitive() {
    const auto nodes = tree();
    CHECK(uia::select(nodes, by_name("save as", NameMatch::Exact)) == 2);
    CHECK(uia::select(nodes, by_name("FILE", NameMatch::Exact)) == 3);
    CHECK(throws_code([&] { (void)uia::select(nodes, by_name("sav", NameMatch::Exact)); },
                      ErrorCode::ElementNotFound));
}

void select_contains_prefers_a_single_exact_name() {
    const auto nodes = tree();
    CHECK(uia::select(nodes, by_name("save", NameMatch::Contains)) == 1);
    CHECK(uia::select(nodes, by_name("EDIT", NameMatch::Contains)) == 4);
    CHECK(throws([&] { (void)uia::select(nodes, by_name("sav", NameMatch::Contains)); },
                 ErrorCode::AmbiguousElement, "2 ui elements match; narrow the selector"));
}

void select_by_role_automation_id_and_index() {
    const auto nodes = tree();
    const UiSelector open = by_name("open", NameMatch::Exact);
    CHECK(throws_code([&] { (void)uia::select(nodes, open); }, ErrorCode::AmbiguousElement));
    UiSelector open_button = open;
    open_button.role = "button";
    CHECK(uia::select(nodes, open_button) == 5);
    UiSelector menu;
    menu.role = "menu item";
    CHECK(uia::select(nodes, menu) == 3);
    UiSelector id;
    id.automation_id = "saveasbtn";
    CHECK(uia::select(nodes, id) == 2);
    UiSelector index;
    index.index = 8;
    CHECK(uia::select(nodes, index) == 6);
    UiSelector stale;
    stale.index = 8;
    stale.role = "Button";
    CHECK(throws_code([&] { (void)uia::select(nodes, stale); }, ErrorCode::ElementNotFound));
    UiSelector missing;
    missing.index = 5;
    CHECK(throws_code([&] { (void)uia::select(nodes, missing); }, ErrorCode::ElementNotFound));
    UiSelector buttons;
    buttons.role = "Button";
    CHECK(throws([&] { (void)uia::select(nodes, buttons); }, ErrorCode::AmbiguousElement,
                 "3 ui elements match; narrow the selector"));
}

void runtime_id_pins_against_look_alike_siblings() {
    auto nodes = tree();
    UiNode moved = nodes[1];
    moved.index = 9;
    nodes[1].runtime_id = {42, 77};
    nodes.push_back(moved);
    UiSelector pinned;
    pinned.runtime_id = std::vector<std::int32_t>{42, 1};
    CHECK(uia::select(nodes, pinned) == nodes.size() - 1);
    UiSelector gone;
    gone.runtime_id = std::vector<std::int32_t>{42, 1234};
    CHECK(throws_code([&] { (void)uia::select(nodes, gone); }, ErrorCode::ElementNotFound));
    UiSelector empty;
    empty.runtime_id = std::vector<std::int32_t>{};
    nodes[0].runtime_id.clear();
    CHECK(throws_code([&] { (void)uia::select(nodes, empty); }, ErrorCode::ElementNotFound));
}

void empty_selector_is_invalid() {
    CHECK(throws_code([] { (void)uia::select(tree(), UiSelector{}); }, ErrorCode::InvalidArgument));
    CHECK(throws_code([] { (void)uia::select({}, by_name("x", NameMatch::Contains)); },
                      ErrorCode::ElementNotFound));
}

void to_text_renders_one_line_per_node() {
    UiNode save = node(12, 2, "Button", "Save", "SaveBtn");
    save.enabled = false;
    UiNode edit = node(13, 3, "Edit", "Body \"quoted\"\nline", "");
    edit.patterns = {"value", "focus"};
    edit.value = "hello";
    edit.focused = true;
    edit.offscreen = true;
    const UiSnapshot snapshot{{save, edit}, false};
    CHECK(snapshot.to_text() ==
          "    [12] Button \"Save\" id=SaveBtn (10,20,80,24) [invoke] disabled\n"
          "      [13] Edit \"Body \\\"quoted\\\" line\" value=\"hello\" (10,20,80,24) "
          "[value,focus] focused offscreen\n");
}

void to_text_notes_truncation_and_clips_long_text() {
    UiNode longer = node(0, 0, "Document", std::string(200, 'x'), "");
    longer.patterns.clear();
    const std::string text = UiSnapshot{{longer}, true}.to_text();
    const std::string first = text.substr(0, text.find('\n'));
    const std::string head = "[0] Document \"" + std::string(80, 'x') + "…\"";
    CHECK(first.rfind(head, 0) == 0);
    CHECK(first.size() >= 13 && first.substr(first.size() - 13) == "(10,20,80,24)");
    const std::string tail =
        "... truncated after 1 nodes; narrow with query/role or raise max_nodes\n";
    CHECK(text.size() >= tail.size() && text.substr(text.size() - tail.size()) == tail);
    CHECK(UiSnapshot{}.to_text().empty());
}

void password_values_are_never_visible() {
    CHECK(!uia::visible_value(true, "hunter2"));
    CHECK(uia::visible_value(false, "abc") == std::optional<std::string>{"abc"});
    CHECK(!uia::visible_value(false, std::nullopt));
    std::string accents;
    for (std::size_t i = 0; i < uia::kMaxValueChars + 5; ++i) {
        accents += "é";
    }
    const auto capped = uia::visible_value(false, accents);
    CHECK(capped && uia::char_count(*capped) == uia::kMaxValueChars);
}

void filters_keep_walk_indexes_and_cap() {
    UiSnapshotOptions options;
    options.query = "OPEN";
    const UiSnapshot snapshot = uia::finish(tree(), false, options);
    CHECK(snapshot.nodes.size() == 2 && snapshot.nodes[0].index == 7 &&
          snapshot.nodes[1].index == 8);
    CHECK(!snapshot.truncated);
    UiSnapshotOptions by_id;
    by_id.query = "btn";
    by_id.role = "BUTTON";
    CHECK(uia::finish(tree(), false, by_id).nodes.size() == 2);
    UiSnapshotOptions capped;
    capped.max_nodes = 3;
    const UiSnapshot c = uia::finish(tree(), false, capped);
    CHECK(c.nodes.size() == 3 && c.truncated);
    CHECK(uia::finish(tree(), true, UiSnapshotOptions{}).truncated);
}

void tree_order_is_depth_first_and_keeps_indexes() {
    std::vector<UiNode> nodes;
    const std::size_t depths[] = {0, 1, 1, 2, 2, 2};
    for (std::size_t i = 0; i < 6; ++i) {
        nodes.push_back(node(i, depths[i], "Pane", "", ""));
    }
    const auto indexes = [](const std::vector<UiNode>& v) {
        std::vector<std::size_t> out;
        for (const auto& n : v) {
            out.push_back(n.index);
        }
        return out;
    };
    using P = std::optional<std::size_t>;
    CHECK(indexes(uia::tree_order(nodes, {P{}, P{0}, P{0}, P{1}, P{1}, P{2}})) ==
          (std::vector<std::size_t>{0, 1, 3, 4, 2, 5}));
    CHECK(indexes(uia::tree_order(nodes, {P{}, P{0}, P{9}})) ==
          (std::vector<std::size_t>{0, 1, 2, 3, 4, 5}));
}

void limits() {
    UiSnapshotOptions options;
    CHECK(uia::walk_limit(options) == 150);
    options.query = "";
    CHECK(uia::walk_limit(options) == 150);
    options.role = "Button";
    CHECK(uia::walk_limit(options) == uia::kFilteredWalkNodes);
    options.max_nodes = 0;
    CHECK(throws_code([&] { uia::validate_options(options); }, ErrorCode::InvalidArgument));
    options.max_nodes = 10;
    options.max_depth = 65;
    CHECK(throws_code([&] { uia::validate_options(options); }, ErrorCode::InvalidArgument));
    UiSelector nine;
    nine.index = 9;
    CHECK(uia::resolve_limit(nine) == 10);
    CHECK(uia::resolve_limit(by_name("x", NameMatch::Exact)) == uia::kResolveWalkNodes);
    UiSelector huge;
    huge.index = SIZE_MAX;
    CHECK(uia::resolve_limit(huge) == uia::kHardMaxNodes);
}

void roles_and_pattern_requirements() {
    CHECK(uia::role_name(50000) == "Button");
    CHECK(uia::role_name(50004) == "Edit");
    CHECK(uia::role_name(50011) == "MenuItem");
    CHECK(uia::role_name(50032) == "Window");
    CHECK(uia::role_name(50040) == "AppBar");
    CHECK(uia::role_name(50041) == "Unknown");
    CHECK(uia::role_name(0) == "Unknown");
    CHECK(uia::role_name(INT32_MIN) == "Unknown");
    UiNode n = node(1, 1, "Button", "OK", "");
    CHECK(!error_of([&] { uia::require_pattern(n, UiAction::Invoke); }));
    CHECK(!error_of([&] { uia::require_pattern(n, UiAction::Focus); }));
    CHECK(throws([&] { uia::require_pattern(n, UiAction::Toggle); }, ErrorCode::InvalidArgument,
                 "element does not support TogglePattern"));
    CHECK(throws([&] { uia::require_value(n); }, ErrorCode::InvalidArgument,
                 "element has no ValuePattern"));
    n.enabled = false;
    CHECK(throws([&] { uia::require_pattern(n, UiAction::Invoke); }, ErrorCode::InvalidArgument,
                 "element is disabled"));
    n.patterns.emplace_back("value");
    CHECK(throws([&] { uia::require_value(n); }, ErrorCode::InvalidArgument,
                 "element is disabled"));
}

void clip_and_cap() {
    CHECK(uia::clip("a\tb\\c\x07", 10) == "a b\\\\c");
    CHECK(uia::clip("abcdef", 3) == "abc…");
    CHECK(uia::cap("abcdef", 3) == "abc");
    CHECK(uia::cap("ab", 3) == "ab");
    CHECK(uia::cap("ééé", 2) == "éé");
    CHECK(uia::fold("SAVE É") == "save é");
    CHECK(uia::role_eq("menu_item", "MenuItem"));
}

// ---- src/uia_win.rs ------------------------------------------------------------

void com_errors_map_to_typed_errors() {
    CHECK(uia::com_error("x", uia::com::kElementNotAvailable).code() == ErrorCode::ElementNotFound);
    const Error disabled = uia::com_error("x", uia::com::kElementNotEnabled);
    CHECK(disabled.code() == ErrorCode::InvalidArgument &&
          std::string{disabled.what()} == "element is disabled");
    const Error hung = uia::com_error("Walk", uia::com::kTimeout);
    CHECK(hung.code() == ErrorCode::Uia &&
          std::string{hung.what()}.find("did not respond") != std::string::npos);
    const Error other = uia::com_error("Walk", static_cast<long>(0x80004005UL));
    CHECK(other.code() == ErrorCode::Uia &&
          std::string{other.what()}.rfind("Walk failed: 0x80004005", 0) == 0);
}

void token_lets_only_one_side_win() {
    autogui::CancelToken token;
    CHECK(token.try_cancel());
    CHECK(token.is_cancelled());
    CHECK(!token.try_begin_act());
    autogui::CancelToken acting;
    CHECK(acting.try_begin_act());
    CHECK(!acting.try_cancel());
    CHECK(!acting.is_cancelled());
}

void timeouts_after_an_action_are_unconfirmed() {
    const Error hung = uia::action_error("InvokePattern.Invoke", uia::com::kTimeout);
    CHECK(std::string{hung.what()}.rfind("unconfirmed:", 0) == 0);
    CHECK(uia::action_error("x", uia::com::kElementNotAvailable).code() ==
          ErrorCode::ElementNotFound);
}

// ---- worker (uia_win.rs Engine::run) ------------------------------------------

struct Fake {
    int value{7};
};

void worker_runs_times_out_and_respawns() {
    using namespace std::chrono_literals;
    uia::Worker<Fake> worker{[] { return std::make_unique<Fake>(); }};
    CHECK(worker.run<int>(1s, {}, [](Fake& f, autogui::CancelToken&) { return f.value; }) == 7);
    // A hung job: the caller gives up, abandons the worker, nothing acts.
    auto acted = std::make_shared<std::atomic<bool>>(false);
    CHECK(throws(
        [&] {
            (void)worker.run<int>(50ms, {}, [acted](Fake&, autogui::CancelToken& token) {
                std::this_thread::sleep_for(300ms);
                if (token.try_begin_act()) {
                    acted->store(true);
                }
                return 1;
            });
        },
        ErrorCode::Uia, "no response within 0.1 s; the app may be hung"));
    CHECK(!worker.running());
    std::this_thread::sleep_for(400ms);
    CHECK(!acted->load());
    // The next call starts a fresh worker.
    CHECK(worker.run<int>(1s, {}, [](Fake& f, autogui::CancelToken&) { return f.value + 1; }) == 8);
    // The action started, then the deadline passed: unconfirmed.
    CHECK(throws(
        [&] {
            (void)worker.run<int>(50ms, {}, [](Fake&, autogui::CancelToken& token) {
                (void)token.try_begin_act();
                std::this_thread::sleep_for(300ms);
                return 1;
            });
        },
        ErrorCode::Uia, uia::kUnconfirmed));
    // Job errors come back as they are.
    CHECK(throws(
        [&] {
            (void)worker.run<int>(1s, {}, [](Fake&, autogui::CancelToken&) -> int {
                throw uia::element_not_found();
            });
        },
        ErrorCode::ElementNotFound, "ui element not found"));
}

void worker_cancellation() {
    using namespace std::chrono_literals;
    uia::Worker<Fake> worker{[] { return std::make_unique<Fake>(); }};
    // check fails before the action: its error wins and the job sees the cancel.
    auto saw_cancel = std::make_shared<std::atomic<bool>>(false);
    int calls = 0;
    const uia::Check cancel_second = [&calls] {
        if (++calls >= 2) {
            throw Error(ErrorCode::Cancelled, "request cancelled or client disconnected");
        }
    };
    CHECK(throws_code(
        [&] {
            (void)worker.run<int>(2s, cancel_second, [saw_cancel](Fake&, autogui::CancelToken& t) {
                for (int i = 0; i < 100 && !t.is_cancelled(); ++i) {
                    std::this_thread::sleep_for(10ms);
                }
                saw_cancel->store(t.is_cancelled());
                return 0;
            });
        },
        ErrorCode::Cancelled));
    std::this_thread::sleep_for(100ms);
    CHECK(saw_cancel->load());
    // check fails while the action is in flight: its outcome is reported.
    calls = 0;
    CHECK(worker.run<int>(2s, cancel_second, [](Fake&, autogui::CancelToken& t) {
        (void)t.try_begin_act();
        std::this_thread::sleep_for(100ms);
        return 5;
    }) == 5);
    // The very first check runs before anything is sent.
    CHECK(throws_code(
        [&] {
            (void)worker.run<int>(1s, [] { throw Error(ErrorCode::Stopped, "stop"); },
                                  [](Fake&, autogui::CancelToken&) { return 0; });
        },
        ErrorCode::Stopped));
    // A context that fails to initialize reports its own error.
    CHECK(throws(
        [] {
            uia::Worker<Fake> broken{[]() -> std::unique_ptr<Fake> {
                throw uia::uia_error("CoInitializeEx failed: 0x80010106");
            }};
        },
        ErrorCode::Uia, "CoInitializeEx failed: 0x80010106"));
}

// ---- crates/control/src/commands/ui.rs ---------------------------------------------

void auto_prefers_patterns_in_order() {
    using ui::ClickAction;
    using ui::ClickKind;
    using ui::Method;
    const ClickAction automatic{ClickKind::Auto, UiAction::Invoke};
    CHECK(ui::method(cnode(1, "TreeItem", "x", {"select", "expand_collapse"}), automatic) ==
          (Method{false, UiAction::Select}));
    const UiNode button = cnode(1, "Button", "x", {"toggle", "invoke"});
    CHECK(ui::method(button, automatic) == (Method{false, UiAction::Invoke}));
    CHECK(ui::method(cnode(1, "ComboBox", "x", {"expand_collapse", "value"}), automatic) ==
          (Method{false, UiAction::Expand}));
    const UiNode text = cnode(1, "Text", "x", {});
    CHECK(ui::method(text, automatic).click);
    CHECK(ui::method(button, ClickAction{ClickKind::Click, UiAction::Invoke}).click);
    CHECK(ui::method(text, ClickAction{ClickKind::Pattern, UiAction::Focus}) ==
          (Method{false, UiAction::Focus}));
    CHECK((Method{false, UiAction::Collapse}).name() == "collapse");
    CHECK((Method{true, UiAction::Invoke}).name() == "click");
    CHECK(throws([] { (void)ui::parse_action("press"); }, ErrorCode::InvalidArgument,
                 "action must be auto|invoke|click|toggle|select|expand|collapse|focus"));
    CHECK(ui::parse_action(std::nullopt) == automatic);
}

void pin_matches_only_the_same_element() {
    UiNode n = cnode(7, "Button", "Save", {});
    const UiSelector pinned = ui::pin(n);
    CHECK(pinned.index == std::optional<std::size_t>{7});
    CHECK(pinned.name_match == NameMatch::Exact);
    CHECK(!pinned.automation_id);
    n.automation_id = "SaveBtn";
    CHECK(ui::pin(n).automation_id == std::optional<std::string>{"SaveBtn"});
}

void selector_validation() {
    CHECK(throws_code([] { (void)ui::selector(std::nullopt, false, std::nullopt, std::nullopt); },
                      ErrorCode::InvalidArgument));
    CHECK(throws([] { (void)ui::selector(" ", false, std::nullopt, std::nullopt); },
                 ErrorCode::InvalidArgument, "name must not be empty"));
    CHECK(throws_code(
        [] { (void)ui::selector(std::string(513, 'x'), false, std::nullopt, std::nullopt); },
        ErrorCode::InvalidArgument));
    const UiSelector s = ui::selector("Save", true, "Button", std::nullopt);
    CHECK(s.name_match == NameMatch::Exact);
    CHECK(!s.index);
}

void covered_points_are_refused() {
    CHECK(!error_of([] { ui::require_uncovered(42, 42); }));
    for (const std::optional<std::intptr_t> root : {std::optional<std::intptr_t>{7},
                                                    std::optional<std::intptr_t>{}}) {
        CHECK(throws([&] { ui::require_uncovered(root, 42); }, ErrorCode::InvalidArgument,
                     "element is covered by another window; retry"));
    }
}

void pin_prefers_runtime_id_over_look_alike_fields() {
    UiNode n = cnode(7, "Button", "Save", {});
    n.runtime_id = {42, 9, 3};
    const UiSelector pinned = ui::pin(n);
    CHECK(pinned.runtime_id == (std::optional<std::vector<std::int32_t>>{{42, 9, 3}}));
    CHECK(!pinned.index && !pinned.name);
    UiNode twin = n;
    twin.runtime_id = {42, 9, 4};
    CHECK(ui::pin(twin) != pinned);
    UiNode renamed = n;
    renamed.name = "Save As";
    CHECK(ui::pin(renamed) == pinned);
}

void click_point_requires_a_visible_enabled_element_inside_the_window() {
    const autogui::Rect window{0, 0, 100, 100};
    UiNode n = cnode(1, "Button", "OK", {});
    const autogui::Point p = ui::click_point(n, window);
    CHECK(p.x == 20 && p.y == 15);
    CHECK(error_of([&] { (void)ui::click_point(n, autogui::Rect{50, 50, 10, 10}); }));
    n.offscreen = true;
    CHECK(error_of([&] { (void)ui::click_point(n, window); }));
    n.offscreen = false;
    n.rect = autogui::Rect{0, 0, 0, 0};
    CHECK(error_of([&] { (void)ui::click_point(n, window); }));
    n.rect = autogui::Rect{10, 10, 20, 10};
    n.enabled = false;
    CHECK(throws([&] { (void)ui::click_point(n, window); }, ErrorCode::InvalidArgument,
                 "element is disabled"));
}

void text_and_abort_matching() {
    UiNode edit = cnode(3, "Edit", "Body", {"value"});
    edit.value = "Hello World";
    const std::vector<UiNode> nodes{cnode(1, "Button", "Save", {}), edit,
                                    cnode(4, "Text", "Error: disk full", {})};
    const UiNode* world = ui::text_hit(nodes, "WORLD", std::nullopt);
    CHECK(world != nullptr && world->index == 3);
    const UiNode* save = ui::text_hit(nodes, "save", std::string{"button"});
    CHECK(save != nullptr && save->index == 1);
    CHECK(ui::text_hit(nodes, "save", std::string{"Edit"}) == nullptr);
    const auto hit = ui::abort_hit(nodes, {"missing", "error"});
    CHECK(hit && hit->first == "error" && hit->second->index == 4);
    CHECK(!ui::abort_hit(nodes, {}));
}

void wait_validation() {
    using namespace std::chrono_literals;
    const auto spec = [](std::string text, std::size_t abort, std::chrono::seconds secs) {
        ui::WaitSpec s;
        s.text = std::move(text);
        s.abort_on.assign(abort, "x");
        s.timeout = secs;
        return s;
    };
    CHECK(!error_of([&] { ui::validate_wait(spec("ok", 8, 30s)); }));
    CHECK(error_of([&] { ui::validate_wait(spec("", 0, 5s)); }));
    CHECK(error_of([&] { ui::validate_wait(spec("ok", 9, 5s)); }));
    CHECK(error_of([&] { ui::validate_wait(spec("ok", 0, 31s)); }));
}

// ---- wait timing with an injected clock -------------------------------------------

struct FakeTime {
    std::chrono::steady_clock::time_point t{};
    std::vector<uia::Duration> sleeps{};
    ui::WaitClock clock() {
        return ui::WaitClock{[this] { return t; },
                             [this](uia::Duration d) {
                                 sleeps.push_back(d);
                                 t += d;
                             }};
    }
};

UiSnapshot snapshot_of(std::vector<UiNode> nodes, bool truncated = false) {
    return UiSnapshot{std::move(nodes), truncated};
}

void wait_polls_every_200ms_until_present() {
    using namespace std::chrono_literals;
    FakeTime time;
    std::vector<uia::Duration> budgets;
    int polls = 0;
    ui::WaitSpec spec;
    spec.text = "saved";
    spec.timeout = 5s;
    const auto outcome = ui::wait(
        [&](uia::Duration budget) {
            budgets.push_back(budget);
            ++polls;
            return polls < 3 ? snapshot_of({cnode(1, "Text", "Saving...", {})})
                             : snapshot_of({cnode(2, "Text", "All Saved", {})});
        },
        spec, [] {}, time.clock());
    CHECK(outcome.state == "present");
    CHECK(outcome.matched && outcome.matched->index == 2);
    CHECK(!outcome.aborted_on);
    CHECK(outcome.elapsed == 400ms);
    CHECK(polls == 3);
    // Each walk gets the time left; the pause sleeps in 25 ms slices.
    CHECK(budgets.size() == 3 && budgets[0] == 5s && budgets[1] == 4800ms && budgets[2] == 4600ms);
    CHECK(time.sleeps.size() == 16);
    CHECK(std::all_of(time.sleeps.begin(), time.sleeps.end(),
                      [](uia::Duration d) { return d == 25ms; }));
}

void wait_absent_and_abort() {
    using namespace std::chrono_literals;
    FakeTime time;
    ui::WaitSpec gone;
    gone.text = "Loading";
    gone.present = false;
    const auto absent = ui::wait(
        [&](uia::Duration) { return snapshot_of({cnode(1, "Text", "Done", {})}, true); }, gone,
        [] {}, time.clock());
    CHECK(absent.state == "absent" && !absent.matched && absent.truncated);
    CHECK(absent.elapsed == 0ms);
    ui::WaitSpec spec;
    spec.text = "Saved";
    spec.abort_on = {"error"};
    const auto aborted = ui::wait(
        [&](uia::Duration) {
            return snapshot_of({cnode(1, "Text", "Saved", {}), cnode(2, "Text", "Error!", {})});
        },
        spec, [] {}, time.clock());
    CHECK(aborted.state == "aborted" && aborted.aborted_on == std::optional<std::string>{"error"});
    CHECK(aborted.matched && aborted.matched->index == 2);
}

void wait_times_out_and_polls_once_at_zero() {
    using namespace std::chrono_literals;
    {
        FakeTime time;
        int polls = 0;
        ui::WaitSpec spec;
        spec.text = "never";
        spec.timeout = 500ms;
        CHECK(throws(
            [&] {
                (void)ui::wait([&](uia::Duration) { ++polls; return snapshot_of({}); }, spec,
                               [] {}, time.clock());
            },
            ErrorCode::Io, "timed out waiting for ui text"));
        // Polls at 0, 200, 400 and 500 ms (the last pause is cut to 100 ms).
        CHECK(polls == 4);
        CHECK(time.t.time_since_epoch() == 500ms);
    }
    {
        FakeTime time;
        std::vector<uia::Duration> budgets;
        ui::WaitSpec spec;
        spec.text = "never";
        spec.timeout = 0s;
        CHECK(throws_code(
            [&] {
                (void)ui::wait(
                    [&](uia::Duration b) {
                        budgets.push_back(b);
                        return snapshot_of({});
                    },
                    spec, [] {}, time.clock());
            },
            ErrorCode::Io));
        CHECK(budgets.size() == 1 && budgets[0] == 1s);
    }
    {
        // A UIA failure after the deadline is a timeout; before it, itself.
        FakeTime time;
        ui::WaitSpec spec;
        spec.text = "x";
        spec.timeout = 100ms;
        CHECK(throws(
            [&] {
                (void)ui::wait(
                    [&](uia::Duration) -> UiSnapshot {
                        time.t += 150ms;
                        throw uia::uia_error("no response within 1.0 s; the app may be hung");
                    },
                    spec, [] {}, time.clock());
            },
            ErrorCode::Io, "timed out waiting for ui text"));
        FakeTime early;
        CHECK(throws_code(
            [&] {
                (void)ui::wait([](uia::Duration) -> UiSnapshot { throw uia::uia_error("boom"); },
                               spec, [] {}, early.clock());
            },
            ErrorCode::Uia));
    }
    {
        // Cancellation is checked between the 25 ms sleep slices.
        FakeTime time;
        int checks = 0;
        ui::WaitSpec spec;
        spec.text = "never";
        CHECK(throws_code(
            [&] {
                (void)ui::wait([](uia::Duration) { return snapshot_of({}); }, spec,
                               [&] {
                                   if (++checks == 4) {
                                       throw Error(ErrorCode::Cancelled, "cancelled");
                                   }
                               },
                               time.clock());
            },
            ErrorCode::Cancelled));
        CHECK(time.t.time_since_epoch() == 50ms);
    }
}

// ---- crates/control/src/mcp/ui.rs --------------------------------------------------

void unconfirmed_actions_ask_to_re_observe() {
    const ToolError sent = report(std::make_exception_ptr(uia::unconfirmed()));
    CHECK(sent.hint.find("re-observe with ui_snapshot") != std::string::npos);
    CHECK(!sent.retryable);
    CHECK(report(std::make_exception_ptr(uia::uia_error("Walk failed")))
              .hint.find("retry once") != std::string::npos);
    CHECK(report(std::make_exception_ptr(ui::timed_out())).code == "timeout");
    CHECK(report(std::make_exception_ptr(uia::ambiguous_element(3))).message ==
          "3 ui elements match; narrow the selector");
}

void element_refs_parse_strictly() {
    CHECK(ui::parse_ref("e3-12") == (ui::ElementRef{3, 12}));
    CHECK(ui::parse_ref("e0-0") == (ui::ElementRef{0, 0}));
    for (const char* bad : {"", "e3", "x3-1", "e-1", "e3-", "e3-1-2", "e+3-1", "e3-+1", "E3-1",
                            " e3-1", "e99999999999999999999-1"}) {
        if (!throws_code([&] { (void)ui::parse_ref(bad); }, ErrorCode::InvalidArgument)) {
            std::printf("  ref %s\n", bad);
            CHECK(false);
        }
    }
}

void stale_or_foreign_refs_are_element_not_found() {
    UiSelector pinned;
    pinned.index = 4;
    pinned.name = "Save";
    pinned.name_match = NameMatch::Exact;
    pinned.role = "Button";
    UiState state;
    state.generation = 2;
    state.refs = ui::Refs{2, "w1-0", {{4, pinned}}};
    CHECK(state.selector("w1-0", ui::ElementRef{2, 4}) == pinned);
    struct Case {
        const char* target;
        std::uint64_t generation;
        std::size_t index;
    };
    for (const Case c : {Case{"w1-0", 1, 4}, Case{"w1-0", 3, 4}, Case{"w1-1", 2, 4},
                         Case{"w1-0", 2, 5}}) {
        CHECK(throws_code([&] { (void)state.selector(c.target, ui::ElementRef{c.generation, c.index}); },
                          ErrorCode::ElementNotFound));
    }
    CHECK(throws_code([] { (void)UiState{}.selector("w1-0", ui::ElementRef{1, 0}); },
                      ErrorCode::ElementNotFound));
    UiSelector fields;
    fields.role = "Edit";
    CHECK(UiState{}.selector("w9-9", fields) == fields);
    CHECK(report(std::make_exception_ptr(uia::element_not_found())).code == "element_not_found");
}

void element_ref_is_issued_only_for_the_same_element() {
    UiNode n;
    n.index = 4;
    n.depth = 1;
    n.role = "Button";
    n.name = "Save";
    n.rect = autogui::Rect{0, 0, 1, 1};
    n.enabled = true;
    UiState state;
    state.generation = 7;
    state.refs = ui::Refs{7, "w1-0", {{4, ui::pin(n)}}};
    CHECK(state.element_ref("w1-0", n) == std::optional<std::string>{"e7-4"});
    CHECK(!state.element_ref("w2-0", n));
    n.name = "Save As";
    CHECK(!state.element_ref("w1-0", n));
}

void choice_validation() {
    const auto fields = [](std::optional<std::string> name, std::optional<std::string> how) {
        return ui::choice(std::nullopt, std::move(name), how, std::nullopt, std::nullopt);
    };
    CHECK(throws_code([&] { (void)fields(std::nullopt, std::nullopt); }, ErrorCode::InvalidArgument));
    CHECK(throws([&] { (void)fields("x", "regex"); }, ErrorCode::InvalidArgument,
                 "name_match must be exact|contains"));
    const ui::Choice exact = fields("Save", "exact");
    CHECK(std::holds_alternative<UiSelector>(exact) &&
          std::get<UiSelector>(exact).name_match == NameMatch::Exact);
    const ui::Choice ref = ui::choice("e1-2", std::nullopt, std::nullopt, std::nullopt, std::nullopt);
    CHECK(std::holds_alternative<ui::ElementRef>(ref) &&
          std::get<ui::ElementRef>(ref) == (ui::ElementRef{1, 2}));
    CHECK(throws([] { (void)ui::choice("e1-2", "Save", std::nullopt, std::nullopt, std::nullopt); },
                 ErrorCode::InvalidArgument, "use element or name/role/automation_id, not both"));
}

void tree_lines_get_ref_prefixes() {
    CHECK(ui::with_refs("[0] Window \"A\" (0,0,1,1)\n  [3] Button \"[x]\" (0,0,1,1)\n... truncated "
                        "after 2 nodes\n",
                        5) ==
          "[e5-0] Window \"A\" (0,0,1,1)\n  [e5-3] Button \"[x]\" (0,0,1,1)\n... truncated after "
          "2 nodes\n");
    CHECK(ui::with_refs("", 1).empty());
}

void invalid_arguments_fail_before_any_backend(autogui::AutoGui& gui,
                                               autogui::stop::StopLatch& stop) {
    const json too_long = std::string(20001, 'x');
    const std::vector<std::pair<std::string, json>> cases{
        {"ui_snapshot", {{"target", "w1-0"}, {"extra", true}}},
        {"ui_snapshot", json::object()},
        {"ui_snapshot", {{"target", "w1-0"}, {"max_nodes", 0}}},
        {"ui_snapshot", {{"target", "w1-0"}, {"max_nodes", 501}}},
        {"ui_snapshot", {{"target", "w1-0"}, {"max_depth", 0}}},
        {"ui_snapshot", {{"target", "w1-0"}, {"max_depth", 31}}},
        {"ui_snapshot", {{"target", "w1-0"}, {"role", " "}}},
        {"ui_click", {{"target", "w1-0"}}},
        {"ui_click", {{"target", "w1-0"}, {"element", "bogus"}}},
        {"ui_click", {{"target", "w1-0"}, {"element", "e1-1"}, {"role", "Button"}}},
        {"ui_click", {{"target", "w1-0"}, {"name", "Save"}, {"action", "press"}}},
        {"ui_click", {{"target", "w1-0"}, {"name", "Save"}, {"name_match", "glob"}}},
        {"ui_click", {{"target", "w1-0"}, {"name", ""}}},
        {"ui_set_value", {{"target", "w1-0"}, {"name", "Body"}}},
        {"ui_set_value", {{"target", "w1-0"}, {"name", "Body"}, {"text", too_long}}},
        {"ui_wait", {{"target", "w1-0"}}},
        {"ui_wait", {{"target", "w1-0"}, {"text", ""}}},
        {"ui_wait", {{"target", "w1-0"}, {"text", "x"}, {"state", "gone"}}},
        {"ui_wait", {{"target", "w1-0"}, {"text", "x"}, {"timeout", 31}}},
        {"ui_wait",
         {{"target", "w1-0"},
          {"text", "x"},
          {"abort_on", {"a", "b", "c", "d", "e", "f", "g", "h", "i"}}}},
        {"ui_wait", {{"target", "w1-0"}, {"text", "x"}, {"abort_on", {""}}}},
        // Valid arguments, but the target was never listed in this session.
        {"ui_snapshot", {{"target", "w1-0"}}},
        {"ui_click", {{"target", "w1-0"}, {"element", "e1-0"}}},
        {"ui_set_value", {{"target", "w1-0"}, {"automation_id", "Body"}, {"text", "hi"}}},
        {"ui_wait", {{"target", "w1-0"}, {"text", "Saved"}, {"state", "absent"}}},
    };
    for (const auto& [name, args] : cases) {
        Session session{gui, stop};
        try {
            (void)call_ui(session, name, args, {});
            std::printf("  no error: %s %s\n", name.c_str(), args.dump().c_str());
            CHECK(false);
        } catch (...) {
            const ToolError e = report(std::current_exception());
            if (e.code != "invalid_argument") {
                std::printf("  %s %s -> %s: %s\n", name.c_str(), args.dump().c_str(),
                            e.code.c_str(), e.message.c_str());
                CHECK(false);
            }
        }
        if (ui_state(session).automation) {
            std::printf("  %s started UI Automation\n", name.c_str());
            CHECK(false);
        }
    }
}

void serde_style_argument_errors(autogui::AutoGui& gui, autogui::stop::StopLatch& stop) {
    Session session{gui, stop};
    const auto message = [&](const char* name, const json& args) {
        return bad_args([&] { (void)call_ui(session, name, args, {}); });
    };
    CHECK(message("ui_snapshot", {{"target", "w1-0"}, {"extra", true}}) ==
          "invalid tool arguments: unknown field `extra`, expected one of `target`, `query`, "
          "`role`, `max_nodes`, `max_depth`");
    CHECK(message("ui_snapshot", json::object()) == "invalid tool arguments: missing field `target`");
    CHECK(message("ui_snapshot", {{"target", 5}}) ==
          "invalid tool arguments: invalid type: integer `5`, expected a string");
    CHECK(message("ui_snapshot", {{"target", "w1-0"}, {"max_nodes", -1}}) ==
          "invalid tool arguments: invalid value: integer `-1`, expected usize");
    CHECK(message("ui_snapshot", {{"target", "w1-0"}, {"max_nodes", 1.5}}) ==
          "invalid tool arguments: invalid type: floating point `1.5`, expected usize");
    CHECK(message("ui_wait", {{"target", "w1-0"}, {"text", "x"}, {"abort_on", "a"}}) ==
          "invalid tool arguments: invalid type: string \"a\", expected a sequence");
    CHECK(message("ui_wait", {{"target", "w1-0"}, {"text", "x"}, {"timeout", "5"}}) ==
          "invalid tool arguments: invalid type: string \"5\", expected f64");
    CHECK(message("ui_set_value", {{"target", "w1-0"}, {"name", "Body"}}) ==
          "invalid tool arguments: missing field `text`");
    CHECK(message("ui_click", json::array()) ==
          "invalid tool arguments: invalid type: sequence, expected struct Click");
    // null is accepted for optional fields (serde Option).
    CHECK(throws([&] { (void)call_ui(session, "ui_snapshot", {{"target", "w1-0"}, {"query", nullptr}}, {}); },
                 ErrorCode::InvalidArgument, "unknown/stale target; call windows_list again"));
    CHECK(throws([&] { (void)call_ui(session, "ui_frob", json::object(), {}); },
                 ErrorCode::InvalidArgument, "unknown tool"));
}

// ---- read-only live probe ------------------------------------------------------------

void live_snapshot_of_the_taskbar(autogui::AutoGui& gui, autogui::stop::StopLatch& stop) {
    const HWND tray = FindWindowW(L"Shell_TrayWnd", nullptr);
    if (tray == nullptr) {
        std::puts("SKIP live probe: no taskbar window");
        return;
    }
    DWORD pid = 0;
    const DWORD tid = GetWindowThreadProcessId(tray, &pid);
    Session session{gui, stop};
    const auto listed = session.register_windows(
        {autogui::Window(reinterpret_cast<std::intptr_t>(tray), pid, tid)}, {});
    const std::string target = listed.at(0).at("target").get<std::string>();
    try {
        const ToolResult first =
            call_ui(session, "ui_snapshot", {{"target", target}, {"max_nodes", 20}}, {});
        const json& data = first.data;
        CHECK(data.at("count").get<std::size_t>() >= 1);
        CHECK(data.at("nodes").size() == data.at("count").get<std::size_t>());
        CHECK(data.at("nodes")[0].at("element") == "e1-0");
        CHECK(data.at("tree").get<std::string>().rfind("[e1-0] ", 0) == 0);
        CHECK(data.at("coordinates") == "windows desktop physical pixels");
        CHECK(!first.png_base64);
        std::printf("live: %zu nodes, truncated=%d, transaction timeout %ld ms\n",
                    data.at("count").get<std::size_t>(), data.at("truncated").get<bool>() ? 1 : 0,
                    static_cast<long>(
                        ui_state(session).automation->transaction_timeout_ms().value_or(0)));
        // A new snapshot invalidates the old refs.
        const ToolResult second =
            call_ui(session, "ui_snapshot", {{"target", target}, {"max_nodes", 20}}, {});
        CHECK(second.data.at("nodes")[0].at("element") == "e2-0");
        CHECK(throws_code([&] { (void)ui_state(session).selector(target, ui::ElementRef{1, 0}); },
                          ErrorCode::ElementNotFound));
        CHECK(!error_of([&] { (void)ui_state(session).selector(target, ui::ElementRef{2, 0}); }));
        // ui_wait finds a name from the snapshot; a made-up text is absent.
        std::string named;
        for (const json& n : second.data.at("nodes")) {
            if (!n.at("name").get<std::string>().empty()) {
                named = n.at("name").get<std::string>();
                break;
            }
        }
        if (!named.empty()) {
            const ToolResult present = call_ui(
                session, "ui_wait", {{"target", target}, {"text", named}, {"timeout", 2}}, {});
            CHECK(present.data.at("state") == "present");
            CHECK(present.data.at("matched").at("name") == named);
        }
        const ToolResult absent = call_ui(
            session, "ui_wait",
            {{"target", target}, {"text", "zz-no-such-ui-text-7f3a"}, {"state", "absent"}, {"timeout", 0}},
            {});
        CHECK(absent.data.at("state") == "absent");
        CHECK(absent.data.at("matched").is_null() && absent.data.at("aborted_on").is_null());
    } catch (const std::exception& e) {
        std::printf("  live probe error: %s\n", e.what());
        CHECK(false);
    }
}

} // namespace

int main() {
    select_exact_and_case_insensitive();
    select_contains_prefers_a_single_exact_name();
    select_by_role_automation_id_and_index();
    runtime_id_pins_against_look_alike_siblings();
    empty_selector_is_invalid();
    to_text_renders_one_line_per_node();
    to_text_notes_truncation_and_clips_long_text();
    password_values_are_never_visible();
    filters_keep_walk_indexes_and_cap();
    tree_order_is_depth_first_and_keeps_indexes();
    limits();
    roles_and_pattern_requirements();
    clip_and_cap();
    com_errors_map_to_typed_errors();
    token_lets_only_one_side_win();
    timeouts_after_an_action_are_unconfirmed();
    worker_runs_times_out_and_respawns();
    worker_cancellation();
    auto_prefers_patterns_in_order();
    pin_matches_only_the_same_element();
    selector_validation();
    covered_points_are_refused();
    pin_prefers_runtime_id_over_look_alike_fields();
    click_point_requires_a_visible_enabled_element_inside_the_window();
    text_and_abort_matching();
    wait_validation();
    wait_polls_every_200ms_until_present();
    wait_absent_and_abort();
    wait_times_out_and_polls_once_at_zero();
    unconfirmed_actions_ask_to_re_observe();
    element_refs_parse_strictly();
    stale_or_foreign_refs_are_element_not_found();
    element_ref_is_issued_only_for_the_same_element();
    choice_validation();
    tree_lines_get_ref_prefixes();
    autogui::AutoGui gui;
    autogui::stop::StopLatch stop;
    invalid_arguments_fail_before_any_backend(gui, stop);
    serde_style_argument_errors(gui, stop);
    live_snapshot_of_the_taskbar(gui, stop);
    if (failures != 0) {
        std::printf("%d check(s) failed\n", failures);
        return 1;
    }
    std::puts("ui_test: all checks passed");
    return 0;
}
