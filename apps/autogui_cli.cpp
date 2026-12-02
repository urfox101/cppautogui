#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

#include "autogui/autogui.hpp"
#include "autogui/mcp_server.hpp"

int main(int argc, char** argv) {
    const std::string_view cmd = argc > 1 ? std::string_view{argv[1]} : std::string_view{"--help"};

    if (cmd == "--help" || cmd == "-h" || cmd == "help") {
        std::cout << "cppautogui-control 0.3.1 (C++20 rewrite of rsautogui)\n"
                  << "Usage:\n"
                  << "  cppautogui-control --help     Show this help\n"
                  << "  cppautogui-control --version  Print version\n"
                  << "  cppautogui-control doctor     Check platform and backend readiness\n"
                  << "  cppautogui-control mcp        Run bounded JSON-RPC 2.0 MCP server on stdio\n";
        return 0;
    }

    if (cmd == "--version" || cmd == "-V") {
        std::cout << "cppautogui-control 0.3.1\n";
        return 0;
    }

    if (cmd == "doctor") {
        autogui::AutoGui gui;
        const auto sz = gui.size();
        const auto pos = gui.position();
        std::cout << "platform: "
#ifdef _WIN32
                  << "windows (Win32 native backend)\n"
#else
                  << "non-windows (FakeBackend)\n"
#endif
                  << "screen_size: " << sz.width << "x" << sz.height << '\n'
                  << "cursor_position: (" << pos.x << ", " << pos.y << ")\n"
                  << "failsafe: " << (gui.settings().failsafe ? "on" : "off") << '\n'
                  << "stop_key: " << (gui.settings().stop_key ? "on (Ctrl+Alt+F12)" : "off")
                  << '\n';
        return 0;
    }

    if (cmd == "mcp") {
        autogui::AutoGui gui;
        autogui::mcp::Server server(
            [&gui](std::string_view name, std::string_view,
                   const autogui::mcp::CancelToken& cancel) -> std::string {
                if (cancel.is_cancelled()) {
                    throw autogui::Error(autogui::ErrorCode::Cancelled, "request cancelled");
                }
                if (name == "cursor_position") {
                    const auto p = gui.position();
                    std::ostringstream oss;
                    oss << "{\"content\":[{\"type\":\"text\",\"text\":\"{\\\"x\\\":" << p.x
                        << ",\\\"y\\\":" << p.y << "}\"}],\"isError\":false}";
                    return oss.str();
                }
                if (name == "screen_size") {
                    const auto s = gui.size();
                    std::ostringstream oss;
                    oss << "{\"content\":[{\"type\":\"text\",\"text\":\"{\\\"width\\\":" << s.width
                        << ",\\\"height\\\":" << s.height << "}\"}],\"isError\":false}";
                    return oss.str();
                }
                throw autogui::Error(autogui::ErrorCode::InvalidArgument, "unknown tool");
            });
        server.run_stdio(std::cin, std::cout);
        return 0;
    }

    std::cerr << "Unknown command: " << cmd << " (use --help)\n";
    return 2;
}
