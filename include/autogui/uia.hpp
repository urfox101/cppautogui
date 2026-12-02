#ifndef AUTOGUI_UIA_HPP
#define AUTOGUI_UIA_HPP

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "autogui/error.hpp"
#include "autogui/locate.hpp"
#include "autogui/types.hpp"

namespace autogui {

enum class NameMatch {
    Exact,
    Contains,
    Prefix,
};

enum class UiAction {
    Invoke,
    Toggle,
    Select,
    Expand,
    Collapse,
    Focus,
    SetValue,
};

enum class UiPattern : std::uint32_t {
    None = 0U,
    Invoke = 1U << 0U,
    Toggle = 1U << 1U,
    SelectionItem = 1U << 2U,
    ExpandCollapse = 1U << 3U,
    Value = 1U << 4U,
    Focus = 1U << 5U,
};

[[nodiscard]] constexpr UiPattern operator|(UiPattern lhs, UiPattern rhs) noexcept {
    return static_cast<UiPattern>(static_cast<std::uint32_t>(lhs) |
                                  static_cast<std::uint32_t>(rhs));
}

[[nodiscard]] constexpr UiPattern operator&(UiPattern lhs, UiPattern rhs) noexcept {
    return static_cast<UiPattern>(static_cast<std::uint32_t>(lhs) &
                                  static_cast<std::uint32_t>(rhs));
}

constexpr UiPattern& operator|=(UiPattern& lhs, UiPattern rhs) noexcept {
    lhs = lhs | rhs;
    return lhs;
}

[[nodiscard]] constexpr bool has_pattern(UiPattern mask, UiPattern flag) noexcept {
    if (flag == UiPattern::None) {
        return true;
    }
    return (mask & flag) == flag;
}

[[nodiscard]] std::string format_patterns(UiPattern patterns);

enum class CancelState : std::uint8_t {
    Pending = 0U,
    Acting = 1U,
    Cancelled = 2U,
};

class CancelToken final {
  public:
    CancelToken() noexcept = default;
    CancelToken(const CancelToken&) = delete;
    CancelToken& operator=(const CancelToken&) = delete;
    CancelToken(CancelToken&&) = delete;
    CancelToken& operator=(CancelToken&&) = delete;
    ~CancelToken() noexcept = default;

    [[nodiscard]] bool try_begin_act() noexcept {
        std::uint8_t expected = static_cast<std::uint8_t>(CancelState::Pending);
        return state_.compare_exchange_strong(expected,
                                              static_cast<std::uint8_t>(CancelState::Acting),
                                              std::memory_order_acq_rel, std::memory_order_acquire);
    }

    [[nodiscard]] bool try_cancel() noexcept {
        std::uint8_t expected = static_cast<std::uint8_t>(CancelState::Pending);
        return state_.compare_exchange_strong(expected,
                                              static_cast<std::uint8_t>(CancelState::Cancelled),
                                              std::memory_order_acq_rel, std::memory_order_acquire);
    }

    [[nodiscard]] CancelState state() const noexcept {
        return static_cast<CancelState>(state_.load(std::memory_order_acquire));
    }

    [[nodiscard]] bool is_cancelled() const noexcept { return state() == CancelState::Cancelled; }

    [[nodiscard]] bool is_acting() const noexcept { return state() == CancelState::Acting; }

  private:
    std::atomic<std::uint8_t> state_{static_cast<std::uint8_t>(CancelState::Pending)};
};

struct UiNode {
    std::string ref{};
    std::string role{};
    std::string name{};
    std::string automation_id{};
    std::optional<std::string> value{};
    Rect bounds{};
    bool enabled{true};
    bool focusable{false};
    bool focused{false};
    bool offscreen{false};
    bool is_password{false};
    UiPattern patterns{UiPattern::None};
    std::optional<std::size_t> parent_index{};
};

struct UiSelector {
    std::optional<std::string> ref{};
    std::optional<std::string> role{};
    std::optional<std::string> name{};
    NameMatch name_match{NameMatch::Exact};
    std::optional<std::string> automation_id{};
    std::optional<std::size_t> index{};

    [[nodiscard]] bool empty() const noexcept {
        return !ref.has_value() && !role.has_value() && !name.has_value() &&
               !automation_id.has_value();
    }
};

struct UiSnapshotOptions {
    std::size_t max_nodes{200};
    std::size_t max_depth{12};
    std::chrono::milliseconds timeout{std::chrono::milliseconds{5000}};
};

struct UiSnapshot {
    std::vector<UiNode> nodes{};
    bool truncated{false};

    [[nodiscard]] const UiNode& select(const UiSelector& selector) const;
    [[nodiscard]] std::string format_tree() const;
};

class UiAutomation final {
  public:
    static constexpr std::size_t kDefaultMaxNameChars{120};
    static constexpr std::chrono::milliseconds kDefaultTimeout{5000};

    explicit UiAutomation(CheckCallback check = {});
    ~UiAutomation() noexcept;

    UiAutomation(const UiAutomation&) = delete;
    UiAutomation& operator=(const UiAutomation&) = delete;
    UiAutomation(UiAutomation&&) noexcept;
    UiAutomation& operator=(UiAutomation&&) noexcept;

    [[nodiscard]] static std::optional<std::string> visible_value(const UiNode& node);
    [[nodiscard]] static std::string cap_name(std::string_view text,
                                              std::size_t max_chars = kDefaultMaxNameChars);
    [[nodiscard]] static UiPattern required_pattern(UiAction action) noexcept;
    static void require_pattern(const UiNode& node, UiAction action);
    [[nodiscard]] static const UiNode& select_node(std::span<const UiNode> nodes,
                                                   const UiSelector& selector);

    [[nodiscard]] UiSnapshot snapshot(std::uintptr_t window_handle = 0,
                                      const UiSnapshotOptions& options = {}) const;

    void act(std::uintptr_t window_handle, const UiSelector& selector, UiAction action,
             std::chrono::milliseconds timeout = kDefaultTimeout) const;

    void set_value(std::uintptr_t window_handle, const UiSelector& selector, std::string_view value,
                   std::chrono::milliseconds timeout = kDefaultTimeout) const;

  private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace autogui

#endif // AUTOGUI_UIA_HPP
