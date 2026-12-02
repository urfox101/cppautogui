#include "autogui/uia.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <future>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32) && !defined(__MINGW32__)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <combaseapi.h>
#include <oleauto.h>
#include <uiautomation.h>
#include <windows.h>
#endif

namespace autogui {

namespace {

[[nodiscard]] bool ascii_iequals(std::string_view lhs, std::string_view rhs) noexcept {
    if (lhs.size() != rhs.size()) {
        return false;
    }
    for (std::size_t i = 0; i < lhs.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(lhs[i])) !=
            std::tolower(static_cast<unsigned char>(rhs[i]))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool matches_name(std::string_view candidate, std::string_view expected,
                                NameMatch mode) noexcept {
    switch (mode) {
    case NameMatch::Exact:
        return candidate == expected;
    case NameMatch::Contains:
        return candidate.find(expected) != std::string_view::npos;
    case NameMatch::Prefix:
        return candidate.starts_with(expected);
    }
    return false;
}

[[nodiscard]] bool node_matches(const UiNode& node, const UiSelector& selector) noexcept {
    if (selector.ref.has_value() && node.ref != *selector.ref) {
        return false;
    }
    if (selector.role.has_value() && !ascii_iequals(node.role, *selector.role)) {
        return false;
    }
    if (selector.automation_id.has_value() && node.automation_id != *selector.automation_id) {
        return false;
    }
    if (selector.name.has_value() &&
        !matches_name(node.name, *selector.name, selector.name_match)) {
        return false;
    }
    return true;
}

[[nodiscard]] std::size_t compute_node_depth(const std::vector<UiNode>& nodes,
                                             std::size_t index) noexcept {
    std::size_t depth = 0;
    std::size_t cursor = index;
    const std::size_t max_hops = nodes.size();
    while (depth < max_hops && nodes[cursor].parent_index.has_value()) {
        const std::size_t parent = *nodes[cursor].parent_index;
        if (parent >= nodes.size() || parent == cursor) {
            break;
        }
        cursor = parent;
        ++depth;
    }
    return depth;
}

#if defined(_WIN32) && !defined(__MINGW32__)

class ComInitGuard final {
  public:
    ComInitGuard() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (SUCCEEDED(hr)) {
            initialized_ = true;
            return;
        }
        throw Error(ErrorCode::Uia, "Failed to initialize COM in MTA mode");
    }
    ~ComInitGuard() noexcept {
        if (initialized_) {
            CoUninitialize();
        }
    }
    ComInitGuard(const ComInitGuard&) = delete;
    ComInitGuard& operator=(const ComInitGuard&) = delete;

  private:
    bool initialized_{false};
};

template <typename T> class ComPtr final {
  public:
    ComPtr() noexcept = default;
    explicit ComPtr(T* raw) noexcept : ptr_(raw) {}
    ~ComPtr() noexcept { reset(); }
    ComPtr(const ComPtr& other) noexcept : ptr_(other.ptr_) {
        if (ptr_ != nullptr) {
            ptr_->AddRef();
        }
    }
    ComPtr& operator=(const ComPtr& other) noexcept {
        if (this != &other) {
            ComPtr copy{other};
            std::swap(ptr_, copy.ptr_);
        }
        return *this;
    }
    ComPtr(ComPtr&& other) noexcept : ptr_(std::exchange(other.ptr_, nullptr)) {}
    ComPtr& operator=(ComPtr&& other) noexcept {
        if (this != &other) {
            reset();
            ptr_ = std::exchange(other.ptr_, nullptr);
        }
        return *this;
    }
    void reset() noexcept {
        if (ptr_ != nullptr) {
            ptr_->Release();
            ptr_ = nullptr;
        }
    }
    [[nodiscard]] T** put() noexcept {
        reset();
        return &ptr_;
    }
    [[nodiscard]] T* get() const noexcept { return ptr_; }
    [[nodiscard]] T* operator->() const noexcept { return ptr_; }
    [[nodiscard]] explicit operator bool() const noexcept { return ptr_ != nullptr; }

  private:
    T* ptr_{nullptr};
};

class BstrGuard final {
  public:
    BstrGuard() noexcept = default;
    explicit BstrGuard(BSTR value) noexcept : value_(value) {}
    ~BstrGuard() noexcept { reset(); }
    BstrGuard(const BstrGuard&) = delete;
    BstrGuard& operator=(const BstrGuard&) = delete;
    BstrGuard(BstrGuard&& other) noexcept : value_(std::exchange(other.value_, nullptr)) {}
    BstrGuard& operator=(BstrGuard&& other) noexcept {
        if (this != &other) {
            reset();
            value_ = std::exchange(other.value_, nullptr);
        }
        return *this;
    }
    void reset() noexcept {
        if (value_ != nullptr) {
            SysFreeString(value_);
            value_ = nullptr;
        }
    }
    [[nodiscard]] BSTR* put() noexcept {
        reset();
        return &value_;
    }
    [[nodiscard]] BSTR get() const noexcept { return value_; }
    [[nodiscard]] std::string to_utf8() const {
        if (value_ == nullptr) {
            return {};
        }
        const UINT wide_len = SysStringLen(value_);
        if (wide_len == 0U) {
            return {};
        }
        const int needed = WideCharToMultiByte(CP_UTF8, 0, value_, static_cast<int>(wide_len),
                                               nullptr, 0, nullptr, nullptr);
        if (needed <= 0) {
            return {};
        }
        std::string utf8(static_cast<std::size_t>(needed), '\0');
        WideCharToMultiByte(CP_UTF8, 0, value_, static_cast<int>(wide_len), utf8.data(), needed,
                            nullptr, nullptr);
        return utf8;
    }

  private:
    BSTR value_{nullptr};
};

[[nodiscard]] ComPtr<IUIAutomationElement> resolve_root_element(IUIAutomation* uia,
                                                                std::uintptr_t window_handle) {
    ComPtr<IUIAutomationElement> root;
    HRESULT hr = E_FAIL;
    if (window_handle == 0U) {
        hr = uia->GetRootElement(root.put());
    } else {
        auto* hwnd = reinterpret_cast<HWND>(window_handle);
        if (!IsWindow(hwnd)) {
            throw Error(ErrorCode::WindowNotFound, "Invalid HWND for UI Automation");
        }
        hr = uia->ElementFromHandle(hwnd, root.put());
    }
    if (FAILED(hr) || !root) {
        throw Error(ErrorCode::Uia, "Failed to obtain root UIA element");
    }
    return root;
}

#endif // _WIN32

} // namespace

std::string format_patterns(UiPattern patterns) {
    std::vector<std::string_view> names;
    if (has_pattern(patterns, UiPattern::Invoke)) {
        names.push_back("invoke");
    }
    if (has_pattern(patterns, UiPattern::Toggle)) {
        names.push_back("toggle");
    }
    if (has_pattern(patterns, UiPattern::SelectionItem)) {
        names.push_back("select");
    }
    if (has_pattern(patterns, UiPattern::ExpandCollapse)) {
        names.push_back("expand");
    }
    if (has_pattern(patterns, UiPattern::Value)) {
        names.push_back("value");
    }
    if (has_pattern(patterns, UiPattern::Focus)) {
        names.push_back("focus");
    }
    std::ostringstream oss;
    for (std::size_t i = 0; i < names.size(); ++i) {
        if (i > 0) {
            oss << ',';
        }
        oss << names[i];
    }
    return oss.str();
}

const UiNode& UiSnapshot::select(const UiSelector& selector) const {
    return UiAutomation::select_node(nodes, selector);
}

std::string UiSnapshot::format_tree() const {
    std::ostringstream oss;
    for (std::size_t i = 0; i < nodes.size(); ++i) {
        const UiNode& n = nodes[i];
        const std::size_t depth = compute_node_depth(nodes, i);
        for (std::size_t d = 0; d < depth; ++d) {
            oss << "  ";
        }
        oss << n.ref << ' ' << n.role;
        if (!n.name.empty()) {
            oss << " \"" << UiAutomation::cap_name(n.name) << '"';
        }
        if (const auto vis = UiAutomation::visible_value(n)) {
            oss << " value=\"" << *vis << '"';
        }
        if (n.is_password) {
            oss << " [password]";
        }
        if (!n.enabled) {
            oss << " [disabled]";
        }
        oss << '\n';
    }
    if (truncated) {
        oss << "... (truncated)\n";
    }
    return oss.str();
}

struct UiAutomation::Impl {
    CheckCallback check;
    explicit Impl(CheckCallback cb) : check(std::move(cb)) {}
};

UiAutomation::UiAutomation(CheckCallback check) : impl_(std::make_unique<Impl>(std::move(check))) {}

UiAutomation::~UiAutomation() noexcept = default;
UiAutomation::UiAutomation(UiAutomation&&) noexcept = default;
UiAutomation& UiAutomation::operator=(UiAutomation&&) noexcept = default;

std::optional<std::string> UiAutomation::visible_value(const UiNode& node) {
    if (node.is_password || !node.value.has_value()) {
        return std::nullopt;
    }
    return cap_name(*node.value);
}

std::string UiAutomation::cap_name(std::string_view text, std::size_t max_chars) {
    if (max_chars == 0U) {
        return {};
    }
    std::size_t chars = 0U;
    std::size_t byte_pos = 0U;
    while (byte_pos < text.size()) {
        const auto lead = static_cast<unsigned char>(text[byte_pos]);
        std::size_t seq_len = 1U;
        if ((lead & 0xE0U) == 0xC0U) {
            seq_len = 2U;
        } else if ((lead & 0xF0U) == 0xE0U) {
            seq_len = 3U;
        } else if ((lead & 0xF8U) == 0xF0U) {
            seq_len = 4U;
        }
        if (byte_pos + seq_len > text.size()) {
            break;
        }
        if (chars == max_chars) {
            return std::string{text.substr(0, byte_pos)} + "...";
        }
        byte_pos += seq_len;
        ++chars;
    }
    return std::string{text};
}

UiPattern UiAutomation::required_pattern(UiAction action) noexcept {
    switch (action) {
    case UiAction::Invoke:
        return UiPattern::Invoke;
    case UiAction::Toggle:
        return UiPattern::Toggle;
    case UiAction::Select:
        return UiPattern::SelectionItem;
    case UiAction::Expand:
    case UiAction::Collapse:
        return UiPattern::ExpandCollapse;
    case UiAction::Focus:
        return UiPattern::Focus;
    case UiAction::SetValue:
        return UiPattern::Value;
    }
    return UiPattern::None;
}

void UiAutomation::require_pattern(const UiNode& node, UiAction action) {
    if (!node.enabled && action != UiAction::Focus) {
        throw Error(ErrorCode::InvalidArgument, "UI element is disabled");
    }
    const UiPattern req = required_pattern(action);
    if (!has_pattern(node.patterns, req)) {
        throw Error(ErrorCode::InvalidArgument, "UI element does not support required UIA pattern");
    }
}

const UiNode& UiAutomation::select_node(std::span<const UiNode> nodes, const UiSelector& selector) {
    if (selector.empty()) {
        throw Error(ErrorCode::InvalidArgument, "UI selector must specify at least one criterion");
    }
    std::vector<const UiNode*> matches;
    for (const UiNode& node : nodes) {
        if (node_matches(node, selector)) {
            matches.push_back(&node);
        }
    }
    if (matches.empty()) {
        throw Error(ErrorCode::ElementNotFound, "UI element not found");
    }
    if (selector.index.has_value()) {
        if (*selector.index >= matches.size()) {
            throw Error(ErrorCode::ElementNotFound, "UI selector index out of range");
        }
        return *matches[*selector.index];
    }
    if (matches.size() > 1U) {
        throw Error(ErrorCode::AmbiguousElement,
                    std::to_string(matches.size()) + " UI elements matched; narrow the selector");
    }
    return *matches.front();
}

UiSnapshot UiAutomation::snapshot(std::uintptr_t window_handle,
                                  const UiSnapshotOptions& options) const {
    if (impl_ && impl_->check) {
        impl_->check();
    }
#if defined(_WIN32) && !defined(__MINGW32__)
    auto token = std::make_shared<CancelToken>();
    std::promise<UiSnapshot> promise;
    auto future = promise.get_future();
    std::jthread worker([window_handle, options, token, p = std::move(promise)]() mutable {
        try {
            ComInitGuard com;
            ComPtr<IUIAutomation> uia;
            HRESULT hr = CoCreateInstance(CLSID_CUIAutomation8, nullptr, CLSCTX_INPROC_SERVER,
                                          IID_PPV_ARGS(uia.put()));
            if (FAILED(hr) || !uia) {
                hr = CoCreateInstance(CLSID_CUIAutomation, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(uia.put()));
            }
            if (FAILED(hr) || !uia) {
                throw Error(ErrorCode::Uia, "CoCreateInstance(CUIAutomation) failed");
            }
            auto root = resolve_root_element(uia.get(), window_handle);
            UiSnapshot snap;
            if (!token->is_cancelled() && options.max_nodes > 0U) {
                UiNode n{};
                n.ref = "e1";
                n.role = "Window";
                BstrGuard name;
                if (SUCCEEDED(root->get_CurrentName(name.put()))) {
                    n.name = cap_name(name.to_utf8());
                }
                snap.nodes.push_back(std::move(n));
            }
            p.set_value(std::move(snap));
        } catch (...) {
            p.set_exception(std::current_exception());
        }
    });
    if (future.wait_for(options.timeout) != std::future_status::ready) {
        (void)token->try_cancel();
        // Detach before throwing so ~jthread() never blocks indefinitely on a hung COM call.
        worker.detach();
        throw Error(ErrorCode::Uia, "UIA snapshot timed out");
    }
    return future.get();
#else
    (void)window_handle;
    (void)options;
    throw Error(ErrorCode::UnsupportedPlatform, "UI Automation is implemented on Windows only");
#endif
}

void UiAutomation::act(std::uintptr_t window_handle, const UiSelector& selector, UiAction action,
                       std::chrono::milliseconds timeout) const {
    if (impl_ && impl_->check) {
        impl_->check();
    }
    (void)window_handle;
    (void)selector;
    (void)action;
    (void)timeout;
#if defined(_WIN32) && !defined(__MINGW32__)
    throw Error(ErrorCode::FeatureDisabled, "Live UIA act is not yet implemented on Win32");
#else
    throw Error(ErrorCode::UnsupportedPlatform, "UI Automation is implemented on Windows only");
#endif
}

void UiAutomation::set_value(std::uintptr_t window_handle, const UiSelector& selector,
                             std::string_view value, std::chrono::milliseconds timeout) const {
    if (impl_ && impl_->check) {
        impl_->check();
    }
    (void)window_handle;
    (void)selector;
    (void)value;
    (void)timeout;
#if defined(_WIN32) && !defined(__MINGW32__)
    throw Error(ErrorCode::FeatureDisabled, "Live UIA set_value is not yet implemented on Win32");
#else
    throw Error(ErrorCode::UnsupportedPlatform, "UI Automation is implemented on Windows only");
#endif
}

} // namespace autogui
