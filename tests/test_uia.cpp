#include <atomic>
#include <thread>

#include "autogui/uia.hpp"
#include "test_framework.hpp"

int main() {
    using namespace autogui;
    test::Runner runner;

    runner.run("selector_exact_contains_prefix_ambiguous_not_found", [] {
        UiSnapshot snap;
        UiNode n1;
        n1.ref = "e1";
        n1.role = "Button";
        n1.name = "Save Draft";
        n1.patterns = UiPattern::Invoke | UiPattern::Focus;
        UiNode n2;
        n2.ref = "e2";
        n2.role = "Button";
        n2.name = "Save As";
        n2.patterns = UiPattern::Invoke;
        snap.nodes = {n1, n2};

        UiSelector exact;
        exact.name = "Save Draft";
        exact.name_match = NameMatch::Exact;
        EXPECT_EQ(snap.select(exact).ref, "e1");

        UiSelector prefix;
        prefix.name = "Save";
        prefix.name_match = NameMatch::Prefix;
        bool ambiguous = false;
        try {
            (void)snap.select(prefix);
        } catch (const Error& e) {
            ambiguous = (e.code() == ErrorCode::AmbiguousElement);
        }
        EXPECT_TRUE(ambiguous);

        prefix.index = 1U;
        EXPECT_EQ(snap.select(prefix).ref, "e2");

        UiSelector missing;
        missing.name = "Delete";
        missing.name_match = NameMatch::Contains;
        bool not_found = false;
        try {
            (void)snap.select(missing);
        } catch (const Error& e) {
            not_found = (e.code() == ErrorCode::ElementNotFound);
        }
        EXPECT_TRUE(not_found);
    });

    runner.run("password_value_redaction_and_utf8_cap_name", [] {
        UiNode secret;
        secret.ref = "e1";
        secret.role = "Edit";
        secret.value = "s3cr3t";
        secret.is_password = true;
        EXPECT_TRUE(!UiAutomation::visible_value(secret).has_value());

        UiNode plain = secret;
        plain.is_password = false;
        EXPECT_EQ(UiAutomation::visible_value(plain).value(), "s3cr3t");

        const std::string capped = UiAutomation::cap_name("你好世界測試", 3);
        EXPECT_EQ(capped, "你好世...");
    });

    runner.run("cancel_token_atomic_race_single_winner", [] {
        CancelToken token;
        std::atomic<int> act_wins{0};
        std::atomic<int> cancel_wins{0};
        {
            std::jthread t1([&] {
                if (token.try_begin_act()) {
                    act_wins.fetch_add(1);
                }
            });
            std::jthread t2([&] {
                if (token.try_cancel()) {
                    cancel_wins.fetch_add(1);
                }
            });
        }
        EXPECT_EQ(act_wins.load() + cancel_wins.load(), 1);
    });

    runner.run("tree_formatting_and_truncation_marker", [] {
        UiSnapshot snap;
        UiNode root;
        root.ref = "e1";
        root.role = "Window";
        root.name = "App";
        UiNode child;
        child.ref = "e2";
        child.role = "Button";
        child.name = "OK";
        child.parent_index = 0U;
        snap.nodes = {root, child};
        snap.truncated = true;
        const std::string tree = snap.format_tree();
        EXPECT_TRUE(tree.find("e1 Window") != std::string::npos);
        EXPECT_TRUE(tree.find("  e2 Button") != std::string::npos);
        EXPECT_TRUE(tree.find("truncated") != std::string::npos);
    });

#ifndef _WIN32
    runner.run("non_windows_live_uia_returns_unsupported", [] {
        UiAutomation uia;
        bool unsupported = false;
        try {
            (void)uia.snapshot();
        } catch (const Error& e) {
            unsupported = (e.code() == ErrorCode::UnsupportedPlatform);
        }
        EXPECT_TRUE(unsupported);
    });
#endif

    return runner.exit_code();
}
