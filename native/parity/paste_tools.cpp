#include "paste_tools.hpp"

#include "args_decode.hpp"
#include "locate_tools.hpp"
#include "session.hpp"

#include <autogui/clipboard.hpp>
#include <autogui/error.hpp>

#include <exception>
#include <thread>
#include <utility>

namespace cppautogui::native::parity {

PasteArgs parse_paste_args(const nlohmann::json& arguments) {
    using args::Kind;
    const nlohmann::json v = args::decode(arguments, "PasteText",
                                          {{"target", Kind::String, true},
                                           {"text", Kind::String, true},
                                           {"restore_clipboard", Kind::Bool, false}});
    PasteArgs out;
    out.target = v.at("target").get<std::string>();
    out.text = v.at("text").get<std::string>();
    if (v.contains("restore_clipboard")) {
        out.restore_clipboard = v.at("restore_clipboard").get<bool>();
    }
    return out;
}

std::size_t count_chars(std::string_view text) noexcept {
    std::size_t count = 0;
    for (const char c : text) {
        if ((static_cast<unsigned char>(c) & 0xC0U) != 0x80U) {
            ++count;
        }
    }
    return count;
}

std::size_t validate_paste_text(std::string_view text) {
    const std::size_t count = count_chars(text);
    if (count > kMaxPasteChars) {
        throw autogui::Error(autogui::ErrorCode::InvalidArgument,
                             "text exceeds 20000 characters; paste smaller chunks");
    }
    if (text.find('\0') != std::string_view::npos) {
        throw autogui::Error(autogui::ErrorCode::InvalidArgument, "text must not contain NUL");
    }
    return count;
}

std::string_view not_restored_note(bool restore, bool had_text) noexcept {
    if (!restore) {
        return "input sent; clipboard restore was disabled, so the pasted text remains on the "
               "clipboard";
    }
    if (!had_text) {
        return "input sent; the previous clipboard held no text (empty or non-text), so nothing "
               "was restored and the pasted text remains on the clipboard";
    }
    return "input sent; restoring the previous clipboard text failed, so the pasted text remains "
           "on the clipboard";
}

std::string paste_note(bool restored, bool restore, bool had_text) {
    std::string note = "input sent; capture/inspect the app to confirm its result";
    if (!restored) {
        note += ". ";
        note += not_restored_note(restore, had_text);
    }
    return note;
}

ClipboardOps system_clipboard() {
    return ClipboardOps{[] { return autogui::clipboard::get_text(); },
                        [](std::string_view text) { autogui::clipboard::set_text(text); }};
}

bool paste_through_clipboard(std::string_view text, bool restore, const ClipboardOps& clipboard,
                             const PasteSteps& steps) {
    if (count_chars(text) > kMaxPasteChars) {
        throw autogui::Error(autogui::ErrorCode::InvalidArgument,
                             "paste text exceeds 20000 characters");
    }
    if (text.find('\0') != std::string_view::npos) {
        throw autogui::Error(autogui::ErrorCode::InvalidArgument, "text must not contain NUL");
    }
    steps.before_action();
    std::optional<std::string> previous;
    if (restore) {
        previous = clipboard.get_text();
    }
    if (steps.before_clipboard) {
        steps.before_clipboard();
    }
    clipboard.set_text(text);
    // Errors up to here mean nothing was pasted. From the chord on the text
    // may already have reached the target, so no error is returned for the
    // rest of the call: an agent retrying would paste twice.
    std::exception_ptr chord_error;
    try {
        steps.send_paste_chord();
    } catch (...) {
        chord_error = std::current_exception();
    }
    steps.settle();
    bool restored = false;
    if (previous) {
        try {
            clipboard.set_text(*previous);
            restored = true;
        } catch (...) {
            restored = false;
        }
    }
    try {
        steps.after_write();
    } catch (...) {
        // A fail-safe trip here only reports the cursor position; the next
        // action runs the same check again.
    }
    if (chord_error) {
        std::rethrow_exception(chord_error);
    }
    return restored;
}

nlohmann::json paste_result(std::size_t characters, bool restored, bool restore, bool had_text) {
    return nlohmann::json{{"characters_sent", characters},
                          {"clipboard_restored", restored},
                          {"note", paste_note(restored, restore, had_text)}};
}

ToolResult call_paste(Session& session, const std::string& name, const json& arguments,
                      const Check& check) {
    const auto cancel = [&check] {
        if (check) {
            check();
        }
    };
    if (name != "paste_text") {
        throw autogui::Error(autogui::ErrorCode::FeatureDisabled, "paste_text");
    }
    const PasteArgs a = parse_paste_args(arguments);
    // Limits first: nothing below runs for text that can never be pasted.
    const std::size_t count = validate_paste_text(a.text);
    const bool restore = a.restore_clipboard.value_or(true);
    const autogui::Window window = session.target(a.target);
    session.activate(window, cancel);
    cancel();
    ensure_active(window);
    const ClipboardOps clipboard = system_clipboard();
    // Read before pasting so the note can tell "nothing to restore" apart from
    // "restore failed"; a read failure stops before any input is sent.
    const bool had_text = restore && clipboard.get_text().has_value();
    autogui::AutoGui& gui = session.gui();
    PasteSteps steps;
    steps.before_action = [&] {
        cancel();
        gui.check_safety();
    };
    steps.before_clipboard = steps.before_action;
    steps.send_paste_chord = [&] {
        ensure_active(window);
        cancel();
        gui.hotkey({"ctrl", "v"});
    };
    steps.settle = [] { std::this_thread::sleep_for(kPasteSettle); };
    steps.after_write = [&gui] { gui.check_safety(); };
    const bool restored = paste_through_clipboard(a.text, restore, clipboard, steps);
    return ToolResult{paste_result(count, restored, restore, had_text), std::nullopt};
}

} // namespace cppautogui::native::parity
