#include <sstream>

#include "autogui/error.hpp"
#include "autogui/mcp_server.hpp"
#include "test_framework.hpp"

int main() {
    using namespace autogui::mcp;
    autogui::test::Runner runner;

    runner.run("mcp_handshake_and_tools_list", [] {
        Server server([](std::string_view name, std::string_view, const CancelToken&) {
            if (name == "cursor_position") {
                return std::string{
                    "{\"content\":[{\"type\":\"text\",\"text\":\"ok\"}],\"isError\":false}"};
            }
            throw autogui::Error(autogui::ErrorCode::InvalidArgument, "unknown");
        });

        // Calling tools/list before initialize must fail with -32002
        const auto early =
            server.handle_line(R"({"jsonrpc":"2.0","id":1,"method":"tools/list","params":{}})");
        EXPECT_TRUE(early.has_value());
        EXPECT_TRUE(early->find("-32002") != std::string::npos);

        // Initialize with UTF-8 BOM stripped
        const auto init =
            server.handle_line("\xEF\xBB\xBF"
                               R"({"jsonrpc":"2.0","id":2,"method":"initialize","params":{}})");
        EXPECT_TRUE(init.has_value());
        EXPECT_TRUE(init->find("cppautogui-control") != std::string::npos);
        EXPECT_TRUE(server.is_initialized());
        EXPECT_TRUE(!server.is_ready());

        // Notification produces no reply and marks server ready
        const auto notif =
            server.handle_line(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");
        EXPECT_TRUE(!notif.has_value());
        EXPECT_TRUE(server.is_ready());

        const auto list =
            server.handle_line(R"({"jsonrpc":"2.0","id":3,"method":"tools/list","params":{}})");
        EXPECT_TRUE(list.has_value());
        EXPECT_TRUE(list->find("cursor_position") != std::string::npos);
    });

    runner.run("mcp_lock_free_cancel_token", [] {
        Server server([](std::string_view, std::string_view, const CancelToken&) {
            return std::string{"{\"content\":[],\"isError\":false}"};
        });
        (void)server.handle_line(R"({"jsonrpc":"2.0","id":1,"method":"initialize"})");
        (void)server.handle_line(R"({"jsonrpc":"2.0","method":"notifications/initialized"})");

        CancelToken token;
        token.cancel();
        const auto res = server.handle_line(
            R"({"jsonrpc":"2.0","id":4,"method":"tools/call","params":{"name":"cursor_position"}})",
            token);
        EXPECT_TRUE(res.has_value());
        EXPECT_TRUE(res->find("cancelled") != std::string::npos);
    });

    runner.run("mcp_stdio_round_trip", [] {
        Server server([](std::string_view, std::string_view, const CancelToken&) {
            return std::string{"{\"content\":[],\"isError\":false}"};
        });
        std::istringstream in(R"({"jsonrpc":"2.0","id":1,"method":"ping"})"
                              "\n");
        std::ostringstream out;
        server.run_stdio(in, out);
        EXPECT_TRUE(out.str().find("\"result\":{}") != std::string::npos);
    });

    return runner.exit_code();
}
