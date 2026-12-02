#pragma once

#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "autogui/types.hpp"

namespace autogui {

class Backend {
  public:
    virtual ~Backend() = default;

    Backend(const Backend&) = delete;
    Backend& operator=(const Backend&) = delete;

    [[nodiscard]] virtual Point mouse_pos() const = 0;
    virtual void move_mouse(Point p) = 0;
    virtual void button(MouseButton b, bool down) = 0;
    virtual void scroll(std::int32_t dy, std::int32_t dx) = 0;
    virtual void key(std::string_view name, bool down) = 0;
    virtual void text(std::string_view utf8) = 0;
    [[nodiscard]] virtual Size screen_size() const = 0;
    [[nodiscard]] virtual Screenshot capture(std::optional<Rect> region) const = 0;

  protected:
    Backend() = default;
};

class FakeBackend final : public Backend {
  public:
    FakeBackend(std::int32_t width, std::int32_t height);

    [[nodiscard]] Point mouse_pos() const override;
    void move_mouse(Point p) override;
    void button(MouseButton b, bool down) override;
    void scroll(std::int32_t dy, std::int32_t dx) override;
    void key(std::string_view name, bool down) override;
    void text(std::string_view utf8) override;
    [[nodiscard]] Size screen_size() const override;
    [[nodiscard]] Screenshot capture(std::optional<Rect> region) const override;

    void set_pos(Point p);
    void set_screen(Screenshot shot);
    [[nodiscard]] std::vector<std::string> events() const;
    [[nodiscard]] std::vector<std::string> held_keys() const;

  private:
    void record(std::string event);

    mutable std::mutex mutex_;
    Point pos_{};
    Size size_{};
    Screenshot screen_{};
    std::vector<std::string> events_{};
    std::vector<std::string> held_{};
};

[[nodiscard]] std::unique_ptr<Backend> make_default_backend();

} // namespace autogui
