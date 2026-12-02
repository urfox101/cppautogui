#include "autogui/mcp_server.hpp"

#include <cctype>
#include <sstream>

#include "autogui/error.hpp"

namespace autogui::mcp {

namespace {

std::string_view strip_bom(std::string_view line) noexcept {
    constexpr std::string_view kBom = "\xEF\xBB\xBF";
    if (line.starts_with(kBom)) {
        line.remove_prefix(kBom.size());
    }
    return line;
}

std::string_view trim(std::string_view s) noexcept {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) {
        s.remove_suffix(1);
    }
    return s;
}

std::string rpc_error(std::string_view id_raw, int code, std::string_view message) {
    std::ostringstream oss;
    oss << "{\"jsonrpc\":\"2.0\",\"id\":" << id_raw << ",\"error\":{\"code\":" << code
        << ",\"message\":\"" << Server::json_escape(message) << "\"}}";
    return oss.str();
}

std::string rpc_result(std::string_view id_raw, std::string_view result_json) {
    std::ostringstream oss;
    oss << "{\"jsonrpc\":\"2.0\",\"id\":" << id_raw << ",\"result\":" << result_json << "}";
    return oss.str();
}

std::size_t find_key_value_start(std::string_view json, std::string_view key) noexcept {
    const std::string needle = "\"" + std::string{key} + "\"";
    std::size_t pos = 0;
    while ((pos = json.find(needle, pos)) != std::string_view::npos) {
        std::size_t cur = pos + needle.size();
        while (cur < json.size() && std::isspace(static_cast<unsigned char>(json[cur]))) {
            ++cur;
        }
        if (cur < json.size() && json[cur] == ':') {
            ++cur;
            while (cur < json.size() && std::isspace(static_cast<unsigned char>(json[cur]))) {
                ++cur;
            }
            return cur;
        }
        pos += needle.size();
    }
    return std::string_view::npos;
}

}  // namespace

std::string Server::json_escape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (char ch : text) {
        switch (ch) {
            case '"':
                out += "\\\"";
                break;
            case '\\':
                out += "\\\\";
                break;
            case '\n':
                out += "\\n";
                break;
            case '\r':
                out += "\\r";
                break;
            case '\t':
                out += "\\t";
                break;
            default:
                out.push_back(ch);
                break;
        }
    }
    return out;
}

std::optional<std::string> Server::extract_json_string(std::string_view json,
                                                       std::string_view key) {
    const std::size_t start = find_key_value_start(json, key);
    if (start == std::string_view::npos || start >= json.size() || json[start] != '"') {
        return std::nullopt;
    }
    std::string out;
    bool escaped = false;
    for (std::size_t i = start + 1; i < json.size(); ++i) {
        const char ch = json[i];
        if (escaped) {
            switch (ch) {
                case 'n':
                    out.push_back('\n');
                    break;
                case 'r':
                    out.push_back('\r');
                    break;
                case 't':
                    out.push_back('\t');
                    break;
                default:
                    out.push_back(ch);
                    break;
            }
            escaped = false;
        } else if (ch == '\\') {
            escaped = true;
        } else if (ch == '"') {
            return out;
        } else {
            out.push_back(ch);
        }
    }
    return std::nullopt;
}

std::optional<std::string> Server::extract_json_id(std::string_view json) {
    const std::size_t start = find_key_value_start(json, "id");
    if (start == std::string_view::npos || start >= json.size()) {
        return std::nullopt;
    }
    if (json[start] == '"') {
        std::size_t i = start + 1;
        bool escaped = false;
        while (i < json.size()) {
            if (escaped) {
                escaped = false;
            } else if (json[i] == '\\') {
                escaped = true;
            } else if (json[i] == '"') {
                return std::string{json.substr(start, i - start + 1)};
            }
            ++i;
        }
        return std::nullopt;
    }
    std::size_t end = start;
    if (json[end] == '-') {
        ++end;
    }
    while (end < json.size() && std::isdigit(static_cast<unsigned char>(json[end]))) {
        ++end;
    }
    if (end > start) {
        return std::string{json.substr(start, end - start)};
    }
    return std::nullopt;
}

Server::Server(ToolHandler handler) : handler_(std::move(handler)) {}

std::optional<std::string> Server::handle_line(std::string_view raw_line,
                                               const CancelToken& cancel) {
    const std::string_view line = trim(strip_bom(raw_line));
    if (line.empty()) {
        return std::nullopt;
    }
    if (line.size() > kMaxMessageBytes) {
        return rpc_error("null", -32600, "MCP message exceeds 1 MiB");
    }
    if (line.front() != '{' || line.back() != '}') {
        return rpc_error("null", -32700, "Parse error");
    }

    const auto version = extract_json_string(line, "jsonrpc");
    const auto method = extract_json_string(line, "method");
    const auto id = extract_json_id(line);
    if (version != "2.0" || !method) {
        return rpc_error(id.value_or("null"), -32600, "Invalid JSON-RPC request");
    }

    // Notifications (no id) never return a response.
    if (!id) {
        if (*method == "notifications/initialized" && initialized_) {
            ready_ = true;
        } else if (*method == "notifications/cancelled") {
            if (const auto req_id = extract_json_string(line, "requestId")) {
                std::lock_guard<std::mutex> lock(pending_mutex_);
                if (const auto it = pending_.find("\"" + *req_id + "\""); it != pending_.end()) {
                    it->second.cancel();
                }
            }
        }
        return std::nullopt;
    }

    if (*method == "ping") {
        return rpc_result(*id, "{}");
    }

    if (*method == "initialize") {
        if (initialized_) {
            return rpc_error(*id, -32600, "Already initialized");
        }
        initialized_ = true;
        std::ostringstream oss;
        oss << "{\"protocolVersion\":\"" << kProtocolVersion
            << "\",\"capabilities\":{\"tools\":{\"listChanged\":false}},"
            << "\"serverInfo\":{\"name\":\"cppautogui-control\",\"version\":\"0.3.1\"}}";
        return rpc_result(*id, oss.str());
    }

    if (!ready_) {
        return rpc_error(*id, -32002, "Initialize and send notifications/initialized first");
    }

    if (*method == "tools/list") {
        return rpc_result(
            *id,
            "{\"tools\":[{\"name\":\"cursor_position\",\"description\":\"Read cursor coordinates\"},"
            "{\"name\":\"screen_size\",\"description\":\"Read primary monitor size\"}]}");
    }

    if (*method == "tools/call") {
        const auto tool_name = extract_json_string(line, "name");
        if (!tool_name) {
            return rpc_error(*id, -32602, "Tool name required");
        }
        if (cancel.is_cancelled()) {
            return rpc_result(
                *id, "{\"content\":[{\"type\":\"text\",\"text\":\"cancelled\"}],\"isError\":true}");
        }
        try {
            const std::string output = handler_(*tool_name, line, cancel);
            return rpc_result(*id, output);
        } catch (const Error& e) {
            std::ostringstream oss;
            oss << "{\"content\":[{\"type\":\"text\",\"text\":\"" << json_escape(e.what())
                << "\"}],\"structuredContent\":{\"code\":\"" << error_code_name(e.code())
                << "\"},\"isError\":true}";
            return rpc_result(*id, oss.str());
        }
    }

    return rpc_error(*id, -32601, "Method not found");
}

void Server::run_stdio(std::istream& in, std::ostream& out) {
    std::string line;
    while (std::getline(in, line)) {
        if (line.size() > kMaxMessageBytes) {
            out << rpc_error("null", -32600, "MCP message exceeds 1 MiB") << '\n';
            out.flush();
            break;
        }
        CancelToken token;
        if (const auto reply = handle_line(line, token)) {
            out << *reply << '\n';
            out.flush();
        }
    }
}

}  // namespace autogui::mcp
