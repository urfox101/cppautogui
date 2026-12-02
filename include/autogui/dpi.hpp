#pragma once

namespace autogui {

class DpiGuard {
  public:
    DpiGuard();
    ~DpiGuard() noexcept;

    DpiGuard(const DpiGuard&) = delete;
    DpiGuard& operator=(const DpiGuard&) = delete;

  private:
    void* previous_{nullptr};
};

} // namespace autogui
