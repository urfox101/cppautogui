#include "autogui/dpi.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace autogui {

DpiGuard::DpiGuard() {
#ifdef _WIN32
    previous_ = reinterpret_cast<void*>(
        SetThreadDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2));
#endif
}

DpiGuard::~DpiGuard() noexcept {
#ifdef _WIN32
    if (previous_ != nullptr) {
        SetThreadDpiAwarenessContext(reinterpret_cast<DPI_AWARENESS_CONTEXT>(previous_));
    }
#endif
}

}  // namespace autogui
