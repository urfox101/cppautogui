#pragma once
// Windows UI Automation client for the ui_* tools. Port of rsautogui
// src/uia.rs (types, selector matching, tree rendering) and src/uia_win.rs
// (COM worker) at commit 3e52013.
//
// The prebuilt SDK's autogui::UiAutomation is a stub in this MinGW build (it
// throws unsupported_platform), and its data model differs from rsautogui
// (no walk index/depth/RuntimeId, different defaults), so this module talks
// to COM IUIAutomation directly.
//
// Every COM object lives on one MTA worker thread owned by UiAutomation;
// only plain data crosses threads. A call that does not finish in time
// abandons that worker and the next call starts a fresh one.
//
// Element text (names, values) comes from other applications: untrusted
// data. Values of password fields are never returned.

#include <autogui/error.hpp>
#include <autogui/types.hpp>
#include <autogui/uia.hpp> // autogui::CancelToken
#include <autogui/window.hpp>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <oleauto.h>
// MinGW-w64: UIA_* property/pattern ids only, no client interfaces (see the
// "COM declarations" section). <uiautomation.h> is not included because its
// <uiautomationcoreapi.h> does not compile as C++ (a parameter named `new`).
#include <uiautomationclient.h>

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <exception>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace cppautogui::native::parity::uia {

using Check = std::function<void()>;
using Duration = std::chrono::nanoseconds;

// Longest wait for one request by callers without their own budget.
inline constexpr Duration kUiCallTimeout = std::chrono::seconds{15};
// Message of errors after an action was sent but not confirmed.
inline constexpr std::string_view kUnconfirmed =
    "unconfirmed: action sent but unconfirmed; re-observe with ui_snapshot before retrying";

// Hard cap on nodes visited by one walk, whatever the caller asks for.
inline constexpr std::size_t kHardMaxNodes = 5000;
// Hard cap on walk depth.
inline constexpr std::size_t kHardMaxDepth = 64;
// Nodes visited when a snapshot filters by query/role.
inline constexpr std::size_t kFilteredWalkNodes = 1000;
// Nodes visited to resolve a name/role/automation_id selector.
inline constexpr std::size_t kResolveWalkNodes = 1000;
// Characters kept from an element name or value.
inline constexpr std::size_t kMaxNameChars = 512;
inline constexpr std::size_t kMaxValueChars = 4096;

// Pattern names reported in UiNode::patterns.
inline constexpr std::string_view kPatternInvoke = "invoke";
inline constexpr std::string_view kPatternToggle = "toggle";
inline constexpr std::string_view kPatternSelect = "select";
inline constexpr std::string_view kPatternExpand = "expand_collapse";
inline constexpr std::string_view kPatternValue = "value";
inline constexpr std::string_view kPatternFocus = "focus";

// Worker timing (uia_win.rs).
inline constexpr Duration kInitTimeout = std::chrono::seconds{10};
inline constexpr Duration kWalkBudget = std::chrono::seconds{8};
inline constexpr Duration kCheckSlice = std::chrono::milliseconds{20};
inline constexpr unsigned long kConnectionTimeoutMs = 2000;
inline constexpr unsigned long kTransactionTimeoutMs = 3000;

// What a snapshot walks and returns.
struct UiSnapshotOptions {
    // Case-insensitive substring of the name or automation id.
    std::optional<std::string> query{};
    // Control type name such as "Button" (case-insensitive).
    std::optional<std::string> role{};
    std::size_t max_nodes{150};
    // Deepest level walked; the window itself is depth 0.
    std::size_t max_depth{12};
    bool operator==(const UiSnapshotOptions&) const = default;
};

// One element of the control view. `index` is its breadth-first position in
// the window's tree, stable while the tree does not change.
struct UiNode {
    std::size_t index{0};
    std::size_t depth{0};
    std::string role{};
    std::string name{};
    std::string automation_id{};
    // Bounding rectangle in Windows desktop physical pixels.
    autogui::Rect rect{};
    bool enabled{false};
    bool focused{false};
    bool offscreen{false};
    // invoke, toggle, select, expand_collapse, value, focus.
    std::vector<std::string> patterns{};
    // ValuePattern value; nullopt without a ValuePattern and for passwords.
    std::optional<std::string> value{};
    // UIA RuntimeId; empty when the provider reports none.
    std::vector<std::int32_t> runtime_id{};
    bool operator==(const UiNode&) const = default;
};

// Nodes listed in tree (depth-first) order; truncated when a limit cut it.
struct UiSnapshot {
    std::vector<UiNode> nodes{};
    bool truncated{false};
    // One indented line per node plus a final note when truncated.
    [[nodiscard]] std::string to_text() const;
};

// Both modes are case-insensitive.
enum class NameMatch { Exact, Contains };

// Picks exactly one element; all given fields must match.
struct UiSelector {
    std::optional<std::size_t> index{};
    std::optional<std::string> name{};
    NameMatch name_match{NameMatch::Contains};
    std::optional<std::string> role{};
    std::optional<std::string> automation_id{};
    std::optional<std::vector<std::int32_t>> runtime_id{};
    bool operator==(const UiSelector&) const = default;
};

// Pattern-based element actions; none of them moves the mouse.
enum class UiAction { Invoke, Toggle, Select, Expand, Collapse, Focus };

// ---- errors (messages follow rsautogui's Display text) ---------------------

[[nodiscard]] autogui::Error invalid_argument(std::string message);
[[nodiscard]] autogui::Error element_not_found();
[[nodiscard]] autogui::Error ambiguous_element(std::size_t count);
[[nodiscard]] autogui::Error uia_error(std::string message);
[[nodiscard]] autogui::Error unconfirmed();
// Maps a failed HRESULT; `context` is a static API name, never app text.
[[nodiscard]] autogui::Error com_error(std::string_view context, long hr);
// com_error for a call that may already have acted: UIA_E_TIMEOUT there is
// "unconfirmed".
[[nodiscard]] autogui::Error action_error(std::string_view context, long hr);

// ---- text helpers (UTF-8) --------------------------------------------------

// Unicode scalar values in `text`.
[[nodiscard]] std::size_t char_count(std::string_view text);
// Unicode lower case (like Rust str::to_lowercase, simple mappings).
[[nodiscard]] std::string fold(std::string_view text);
// Single-line, length-limited display text with quotes escaped.
[[nodiscard]] std::string clip(std::string_view text, std::size_t max_chars);
// The first `max_chars` characters of `text`.
[[nodiscard]] std::string cap(std::string_view text, std::size_t max_chars);
// Lossy UTF-16 -> UTF-8 (lone surrogates become U+FFFD) and back.
[[nodiscard]] std::string to_utf8(std::u16string_view text);
[[nodiscard]] std::u16string to_utf16(std::string_view text);

// ---- pure selector / snapshot logic (uia.rs) -------------------------------

// Never a password; at most kMaxValueChars characters.
[[nodiscard]] std::optional<std::string> visible_value(bool is_password,
                                                       std::optional<std::string> raw);
// Human-friendly name of a UIA_*ControlTypeId.
[[nodiscard]] std::string_view role_name(std::int32_t control_type);
// Case-insensitive, ignoring spaces and underscores (menu item == MenuItem).
[[nodiscard]] bool role_eq(std::string_view a, std::string_view b);
void validate_selector(const UiSelector& selector);
// Position in `nodes` of the single node matching `selector`.
[[nodiscard]] std::size_t select(const std::vector<UiNode>& nodes, const UiSelector& selector);
void validate_options(const UiSnapshotOptions& options);
[[nodiscard]] std::size_t walk_limit(const UiSnapshotOptions& options);
[[nodiscard]] std::size_t resolve_limit(const UiSelector& selector);
// Reorders breadth-first nodes depth-first using parent walk indexes.
[[nodiscard]] std::vector<UiNode> tree_order(std::vector<UiNode> nodes,
                                             const std::vector<std::optional<std::size_t>>& parents);
// Applies the query/role filters and the max_nodes cap.
[[nodiscard]] UiSnapshot finish(std::vector<UiNode> nodes, bool walk_truncated,
                                const UiSnapshotOptions& options);
void require_pattern(const UiNode& node, UiAction action);
void require_value(const UiNode& node);

// ---- worker thread ---------------------------------------------------------

// One worker thread that owns a `Ctx` built on that thread by `factory`.
// run() waits at most `timeout`, calling `check` every kCheckSlice; a check
// error or the timeout cancels the job's token. If the action already began
// (token.try_begin_act()), the caller waits for its outcome until the
// deadline and reports a miss as "unconfirmed". A worker that does not
// answer in time is abandoned (detached, never joined).
template <class Ctx>
class Worker {
  public:
    using Factory = std::function<std::unique_ptr<Ctx>()>;

    explicit Worker(Factory factory, Duration init_timeout = kInitTimeout)
        : factory_(std::move(factory)) {
        channel_ = spawn(init_timeout);
    }
    ~Worker() { abandon(); }
    Worker(const Worker&) = delete;
    Worker& operator=(const Worker&) = delete;
    Worker(Worker&&) = delete;
    Worker& operator=(Worker&&) = delete;

    [[nodiscard]] bool running() const noexcept { return channel_ != nullptr; }

    template <class T, class Job>
    T run(Duration timeout, const Check& check, Job job) {
        using Clock = std::chrono::steady_clock;
        const auto deadline = Clock::now() + timeout;
        if (check) {
            check();
        }
        if (!channel_) {
            channel_ = spawn(std::clamp<Duration>(timeout, std::chrono::seconds{1}, kInitTimeout));
        }
        auto token = std::make_shared<autogui::CancelToken>();
        auto reply = std::make_shared<Reply<T>>();
        auto guard = std::make_shared<DropGuard<T>>(reply);
        {
            const std::lock_guard lock{channel_->mutex};
            if (channel_->closed) {
                channel_.reset();
                throw uia_error("worker thread exited; retry");
            }
            channel_->jobs.emplace_back([guard, token, job = std::move(job)](Ctx& ctx) mutable {
                try {
                    guard->reply->set(job(ctx, *token));
                } catch (...) {
                    guard->reply->fail(std::current_exception());
                }
            });
        }
        channel_->wake.notify_all();
        for (;;) {
            const auto left = deadline - Clock::now();
            switch (reply->wait_for(std::min<Duration>(std::max<Duration>(left, Duration{0}), kCheckSlice))) {
            case State::Done:
                return reply->take();
            case State::Dropped:
                channel_.reset();
                throw uia_error("worker thread exited; retry");
            case State::Waiting:
                break;
            }
            try {
                if (check) {
                    check();
                }
            } catch (...) {
                if (token->try_cancel()) {
                    throw;
                }
                // The action is in flight: report its outcome, not the cancel.
                if (reply->wait_for(std::max<Duration>(deadline - Clock::now(), Duration{0})) ==
                    State::Done) {
                    return reply->take();
                }
                abandon();
                throw unconfirmed();
            }
            if (Clock::now() >= deadline) {
                abandon();
                if (token->try_cancel()) {
                    char text[96];
                    std::snprintf(text, sizeof text,
                                  "no response within %.1f s; the app may be hung",
                                  std::chrono::duration<double>(timeout).count());
                    throw uia_error(text);
                }
                throw unconfirmed();
            }
        }
    }

  private:
    enum class State { Waiting, Done, Dropped };

    template <class T>
    struct Reply {
        std::mutex mutex;
        std::condition_variable ready;
        std::optional<T> value{};
        std::exception_ptr error{};
        bool done{false};
        bool dropped{false};

        void set(T v) {
            {
                const std::lock_guard lock{mutex};
                value.emplace(std::move(v));
                done = true;
            }
            ready.notify_all();
        }
        void fail(std::exception_ptr e) {
            {
                const std::lock_guard lock{mutex};
                error = std::move(e);
                done = true;
            }
            ready.notify_all();
        }
        void drop() noexcept {
            {
                const std::lock_guard lock{mutex};
                if (done) {
                    return;
                }
                dropped = true;
            }
            ready.notify_all();
        }
        State wait_for(Duration how_long) {
            std::unique_lock lock{mutex};
            ready.wait_for(lock, how_long, [this] { return done || dropped; });
            return done ? State::Done : (dropped ? State::Dropped : State::Waiting);
        }
        T take() {
            const std::lock_guard lock{mutex};
            if (error) {
                std::rethrow_exception(error);
            }
            return std::move(*value);
        }
    };

    // Marks the reply dropped if the job is destroyed without running.
    template <class T>
    struct DropGuard {
        explicit DropGuard(std::shared_ptr<Reply<T>> r) : reply(std::move(r)) {}
        ~DropGuard() { reply->drop(); }
        DropGuard(const DropGuard&) = delete;
        DropGuard& operator=(const DropGuard&) = delete;
        std::shared_ptr<Reply<T>> reply;
    };

    struct Channel {
        std::mutex mutex;
        std::condition_variable wake;
        std::deque<std::function<void(Ctx&)>> jobs;
        bool closed{false};
        bool ready{false};
        std::exception_ptr init_error{};
    };

    // Starts a worker and waits until its context is ready.
    std::shared_ptr<Channel> spawn(Duration wait) {
        auto channel = std::make_shared<Channel>();
        std::thread([channel, factory = factory_] { work(channel, factory); }).detach();
        std::unique_lock lock{channel->mutex};
        if (!channel->wake.wait_for(lock, wait, [&] { return channel->ready; })) {
            channel->closed = true;
            lock.unlock();
            channel->wake.notify_all();
            throw uia_error("UI Automation did not initialize in time");
        }
        if (channel->init_error) {
            std::rethrow_exception(channel->init_error);
        }
        return channel;
    }

    static void work(const std::shared_ptr<Channel>& channel, const Factory& factory) {
        std::unique_ptr<Ctx> ctx;
        try {
            ctx = factory();
        } catch (...) {
            {
                const std::lock_guard lock{channel->mutex};
                channel->init_error = std::current_exception();
                channel->ready = true;
            }
            channel->wake.notify_all();
            return;
        }
        {
            const std::lock_guard lock{channel->mutex};
            channel->ready = true;
        }
        channel->wake.notify_all();
        for (;;) {
            std::function<void(Ctx&)> job;
            {
                std::unique_lock lock{channel->mutex};
                channel->wake.wait(lock, [&] { return channel->closed || !channel->jobs.empty(); });
                if (channel->closed) {
                    break; // queued jobs are dropped with the channel
                }
                job = std::move(channel->jobs.front());
                channel->jobs.pop_front();
            }
            job(*ctx);
        }
        // `ctx` (and its COM objects) is destroyed here, on this thread.
    }

    // Lets the worker exit once its current call returns; never joined.
    void abandon() noexcept {
        if (!channel_) {
            return;
        }
        {
            const std::lock_guard lock{channel_->mutex};
            channel_->closed = true;
        }
        channel_->wake.notify_all();
        channel_.reset();
    }

    Factory factory_;
    std::shared_ptr<Channel> channel_;
};

// ---- COM declarations --------------------------------------------------------
//
// The MinGW-w64 uiautomationclient.h shipped with the GCC 12 toolchain is the
// Wine version: it defines the UIA_* property/pattern ids but declares none of
// the client interfaces (IUIAutomation, IUIAutomationElement, cache requests,
// pattern interfaces), their IIDs, CLSID_CUIAutomation(8) or the UIA_E_*
// codes. The declarations below are copied from the Windows SDK
// UIAutomationClient.h (10.0.26100.0) vtable order. Methods this client never
// calls are declared as numbered placeholder slots (`slot_N`, N = vtable
// index), and each interface is declared only up to its last used slot: only
// the slot positions matter for the calls made through them.
namespace com {

inline constexpr long kElementNotEnabled = static_cast<long>(0x80040200UL);   // UIA_E_ELEMENTNOTENABLED
inline constexpr long kElementNotAvailable = static_cast<long>(0x80040201UL); // UIA_E_ELEMENTNOTAVAILABLE
inline constexpr long kTimeout = static_cast<long>(0x80131505UL);             // UIA_E_TIMEOUT (COR_E_TIMEOUT)
inline constexpr int kTreeScopeElement = 0x1;
inline constexpr int kTreeScopeChildren = 0x2;

inline constexpr GUID kClsidCUIAutomation{
    0xff48dba4, 0x60ef, 0x4201, {0xaa, 0x87, 0x54, 0x10, 0x3e, 0xef, 0x59, 0x4e}};
inline constexpr GUID kClsidCUIAutomation8{
    0xe22ad333, 0xb25f, 0x460c, {0x83, 0xd0, 0x05, 0x81, 0x10, 0x73, 0x95, 0xc9}};
inline constexpr GUID kIidIUIAutomation{
    0x30cbe57d, 0xd9d0, 0x452a, {0xab, 0x13, 0x7a, 0xc5, 0xac, 0x48, 0x25, 0xee}};
inline constexpr GUID kIidIUIAutomation2{
    0x34723aff, 0x0c9d, 0x49d0, {0x98, 0x96, 0x7a, 0xb5, 0x2d, 0xf8, 0xcd, 0x8a}};
inline constexpr GUID kIidInvokePattern{
    0xfb377fbe, 0x8ea6, 0x46d5, {0x9c, 0x73, 0x64, 0x99, 0x64, 0x2d, 0x30, 0x59}};
inline constexpr GUID kIidTogglePattern{
    0x94cf8058, 0x9b8d, 0x4ab9, {0x8b, 0xfd, 0x4c, 0xd0, 0xa3, 0x3c, 0x8c, 0x70}};
inline constexpr GUID kIidSelectionItemPattern{
    0xa8efa66a, 0x0fda, 0x421a, {0x91, 0x94, 0x38, 0x02, 0x1f, 0x35, 0x78, 0xea}};
inline constexpr GUID kIidExpandCollapsePattern{
    0x619be086, 0x1f4e, 0x4ee4, {0xba, 0xfa, 0x21, 0x01, 0x28, 0x73, 0x87, 0x30}};
inline constexpr GUID kIidValuePattern{
    0xa94cd8b1, 0x0844, 0x4cd6, {0x9d, 0x2d, 0x64, 0x05, 0x37, 0xab, 0x39, 0xe9}};

#define CPPAUTOGUI_UIA_SLOT(n) virtual HRESULT STDMETHODCALLTYPE slot_##n() = 0;

struct IUIAutomationElement;

// No methods of its own.
struct IUIAutomationCondition : IUnknown {};

struct IUIAutomationCacheRequest : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE AddProperty(int property_id) = 0; // 3
    CPPAUTOGUI_UIA_SLOT(4)                                              // AddPattern
    CPPAUTOGUI_UIA_SLOT(5)                                              // Clone
    CPPAUTOGUI_UIA_SLOT(6)                                              // get_TreeScope
    virtual HRESULT STDMETHODCALLTYPE put_TreeScope(int scope) = 0;     // 7
    CPPAUTOGUI_UIA_SLOT(8)                                              // get_TreeFilter
    virtual HRESULT STDMETHODCALLTYPE put_TreeFilter(IUIAutomationCondition* filter) = 0; // 9
};

struct IUIAutomationElementArray : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE get_Length(int* length) = 0;                         // 3
    virtual HRESULT STDMETHODCALLTYPE GetElement(int index, IUIAutomationElement** out) = 0; // 4
};

struct IUIAutomationElement : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetFocus() = 0; // 3
    CPPAUTOGUI_UIA_SLOT(4)  // GetRuntimeId
    CPPAUTOGUI_UIA_SLOT(5)  // FindFirst
    CPPAUTOGUI_UIA_SLOT(6)  // FindAll
    CPPAUTOGUI_UIA_SLOT(7)  // FindFirstBuildCache
    CPPAUTOGUI_UIA_SLOT(8)  // FindAllBuildCache
    virtual HRESULT STDMETHODCALLTYPE BuildUpdatedCache(IUIAutomationCacheRequest* request,
                                                        IUIAutomationElement** updated) = 0; // 9
    CPPAUTOGUI_UIA_SLOT(10) // GetCurrentPropertyValue
    CPPAUTOGUI_UIA_SLOT(11) // GetCurrentPropertyValueEx
    virtual HRESULT STDMETHODCALLTYPE GetCachedPropertyValue(int property_id, VARIANT* value) = 0; // 12
    CPPAUTOGUI_UIA_SLOT(13) // GetCachedPropertyValueEx
    virtual HRESULT STDMETHODCALLTYPE GetCurrentPatternAs(int pattern_id, REFIID riid,
                                                          void** pattern) = 0; // 14
    CPPAUTOGUI_UIA_SLOT(15) // GetCachedPatternAs
    CPPAUTOGUI_UIA_SLOT(16) // GetCurrentPattern
    CPPAUTOGUI_UIA_SLOT(17) // GetCachedPattern
    CPPAUTOGUI_UIA_SLOT(18) // GetCachedParent
    virtual HRESULT STDMETHODCALLTYPE GetCachedChildren(IUIAutomationElementArray** children) = 0; // 19
    // 20..51: get_Current* properties.
    CPPAUTOGUI_UIA_SLOT(20) CPPAUTOGUI_UIA_SLOT(21) CPPAUTOGUI_UIA_SLOT(22) CPPAUTOGUI_UIA_SLOT(23)
    CPPAUTOGUI_UIA_SLOT(24) CPPAUTOGUI_UIA_SLOT(25) CPPAUTOGUI_UIA_SLOT(26) CPPAUTOGUI_UIA_SLOT(27)
    CPPAUTOGUI_UIA_SLOT(28) CPPAUTOGUI_UIA_SLOT(29) CPPAUTOGUI_UIA_SLOT(30) CPPAUTOGUI_UIA_SLOT(31)
    CPPAUTOGUI_UIA_SLOT(32) CPPAUTOGUI_UIA_SLOT(33) CPPAUTOGUI_UIA_SLOT(34) CPPAUTOGUI_UIA_SLOT(35)
    CPPAUTOGUI_UIA_SLOT(36) CPPAUTOGUI_UIA_SLOT(37) CPPAUTOGUI_UIA_SLOT(38) CPPAUTOGUI_UIA_SLOT(39)
    CPPAUTOGUI_UIA_SLOT(40) CPPAUTOGUI_UIA_SLOT(41) CPPAUTOGUI_UIA_SLOT(42) CPPAUTOGUI_UIA_SLOT(43)
    CPPAUTOGUI_UIA_SLOT(44) CPPAUTOGUI_UIA_SLOT(45) CPPAUTOGUI_UIA_SLOT(46) CPPAUTOGUI_UIA_SLOT(47)
    CPPAUTOGUI_UIA_SLOT(48) CPPAUTOGUI_UIA_SLOT(49) CPPAUTOGUI_UIA_SLOT(50) CPPAUTOGUI_UIA_SLOT(51)
    CPPAUTOGUI_UIA_SLOT(52) // get_CachedProcessId
    virtual HRESULT STDMETHODCALLTYPE get_CachedControlType(int* control_type) = 0; // 53
    CPPAUTOGUI_UIA_SLOT(54) // get_CachedLocalizedControlType
    virtual HRESULT STDMETHODCALLTYPE get_CachedName(BSTR* name) = 0; // 55
    CPPAUTOGUI_UIA_SLOT(56) // get_CachedAcceleratorKey
    CPPAUTOGUI_UIA_SLOT(57) // get_CachedAccessKey
    virtual HRESULT STDMETHODCALLTYPE get_CachedHasKeyboardFocus(BOOL* value) = 0;    // 58
    virtual HRESULT STDMETHODCALLTYPE get_CachedIsKeyboardFocusable(BOOL* value) = 0; // 59
    virtual HRESULT STDMETHODCALLTYPE get_CachedIsEnabled(BOOL* value) = 0;           // 60
    virtual HRESULT STDMETHODCALLTYPE get_CachedAutomationId(BSTR* id) = 0;           // 61
    CPPAUTOGUI_UIA_SLOT(62) // get_CachedClassName
    CPPAUTOGUI_UIA_SLOT(63) // get_CachedHelpText
    CPPAUTOGUI_UIA_SLOT(64) // get_CachedCulture
    CPPAUTOGUI_UIA_SLOT(65) // get_CachedIsControlElement
    CPPAUTOGUI_UIA_SLOT(66) // get_CachedIsContentElement
    virtual HRESULT STDMETHODCALLTYPE get_CachedIsPassword(BOOL* value) = 0; // 67
    CPPAUTOGUI_UIA_SLOT(68) // get_CachedNativeWindowHandle
    CPPAUTOGUI_UIA_SLOT(69) // get_CachedItemType
    virtual HRESULT STDMETHODCALLTYPE get_CachedIsOffscreen(BOOL* value) = 0; // 70
    CPPAUTOGUI_UIA_SLOT(71) // get_CachedOrientation
    CPPAUTOGUI_UIA_SLOT(72) // get_CachedFrameworkId
    CPPAUTOGUI_UIA_SLOT(73) // get_CachedIsRequiredForForm
    CPPAUTOGUI_UIA_SLOT(74) // get_CachedItemStatus
    virtual HRESULT STDMETHODCALLTYPE get_CachedBoundingRectangle(RECT* rect) = 0; // 75
};

struct IUIAutomation : IUnknown {
    CPPAUTOGUI_UIA_SLOT(3) // CompareElements
    CPPAUTOGUI_UIA_SLOT(4) // CompareRuntimeIds
    CPPAUTOGUI_UIA_SLOT(5) // GetRootElement
    CPPAUTOGUI_UIA_SLOT(6) // ElementFromHandle
    CPPAUTOGUI_UIA_SLOT(7) // ElementFromPoint
    CPPAUTOGUI_UIA_SLOT(8) // GetFocusedElement
    CPPAUTOGUI_UIA_SLOT(9) // GetRootElementBuildCache
    virtual HRESULT STDMETHODCALLTYPE ElementFromHandleBuildCache(
        void* hwnd, IUIAutomationCacheRequest* request, IUIAutomationElement** element) = 0; // 10
    CPPAUTOGUI_UIA_SLOT(11) // ElementFromPointBuildCache
    CPPAUTOGUI_UIA_SLOT(12) // GetFocusedElementBuildCache
    CPPAUTOGUI_UIA_SLOT(13) // CreateTreeWalker
    CPPAUTOGUI_UIA_SLOT(14) // get_ControlViewWalker
    CPPAUTOGUI_UIA_SLOT(15) // get_ContentViewWalker
    CPPAUTOGUI_UIA_SLOT(16) // get_RawViewWalker
    CPPAUTOGUI_UIA_SLOT(17) // get_RawViewCondition
    virtual HRESULT STDMETHODCALLTYPE get_ControlViewCondition(IUIAutomationCondition** c) = 0; // 18
    CPPAUTOGUI_UIA_SLOT(19) // get_ContentViewCondition
    virtual HRESULT STDMETHODCALLTYPE CreateCacheRequest(IUIAutomationCacheRequest** r) = 0; // 20
    // 21..57: conditions, event handlers, conversions, proxies, IAccessible.
    CPPAUTOGUI_UIA_SLOT(21) CPPAUTOGUI_UIA_SLOT(22) CPPAUTOGUI_UIA_SLOT(23) CPPAUTOGUI_UIA_SLOT(24)
    CPPAUTOGUI_UIA_SLOT(25) CPPAUTOGUI_UIA_SLOT(26) CPPAUTOGUI_UIA_SLOT(27) CPPAUTOGUI_UIA_SLOT(28)
    CPPAUTOGUI_UIA_SLOT(29) CPPAUTOGUI_UIA_SLOT(30) CPPAUTOGUI_UIA_SLOT(31) CPPAUTOGUI_UIA_SLOT(32)
    CPPAUTOGUI_UIA_SLOT(33) CPPAUTOGUI_UIA_SLOT(34) CPPAUTOGUI_UIA_SLOT(35) CPPAUTOGUI_UIA_SLOT(36)
    CPPAUTOGUI_UIA_SLOT(37) CPPAUTOGUI_UIA_SLOT(38) CPPAUTOGUI_UIA_SLOT(39) CPPAUTOGUI_UIA_SLOT(40)
    CPPAUTOGUI_UIA_SLOT(41) CPPAUTOGUI_UIA_SLOT(42) CPPAUTOGUI_UIA_SLOT(43) CPPAUTOGUI_UIA_SLOT(44)
    CPPAUTOGUI_UIA_SLOT(45) CPPAUTOGUI_UIA_SLOT(46) CPPAUTOGUI_UIA_SLOT(47) CPPAUTOGUI_UIA_SLOT(48)
    CPPAUTOGUI_UIA_SLOT(49) CPPAUTOGUI_UIA_SLOT(50) CPPAUTOGUI_UIA_SLOT(51) CPPAUTOGUI_UIA_SLOT(52)
    CPPAUTOGUI_UIA_SLOT(53) CPPAUTOGUI_UIA_SLOT(54) CPPAUTOGUI_UIA_SLOT(55) CPPAUTOGUI_UIA_SLOT(56)
    CPPAUTOGUI_UIA_SLOT(57)
};

struct IUIAutomation2 : IUIAutomation {
    CPPAUTOGUI_UIA_SLOT(58) // get_AutoSetFocus
    CPPAUTOGUI_UIA_SLOT(59) // put_AutoSetFocus
    virtual HRESULT STDMETHODCALLTYPE get_ConnectionTimeout(DWORD* ms) = 0;  // 60
    virtual HRESULT STDMETHODCALLTYPE put_ConnectionTimeout(DWORD ms) = 0;   // 61
    virtual HRESULT STDMETHODCALLTYPE get_TransactionTimeout(DWORD* ms) = 0; // 62
    virtual HRESULT STDMETHODCALLTYPE put_TransactionTimeout(DWORD ms) = 0;  // 63
};

struct IUIAutomationInvokePattern : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Invoke() = 0; // 3
};

struct IUIAutomationTogglePattern : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Toggle() = 0; // 3
};

struct IUIAutomationSelectionItemPattern : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Select() = 0; // 3
};

struct IUIAutomationExpandCollapsePattern : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE Expand() = 0;   // 3
    virtual HRESULT STDMETHODCALLTYPE Collapse() = 0; // 4
};

struct IUIAutomationValuePattern : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE SetValue(BSTR value) = 0;         // 3
    virtual HRESULT STDMETHODCALLTYPE get_CurrentValue(BSTR* value) = 0; // 4
};

#undef CPPAUTOGUI_UIA_SLOT

// Owning COM interface pointer (Release on destruction, AddRef on copy).
template <class I>
class ComPtr {
  public:
    ComPtr() noexcept = default;
    ComPtr(const ComPtr& other) noexcept : p_(other.p_) {
        if (p_ != nullptr) {
            p_->AddRef();
        }
    }
    ComPtr(ComPtr&& other) noexcept : p_(std::exchange(other.p_, nullptr)) {}
    ComPtr& operator=(ComPtr other) noexcept {
        std::swap(p_, other.p_);
        return *this;
    }
    ~ComPtr() { reset(); }

    void reset() noexcept {
        if (p_ != nullptr) {
            std::exchange(p_, nullptr)->Release();
        }
    }
    [[nodiscard]] I* get() const noexcept { return p_; }
    I* operator->() const noexcept { return p_; }
    I& operator*() const noexcept { return *p_; }
    explicit operator bool() const noexcept { return p_ != nullptr; }
    // Releases the current pointer and returns the slot for an out-parameter.
    [[nodiscard]] I** put() noexcept {
        reset();
        return &p_;
    }
    [[nodiscard]] void** put_void() noexcept { return reinterpret_cast<void**>(put()); }

  private:
    I* p_{nullptr};
};

} // namespace com

// ---- the COM client ----------------------------------------------------------

// Fail-safe hook around actions: `failsafe` runs before and after the
// action (throwing autogui::Error to refuse), then `pause` is slept.
struct Mutation {
    std::function<void()> failsafe{};
    std::chrono::milliseconds pause{0};
    // Copied to the COM worker. Must remain valid after the caller returns.
    Check worker_stop_guard{};
};

class UiAutomation {
  public:
    // Starts the worker thread and connects to UI Automation.
    UiAutomation();
    ~UiAutomation();
    UiAutomation(const UiAutomation&) = delete;
    UiAutomation& operator=(const UiAutomation&) = delete;
    UiAutomation(UiAutomation&&) noexcept;
    UiAutomation& operator=(UiAutomation&&) noexcept;

    // Walks `window` breadth-first within the option limits.
    [[nodiscard]] UiSnapshot snapshot_within(const autogui::Window& window,
                                             const UiSnapshotOptions& options, Duration timeout,
                                             const Check& check);
    // Re-walks `window` and returns the single element matching `selector`.
    [[nodiscard]] UiNode resolve_within(const autogui::Window& window, const UiSelector& selector,
                                        Duration timeout, const Check& check);
    // Resolves `selector` and performs `action` through its UIA pattern.
    UiNode act_within(const autogui::Window& window, const UiSelector& selector, UiAction action,
                      Duration timeout, const Check& check, const Mutation& mutation);
    // Sets the ValuePattern value and returns the value read back (empty
    // for password fields, whose value is never read).
    std::string set_value_within(const autogui::Window& window, const UiSelector& selector,
                                 std::string_view text, Duration timeout, const Check& check,
                                 const Mutation& mutation);

    // Live diagnostics for tests: IUIAutomation2 transaction timeout in ms
    // (nullopt when IUIAutomation2 is unavailable).
    [[nodiscard]] std::optional<unsigned long> transaction_timeout_ms();

  private:
    struct Engine;
    std::unique_ptr<Engine> engine_;
};

} // namespace cppautogui::native::parity::uia
