#include <chrono>
#include <filesystem>

#include "autogui/mcp_session.hpp"
#include "test_framework.hpp"

int main() {
    using namespace autogui;
    test::Runner runner;

    runner.run("action_log_redacts_sensitive_text_and_prunes_30_days", [] {
        const std::string r1 = redact_tool_args("type_text", R"({"text":"MySecretPassword123"})");
        EXPECT_TRUE(r1.find("MySecretPassword123") == std::string::npos);
        EXPECT_EQ(r1, R"({"text_chars":19})");

        const std::string r2 = redact_tool_args("ui_set_value", R"({"value":"你好世界"})");
        EXPECT_TRUE(r2.find("你好世界") == std::string::npos);
        EXPECT_EQ(r2, R"({"text_chars":4})");

        const std::vector<std::string> names = {
            "actions-2026-10-01.jsonl",
            "actions-2026-11-02.jsonl",
            "actions-2026-12-01.jsonl",
            "notes.txt",
        };
        const auto expired = find_expired_logs(names, "2026-12-02", 30);
        EXPECT_EQ(expired.size(), 1U);
        EXPECT_EQ(expired[0], "actions-2026-10-01.jsonl");
    });

    runner.run("capture_proof_single_use_ttl_and_invalidation", [] {
        auto fake = std::make_unique<FakeBackend>(200, 100);
        AutoGui gui(std::move(fake));
        gui.settings_mut().pause = std::chrono::milliseconds{0};
        stop::StopLatch latch;

        auto now = std::chrono::steady_clock::now();
        McpSession session(gui, latch, nullptr, [&] { return now; });

        const std::string cap = session.call_tool("capture", "{}");
        const auto cid = mcp::Server::extract_json_string(cap, "capture_id");
        EXPECT_TRUE(cid.has_value());

        (void)session.call_tool("click_at", R"({"capture_id":")" + *cid + R"(","x":10,"y":20})");

        bool reused = false;
        try {
            (void)session.call_tool("click_at",
                                    R"({"capture_id":")" + *cid + R"(","x":10,"y":20})");
        } catch (const Error& e) {
            reused = (e.code() == ErrorCode::InvalidArgument);
        }
        EXPECT_TRUE(reused);

        const std::string cap2 = session.call_tool("capture", "{}");
        const auto cid2 = mcp::Server::extract_json_string(cap2, "capture_id");
        now += std::chrono::seconds{61};
        bool expired = false;
        try {
            (void)session.call_tool("click_at", R"({"capture_id":")" + *cid2 + R"(","x":5,"y":5})");
        } catch (const Error& e) {
            expired = (e.code() == ErrorCode::InvalidArgument);
        }
        EXPECT_TRUE(expired);

        (void)session.call_tool("capture", "{}");
        EXPECT_TRUE(session.active_capture_proof().has_value());
        (void)session.call_tool("type_text", R"({"text":"abc"})");
        EXPECT_TRUE(!session.active_capture_proof().has_value());
    });

    runner.run("stop_latch_and_forbidden_stop_hotkey", [] {
        auto fake = std::make_unique<FakeBackend>(200, 100);
        AutoGui gui(std::move(fake));
        gui.settings_mut().pause = std::chrono::milliseconds{0};
        stop::StopLatch latch;
        McpSession session(gui, latch);

        bool denied = false;
        try {
            (void)session.call_tool("hotkey", R"({"keys":["ctrl","alt","f12"]})");
        } catch (const Error& e) {
            denied = (e.code() == ErrorCode::PermissionDenied);
        }
        EXPECT_TRUE(denied);

        latch.trip();
        EXPECT_TRUE(session.call_tool("session_status").find("\"stopped\":true") !=
                    std::string::npos);
        EXPECT_TRUE(session.call_tool("cursor_position").find("\"x\":") != std::string::npos);

        bool blocked = false;
        try {
            (void)session.call_tool("type_text", R"({"text":"hello"})");
        } catch (const Error& e) {
            blocked = (e.code() == ErrorCode::Stopped);
        }
        EXPECT_TRUE(blocked);
    });

    runner.run("depth_guard_restores_depth_on_exception", [] {
        auto fake = std::make_unique<FakeBackend>(200, 100);
        AutoGui gui(std::move(fake));
        gui.settings_mut().pause = std::chrono::milliseconds{0};
        stop::StopLatch latch;
        McpSession session(gui, latch);

        bool failed = false;
        try {
            (void)session.call_tool("run", R"({"steps":[{"tool":"nonexistent"}]})");
        } catch (const Error&) {
            failed = true;
        }
        EXPECT_TRUE(failed);
        EXPECT_EQ(session.run_depth(), 0U);
    });

    runner.run("regression_drag_bounds_last_ref_jsonl_injection_and_json_spoofing", [] {
        // C-2: JSONL injection prevented
        const std::string injected = redact_tool_args("click_at", R"({"x":1},"injected":true)");
        EXPECT_TRUE(injected.find("_raw_invalid_json") != std::string::npos);

        auto fake = std::make_unique<FakeBackend>(200, 100);
        auto* raw = fake.get();
        AutoGui gui(std::move(fake));
        gui.settings_mut().pause = std::chrono::milliseconds{0};
        stop::StopLatch latch;
        McpSession session(gui, latch);

        // C-4: drag out-of-bounds rejected
        const std::string cap = session.call_tool("capture", "{}");
        const auto cid = mcp::Server::extract_json_string(cap, "capture_id");
        bool drag_oob = false;
        try {
            (void)session.call_tool("drag", R"({"capture_id":")" + *cid +
                                                R"(","x1":10,"y1":10,"x2":999,"y2":10})");
        } catch (const Error& e) {
            drag_oob = (e.code() == ErrorCode::InvalidArgument);
        }
        EXPECT_TRUE(drag_oob);

        // C-5: handle_run resolves "$last" from prior capture
        const std::string batch_out = session.call_tool(
            "run",
            R"({"steps":[{"tool":"capture"},{"tool":"click_at","capture_id":"$last","x":15,"y":25}]})");
        EXPECT_TRUE(batch_out.find("\"ok\":true") != std::string::npos);

        // C-6: string value containing "\"x\": 999" must NOT spoof real top-level "x"
        const std::string cap2 = session.call_tool("capture", "{}");
        const auto cid2 = mcp::Server::extract_json_string(cap2, "capture_id");
        (void)session.call_tool("click_at", R"({"note":"\"x\": 999","capture_id":")" + *cid2 +
                                                R"(","x":12,"y":34})");
        EXPECT_EQ(raw->mouse_pos(), (Point{12, 34}));
    });

    return runner.exit_code();
}
