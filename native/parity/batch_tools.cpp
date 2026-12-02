// Port of rsautogui crates/control/src/mcp/batch.rs (commit 3e52013).
#include "batch_tools.hpp"

#include "errors.hpp"

#include <autogui/error.hpp>

#include <algorithm>
#include <exception>
#include <initializer_list>
#include <utility>

namespace cppautogui::native::parity {
namespace {

using autogui::Error;
using autogui::ErrorCode;
using nlohmann::json;

constexpr std::size_t max_steps = 8;
constexpr std::array<std::string_view, 3> forbidden{"run", "app_launch", "screensaver"};

template <std::size_t N>
bool listed(const std::array<std::string_view, N>& names, std::string_view name) noexcept {
    return std::find(names.begin(), names.end(), name) != names.end();
}

// serde's derived visitor for a `deny_unknown_fields` struct (keys sorted,
// first unknown key fails with serde's wording, raised by Args).
template <class F>
void visit_struct(const json& value, std::initializer_list<std::string_view> fields,
                  std::string_view type, F&& on_field) {
    if (!value.is_object()) {
        [[maybe_unused]] const Args reject(value, fields, type);
    }
    for (const auto& [key, field] : value.items()) {
        if (std::find(fields.begin(), fields.end(), key) == fields.end()) {
            [[maybe_unused]] const Args reject(value, fields, type);
        }
        on_field(key, field);
    }
}

struct RawStep {
    std::string tool;
    std::optional<json> arguments;
};

RawStep decode_step(const json& value) {
    std::optional<std::string> tool;
    std::optional<json> arguments;
    visit_struct(value, {"tool", "arguments"}, "struct Step",
                 [&](const std::string& key, const json& v) {
                     if (key == "tool") {
                         tool = to_string(v);
                     } else if (!v.is_null()) {
                         arguments = v;
                     }
                 });
    if (!tool) {
        invalid_arguments("missing field `tool`");
    }
    return RawStep{std::move(*tool), std::move(arguments)};
}

json failure(const std::string& tool, const std::exception_ptr& error) {
    return {{"tool", tool}, {"ok", false}, {"error", report(error).structured()}};
}

Check or_noop(const Check& check) { return check ? check : Check([] {}); }

} // namespace

Batch parse_batch(const json& args) {
    std::optional<std::vector<RawStep>> raw_steps;
    std::optional<std::uint64_t> settle_ms;
    std::optional<std::string> image;
    visit_struct(args, {"steps", "settle_ms", "image"}, "struct Args",
                 [&](const std::string& key, const json& v) {
                     if (key == "steps") {
                         std::vector<RawStep> steps;
                         for (const auto& step : to_sequence(v)) {
                             steps.push_back(decode_step(step));
                         }
                         raw_steps = std::move(steps);
                     } else if (v.is_null()) {
                         return;
                     } else if (key == "settle_ms") {
                         settle_ms = to_u64(v);
                     } else {
                         image = to_string(v);
                     }
                 });
    if (!raw_steps) {
        invalid_arguments("missing field `steps`");
    }
    if (raw_steps->empty() || raw_steps->size() > max_steps) {
        throw Error(ErrorCode::InvalidArgument, "steps must contain 1..8 entries");
    }
    const auto settle = settle_ms.value_or(100);
    if (settle > 2000) {
        throw Error(ErrorCode::InvalidArgument, "settle_ms must be 0..2000");
    }
    bool image_last = false;
    if (image && *image == "last") {
        image_last = true;
    } else if (image && *image != "none") {
        throw Error(ErrorCode::InvalidArgument, "image must be none or last");
    }
    Batch batch;
    batch.settle = std::chrono::milliseconds{static_cast<std::int64_t>(settle)};
    batch.image_last = image_last;
    for (auto& step : *raw_steps) {
        if (listed(forbidden, step.tool)) {
            throw Error(ErrorCode::InvalidArgument,
                        "run cannot contain run, app_launch or screensaver");
        }
        if (!listed(rsautogui_tool_names, step.tool)) {
            throw Error(ErrorCode::InvalidArgument, "unknown tool in steps");
        }
        json arguments = json::object();
        if (step.arguments) {
            if (!step.arguments->is_object()) {
                throw Error(ErrorCode::InvalidArgument, "step arguments must be an object");
            }
            arguments = std::move(*step.arguments);
        }
        batch.steps.push_back(BatchStep{std::move(step.tool), std::move(arguments)});
    }
    return batch;
}

BatchOutcome execute_batch(const Batch& batch, const StepFn& exec, const Check& check_in,
                           const Timing& timing) {
    const Check check = or_noop(check_in);
    json results = json::array();
    std::size_t completed = 0;
    json stopped_at = nullptr;
    std::optional<std::string> last_capture;
    std::optional<std::string> image;
    for (std::size_t index = 0; index < batch.steps.size(); ++index) {
        const auto& [tool, step_arguments] = batch.steps[index];
        try {
            check();
            if (index > 0) {
                paced_sleep(batch.settle, check, timing);
            }
            json arguments = step_arguments;
            const auto id = arguments.find("capture_id");
            if (id != arguments.end() && id->is_string() && *id == "$last") {
                if (!last_capture) {
                    throw Error(ErrorCode::InvalidArgument,
                                "$last used before any capture in this batch");
                }
                *id = *last_capture;
            }
            ToolResult result = exec(tool, arguments);
            // The capture_id in the step's structured result.
            if (result.data.is_object()) {
                const auto found = result.data.find("capture_id");
                if (found != result.data.end() && found->is_string()) {
                    last_capture = found->get<std::string>();
                }
            }
            if (batch.image_last && index + 1 == batch.steps.size() && result.png_base64) {
                image = std::move(result.png_base64);
            }
            results.push_back({{"tool", tool}, {"ok", true}, {"result", std::move(result.data)}});
            ++completed;
        } catch (...) {
            results.push_back(failure(tool, std::current_exception()));
            stopped_at = index;
            break;
        }
    }
    return BatchOutcome{
        {{"completed", completed}, {"stopped_at", std::move(stopped_at)}, {"results", std::move(results)}},
        std::move(image),
    };
}

std::optional<std::string> fatal_code(const json& summary) {
    const auto results = summary.find("results");
    if (results == summary.end() || !results->is_array() || results->empty()) {
        return std::nullopt;
    }
    const auto& last = results->back();
    if (!last.is_object()) {
        return std::nullopt;
    }
    const auto error = last.find("error");
    if (error == last.end() || !error->is_object()) {
        return std::nullopt;
    }
    const auto code = error->find("code");
    if (code == error->end() || !code->is_string()) {
        return std::nullopt;
    }
    const auto text = code->get<std::string>();
    if (text == "stopped" || text == "fail_safe" || text == "cancelled") {
        return text;
    }
    return std::nullopt;
}

bool run_is_error(const ToolResult& result) {
    return result.data.is_object() && result.data.contains("code") && fatal_code(result.data);
}

ToolResult call_batch(Session& session, const std::string& name, const json& args,
                      const Check& check,
                      const std::function<ToolResult(const std::string&, const json&)>& dispatch_step) {
    return call_batch(session, name, args, check, dispatch_step, Timing::real());
}

ToolResult call_batch(Session& /*session*/, const std::string& /*name*/, const json& args,
                      const Check& check,
                      const std::function<ToolResult(const std::string&, const json&)>& dispatch_step,
                      const Timing& timing) {
    const Batch batch = parse_batch(args);
    auto outcome = execute_batch(batch, dispatch_step, check, timing);
    if (const auto code = fatal_code(outcome.summary)) {
        outcome.summary["code"] = *code;
    }
    return ToolResult{std::move(outcome.summary), std::move(outcome.png_base64)};
}

} // namespace cppautogui::native::parity
