#pragma once

#include <cmath>
#include <exception>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace autogui::test {

struct Runner {
    int passed{0};
    int failed{0};

    template <typename Fn>
    void run(const char* name, Fn&& fn) {
        try {
            fn();
            ++passed;
            std::cout << "[PASS] " << name << '\n';
        } catch (const std::exception& ex) {
            ++failed;
            std::cerr << "[FAIL] " << name << ": " << ex.what() << '\n';
        }
    }

    [[nodiscard]] int exit_code() const noexcept {
        std::cout << "Summary: " << passed << " passed, " << failed << " failed\n";
        return failed == 0 ? 0 : 1;
    }
};

inline void expect(bool cond, const char* expr, int line) {
    if (!cond) {
        std::ostringstream oss;
        oss << "assertion failed at line " << line << ": " << expr;
        throw std::runtime_error(oss.str());
    }
}

}  // namespace autogui::test

#define EXPECT_TRUE(expr) ::autogui::test::expect(static_cast<bool>(expr), #expr, __LINE__)
#define EXPECT_EQ(a, b) ::autogui::test::expect((a) == (b), #a " == " #b, __LINE__)
#define EXPECT_NEAR(a, b, eps)     ::autogui::test::expect(std::abs((a) - (b)) <= (eps), #a " ~= " #b, __LINE__)
