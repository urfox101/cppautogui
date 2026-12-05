// Port of rsautogui src/uia.rs and src/uia_win.rs (commit 3e52013).
#include "uia_client.hpp"

#include <autogui/dpi.hpp>

#include <algorithm>
#include <array>
#include <cstdio>
#include <stdexcept>
#include <thread>
#include <utility>

namespace cppautogui::native::parity::uia {

using autogui::Error;
using autogui::ErrorCode;

// ---- errors ------------------------------------------------------------------

Error invalid_argument(std::string message) {
    return Error(ErrorCode::InvalidArgument, std::move(message));
}

Error element_not_found() { return Error(ErrorCode::ElementNotFound, "ui element not found"); }

Error ambiguous_element(std::size_t count) {
    return Error(ErrorCode::AmbiguousElement,
                 std::to_string(count) + " ui elements match; narrow the selector");
}

Error uia_error(std::string message) { return Error(ErrorCode::Uia, std::move(message)); }

Error unconfirmed() { return uia_error(std::string{kUnconfirmed}); }

namespace {

// The system text for `hr`, trailing whitespace trimmed (windows-rs
// Error::message()); empty when Windows has none.
std::string system_message(long hr) {
    wchar_t* buffer = nullptr;
    const DWORD length = FormatMessageW(
        FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
        nullptr, static_cast<DWORD>(hr), 0, reinterpret_cast<wchar_t*>(&buffer), 0, nullptr);
    std::string text;
    if (length != 0 && buffer != nullptr) {
        text = to_utf8(std::u16string_view{reinterpret_cast<const char16_t*>(buffer), length});
    }
    if (buffer != nullptr) {
        LocalFree(buffer);
    }
    while (!text.empty() && (text.back() == ' ' || text.back() == '\r' || text.back() == '\n' ||
                             text.back() == '\t')) {
        text.pop_back();
    }
    return text;
}

} // namespace

Error com_error(std::string_view context, long hr) {
    switch (hr) {
    case com::kElementNotAvailable:
        return element_not_found();
    case com::kElementNotEnabled:
        return invalid_argument("element is disabled");
    case com::kTimeout:
        return uia_error(std::string{context} + ": the app did not respond in time");
    default:
        break;
    }
    char code[16];
    std::snprintf(code, sizeof code, "0x%08lX", static_cast<unsigned long>(hr) & 0xFFFFFFFFUL);
    return uia_error(std::string{context} + " failed: " + code + " " + system_message(hr));
}

Error action_error(std::string_view context, long hr) {
    if (hr == com::kTimeout) {
        return unconfirmed();
    }
    return com_error(context, hr);
}

// ---- text helpers ----------------------------------------------------------------

namespace {

constexpr char32_t kReplacement = 0xFFFD;

// Decodes one code point at `i` (advancing it); invalid bytes yield U+FFFD.
char32_t next_code_point(std::string_view text, std::size_t& i) {
    const auto byte = [&](std::size_t k) { return static_cast<unsigned char>(text[k]); };
    const unsigned char lead = byte(i);
    std::size_t length = 0;
    char32_t cp = 0;
    if (lead < 0x80) {
        ++i;
        return lead;
    }
    if ((lead & 0xE0) == 0xC0) {
        length = 2;
        cp = lead & 0x1F;
    } else if ((lead & 0xF0) == 0xE0) {
        length = 3;
        cp = lead & 0x0F;
    } else if ((lead & 0xF8) == 0xF0) {
        length = 4;
        cp = lead & 0x07;
    } else {
        ++i;
        return kReplacement;
    }
    if (i + length > text.size()) {
        ++i;
        return kReplacement;
    }
    for (std::size_t k = 1; k < length; ++k) {
        if ((byte(i + k) & 0xC0) != 0x80) {
            ++i;
            return kReplacement;
        }
        cp = (cp << 6) | (byte(i + k) & 0x3F);
    }
    i += length;
    return cp;
}

void append_utf8(std::string& out, char32_t cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

// Rust char::is_control: general category Cc.
bool is_control(char32_t cp) { return cp < 0x20 || (cp >= 0x7F && cp <= 0x9F); }

} // namespace

std::size_t char_count(std::string_view text) {
    std::size_t count = 0;
    for (std::size_t i = 0; i < text.size();) {
        next_code_point(text, i);
        ++count;
    }
    return count;
}

std::string to_utf8(std::u16string_view text) {
    std::string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size(); ++i) {
        const char32_t unit = text[i];
        if (unit >= 0xD800 && unit <= 0xDBFF && i + 1 < text.size() && text[i + 1] >= 0xDC00 &&
            text[i + 1] <= 0xDFFF) {
            append_utf8(out, 0x10000 + ((unit - 0xD800) << 10) + (text[i + 1] - 0xDC00));
            ++i;
        } else if (unit >= 0xD800 && unit <= 0xDFFF) {
            append_utf8(out, kReplacement);
        } else {
            append_utf8(out, unit);
        }
    }
    return out;
}

std::u16string to_utf16(std::string_view text) {
    std::u16string out;
    out.reserve(text.size());
    for (std::size_t i = 0; i < text.size();) {
        const char32_t cp = next_code_point(text, i);
        if (cp >= 0x10000) {
            out.push_back(static_cast<char16_t>(0xD800 + ((cp - 0x10000) >> 10)));
            out.push_back(static_cast<char16_t>(0xDC00 + ((cp - 0x10000) & 0x3FF)));
        } else {
            out.push_back(static_cast<char16_t>(cp));
        }
    }
    return out;
}

std::string fold(std::string_view text) {
    if (std::all_of(text.begin(), text.end(),
                    [](char c) { return static_cast<unsigned char>(c) < 0x80; })) {
        std::string out{text};
        for (char& c : out) {
            if (c >= 'A' && c <= 'Z') {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }
        return out;
    }
    std::u16string wide = to_utf16(text);
    if (wide.empty()) {
        return {};
    }
    std::u16string lower(wide.size() * 2 + 8, u'\0');
    const int length = LCMapStringEx(
        LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, reinterpret_cast<const wchar_t*>(wide.data()),
        static_cast<int>(wide.size()), reinterpret_cast<wchar_t*>(lower.data()),
        static_cast<int>(lower.size()), nullptr, nullptr, 0);
    if (length <= 0) {
        return std::string{text};
    }
    lower.resize(static_cast<std::size_t>(length));
    return to_utf8(lower);
}

std::string clip(std::string_view text, std::size_t max_chars) {
    std::string out;
    std::size_t count = 0;
    for (std::size_t i = 0; i < text.size(); ++count) {
        if (count == max_chars) {
            out += "…";
            break;
        }
        const char32_t cp = next_code_point(text, i);
        switch (cp) {
        case U'\r':
        case U'\n':
        case U'\t':
            out.push_back(' ');
            break;
        case U'"':
            out += "\\\"";
            break;
        case U'\\':
            out += "\\\\";
            break;
        default:
            if (!is_control(cp)) {
                append_utf8(out, cp);
            }
        }
    }
    return out;
}

std::string cap(std::string_view text, std::size_t max_chars) {
    std::size_t i = 0;
    for (std::size_t count = 0; count < max_chars && i < text.size(); ++count) {
        next_code_point(text, i);
    }
    return std::string{text.substr(0, i)};
}

// ---- pure logic --------------------------------------------------------------

std::optional<std::string> visible_value(bool is_password, std::optional<std::string> raw) {
    if (is_password || !raw) {
        return std::nullopt;
    }
    return cap(*raw, kMaxValueChars);
}

std::string_view role_name(std::int32_t control_type) {
    static constexpr std::array<std::string_view, 41> kNames{
        "Button",   "Calendar",  "CheckBox",     "ComboBox",    "Edit",        "Hyperlink",
        "Image",    "ListItem",  "List",         "Menu",        "MenuBar",     "MenuItem",
        "ProgressBar", "RadioButton", "ScrollBar", "Slider",    "Spinner",     "StatusBar",
        "Tab",      "TabItem",   "Text",         "ToolBar",     "ToolTip",     "Tree",
        "TreeItem", "Custom",    "Group",        "Thumb",       "DataGrid",    "DataItem",
        "Document", "SplitButton", "Window",     "Pane",        "Header",      "HeaderItem",
        "Table",    "TitleBar",  "Separator",    "SemanticZoom", "AppBar"};
    if (control_type < 50000) {
        return "Unknown";
    }
    const auto offset = static_cast<std::size_t>(control_type - 50000);
    return offset < kNames.size() ? kNames[offset] : std::string_view{"Unknown"};
}

namespace {

std::string role_norm(std::string_view text) {
    std::string kept;
    for (const char c : text) {
        if (c != ' ' && c != '_') {
            kept.push_back(c);
        }
    }
    return fold(kept);
}

bool name_matches(const UiNode& node, std::string_view name, NameMatch how) {
    const std::string have = fold(node.name);
    const std::string want = fold(name);
    return how == NameMatch::Exact ? have == want : have.find(want) != std::string::npos;
}

bool matches(const UiNode& node, const UiSelector& selector) {
    return (!selector.index || node.index == *selector.index) &&
           (!selector.name || name_matches(node, *selector.name, selector.name_match)) &&
           (!selector.role || role_eq(node.role, *selector.role)) &&
           (!selector.automation_id || fold(node.automation_id) == fold(*selector.automation_id)) &&
           (!selector.runtime_id ||
            (!selector.runtime_id->empty() && node.runtime_id == *selector.runtime_id));
}

bool query_matches(const UiNode& node, std::string_view query) {
    const std::string q = fold(query);
    return fold(node.name).find(q) != std::string::npos ||
           fold(node.automation_id).find(q) != std::string::npos;
}

bool filtered(const UiSnapshotOptions& options) {
    return (options.query && !options.query->empty()) || (options.role && !options.role->empty());
}

bool has_pattern(const UiNode& node, std::string_view pattern) {
    return std::find(node.patterns.begin(), node.patterns.end(), pattern) != node.patterns.end();
}

} // namespace

bool role_eq(std::string_view a, std::string_view b) { return role_norm(a) == role_norm(b); }

void validate_selector(const UiSelector& selector) {
    if (!selector.index && !selector.name && !selector.role && !selector.automation_id &&
        !selector.runtime_id) {
        throw invalid_argument("selector needs an index, name, role or automation_id");
    }
}

std::size_t select(const std::vector<UiNode>& nodes, const UiSelector& selector) {
    validate_selector(selector);
    std::vector<std::size_t> found;
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        if (matches(nodes[i], selector)) {
            found.push_back(i);
        }
    }
    if (found.empty()) {
        throw element_not_found();
    }
    if (found.size() == 1) {
        return found.front();
    }
    if (selector.name_match == NameMatch::Contains && selector.name) {
        std::vector<std::size_t> exact;
        for (const std::size_t i : found) {
            if (name_matches(nodes[i], *selector.name, NameMatch::Exact)) {
                exact.push_back(i);
            }
        }
        if (exact.size() == 1) {
            return exact.front();
        }
    }
    throw ambiguous_element(found.size());
}

void validate_options(const UiSnapshotOptions& options) {
    if (options.max_nodes == 0 || options.max_nodes > kHardMaxNodes) {
        throw invalid_argument("max_nodes must be 1..5000");
    }
    if (options.max_depth > kHardMaxDepth) {
        throw invalid_argument("max_depth must be 0..64");
    }
}

std::size_t walk_limit(const UiSnapshotOptions& options) {
    if (filtered(options)) {
        return std::clamp(options.max_nodes, kFilteredWalkNodes, kHardMaxNodes);
    }
    return std::min(options.max_nodes, kHardMaxNodes);
}

std::size_t resolve_limit(const UiSelector& selector) {
    if (!selector.index) {
        return kResolveWalkNodes;
    }
    const std::size_t index = *selector.index;
    const std::size_t next = index == SIZE_MAX ? SIZE_MAX : index + 1;
    return std::min(next, kHardMaxNodes);
}

std::vector<UiNode> tree_order(std::vector<UiNode> nodes,
                               const std::vector<std::optional<std::size_t>>& parents) {
    const std::size_t count = nodes.size();
    std::vector<std::vector<std::size_t>> children(count);
    std::vector<std::size_t> roots;
    for (std::size_t i = 0; i < std::min(count, parents.size()); ++i) {
        const auto& parent = parents[i];
        if (parent && *parent < i) {
            children[*parent].push_back(i);
        } else {
            roots.push_back(i);
        }
    }
    // Nodes without a parent entry (should not happen) are kept as roots.
    for (std::size_t i = parents.size(); i < count; ++i) {
        roots.push_back(i);
    }
    std::vector<std::size_t> order;
    order.reserve(count);
    std::vector<std::size_t> stack(roots.rbegin(), roots.rend());
    while (!stack.empty()) {
        const std::size_t i = stack.back();
        stack.pop_back();
        order.push_back(i);
        stack.insert(stack.end(), children[i].rbegin(), children[i].rend());
    }
    std::vector<std::optional<UiNode>> slots;
    slots.reserve(count);
    for (auto& node : nodes) {
        slots.emplace_back(std::move(node));
    }
    std::vector<UiNode> out;
    out.reserve(count);
    for (const std::size_t i : order) {
        if (i < slots.size() && slots[i]) {
            out.push_back(std::move(*slots[i]));
            slots[i].reset();
        }
    }
    return out;
}

UiSnapshot finish(std::vector<UiNode> nodes, bool walk_truncated, const UiSnapshotOptions& options) {
    const std::optional<std::string> query =
        options.query && !options.query->empty() ? options.query : std::nullopt;
    const std::optional<std::string> role =
        options.role && !options.role->empty() ? options.role : std::nullopt;
    UiSnapshot snapshot;
    for (auto& node : nodes) {
        if ((!query || query_matches(node, *query)) && (!role || role_eq(node.role, *role))) {
            snapshot.nodes.push_back(std::move(node));
        }
    }
    snapshot.truncated = walk_truncated;
    if (snapshot.nodes.size() > options.max_nodes) {
        snapshot.nodes.resize(options.max_nodes);
        snapshot.truncated = true;
    }
    return snapshot;
}

void require_pattern(const UiNode& node, UiAction action) {
    if (!node.enabled) {
        throw invalid_argument("element is disabled");
    }
    std::string_view pattern;
    std::string_view message;
    switch (action) {
    case UiAction::Invoke:
        pattern = kPatternInvoke;
        message = "element does not support InvokePattern";
        break;
    case UiAction::Toggle:
        pattern = kPatternToggle;
        message = "element does not support TogglePattern";
        break;
    case UiAction::Select:
        pattern = kPatternSelect;
        message = "element does not support SelectionItemPattern";
        break;
    case UiAction::Expand:
    case UiAction::Collapse:
        pattern = kPatternExpand;
        message = "element does not support ExpandCollapsePattern";
        break;
    case UiAction::Focus:
        return;
    }
    if (!has_pattern(node, pattern)) {
        throw invalid_argument(std::string{message});
    }
}

void require_value(const UiNode& node) {
    if (!has_pattern(node, kPatternValue)) {
        throw invalid_argument("element has no ValuePattern");
    }
    if (!node.enabled) {
        throw invalid_argument("element is disabled");
    }
}

std::string UiSnapshot::to_text() const {
    std::string out;
    for (const UiNode& node : nodes) {
        out.append(2 * std::min(node.depth, kHardMaxDepth), ' ');
        out += "[" + std::to_string(node.index) + "] " + node.role;
        if (!node.name.empty()) {
            out += " \"" + clip(node.name, 80) + "\"";
        }
        if (!node.automation_id.empty()) {
            out += " id=" + clip(node.automation_id, 60);
        }
        if (node.value) {
            out += " value=\"" + clip(*node.value, 60) + "\"";
        }
        const autogui::Rect& r = node.rect;
        out += " (" + std::to_string(r.left) + "," + std::to_string(r.top) + "," +
               std::to_string(r.width) + "," + std::to_string(r.height) + ")";
        if (!node.patterns.empty()) {
            out += " [";
            for (std::size_t i = 0; i < node.patterns.size(); ++i) {
                out += (i == 0 ? "" : ",") + node.patterns[i];
            }
            out += "]";
        }
        if (!node.enabled) {
            out += " disabled";
        }
        if (node.focused) {
            out += " focused";
        }
        if (node.offscreen) {
            out += " offscreen";
        }
        out.push_back('\n');
    }
    if (truncated) {
        out += "... truncated after " + std::to_string(nodes.size()) +
               " nodes; narrow with query/role or raise max_nodes\n";
    }
    return out;
}

// ---- COM worker ------------------------------------------------------------------

namespace {

using com::ComPtr;
using com::IUIAutomation;
using com::IUIAutomation2;
using com::IUIAutomationCacheRequest;
using com::IUIAutomationCondition;
using com::IUIAutomationElement;
using com::IUIAutomationElementArray;

// Balances a successful CoInitializeEx on the worker thread.
class Apartment {
  public:
    Apartment() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (FAILED(hr)) {
            char text[64];
            std::snprintf(text, sizeof text, "CoInitializeEx failed: 0x%08lX",
                          static_cast<unsigned long>(hr) & 0xFFFFFFFFUL);
            throw uia_error(text);
        }
    }
    ~Apartment() { CoUninitialize(); }
    Apartment(const Apartment&) = delete;
    Apartment& operator=(const Apartment&) = delete;
};

// Owned BSTR.
class Bstr {
  public:
    Bstr() noexcept = default;
    explicit Bstr(std::string_view text) {
        const std::u16string wide = to_utf16(text);
        value_ = SysAllocStringLen(reinterpret_cast<const OLECHAR*>(wide.data()),
                                   static_cast<UINT>(wide.size()));
        if (value_ == nullptr && !wide.empty()) {
            throw uia_error("SysAllocStringLen failed");
        }
    }
    ~Bstr() { SysFreeString(value_); }
    Bstr(const Bstr&) = delete;
    Bstr& operator=(const Bstr&) = delete;

    [[nodiscard]] BSTR get() const noexcept { return value_; }
    [[nodiscard]] BSTR* put() noexcept {
        SysFreeString(std::exchange(value_, nullptr));
        return &value_;
    }
    [[nodiscard]] std::string utf8() const {
        if (value_ == nullptr) {
            return {};
        }
        return to_utf8(std::u16string_view{reinterpret_cast<const char16_t*>(value_),
                                           SysStringLen(value_)});
    }

  private:
    BSTR value_{nullptr};
};

// Reads and frees a VARIANT.
class Variant {
  public:
    Variant() noexcept { VariantInit(&value_); }
    ~Variant() { VariantClear(&value_); }
    Variant(const Variant&) = delete;
    Variant& operator=(const Variant&) = delete;

    [[nodiscard]] VARIANT* put() noexcept {
        VariantClear(&value_);
        return &value_;
    }
    [[nodiscard]] bool boolean() const noexcept {
        return value_.vt == VT_BOOL && value_.boolVal != VARIANT_FALSE;
    }
    // A one-dimensional VT_ARRAY | VT_I4 (RuntimeId), else empty.
    [[nodiscard]] std::vector<std::int32_t> i32_array() const {
        if (value_.vt != (VT_ARRAY | VT_I4) || value_.parray == nullptr) {
            return {};
        }
        const SAFEARRAY& array = *value_.parray;
        const std::size_t count = array.rgsabound[0].cElements;
        if (array.cDims != 1 || array.cbElements != 4 || array.pvData == nullptr || count > 64) {
            return {};
        }
        const auto* data = static_cast<const std::int32_t*>(array.pvData);
        return std::vector<std::int32_t>(data, data + count);
    }
    [[nodiscard]] std::optional<std::string> string() const {
        if (value_.vt != VT_BSTR) {
            return std::nullopt;
        }
        if (value_.bstrVal == nullptr) {
            return std::string{};
        }
        return to_utf8(std::u16string_view{reinterpret_cast<const char16_t*>(value_.bstrVal),
                                           SysStringLen(value_.bstrVal)});
    }

  private:
    VARIANT value_{};
};

constexpr std::array<int, 16> kProperties{
    UIA_RuntimeIdPropertyId,
    UIA_ControlTypePropertyId,
    UIA_NamePropertyId,
    UIA_AutomationIdPropertyId,
    UIA_BoundingRectanglePropertyId,
    UIA_IsEnabledPropertyId,
    UIA_HasKeyboardFocusPropertyId,
    UIA_IsKeyboardFocusablePropertyId,
    UIA_IsOffscreenPropertyId,
    UIA_IsPasswordPropertyId,
    UIA_IsInvokePatternAvailablePropertyId,
    UIA_IsTogglePatternAvailablePropertyId,
    UIA_IsSelectionItemPatternAvailablePropertyId,
    UIA_IsExpandCollapsePatternAvailablePropertyId,
    UIA_IsValuePatternAvailablePropertyId,
    UIA_ValueValuePropertyId,
};

// Throws com_error(context, hr) on failure, or E_POINTER for S_OK with a
// null out-pointer (what windows-rs reports for that case).
template <class P>
void expect(HRESULT hr, const P& out, std::string_view context) {
    if (FAILED(hr)) {
        throw com_error(context, hr);
    }
    if (!out) {
        throw com_error(context, E_POINTER);
    }
}

std::unique_ptr<autogui::DpiGuard> enter_dpi() noexcept {
    try {
        return std::make_unique<autogui::DpiGuard>();
    } catch (...) {
        return nullptr;
    }
}

ComPtr<IUIAutomationCacheRequest> cache_request(IUIAutomation& automation, int scope) {
    ComPtr<IUIAutomationCondition> condition;
    expect(automation.get_ControlViewCondition(condition.put()), condition, "ControlViewCondition");
    ComPtr<IUIAutomationCacheRequest> request;
    expect(automation.CreateCacheRequest(request.put()), request, "CreateCacheRequest");
    for (const int property : kProperties) {
        const HRESULT hr = request->AddProperty(property);
        if (FAILED(hr)) {
            throw com_error("CacheRequest.AddProperty", hr);
        }
    }
    HRESULT hr = request->put_TreeScope(scope);
    if (FAILED(hr)) {
        throw com_error("CacheRequest.SetTreeScope", hr);
    }
    hr = request->put_TreeFilter(condition.get());
    if (FAILED(hr)) {
        throw com_error("CacheRequest.SetTreeFilter", hr);
    }
    return request;
}

} // namespace

// COM state that never leaves the worker thread. Member order matters: the
// DPI guard and apartment outlive every COM object.
struct Com {
    std::unique_ptr<autogui::DpiGuard> dpi{enter_dpi()};
    Apartment apartment{};
    ComPtr<IUIAutomation> automation{};
    // Element properties only.
    ComPtr<IUIAutomationCacheRequest> props{};
    // Element plus control-view children, with the same properties.
    ComPtr<IUIAutomationCacheRequest> children{};

    Com() {
        HRESULT hr = CoCreateInstance(com::kClsidCUIAutomation8, nullptr, CLSCTX_INPROC_SERVER,
                                      com::kIidIUIAutomation, automation.put_void());
        if (FAILED(hr) || !automation) {
            hr = CoCreateInstance(com::kClsidCUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                  com::kIidIUIAutomation, automation.put_void());
        }
        expect(hr, automation, "CoCreateInstance(CUIAutomation)");
        ComPtr<IUIAutomation2> automation2;
        if (SUCCEEDED(automation->QueryInterface(com::kIidIUIAutomation2, automation2.put_void())) &&
            automation2) {
            // Best effort: older systems keep their default timeouts.
            automation2->put_ConnectionTimeout(kConnectionTimeoutMs);
            automation2->put_TransactionTimeout(kTransactionTimeoutMs);
        }
        props = cache_request(*automation, com::kTreeScopeElement);
        children = cache_request(*automation, com::kTreeScopeElement | com::kTreeScopeChildren);
    }
};

namespace {

// Fills `value` with a cached property; false when it cannot be read.
bool cached_value(IUIAutomationElement& element, int property, Variant& value) {
    return SUCCEEDED(element.GetCachedPropertyValue(property, value.put()));
}

bool cached_bool(IUIAutomationElement& element, int property) {
    Variant value;
    return cached_value(element, property, value) && value.boolean();
}

// Reads a BOOL getter; `fallback` when it fails.
template <class Getter>
bool read_bool(Getter getter, bool fallback) {
    BOOL value = FALSE;
    return SUCCEEDED(getter(&value)) ? value != FALSE : fallback;
}

std::pair<UiNode, bool> read_node(IUIAutomationElement& element, std::size_t index,
                                  std::size_t depth) {
    int control = 0;
    if (FAILED(element.get_CachedControlType(&control))) {
        control = 0;
    }
    // A failed getter leaves the BSTR null, which reads as "".
    Bstr name;
    (void)element.get_CachedName(name.put());
    Bstr automation_id;
    (void)element.get_CachedAutomationId(automation_id.put());
    RECT r{};
    if (FAILED(element.get_CachedBoundingRectangle(&r))) {
        r = RECT{};
    }
    const bool enabled =
        read_bool([&](BOOL* v) { return element.get_CachedIsEnabled(v); }, false);
    const bool focused =
        read_bool([&](BOOL* v) { return element.get_CachedHasKeyboardFocus(v); }, false);
    const bool focusable =
        read_bool([&](BOOL* v) { return element.get_CachedIsKeyboardFocusable(v); }, false);
    const bool offscreen =
        read_bool([&](BOOL* v) { return element.get_CachedIsOffscreen(v); }, false);
    // Fail closed: an unreadable IsPassword counts as a password.
    const bool password =
        read_bool([&](BOOL* v) { return element.get_CachedIsPassword(v); }, true);
    std::vector<std::string> patterns;
    const std::array<std::pair<int, std::string_view>, 5> available{{
        {UIA_IsInvokePatternAvailablePropertyId, kPatternInvoke},
        {UIA_IsTogglePatternAvailablePropertyId, kPatternToggle},
        {UIA_IsSelectionItemPatternAvailablePropertyId, kPatternSelect},
        {UIA_IsExpandCollapsePatternAvailablePropertyId, kPatternExpand},
        {UIA_IsValuePatternAvailablePropertyId, kPatternValue},
    }};
    for (const auto& [property, pattern] : available) {
        if (cached_bool(element, property)) {
            patterns.emplace_back(pattern);
        }
    }
    if (focusable) {
        patterns.emplace_back(kPatternFocus);
    }
    std::optional<std::string> raw_value;
    if (std::find(patterns.begin(), patterns.end(), kPatternValue) != patterns.end() && !password) {
        Variant value;
        raw_value = cached_value(element, UIA_ValueValuePropertyId, value)
                        ? value.string().value_or(std::string{})
                        : std::string{};
    }
    std::vector<std::int32_t> runtime_id;
    if (Variant value; cached_value(element, UIA_RuntimeIdPropertyId, value)) {
        runtime_id = value.i32_array();
    }
    const auto span = [](LONG from, LONG to) {
        const long long d = static_cast<long long>(to) - static_cast<long long>(from);
        return static_cast<std::int32_t>(std::clamp<long long>(d, 0, INT32_MAX));
    };
    UiNode node;
    node.index = index;
    node.depth = depth;
    node.role = std::string{role_name(control)};
    node.name = cap(name.utf8(), kMaxNameChars);
    node.automation_id = cap(automation_id.utf8(), kMaxNameChars);
    node.rect = autogui::Rect{r.left, r.top, span(r.left, r.right), span(r.top, r.bottom)};
    node.enabled = enabled;
    node.focused = focused;
    node.offscreen = offscreen;
    node.patterns = std::move(patterns);
    node.value = visible_value(password, std::move(raw_value));
    node.runtime_id = std::move(runtime_id);
    return {std::move(node), password};
}

// Control-view children of `element`, each with cached properties.
std::vector<ComPtr<IUIAutomationElement>> children_of(Com& com, IUIAutomationElement& element) {
    ComPtr<IUIAutomationElement> updated;
    expect(element.BuildUpdatedCache(com.children.get(), updated.put()), updated,
           "BuildUpdatedCache");
    ComPtr<IUIAutomationElementArray> array;
    const HRESULT hr = updated->GetCachedChildren(array.put());
    if (FAILED(hr)) {
        throw com_error("GetCachedChildren", hr);
    }
    std::vector<ComPtr<IUIAutomationElement>> out;
    if (!array) {
        return out; // S_OK with a null array: no children.
    }
    int length = 0;
    const HRESULT length_hr = array->get_Length(&length);
    if (FAILED(length_hr)) {
        throw com_error("Length", length_hr);
    }
    for (int i = 0; i < length; ++i) {
        ComPtr<IUIAutomationElement> kid;
        if (SUCCEEDED(array->GetElement(i, kid.put())) && kid) {
            out.push_back(std::move(kid));
        }
    }
    return out;
}

struct Walked {
    std::vector<UiNode> nodes{};
    // Walk index of each node's parent (nullopt for the window).
    std::vector<std::optional<std::size_t>> parents{};
    std::vector<bool> passwords{};
    std::vector<ComPtr<IUIAutomationElement>> elements{};
    bool truncated{false};

    void push(ComPtr<IUIAutomationElement> element, std::size_t depth,
              std::optional<std::size_t> parent) {
        auto [node, password] = read_node(*element, nodes.size(), depth);
        nodes.push_back(std::move(node));
        parents.push_back(parent);
        passwords.push_back(password);
        elements.push_back(std::move(element));
    }

    struct Pick {
        const UiNode& node;
        IUIAutomationElement& element;
        bool password;
    };
    [[nodiscard]] Pick pick(const UiSelector& selector) const {
        const std::size_t at = select(nodes, selector);
        if (at >= elements.size() || at >= passwords.size() || !elements[at]) {
            throw element_not_found();
        }
        return Pick{nodes[at], *elements[at].get(), passwords[at]};
    }
};

// Breadth-first, level by level, over the control view: node indexes are
// stable whatever the limits. Never uses FindAll(TreeScope_Subtree).
Walked walk(Com& com, std::intptr_t hwnd, std::size_t max_nodes, std::size_t max_depth,
            const std::vector<std::int32_t>* stop, const autogui::CancelToken& token) {
    const auto started = std::chrono::steady_clock::now();
    Walked walked;
    const auto found = [&] {
        return stop != nullptr && !walked.nodes.empty() && walked.nodes.back().runtime_id == *stop;
    };
    ComPtr<IUIAutomationElement> root;
    const HRESULT hr = com.automation->ElementFromHandleBuildCache(
        reinterpret_cast<void*>(hwnd), com.props.get(), root.put());
    if (FAILED(hr) || !root) {
        const Error error = com_error("ElementFromHandle", FAILED(hr) ? hr : E_POINTER);
        if (error.code() == ErrorCode::ElementNotFound) {
            throw Error(ErrorCode::WindowNotFound, "window not found");
        }
        throw error;
    }
    walked.push(std::move(root), 0, std::nullopt);
    if (found()) {
        return walked;
    }
    std::size_t level_start = 0;
    const std::size_t deepest = std::min(max_depth, kHardMaxDepth);
    for (std::size_t depth = 1; depth <= deepest; ++depth) {
        const std::size_t level_end = walked.nodes.size();
        if (level_start == level_end) {
            break;
        }
        for (std::size_t parent = level_start; parent < level_end; ++parent) {
            if (token.is_cancelled()) {
                throw uia_error("request was cancelled");
            }
            if (walked.nodes.size() >= max_nodes ||
                std::chrono::steady_clock::now() - started > kWalkBudget) {
                walked.truncated = true;
                return walked;
            }
            ComPtr<IUIAutomationElement> element = walked.elements[parent];
            std::vector<ComPtr<IUIAutomationElement>> kids;
            try {
                kids = children_of(com, *element);
            } catch (const Error& error) {
                // The element vanished or refused: skip its subtree.
                if (error.code() == ErrorCode::ElementNotFound ||
                    error.code() == ErrorCode::InvalidArgument ||
                    (error.code() == ErrorCode::Uia &&
                     std::string_view{error.what()}.find("did not respond") ==
                         std::string_view::npos)) {
                    continue;
                }
                throw;
            }
            for (auto& kid : kids) {
                if (walked.nodes.size() >= max_nodes) {
                    walked.truncated = true;
                    return walked;
                }
                walked.push(std::move(kid), depth, parent);
                if (found()) {
                    return walked;
                }
            }
        }
        level_start = level_end;
    }
    return walked;
}

// Walks for `selector`; a RuntimeId selector stops at its element.
Walked walk_for(Com& com, std::intptr_t hwnd, std::size_t limit, const UiSelector& selector,
                const autogui::CancelToken& token) {
    const std::vector<std::int32_t>* stop =
        selector.runtime_id && !selector.runtime_id->empty() ? &*selector.runtime_id : nullptr;
    return walk(com, hwnd, limit, kHardMaxDepth, stop, token);
}

template <class I>
ComPtr<I> pattern_of(IUIAutomationElement& element, int id, const GUID& iid,
                     std::string_view name) {
    ComPtr<I> pattern;
    expect(element.GetCurrentPatternAs(id, iid, pattern.put_void()), pattern, name);
    return pattern;
}

void act_on(HRESULT hr, std::string_view context) {
    if (FAILED(hr)) {
        throw action_error(context, hr);
    }
}

void perform(IUIAutomationElement& element, UiAction action) {
    switch (action) {
    case UiAction::Invoke:
        act_on(pattern_of<com::IUIAutomationInvokePattern>(element, UIA_InvokePatternId,
                                                           com::kIidInvokePattern, "InvokePattern")
                   ->Invoke(),
               "InvokePattern.Invoke");
        return;
    case UiAction::Toggle:
        act_on(pattern_of<com::IUIAutomationTogglePattern>(element, UIA_TogglePatternId,
                                                           com::kIidTogglePattern, "TogglePattern")
                   ->Toggle(),
               "TogglePattern.Toggle");
        return;
    case UiAction::Select:
        act_on(pattern_of<com::IUIAutomationSelectionItemPattern>(
                   element, UIA_SelectionItemPatternId, com::kIidSelectionItemPattern,
                   "SelectionItemPattern")
                   ->Select(),
               "SelectionItemPattern.Select");
        return;
    case UiAction::Expand:
        act_on(pattern_of<com::IUIAutomationExpandCollapsePattern>(
                   element, UIA_ExpandCollapsePatternId, com::kIidExpandCollapsePattern,
                   "ExpandCollapsePattern")
                   ->Expand(),
               "ExpandCollapsePattern.Expand");
        return;
    case UiAction::Collapse:
        act_on(pattern_of<com::IUIAutomationExpandCollapsePattern>(
                   element, UIA_ExpandCollapsePatternId, com::kIidExpandCollapsePattern,
                   "ExpandCollapsePattern")
                   ->Collapse(),
               "ExpandCollapsePattern.Collapse");
        return;
    case UiAction::Focus:
        act_on(element.SetFocus(), "SetFocus");
        return;
    }
}

void begin_action(autogui::CancelToken& token, const Check& stop_guard) {
    if (stop_guard) {
        stop_guard();
    }
    if (!token.try_begin_act()) {
        throw uia_error("request was cancelled before the action");
    }
}

void before_mutation(const Mutation& mutation) {
    if (mutation.failsafe) {
        mutation.failsafe();
    }
}

void after_mutation(const Mutation& mutation) {
    before_mutation(mutation);
    if (mutation.pause.count() > 0) {
        std::this_thread::sleep_for(mutation.pause);
    }
}

struct WalkResult {
    std::vector<UiNode> nodes;
    std::vector<std::optional<std::size_t>> parents;
    bool truncated{false};
};

} // namespace

struct UiAutomation::Engine {
    Worker<Com> worker{[] { return std::make_unique<Com>(); }};
};

UiAutomation::UiAutomation() : engine_(std::make_unique<Engine>()) {}
UiAutomation::~UiAutomation() = default;
UiAutomation::UiAutomation(UiAutomation&&) noexcept = default;
UiAutomation& UiAutomation::operator=(UiAutomation&&) noexcept = default;

UiSnapshot UiAutomation::snapshot_within(const autogui::Window& window,
                                         const UiSnapshotOptions& options, Duration timeout,
                                         const Check& check) {
    validate_options(options);
    (void)window.title(); // validates the HWND and its original process/thread
    const std::intptr_t hwnd = window.hwnd();
    const std::size_t limit = walk_limit(options);
    const std::size_t depth = options.max_depth;
    WalkResult walked = engine_->worker.run<WalkResult>(
        timeout, check, [hwnd, limit, depth](Com& com, autogui::CancelToken& token) {
            Walked w = walk(com, hwnd, limit, depth, nullptr, token);
            return WalkResult{std::move(w.nodes), std::move(w.parents), w.truncated};
        });
    return finish(tree_order(std::move(walked.nodes), walked.parents), walked.truncated, options);
}

UiNode UiAutomation::resolve_within(const autogui::Window& window, const UiSelector& selector,
                                    Duration timeout, const Check& check) {
    validate_selector(selector);
    (void)window.title();
    const std::intptr_t hwnd = window.hwnd();
    const std::size_t limit = resolve_limit(selector);
    return engine_->worker.run<UiNode>(
        timeout, check, [hwnd, limit, selector](Com& com, autogui::CancelToken& token) {
            const Walked walked = walk_for(com, hwnd, limit, selector, token);
            return walked.pick(selector).node;
        });
}

UiNode UiAutomation::act_within(const autogui::Window& window, const UiSelector& selector,
                                UiAction action, Duration timeout, const Check& check,
                                const Mutation& mutation) {
    validate_selector(selector);
    (void)window.title();
    before_mutation(mutation);
    const std::intptr_t hwnd = window.hwnd();
    const std::size_t limit = resolve_limit(selector);
    UiNode node = engine_->worker.run<UiNode>(
        timeout, check, [hwnd, limit, selector, action, guard = mutation.worker_stop_guard](
                            Com& com, autogui::CancelToken& token) {
            const Walked walked = walk_for(com, hwnd, limit, selector, token);
            const Walked::Pick picked = walked.pick(selector);
            require_pattern(picked.node, action);
            begin_action(token, guard);
            perform(picked.element, action);
            return picked.node;
        });
    after_mutation(mutation);
    return node;
}

std::string UiAutomation::set_value_within(const autogui::Window& window,
                                           const UiSelector& selector, std::string_view text,
                                           Duration timeout, const Check& check,
                                           const Mutation& mutation) {
    validate_selector(selector);
    (void)window.title();
    before_mutation(mutation);
    const std::intptr_t hwnd = window.hwnd();
    const std::size_t limit = resolve_limit(selector);
    std::string value = engine_->worker.run<std::string>(
        timeout, check,
        [hwnd, limit, selector, owned = std::string{text}, guard = mutation.worker_stop_guard](
            Com& com, autogui::CancelToken& token) {
            const Walked walked = walk_for(com, hwnd, limit, selector, token);
            const Walked::Pick picked = walked.pick(selector);
            require_value(picked.node);
            auto pattern = pattern_of<com::IUIAutomationValuePattern>(
                picked.element, UIA_ValuePatternId, com::kIidValuePattern, "ValuePattern");
            const Bstr wide{owned};
            begin_action(token, guard);
            act_on(pattern->SetValue(wide.get()), "ValuePattern.SetValue");
            if (picked.password) {
                return std::string{};
            }
            Bstr readback;
            act_on(pattern->get_CurrentValue(readback.put()), "ValuePattern.CurrentValue");
            return readback.utf8();
        });
    after_mutation(mutation);
    return value;
}

std::optional<unsigned long> UiAutomation::transaction_timeout_ms() {
    return engine_->worker.run<std::optional<unsigned long>>(
        kUiCallTimeout, {}, [](Com& com, autogui::CancelToken&) -> std::optional<unsigned long> {
            ComPtr<IUIAutomation2> automation2;
            if (FAILED(com.automation->QueryInterface(com::kIidIUIAutomation2,
                                                      automation2.put_void())) ||
                !automation2) {
                return std::nullopt;
            }
            DWORD ms = 0;
            if (FAILED(automation2->get_TransactionTimeout(&ms))) {
                return std::nullopt;
            }
            return ms;
        });
}

} // namespace cppautogui::native::parity::uia
