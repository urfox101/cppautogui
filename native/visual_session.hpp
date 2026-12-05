#pragma once

#include <memory>
#include <string>

#include <nlohmann/json.hpp>

namespace cppautogui::native {


class VisualSession {
  public:
    VisualSession();
    ~VisualSession();

    VisualSession(const VisualSession&) = delete;
    VisualSession& operator=(const VisualSession&) = delete;

    [[nodiscard]] nlohmann::json call(const std::string& name, const nlohmann::json& arguments);

  private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace cppautogui::native
