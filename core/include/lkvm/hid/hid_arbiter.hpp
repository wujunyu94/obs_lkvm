#pragma once

#include "lkvm/hid/i_hid_device.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>

namespace lkvm::hid {

// 3-Tier HID Priority Levels (lower numeric value = higher priority):
//   Priority 1: Human Passthrough (OBS preview or standalone KVM window with toggle hotkey active)
//   Priority 2: Takeover Auto (high-priority gateway lease)
//   Priority 3: External Script Gateway (standard 127.0.0.1:24901 clients)
enum class ArbiterCaller : uint8_t {
    Human    = 1,
    Takeover = 2,
    Gateway  = 3,
};

enum class ArbiterOwner : uint8_t {
    Idle             = 0,
    HumanPassthrough = 1,
    TakeoverAuto     = 2,
    ExternalGateway  = 3,
    EmergencyStopped = 4,
};

[[nodiscard]] inline const char* to_string(ArbiterOwner o) noexcept {
    switch (o) {
        case ArbiterOwner::HumanPassthrough: return "human";
        case ArbiterOwner::TakeoverAuto:     return "takeover";
        case ArbiterOwner::ExternalGateway:  return "gateway";
        case ArbiterOwner::EmergencyStopped: return "emergency_stopped";
        case ArbiterOwner::Idle:
        default:                             return "idle";
    }
}

struct ArbiterResult {
    bool ok = false;
    std::string code;  // "", "human_active", "takeover_active", "emergency_stopped", "backend_disconnected", "bad_args"
    std::string error;
};

struct ArbiterSnapshot {
    ArbiterOwner active_owner = ArbiterOwner::Idle;
    bool human_passthrough = false;
    bool takeover_active = false;
    bool emergency_stopped = false;
    bool human_priority = true;
    HidMouseMode mouse_mode = HidMouseMode::Absolute;
    HidMouseMode pre_takeover_mode = HidMouseMode::Absolute;
    std::optional<std::pair<int, int>> last_cursor_px;
    std::string last_estop_reason;
    uint64_t takeover_events = 0;
    uint64_t rejected_gateway_count = 0;
    HidStatusSnapshot hid_status{};
};

// In-process 3-tier HID priority arbiter.
// Serializes access-check + async device dispatch via op_mu_ -> mu_ strict lock order
// so no in-flight input can ever land after trigger_emergency_stop() / tier transitions.
class HidArbiter {
public:
    HidArbiter();
    ~HidArbiter() = default;

    HidArbiter(const HidArbiter&) = delete;
    HidArbiter& operator=(const HidArbiter&) = delete;

    void set_device(std::shared_ptr<IHidDevice> dev);
    [[nodiscard]] std::shared_ptr<IHidDevice> device() const;

    // Tier state transitions
    void set_human_priority(bool enabled);
    [[nodiscard]] bool human_priority() const noexcept;

    // Priority 1 (KVM Passthrough)
    void set_human_passthrough(bool active);
    [[nodiscard]] bool human_passthrough() const noexcept;

    // Priority 2 (Takeover Auto lease):
    //   Entering: release_all() + saves current mouse mode + switches to Absolute (returns false if F7 e-stopped).
    //   Leaving:  release_all() + restores saved mouse mode (when restore_mode is true).
    bool set_takeover_active(bool active, bool restore_mode = true);
    [[nodiscard]] bool takeover_active() const noexcept;

    // Global F7 emergency stop
    void trigger_emergency_stop(const std::string& reason = "F7");
    void clear_emergency_stop();
    [[nodiscard]] bool emergency_stopped() const noexcept;

    // Mode management
    ArbiterResult set_mouse_mode(HidMouseMode mode, ArbiterCaller caller, bool force = false);
    [[nodiscard]] HidMouseMode mouse_mode() const noexcept;

    // Arbitrated HID operations
    ArbiterResult send_key(ArbiterCaller caller, uint8_t hid_usage, bool pressed, bool force = false);
    ArbiterResult send_key_web(ArbiterCaller caller, const std::string& web_code, bool pressed, bool force = false);
    ArbiterResult send_mouse_button(ArbiterCaller caller, uint8_t mask, bool pressed, bool force = false);
    ArbiterResult send_mouse_abs(ArbiterCaller caller, int16_t ax, int16_t ay, bool force = false);
    ArbiterResult send_mouse_px(ArbiterCaller caller, double x, double y, int width, int height, bool force = false);
    ArbiterResult send_mouse_rel(ArbiterCaller caller, int16_t dx, int16_t dy, bool force = false);
    ArbiterResult send_mouse_wheel(ArbiterCaller caller, int8_t dx, int8_t dy, bool force = false);
    ArbiterResult release_all(ArbiterCaller caller, bool force = false);

    HidPingResult ping(int timeout_ms = 600);

    [[nodiscard]] ArbiterSnapshot snapshot() const;

private:
    template <typename AccessFn, typename DevFn>
    ArbiterResult dispatch_serialized(AccessFn&& access_check, const char* fail_msg, DevFn&& dev_fn);

    ArbiterResult check_access_locked(ArbiterCaller caller, bool force);
    ArbiterOwner compute_owner_locked() const noexcept;

    // Strict lock ordering: op_mu_ (serializes check + non-blocking HID enqueue + state transitions) -> mu_ (state)
    mutable std::mutex op_mu_;
    mutable std::mutex mu_;
    std::shared_ptr<IHidDevice> device_;
    bool human_priority_ = true;
    bool human_passthrough_ = false;
    bool takeover_active_ = false;
    bool emergency_stopped_ = false;
    HidMouseMode mouse_mode_ = HidMouseMode::Absolute;
    HidMouseMode pre_takeover_mode_ = HidMouseMode::Absolute;
    bool pending_restore_mode_after_human_ = false;
    HidMouseMode deferred_restore_mode_ = HidMouseMode::Absolute;
    std::optional<std::pair<int, int>> last_cursor_px_;
    std::string last_estop_reason_;
    uint64_t takeover_events_ = 0;
    uint64_t rejected_gateway_count_ = 0;
    double last_gateway_act_sec_ = 0.0;
};

} // namespace lkvm::hid
