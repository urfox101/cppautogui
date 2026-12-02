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
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front())) != 0) {
        s.remove_prefix(1);
    }
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())) != 0) {
        s.remove_suffix(1);
    }
    return s;
}

std::size_t skip_ws(std::string_view s, std::size_t i) noexcept {
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])) != 0) {
        ++i;
    }
    return i;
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

/// Lexical JSON key scanner that never matches inside string values (no -Wrestrict concat).
std::size_t find_key_value_start(std::string_view json, std::string_view key,
                                 bool top_level_only = false) noexcept {
    std::size_t i = skip_ws(json, 0);
    if (i >= json.size() || json[i] != '{') {
        return std::string_view::npos;
    }
    int depth = 0;
    bool in_str = false;
    bool esc = false;
    while (i < json.size()) {
        const char c = json[i];
        if (in_str) {
            if (esc) {
                esc = false;
            } else if (c == '\\') {
                esc = true;
            } else if (c == '"') {
                in_str = false;
            }
            ++i;
            continue;
        }
        if (c == '{' || c == '[') {
            ++depth;
            ++i;
            continue;
        }
        if (c == '}' || c == ']') {
            --depth;
            ++i;
            continue;
        }
        if (c == '"' && (!top_level_only || depth == 1)) {
            const std::size_t key_start = i + 1;
            ++i;
            bool k_esc = false;
            while (i < json.size()) {
                const char kc = json[i];
                if (k_esc) {
                    k_esc = false;
                } else if (kc == '\\') {
                    k_esc = true;
                } else if (kc == '"') {
                    break;
                }
                ++i;
            }
            if (i >= json.size()) {
                return std::string_view::npos;
            }
            const std::string_view found = json.substr(key_start, i - key_start);
            ++i;
            const std::size_t after_ws = skip_ws(json, i);
            if (after_ws < json.size() && json[after_ws] == ':') {
                const std::size_t val_start = skip_ws(json, after_ws + 1);
                if (found == key) {
                    return val_start;
                }
                i = after_ws + 1;
                continue;
            }
            continue;
        }
        if (c == '"') {
            in_str = true;
        }
        ++i;
    }
    return std::string_view::npos;
}

std::string extract_json_object(std::string_view json, std::string_view key) {
    const std::size_t start = find_key_value_start(json, key, false);
    if (start == std::string_view::npos || start >= json.size() || json[start] != '{') {
        return "{}";
    }
    int depth = 0;
    bool in_str = false;
    bool esc = false;
    for (std::size_t i = start; i < json.size(); ++i) {
        const char c = json[i];
        if (in_str) {
            if (esc) {
                esc = false;
            } else if (c == '\\') {
                esc = true;
            } else if (c == '"') {
                in_str = false;
            }
        } else if (c == '"') {
            in_str = true;
        } else if (c == '{') {
            ++depth;
        } else if (c == '}') {
            --depth;
            if (depth == 0) {
                return std::string{json.substr(start, i - start + 1)};
            }
        }
    }
    return "{}";
}

constexpr std::string_view kToolsListJson =
    "{\"tools\":["
    "{\"name\":\"session_status\",\"description\":\"Inspect session stop/capture/screensaver "
    "state\"},"
    "{\"name\":\"cursor_position\",\"description\":\"Read cursor coordinates\"},"
    "{\"name\":\"screen_size\",\"description\":\"Read primary monitor size\"},"
    "{\"name\":\"capture\",\"description\":\"Capture screen and issue a single-use capture_id\"},"
    "{\"name\":\"click_at\",\"description\":\"Click image-relative coordinates with a "
    "capture_id\"},"
    "{\"name\":\"pointer_move\",\"description\":\"Move pointer using a capture_id\"},"
    "{\"name\":\"drag\",\"description\":\"Drag between two coordinates using a capture_id\"},"
    "{\"name\":\"scroll\",\"description\":\"Scroll wheel using a capture_id\"},"
    "{\"name\":\"type_text\",\"description\":\"Type UTF-8 text (redacted in action logs)\"},"
    "{\"name\":\"hotkey\",\"description\":\"Press key chord (blocks Ctrl+Alt+F12)\"},"
    "{\"name\":\"wait_change\",\"description\":\"Wait for pixels to change on screen\"},"
    "{\"name\":\"screensaver\",\"description\":\"Query, pause, or resume screensaver lease\"},"
    "{\"name\":\"run\",\"description\":\"Run up to 8 sequential tool steps supporting $last\"}"
    "]}";

} // namespace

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
    const std::size_t start = find_key_value_start(json, key, false);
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
    const std::size_t start = find_key_value_start(json, "id", true);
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
    while (end < json.size() && std::isdigit(static_cast<unsigned char>(json[end])) != 0) {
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
            << "\"serverInfo\":{\"name\":\"cppautogui-control\",\"version\":\"0.3.2\"}}";
        return rpc_result(*id, oss.str());
    }

    if (!ready_) {
        return rpc_error(*id, -32002, "Initialize and send notifications/initialized first");
    }

    if (*method == "tools/list") {
        return rpc_result(*id, kToolsListJson);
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
        const std::string arguments_json = extract_json_object(line, "arguments");
        try {
            const std::string output = handler_(*tool_name, arguments_json, cancel);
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

} // namespace autogui::mcp
