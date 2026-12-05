// ui_snapshot, ui_click, ui_set_value, ui_wait. Port of rsautogui
// crates/control/src/mcp/ui.rs and crates/control/src/commands/ui.rs
// (commit 3e52013).
#include "ui_state.hpp"

#include <autogui/dpi.hpp>
#include <autogui/gui.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <span>
#include <stdexcept>
#include <thread>

namespace cppautogui::native::parity {

using autogui::Error;
using autogui::ErrorCode;
using uia::UiAction;
using uia::UiNode;
using uia::UiSelector;

namespace ui {

// ---- commands/ui.rs ----------------------------------------------------------

std::string_view Method::name() const noexcept {
    if (click) {
        return "click";
    }
    switch (action) {
    case UiAction::Invoke:
        return "invoke";
    case UiAction::Toggle:
        return "toggle";
    case UiAction::Select:
        return "select";
    case UiAction::Expand:
        return "expand";
    case UiAction::Collapse:
        return "collapse";
    case UiAction::Focus:
        return "focus";
    }
    return "click";
}

ClickAction parse_action(const std::optional<std::string>& action) {
    const std::string_view text = action ? std::string_view{*action} : "auto";
    if (text == "auto") {
        return {ClickKind::Auto, UiAction::Invoke};
    }
    if (text == "click") {
        return {ClickKind::Click, UiAction::Invoke};
    }
    static constexpr std::array<std::pair<std::string_view, UiAction>, 6> kPatterns{{
        {"invoke", UiAction::Invoke},
        {"toggle", UiAction::Toggle},
        {"select", UiAction::Select},
        {"expand", UiAction::Expand},
        {"collapse", UiAction::Collapse},
        {"focus", UiAction::Focus},
    }};
    for (const auto& [name, value] : kPatterns) {
        if (text == name) {
            return {ClickKind::Pattern, value};
        }
    }
    throw uia::invalid_argument("action must be auto|invoke|click|toggle|select|expand|collapse|focus");
}

Method method(const UiNode& node, ClickAction action) {
    switch (action.kind) {
    case ClickKind::Click:
        return {true, UiAction::Invoke};
    case ClickKind::Pattern:
        return {false, action.action};
    case ClickKind::Auto:
        break;
    }
    static constexpr std::array<std::pair<std::string_view, UiAction>, 4> kOrder{{
        {uia::kPatternInvoke, UiAction::Invoke},
        {uia::kPatternToggle, UiAction::Toggle},
        {uia::kPatternSelect, UiAction::Select},
        {uia::kPatternExpand, UiAction::Expand},
    }};
    for (const auto& [pattern, value] : kOrder) {
        if (std::find(node.patterns.begin(), node.patterns.end(), pattern) != node.patterns.end()) {
            return {false, value};
        }
    }
    return {true, UiAction::Invoke};
}

UiSelector pin(const UiNode& node) {
    UiSelector selector;
    if (!node.runtime_id.empty()) {
        selector.runtime_id = node.runtime_id;
        return selector;
    }
    selector.index = node.index;
    selector.name = node.name;
    selector.name_match = uia::NameMatch::Exact;
    selector.role = node.role;
    if (!node.automation_id.empty()) {
        selector.automation_id = node.automation_id;
    }
    return selector;
}

namespace {

// Rust `text.trim().is_empty()`: only Unicode White_Space characters.
bool blank(std::string_view text) {
    const std::u16string wide = uia::to_utf16(text);
    return std::all_of(wide.begin(), wide.end(), [](char16_t c) {
        return (c >= 0x09 && c <= 0x0D) || c == 0x20 || c == 0x85 || c == 0xA0 || c == 0x1680 ||
               (c >= 0x2000 && c <= 0x200A) || c == 0x2028 || c == 0x2029 || c == 0x202F ||
               c == 0x205F || c == 0x3000;
    });
}

std::optional<std::string> clean(std::optional<std::string> field, const char* what) {
    if (field && blank(*field)) {
        throw uia::invalid_argument(what);
    }
    if (field && uia::char_count(*field) > 512) {
        throw uia::invalid_argument("selector fields must be at most 512 characters");
    }
    return field;
}

} // namespace

UiSelector selector(std::optional<std::string> name, bool exact, std::optional<std::string> role,
                    std::optional<std::string> automation_id) {
    UiSelector s;
    s.name = clean(std::move(name), "name must not be empty");
    s.name_match = exact ? uia::NameMatch::Exact : uia::NameMatch::Contains;
    s.role = clean(std::move(role), "role must not be empty");
    s.automation_id = clean(std::move(automation_id), "automation_id must not be empty");
    if (!s.name && !s.role && !s.automation_id) {
        throw uia::invalid_argument("give an element ref, name, role or automation_id");
    }
    return s;
}

autogui::Point click_point(const UiNode& node, autogui::Rect bounds) {
    if (!node.enabled) {
        throw uia::invalid_argument("element is disabled");
    }
    const autogui::Rect rect = node.rect;
    if (node.offscreen || rect.width <= 0 || rect.height <= 0) {
        throw uia::invalid_argument(
            "element has no on-screen rectangle; use a pattern action or scroll it into view");
    }
    const autogui::Point point = autogui::center(rect);
    if (point.x < bounds.left || point.y < bounds.top || point.x >= bounds.right() ||
        point.y >= bounds.bottom()) {
        throw uia::invalid_argument("element centre is outside the window's visible part of the "
                                    "primary screen; scroll it into view and retry");
    }
    return point;
}

void require_uncovered(std::optional<std::intptr_t> root_at_point, std::intptr_t target) {
    if (root_at_point != target) {
        throw uia::invalid_argument("element is covered by another window; retry");
    }
}

json rect_json(autogui::Rect rect) {
    return json{{"left", rect.left}, {"top", rect.top}, {"width", rect.width}, {"height", rect.height}};
}

namespace {

json optional_json(const std::optional<std::string>& value) {
    return value ? json(*value) : json(nullptr);
}

bool has_text(const UiNode& node, std::string_view needle) {
    return uia::fold(node.name).find(needle) != std::string::npos ||
           (node.value && uia::fold(*node.value).find(needle) != std::string::npos);
}

} // namespace

json node_json(const UiNode& node, const std::optional<std::string>& element) {
    return json{
        {"element", optional_json(element)},
        {"index", node.index},
        {"depth", node.depth},
        {"role", node.role},
        {"name", node.name},
        {"automation_id", node.automation_id},
        {"rect", rect_json(node.rect)},
        {"enabled", node.enabled},
        {"focused", node.focused},
        {"offscreen", node.offscreen},
        {"patterns", node.patterns},
        {"value", optional_json(node.value)},
    };
}

const UiNode* text_hit(const std::vector<UiNode>& nodes, std::string_view text,
                       const std::optional<std::string>& role) {
    const std::string needle = uia::fold(text);
    for (const UiNode& node : nodes) {
        if ((!role || uia::role_eq(node.role, *role)) && has_text(node, needle)) {
            return &node;
        }
    }
    return nullptr;
}

std::optional<std::pair<std::string, const UiNode*>>
abort_hit(const std::vector<UiNode>& nodes, const std::vector<std::string>& abort_on) {
    for (const std::string& word : abort_on) {
        if (const UiNode* node = text_hit(nodes, word, std::nullopt)) {
            return std::pair{word, node};
        }
    }
    return std::nullopt;
}

void validate_wait(const WaitSpec& spec) {
    if (blank(spec.text) || uia::char_count(spec.text) > 512) {
        throw uia::invalid_argument("text must be 1..512 characters");
    }
    if (spec.role && blank(*spec.role)) {
        throw uia::invalid_argument("role must not be empty");
    }
    if (spec.abort_on.size() > 8 ||
        std::any_of(spec.abort_on.begin(), spec.abort_on.end(), [](const std::string& a) {
            return blank(a) || uia::char_count(a) > 512;
        })) {
        throw uia::invalid_argument("abort_on takes at most 8 non-empty strings");
    }
    if (spec.timeout > std::chrono::seconds{30}) {
        throw uia::invalid_argument("timeout must be 0..30 seconds");
    }
}

Error timed_out() { return Error(ErrorCode::Io, "timed out waiting for ui text"); }

WaitClock WaitClock::real() {
    return WaitClock{[] { return std::chrono::steady_clock::now(); },
                     [](uia::Duration d) { std::this_thread::sleep_for(d); }};
}

namespace {

// Sleeps up to `duration` in short slices, checking cancellation.
void pause(uia::Duration duration, const uia::Check& check, const WaitClock& clock) {
    const auto end = clock.now() + duration;
    for (;;) {
        check();
        const auto left = end - clock.now();
        if (left <= uia::Duration::zero()) {
            return;
        }
        clock.sleep(std::min<uia::Duration>(left, kPauseSlice));
    }
}

} // namespace

WaitOutcome wait(const SnapshotFn& snapshot, const WaitSpec& spec, const uia::Check& check,
                 const WaitClock& clock) {
    validate_wait(spec);
    const auto start = clock.now();
    const auto elapsed = [&] {
        return std::chrono::duration_cast<uia::Duration>(clock.now() - start);
    };
    for (;;) {
        check();
        // Each walk gets only the time left (at least kMinPollBudget), so a
        // slow app cannot stretch the wait past its timeout.
        const uia::Duration left = std::max(spec.timeout - elapsed(), uia::Duration::zero());
        const uia::Duration budget = std::max(left, kMinPollBudget);
        uia::UiSnapshot walked;
        try {
            walked = snapshot(budget);
        } catch (const Error& error) {
            if (error.code() == ErrorCode::Uia && elapsed() >= spec.timeout) {
                throw timed_out();
            }
            throw;
        }
        const auto outcome = [&](const char* state, const UiNode* matched,
                                 std::optional<std::string> aborted_on) {
            WaitOutcome o;
            o.state = state;
            if (matched != nullptr) {
                o.matched = *matched;
            }
            o.aborted_on = std::move(aborted_on);
            o.elapsed = elapsed();
            o.truncated = walked.truncated;
            return o;
        };
        if (auto hit = abort_hit(walked.nodes, spec.abort_on)) {
            return outcome("aborted", hit->second, std::move(hit->first));
        }
        const UiNode* hit = text_hit(walked.nodes, spec.text, spec.role);
        if (spec.present && hit != nullptr) {
            return outcome("present", hit, std::nullopt);
        }
        if (!spec.present && hit == nullptr) {
            return outcome("absent", nullptr, std::nullopt);
        }
        const uia::Duration spent = elapsed();
        if (spent >= spec.timeout) {
            throw timed_out();
        }
        pause(std::min(kWaitPoll, spec.timeout - spent), check, clock);
    }
}

// ---- mcp/ui.rs -------------------------------------------------------------------

std::string element_ref(std::uint64_t generation, std::size_t index) {
    return "e" + std::to_string(generation) + "-" + std::to_string(index);
}

ElementRef parse_ref(std::string_view element) {
    const auto bad = [] {
        return uia::invalid_argument(
            "element must be an e<generation>-<index> ref from the latest ui_snapshot");
    };
    const auto digits = [](std::string_view s) {
        return !s.empty() && s.size() <= 19 &&
               std::all_of(s.begin(), s.end(), [](char c) { return c >= '0' && c <= '9'; });
    };
    if (element.empty() || element.front() != 'e') {
        throw bad();
    }
    const std::string_view rest = element.substr(1);
    const std::size_t dash = rest.find('-');
    if (dash == std::string_view::npos) {
        throw bad();
    }
    const std::string_view generation = rest.substr(0, dash);
    const std::string_view index = rest.substr(dash + 1);
    if (!digits(generation) || !digits(index)) {
        throw bad();
    }
    // At most 19 decimal digits always fit in 64 bits.
    const auto parse = [](std::string_view s) {
        std::uint64_t value = 0;
        for (const char c : s) {
            value = value * 10 + static_cast<std::uint64_t>(c - '0');
        }
        return value;
    };
    return ElementRef{parse(generation), static_cast<std::size_t>(parse(index))};
}

Choice choice(std::optional<std::string> element, std::optional<std::string> name,
              const std::optional<std::string>& name_match, std::optional<std::string> role,
              std::optional<std::string> automation_id) {
    bool exact = false;
    if (name_match && *name_match == "exact") {
        exact = true;
    } else if (name_match && *name_match != "contains") {
        throw uia::invalid_argument("name_match must be exact|contains");
    }
    if (element) {
        if (name || name_match || role || automation_id) {
            throw uia::invalid_argument("use element or name/role/automation_id, not both");
        }
        return parse_ref(*element);
    }
    return selector(std::move(name), exact, std::move(role), std::move(automation_id));
}

std::string with_refs(std::string_view tree, std::uint64_t generation) {
    std::string out;
    out.reserve(tree.size() + tree.size() / 8);
    const std::string prefix = "[e" + std::to_string(generation) + "-";
    std::size_t start = 0;
    while (start < tree.size()) {
        std::size_t end = tree.find('\n', start);
        const std::size_t next = end == std::string_view::npos ? tree.size() : end + 1;
        if (end == std::string_view::npos) {
            end = tree.size();
        }
        std::string_view line = tree.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') {
            line.remove_suffix(1); // Rust str::lines() strips "\r\n"
        }
        const std::size_t body_at = std::min(line.find_first_not_of(' '), line.size());
        const std::string_view body = line.substr(body_at);
        if (body.size() >= 2 && body[0] == '[' && body[1] >= '0' && body[1] <= '9') {
            out.append(line.substr(0, body_at));
            out += prefix;
            out.append(body.substr(1));
        } else {
            out.append(line);
        }
        out.push_back('\n');
        start = next;
    }
    return out;
}

} // namespace ui

// ---- UiState ----------------------------------------------------------------------

UiSelector UiState::selector(const std::string& target, const ui::Choice& choice) const {
    if (const auto* fields = std::get_if<UiSelector>(&choice)) {
        return *fields;
    }
    const auto& ref = std::get<ui::ElementRef>(choice);
    if (refs && refs->generation == ref.generation && refs->target == target) {
        if (const auto found = refs->nodes.find(ref.index); found != refs->nodes.end()) {
            return found->second;
        }
    }
    throw uia::element_not_found();
}

std::optional<std::string> UiState::element_ref(const std::string& target, const UiNode& node) const {
    if (!refs || refs->target != target) {
        return std::nullopt;
    }
    const auto found = refs->nodes.find(node.index);
    if (found == refs->nodes.end() || found->second != ui::pin(node)) {
        return std::nullopt;
    }
    return ui::element_ref(refs->generation, node.index);
}

// ---- argument decoding (serde deny_unknown_fields) -------------------------------

namespace {

enum class Kind { String, Usize, F64, Strings };

struct Field {
    std::string_view name;
    Kind kind;
    bool required;
};

[[noreturn]] void bad_arguments(const std::string& detail) {
    throw std::invalid_argument("invalid tool arguments: " + detail);
}

// serde's de::Unexpected text for a JSON value.
std::string unexpected(const json& value) {
    switch (value.type()) {
    case json::value_t::null:
        return "null";
    case json::value_t::boolean:
        return std::string{"boolean `"} + (value.get<bool>() ? "true" : "false") + "`";
    case json::value_t::number_integer:
    case json::value_t::number_unsigned:
        return "integer `" + value.dump() + "`";
    case json::value_t::number_float:
        return "floating point `" + value.dump() + "`";
    case json::value_t::string:
        return "string " + value.dump();
    case json::value_t::array:
        return "sequence";
    case json::value_t::object:
        return "map";
    default:
        return "unknown";
    }
}

std::string_view expected(Kind kind) {
    switch (kind) {
    case Kind::String:
        return "a string";
    case Kind::Usize:
        return "usize";
    case Kind::F64:
        return "f64";
    case Kind::Strings:
        return "a sequence";
    }
    return "a value";
}

[[noreturn]] void invalid_type(const json& value, std::string_view what) {
    bad_arguments("invalid type: " + unexpected(value) + ", expected " + std::string{what});
}

void check_value(const json& value, const Field& field) {
    if (value.is_null() && !field.required) {
        return; // Option<T>: null is None
    }
    switch (field.kind) {
    case Kind::String:
        if (!value.is_string()) {
            invalid_type(value, expected(field.kind));
        }
        return;
    case Kind::Usize:
        // nlohmann keeps integers built in C++ as signed even when >= 0.
        if (value.is_number_unsigned() ||
            (value.is_number_integer() && value.get<std::int64_t>() >= 0)) {
            return;
        }
        if (value.is_number_integer()) {
            bad_arguments("invalid value: " + unexpected(value) + ", expected usize");
        }
        invalid_type(value, expected(field.kind));
    case Kind::F64:
        if (!value.is_number()) {
            invalid_type(value, expected(field.kind));
        }
        return;
    case Kind::Strings:
        if (!value.is_array()) {
            invalid_type(value, expected(field.kind));
        }
        for (const json& item : value) {
            if (!item.is_string()) {
                invalid_type(item, "a string");
            }
        }
        return;
    }
}

// Validates `args` against `fields` like serde with deny_unknown_fields:
// keys are visited in sorted order, then missing required fields reported.
void decode(const json& args, std::string_view type_name, std::span<const Field> fields) {
    if (!args.is_object()) {
        invalid_type(args, "struct " + std::string{type_name});
    }
    for (const auto& [key, value] : args.items()) {
        const auto field = std::find_if(fields.begin(), fields.end(),
                                        [&](const Field& f) { return f.name == key; });
        if (field == fields.end()) {
            std::string list;
            for (std::size_t i = 0; i < fields.size(); ++i) {
                list += (i == 0 ? "`" : ", `") + std::string{fields[i].name} + "`";
            }
            const std::string head = fields.size() == 1 ? "expected " : "expected one of ";
            bad_arguments("unknown field `" + key + "`, " + head + list);
        }
        check_value(value, *field);
    }
    for (const Field& field : fields) {
        if (field.required && !args.contains(field.name)) {
            bad_arguments("missing field `" + std::string{field.name} + "`");
        }
    }
}

std::optional<std::string> get_string(const json& args, std::string_view key) {
    const auto found = args.find(key);
    if (found == args.end() || found->is_null()) {
        return std::nullopt;
    }
    return found->get<std::string>();
}

std::optional<std::size_t> get_usize(const json& args, std::string_view key) {
    const auto found = args.find(key);
    if (found == args.end() || found->is_null()) {
        return std::nullopt;
    }
    // check_value() already rejected negative and non-integer values.
    return static_cast<std::size_t>(found->get<std::uint64_t>());
}

std::optional<double> get_f64(const json& args, std::string_view key) {
    const auto found = args.find(key);
    if (found == args.end() || found->is_null()) {
        return std::nullopt;
    }
    return found->get<double>();
}

std::optional<std::vector<std::string>> get_strings(const json& args, std::string_view key) {
    const auto found = args.find(key);
    if (found == args.end() || found->is_null()) {
        return std::nullopt;
    }
    return found->get<std::vector<std::string>>();
}

constexpr std::array<Field, 5> kSnapshotFields{{
    {"target", Kind::String, true},
    {"query", Kind::String, false},
    {"role", Kind::String, false},
    {"max_nodes", Kind::Usize, false},
    {"max_depth", Kind::Usize, false},
}};

constexpr std::array<Field, 7> kClickFields{{
    {"target", Kind::String, true},
    {"element", Kind::String, false},
    {"name", Kind::String, false},
    {"name_match", Kind::String, false},
    {"role", Kind::String, false},
    {"automation_id", Kind::String, false},
    {"action", Kind::String, false},
}};

constexpr std::array<Field, 7> kSetValueFields{{
    {"target", Kind::String, true},
    {"element", Kind::String, false},
    {"name", Kind::String, false},
    {"name_match", Kind::String, false},
    {"role", Kind::String, false},
    {"automation_id", Kind::String, false},
    {"text", Kind::String, true},
}};

constexpr std::array<Field, 6> kWaitFields{{
    {"target", Kind::String, true},
    {"text", Kind::String, true},
    {"role", Kind::String, false},
    {"state", Kind::String, false},
    {"abort_on", Kind::Strings, false},
    {"timeout", Kind::F64, false},
}};

uia::UiSnapshotOptions snapshot_options(const json& a) {
    const std::size_t max_nodes = get_usize(a, "max_nodes").value_or(150);
    if (max_nodes < 1 || max_nodes > 500) {
        throw uia::invalid_argument("max_nodes must be 1..500");
    }
    const std::size_t max_depth = get_usize(a, "max_depth").value_or(12);
    if (max_depth < 1 || max_depth > 30) {
        throw uia::invalid_argument("max_depth must be 1..30");
    }
    std::optional<std::string> query = get_string(a, "query");
    if (query && uia::char_count(*query) > 256) {
        throw uia::invalid_argument("query must be at most 256 characters");
    }
    std::optional<std::string> role = get_string(a, "role");
    if (role && (ui::blank(*role) || uia::char_count(*role) > 64)) {
        throw uia::invalid_argument("role must be 1..64 characters");
    }
    uia::UiSnapshotOptions options;
    options.query = query && !query->empty() ? std::move(query) : std::nullopt;
    options.role = std::move(role);
    options.max_nodes = max_nodes;
    options.max_depth = max_depth;
    return options;
}

ui::WaitSpec wait_spec(const json& a) {
    const std::string state = get_string(a, "state").value_or("present");
    bool present = true;
    if (state == "absent") {
        present = false;
    } else if (state != "present") {
        throw uia::invalid_argument("state must be present|absent");
    }
    const double timeout = get_f64(a, "timeout").value_or(5.0);
    if (!std::isfinite(timeout) || timeout < 0.0 || timeout > 30.0) {
        throw uia::invalid_argument("timeout must be 0..30 seconds");
    }
    ui::WaitSpec spec;
    spec.text = a.at("text").get<std::string>();
    spec.role = get_string(a, "role");
    spec.present = present;
    spec.abort_on = get_strings(a, "abort_on").value_or(std::vector<std::string>{});
    spec.timeout = std::chrono::duration_cast<uia::Duration>(std::chrono::duration<double>(timeout));
    ui::validate_wait(spec);
    return spec;
}

// The session's client, created on first use.
uia::UiAutomation& automation(UiState& state) {
    if (!state.automation) {
        state.automation = std::make_unique<uia::UiAutomation>();
    }
    return *state.automation;
}

// cli::active: the target must be foreground and not minimized.
void active(const autogui::Window& window) {
    if (!window.is_active() || window.is_minimized()) {
        throw Error(ErrorCode::PermissionDenied, "target window lost foreground focus");
    }
}

std::optional<autogui::Rect> intersect(autogui::Rect a, autogui::Rect b) {
    const std::int32_t left = std::max(a.left, b.left);
    const std::int32_t top = std::max(a.top, b.top);
    const std::int32_t right = std::min(a.right(), b.right());
    const std::int32_t bottom = std::min(a.bottom(), b.bottom());
    if (right <= left || bottom <= top) {
        return std::nullopt;
    }
    return autogui::Rect{left, top, right - left, bottom - top};
}

// cli::screen_region with the primary screen: the window's visible part.
autogui::Rect screen_region(const autogui::AutoGui& gui, const autogui::Window& window) {
    const autogui::Size size = gui.size();
    const auto region = intersect(window.box_rect(), autogui::Rect{0, 0, size.width, size.height});
    if (!region) {
        throw uia::invalid_argument(
            "target window is outside the selected display (default: primary)");
    }
    return *region;
}

// Root (top-level) window under a desktop physical-pixel point.
std::optional<std::intptr_t> root_window_at(autogui::Point point) {
    // Physical pixels for this call only.
    const autogui::DpiGuard dpi;
    const HWND hwnd = WindowFromPoint(POINT{point.x, point.y});
    const HWND root = hwnd == nullptr ? nullptr : GetAncestor(hwnd, GA_ROOT);
    if (root == nullptr) {
        return std::nullopt;
    }
    return reinterpret_cast<std::intptr_t>(root);
}

// Activates `window`, re-resolves `node` (activation can move it) and clicks
// its centre after foreground, primary-screen and hit-test checks. The
// library click keeps the corner fail-safe.
UiNode real_click(Session& session, uia::UiAutomation& ui, const autogui::Window& window,
                  const UiNode& node, const uia::Check& check) {
    session.activate(window, check);
    auto& gui = session.gui();
    active(window);
    UiNode fresh = ui.resolve_within(window, ui::pin(node), ui::kUiTimeout, check);
    // Clip to the primary screen exactly as capture/click_at do.
    const autogui::Rect bounds = screen_region(gui, window);
    const autogui::Point point = ui::click_point(fresh, bounds);
    check();
    active(window);
    ui::require_uncovered(root_window_at(point), window.hwnd());
    gui.move_to(point.x, point.y);
    check();
    active(window);
    gui.click();
    return fresh;
}

uia::Mutation mutation(Session& session) {
    return uia::Mutation{[&session] { session.gui().check_safety(); },
                         session.gui().settings().pause, session.worker_stop_guard()};
}

} // namespace

ToolResult call_ui(Session& session, const std::string& name, const json& args, const Check& check) {
    const uia::Check guarded = [&check] {
        if (check) {
            check();
        }
    };
    UiState& state = ui_state(session);
    if (name == "ui_snapshot") {
        decode(args, "Snapshot", kSnapshotFields);
        const uia::UiSnapshotOptions options = snapshot_options(args);
        const std::string target = args.at("target").get<std::string>();
        const autogui::Window window = session.target(target);
        guarded();
        const uia::UiSnapshot snapshot =
            automation(state).snapshot_within(window, options, ui::kUiTimeout, guarded);
        guarded();
        if (state.generation == std::numeric_limits<std::uint64_t>::max()) {
            throw uia::invalid_argument("restart session");
        }
        const std::uint64_t generation = ++state.generation;
        ui::Refs refs{generation, target, {}};
        json nodes = json::array();
        for (const UiNode& node : snapshot.nodes) {
            refs.nodes.emplace(node.index, ui::pin(node));
            nodes.push_back(ui::node_json(node, ui::element_ref(generation, node.index)));
        }
        state.refs = std::move(refs);
        return ToolResult{json{
            {"target", target},
            {"tree", ui::with_refs(snapshot.to_text(), generation)},
            {"nodes", std::move(nodes)},
            {"truncated", snapshot.truncated},
            {"count", snapshot.nodes.size()},
            {"coordinates", "windows desktop physical pixels"},
            {"note", "Pass element refs (e" + std::to_string(generation) +
                         "-<index>) to ui_click/ui_set_value; a new ui_snapshot or windows_list "
                         "invalidates them. " +
                         std::string{ui::kUntrusted}},
        }};
    }
    if (name == "ui_click") {
        decode(args, "Click", kClickFields);
        const ui::ClickAction action = ui::parse_action(get_string(args, "action"));
        const ui::Choice choice =
            ui::choice(get_string(args, "element"), get_string(args, "name"),
                       get_string(args, "name_match"), get_string(args, "role"),
                       get_string(args, "automation_id"));
        const std::string target = args.at("target").get<std::string>();
        const autogui::Window window = session.target(target);
        const UiSelector selector = state.selector(target, choice);
        guarded();
        uia::UiAutomation& ui = automation(state);
        UiNode node = ui.resolve_within(window, selector, ui::kUiTimeout, guarded);
        const ui::Method method = ui::method(node, action);
        guarded();
        if (method.click) {
            node = real_click(session, ui, window, node, guarded);
        } else {
            node = ui.act_within(window, ui::pin(node), method.action, ui::kUiTimeout, guarded,
                                 mutation(session));
        }
        return ToolResult{json{
            {"element", ui::optional_json(state.element_ref(target, node))},
            {"index", node.index},
            {"role", node.role},
            {"name", node.name},
            {"method", method.name()},
            {"rect", ui::rect_json(node.rect)},
            {"note", "action sent; ui_snapshot, ui_wait or capture to confirm the result"},
        }};
    }
    if (name == "ui_set_value") {
        decode(args, "SetValue", kSetValueFields);
        const std::string text = args.at("text").get<std::string>();
        if (uia::char_count(text) > ui::kMaxSetValueChars) {
            throw uia::invalid_argument("text exceeds 20000 characters");
        }
        const ui::Choice choice =
            ui::choice(get_string(args, "element"), get_string(args, "name"),
                       get_string(args, "name_match"), get_string(args, "role"),
                       get_string(args, "automation_id"));
        const std::string target = args.at("target").get<std::string>();
        const autogui::Window window = session.target(target);
        const UiSelector selector = state.selector(target, choice);
        guarded();
        uia::UiAutomation& ui = automation(state);
        const UiNode node = ui.resolve_within(window, selector, ui::kUiTimeout, guarded);
        guarded();
        const std::string readback = ui.set_value_within(window, ui::pin(node), text,
                                                         ui::kUiTimeout, guarded, mutation(session));
        // Nodes with a ValuePattern but no value are password fields.
        const json matches = node.value ? json(readback == text) : json(nullptr);
        return ToolResult{json{
            {"element", ui::optional_json(state.element_ref(target, node))},
            {"index", node.index},
            {"role", node.role},
            {"name", node.name},
            {"value_matches", matches},
            {"note", matches.is_null() ? "password field: value set but never read back"
                                       : "value set through ValuePattern and read back"},
        }};
    }
    if (name == "ui_wait") {
        decode(args, "Wait", kWaitFields);
        const ui::WaitSpec spec = wait_spec(args);
        const std::string target = args.at("target").get<std::string>();
        const autogui::Window window = session.target(target);
        guarded();
        uia::UiAutomation& ui = automation(state);
        uia::UiSnapshotOptions options;
        options.max_nodes = ui::kWaitNodes;
        options.max_depth = ui::kWaitDepth;
        const ui::WaitOutcome outcome = ui::wait(
            [&](uia::Duration budget) { return ui.snapshot_within(window, options, budget, guarded); },
            spec, guarded, ui::WaitClock::real());
        json matched = nullptr;
        if (outcome.matched) {
            matched = ui::node_json(*outcome.matched, state.element_ref(target, *outcome.matched));
        }
        const auto elapsed_ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(outcome.elapsed).count();
        return ToolResult{json{
            {"state", outcome.state},
            {"matched", std::move(matched)},
            {"aborted_on", outcome.aborted_on ? json(*outcome.aborted_on) : json(nullptr)},
            {"elapsed_ms", static_cast<std::uint64_t>(std::max<long long>(elapsed_ms, 0))},
            {"truncated", outcome.truncated},
            {"note", outcome.truncated && outcome.state == "absent"
                         ? "the tree exceeded the walk limit, so absent covers only the first "
                           "1000 elements"
                         : std::string{ui::kUntrusted}},
        }};
    }
    throw uia::invalid_argument("unknown tool");
}

} // namespace cppautogui::native::parity
