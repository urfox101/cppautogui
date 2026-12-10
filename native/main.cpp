#include "activity_log.hpp"
#include "capture.hpp"
#include "catalog.hpp"
#include "parity/screensaver_tools.hpp"
#include "visual_session.hpp"

#include <autogui/gui.hpp>
#include <autogui/mcp_server.hpp>
#include <iostream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {
using nlohmann::json;
using namespace cppautogui::native;
constexpr std::string_view version{CPP_AUTOGUI_VERSION};

json rpc_result(const json& id, json result) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"result", std::move(result)}};
}

json rpc_error(const json& id, int code, std::string_view message) {
    return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
}

class Endpoint {
public:
    std::optional<json> handle(const std::string_view line) {
        if (line.find_first_not_of(" \r\n\t") == std::string_view::npos) return std::nullopt;
        const auto limit_depth = [](int depth, json::parse_event_t, json&) {
            if (depth > 64) throw std::invalid_argument("JSON nesting limit exceeded");
            return true;
        };
        json req;
        try { req = json::parse(line, limit_depth); }
        catch (const std::exception&) { return rpc_error(nullptr, -32700, "Invalid JSON"); }
        if (!req.is_object() || !req.contains("method") || !req["method"].is_string() ||
            !req.contains("jsonrpc") || req["jsonrpc"] != "2.0")
            return rpc_error(nullptr, -32600, "Invalid JSON-RPC request");
        const auto& method = req.at("method");
        if (!req.contains("id")) {
            if (method == "notifications/initialized" && initialized_) ready_ = true;
            return std::nullopt;
        }
        const auto& id = req.at("id");
        if (!id.is_string() && !id.is_number_integer()) return rpc_error(nullptr, -32600, "Invalid id");
        if (method == "ping") return rpc_result(id, json::object());
        if (method == "initialize") {
            if (initialized_) return rpc_error(id, -32600, "Already initialized");
            initialized_ = true;
            return rpc_result(id, {{"protocolVersion", autogui::mcp::kProtocolVersion},
                {"capabilities", {{"tools", {{"listChanged", false}}}}},
                {"serverInfo", {{"name", "cppautogui-control"}, {"version", version}}}});
        }
        if (!ready_) return rpc_error(id, -32002, "Initialize and send notifications/initialized first");
        if (method == "tools/list") return rpc_result(id, {{"tools", served_catalog()}});
        if (method != "tools/call") return rpc_error(id, -32601, "Method not found");
        if (!req.contains("params") || !req["params"].is_object())
            return rpc_error(id, -32602, "Expected tool parameters");
        const auto& params = req.at("params");
        if (!params.contains("name") || !params["name"].is_string())
            return rpc_error(id, -32602, "Expected tool name");
        try {
            if (!session_) session_.emplace();
            return rpc_result(id, session_->call(params["name"].get_ref<const std::string&>(),
                                                  params.value("arguments", json::object())));
        } catch (const std::exception&) {
            return rpc_error(id, -32603, "Desktop session unavailable");
        }
    }

private:
    bool initialized_{};
    bool ready_{};
    std::optional<VisualSession> session_;
};

int serve() {
    Endpoint endpoint;
    // Keep the one-MiB SDK request limit even for an unterminated line.
    std::vector<char> buffer(autogui::mcp::kMaxMessageBytes + 2);
    while (std::cin.getline(buffer.data(), static_cast<std::streamsize>(buffer.size()))) {
        auto size = static_cast<std::size_t>(std::cin.gcount());
        if (!std::cin.eof() && size > 0) --size; // getline counted the newline.
        if (size > autogui::mcp::kMaxMessageBytes) {
            std::cout << rpc_error(nullptr, -32600, "MCP message exceeds 1 MiB").dump() << '\n';
            return 1;
        }
        if (auto response = endpoint.handle({buffer.data(), size})) {
            // A reply must never end the connection: replace bytes that are not UTF-8.
            std::cout << response->dump(-1, ' ', false, nlohmann::json::error_handler_t::replace)
                      << '\n' << std::flush;
        }
    }
    if (!std::cin.eof()) {
        std::cout << rpc_error(nullptr, -32600, "MCP message exceeds 1 MiB").dump() << '\n';
        return 1;
    }
    return 0;
}
}

int main(int argc, char** argv) {
    try {
        if (argc == 5 && std::string_view(argv[1]) == parity::screensaver::pause_helper_command) {
            return parity::screensaver::run_pause_helper(argv[2], argv[3], argv[4]);
        }
        const std::string_view command = argc == 2 ? argv[1] : "";
        if (command == "--version") {
            std::cout << "cppautogui-control " << version << '\n';
            return 0;
        }
        if (argc == 1 || command == "--help" || command == "-h") {
            std::cout << "cppautogui-control " << version << "\n"
                         "  --version  Print version\n  doctor     Inspect the Windows desktop backend\n"
                         "  mcp        Serve desktop automation over MCP stdio\n";
            return 0;
        }
        if (command != "mcp" && command != "doctor") {
            std::cerr << "Unknown command. Use --help.\n";
            return 2;
        }
        const auto awareness = initialize_process_dpi();
        if (command == "mcp") return serve();
        autogui::AutoGui gui;
        const auto size = gui.size();
        const auto pos = gui.position();
        std::cout << "platform: windows (Win32 native backend)\nscreen_size: " << size.width << 'x'
                  << size.height << "\ncursor_position: (" << pos.x << ", " << pos.y
                  << ")\ndpi_awareness: " << (awareness == DpiAwareness::system ? "system" : "per-monitor")
                  << "\nfailsafe: " << (gui.settings().failsafe ? "on" : "off")
                  << "\nstop_key: " << (gui.settings().stop_key ? "on (Ctrl+Alt+F12)" : "off")
                  << "\nfft_locate: enabled (auto-dispatch threshold > 2M ops)\n";
        std::cout << "action_log_dir: " << action_log_directory().string() << '\n';
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "cppautogui-control: " << error.what() << '\n';
        return 1;
    }
}
