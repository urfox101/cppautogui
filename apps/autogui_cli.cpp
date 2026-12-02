#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <sstream>
#include <string>
#include <string_view>

#include "autogui/autogui.hpp"

namespace {

std::filesystem::path default_log_dir() {
#ifdef _WIN32
    if (const char* local = std::getenv("LOCALAPPDATA"); local != nullptr && *local != '\0') {
        return std::filesystem::path(local) / "AutoGui" / "logs";
    }
#endif
    return std::filesystem::temp_directory_path() / "cppautogui" / "logs";
}

} // namespace

int main(int argc, char** argv) {
    const std::string_view cmd = argc > 1 ? std::string_view{argv[1]} : std::string_view{"--help"};

    if (cmd == "--help" || cmd == "-h" || cmd == "help") {
        std::cout
            << "cppautogui-control 0.3.2 (Modern C++20 desktop automation & MCP server)\n"
            << "Usage:\n"
            << "  cppautogui-control --help     Show this help\n"
            << "  cppautogui-control --version  Print version\n"
            << "  cppautogui-control doctor     Check platform, backend, and capabilities\n"
            << "  cppautogui-control mcp        Run bounded JSON-RPC 2.0 MCP server on stdio\n";
        return 0;
    }

    if (cmd == "--version" || cmd == "-V") {
        std::cout << "cppautogui-control 0.3.2\n";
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
                  << "stop_key: " << (gui.settings().stop_key ? "on (Ctrl+Alt+F12)" : "off") << '\n'
                  << "fft_locate: enabled (auto-dispatch threshold > 2M ops)\n"
                  << "action_log_dir: " << default_log_dir().string() << '\n';
        return 0;
    }

    if (cmd == "mcp") {
        autogui::AutoGui gui;
        autogui::stop::StopLatch stop_latch;
        stop_latch.arm();
        autogui::ActionLogger logger(default_log_dir());
        autogui::McpSession session(gui, stop_latch, &logger);

        autogui::mcp::Server server(
            [&session](std::string_view name, std::string_view args_json,
                       const autogui::mcp::CancelToken& cancel) -> std::string {
                const std::string payload = session.call_tool(name, args_json, &cancel);
                std::ostringstream oss;
                oss << "{\"content\":[{\"type\":\"text\",\"text\":\""
                    << autogui::mcp::Server::json_escape(payload)
                    << "\"}],\"structuredContent\":" << payload << ",\"isError\":false}";
                return oss.str();
            });
        server.run_stdio(std::cin, std::cout);
        return 0;
    }

    std::cerr << "Unknown command: " << cmd << " (use --help)\n";
    return 2;
}
