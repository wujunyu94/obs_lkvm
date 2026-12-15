#pragma once

#include <chrono>
#include <cstdint>

namespace lkvm {

// Monotonic high-resolution steady clock in seconds (zero Win32 header leak).
[[nodiscard]] inline double monotonic_now_sec() noexcept {
    using clock = std::chrono::steady_clock;
    const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                        clock::now().time_since_epoch())
                        .count();
    return static_cast<double>(ns) * 1e-9;
}

} // namespace lkvm
