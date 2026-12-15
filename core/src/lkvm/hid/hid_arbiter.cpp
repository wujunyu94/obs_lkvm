#include "lkvm/hid/hid_arbiter.hpp"
#include "lkvm/time_util.hpp"

#include <algorithm>
#include <cmath>

namespace lkvm::hid {

HidArbiter::HidArbiter() : device_(std::make_shared<NullHidDevice>()) {}

void HidArbiter::set_device(std::shared_ptr<IHidDevice> dev) {
    std::lock_guard<std::mutex> op_lk(op_mu_);
    HidMouseMode cur_mode = HidMouseMode::Absolute;
    std::shared_ptr<IHidDevice> old_dev;
    std::shared_ptr<IHidDevice> active_dev;
    {
        std::lock_guard<std::mutex> lk(mu_);
        old_dev = device_;
        device_ = dev ? std::move(dev) : std::make_shared<NullHidDevice>();
        if (!device_ || device_->kind() == HidBackendKind::ObserveOnly) {
            const bool was_human = human_passthrough_;
            human_passthrough_ = false;
            if (was_human && !emergency_stopped_) {
                if (takeover_active_) {
                    pending_restore_mode_after_human_ = false;
                    mouse_mode_ = HidMouseMode::Absolute;
                } else if (pending_restore_mode_after_human_) {
                    pending_restore_mode_after_human_ = false;
                    mouse_mode_ = deferred_restore_mode_;
                    pre_takeover_mode_ = deferred_restore_mode_;
                }
            }
        }
        cur_mode = mouse_mode_;
        active_dev = device_;
    }
    if (old_dev && old_dev != active_dev && old_dev->kind() != HidBackendKind::ObserveOnly) {
        (void)old_dev->release_all();
    }
    if (active_dev) {
        (void)active_dev->set_mouse_mode(cur_mode);
    }
}

std::shared_ptr<IHidDevice> HidArbiter::device() const {
    std::lock_guard<std::mutex> lk(mu_);
    return device_;
}

void HidArbiter::set_human_priority(bool enabled) {
    std::lock_guard<std::mutex> lk(mu_);
    human_priority_ = enabled;
}

bool HidArbiter::human_priority() const noexcept {
    std::lock_guard<std::mutex> lk(mu_);
    return human_priority_;
}

void HidArbiter::set_human_passthrough(bool active) {
    std::lock_guard<std::mutex> op_lk(op_mu_);
    std::shared_ptr<IHidDevice> dev;
    bool changed = false;
    bool should_apply_mode = false;
    HidMouseMode mode_to_apply = HidMouseMode::Absolute;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (active) {
            if (emergency_stopped_ || !device_ ||
                device_->kind() == HidBackendKind::ObserveOnly || !device_->connected()) {
                return;
            }
        }
        if (human_passthrough_ != active) {
            human_passthrough_ = active;
            changed = true;
            dev = device_;
            if (!active && !emergency_stopped_) {
                if (takeover_active_) {
                    // P1 exited while P2 takeover lease is still active: re-ensure Absolute mode for P2.
                    pending_restore_mode_after_human_ = false;
                    if (mouse_mode_ != HidMouseMode::Absolute) {
                        mouse_mode_ = HidMouseMode::Absolute;
                        mode_to_apply = HidMouseMode::Absolute;
                        should_apply_mode = true;
                    }
                } else if (pending_restore_mode_after_human_) {
                    // P2 lease ended while P1 was active: restore saved pre-takeover mode now!
                    pending_restore_mode_after_human_ = false;
                    mouse_mode_ = deferred_restore_mode_;
                    pre_takeover_mode_ = deferred_restore_mode_;
                    mode_to_apply = deferred_restore_mode_;
                    should_apply_mode = true;
                }
            }
        }
    }
    // Invoke unconditionally on non-null dev even during transient disconnect so
    // device-side queues are purged and deferred mouse mode is persisted for reconnect.
    if (changed && dev) {
        (void)dev->release_all();
        if (should_apply_mode) {
            (void)dev->set_mouse_mode(mode_to_apply);
        }
    }
}

bool HidArbiter::human_passthrough() const noexcept {
    std::lock_guard<std::mutex> lk(mu_);
    return human_passthrough_;
}

bool HidArbiter::set_takeover_active(bool active, bool restore_mode) {
    std::lock_guard<std::mutex> op_lk(op_mu_);
    std::shared_ptr<IHidDevice> dev;
    bool changed = false;
    bool should_release_all = false;
    bool should_apply_mode = false;
    HidMouseMode target_mode = HidMouseMode::Absolute;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (active && emergency_stopped_) {
            return false;
        }
        if (takeover_active_ == active) return true;
        changed = true;
        dev = device_;
        if (active) {
            pre_takeover_mode_ = pending_restore_mode_after_human_ ? deferred_restore_mode_ : mouse_mode_;
            pending_restore_mode_after_human_ = false;
            takeover_active_ = true;
            ++takeover_events_;
            if (!human_passthrough_ && !emergency_stopped_) {
                should_release_all = true;
                mouse_mode_ = HidMouseMode::Absolute;
                target_mode = HidMouseMode::Absolute;
                should_apply_mode = true;
            }
        } else {
            takeover_active_ = false;
            target_mode = pre_takeover_mode_;
            if (human_passthrough_) {
                // Never disturb active P1 Human held keys/buttons; defer mode restoration until P1 exits.
                if (restore_mode && !emergency_stopped_) {
                    pending_restore_mode_after_human_ = true;
                    deferred_restore_mode_ = target_mode;
                }
            } else {
                should_release_all = true;
                pending_restore_mode_after_human_ = false;
                if (restore_mode && !emergency_stopped_) {
                    mouse_mode_ = target_mode;
                    should_apply_mode = true;
                }
            }
        }
    }
    if (changed && dev) {
        if (should_release_all) {
            (void)dev->release_all();
        }
        if (should_apply_mode) {
            (void)dev->set_mouse_mode(target_mode);
        }
    }
    return true;
}

bool HidArbiter::takeover_active() const noexcept {
    std::lock_guard<std::mutex> lk(mu_);
    return takeover_active_;
}

void HidArbiter::trigger_emergency_stop(const std::string& reason) {
    std::lock_guard<std::mutex> op_lk(op_mu_);
    std::shared_ptr<IHidDevice> dev;
    bool restore_mode = false;
    HidMouseMode restored_mode = HidMouseMode::Absolute;
    {
        std::lock_guard<std::mutex> lk(mu_);
        emergency_stopped_ = true;
        human_passthrough_ = false;
        if (takeover_active_) {
            takeover_active_ = false;
            pending_restore_mode_after_human_ = false;
            mouse_mode_ = pre_takeover_mode_;
            restored_mode = pre_takeover_mode_;
            restore_mode = true;
        } else if (pending_restore_mode_after_human_) {
            pending_restore_mode_after_human_ = false;
            mouse_mode_ = deferred_restore_mode_;
            pre_takeover_mode_ = deferred_restore_mode_;
            restored_mode = deferred_restore_mode_;
            restore_mode = true;
        }
        last_estop_reason_ = reason.empty() ? "F7" : reason;
        dev = device_;
    }
    // Always invoke release_all() unconditionally when dev is non-null so any queued
    // pre-F7 inputs are purged even during transient disconnect/reconnect!
    if (dev) {
        (void)dev->release_all();
        if (restore_mode) {
            (void)dev->set_mouse_mode(restored_mode);
        }
    }
}

void HidArbiter::clear_emergency_stop() {
    std::lock_guard<std::mutex> op_lk(op_mu_);
    std::lock_guard<std::mutex> lk(mu_);
    if (emergency_stopped_) {
        emergency_stopped_ = false;
        last_estop_reason_.clear();
    }
}

bool HidArbiter::emergency_stopped() const noexcept {
    std::lock_guard<std::mutex> lk(mu_);
    return emergency_stopped_;
}

ArbiterResult HidArbiter::check_access_locked(ArbiterCaller caller, bool force) {
    if (emergency_stopped_) {
        return {false, "emergency_stopped", "F7 全局急停已触发，请解除急停后重试"};
    }
    if (caller == ArbiterCaller::Human) {
        return {true, "", ""};
    }
    if (caller == ArbiterCaller::Takeover) {
        if (human_passthrough_ && human_priority_ && !force) {
            return {false, "human_active", "人工直通控制生效中"};
        }
        if (!takeover_active_ && !force) {
            return {false, "not_active", "自动接管租约未激活或已超时释放"};
        }
        return {true, "", ""};
    }
    // Priority 3: External Gateway
    if (human_passthrough_ && human_priority_ && !force) {
        ++rejected_gateway_count_;
        return {false, "human_active", "人工直通控制生效中"};
    }
    if (takeover_active_ && !force) {
        ++rejected_gateway_count_;
        return {false, "takeover_active", "高优先级自动接管生效中"};
    }
    last_gateway_act_sec_ = monotonic_now_sec();
    return {true, "", ""};
}

ArbiterOwner HidArbiter::compute_owner_locked() const noexcept {
    if (emergency_stopped_) return ArbiterOwner::EmergencyStopped;
    if (human_passthrough_) return ArbiterOwner::HumanPassthrough;
    if (takeover_active_) return ArbiterOwner::TakeoverAuto;
    if (last_gateway_act_sec_ > 0.0 && (monotonic_now_sec() - last_gateway_act_sec_) < 2.0) {
        return ArbiterOwner::ExternalGateway;
    }
    return ArbiterOwner::Idle;
}

ArbiterResult HidArbiter::set_mouse_mode(HidMouseMode mode, ArbiterCaller caller, bool force) {
    std::lock_guard<std::mutex> op_lk(op_mu_);
    std::shared_ptr<IHidDevice> dev;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const auto ar = check_access_locked(caller, force);
        if (!ar.ok) return ar;
        mouse_mode_ = mode;
        if (!takeover_active_) {
            pre_takeover_mode_ = mode;
            pending_restore_mode_after_human_ = false;
        }
        dev = device_;
    }
    if (dev) {
        (void)dev->set_mouse_mode(mode);
    }
    return {true, "", ""};
}

HidMouseMode HidArbiter::mouse_mode() const noexcept {
    std::lock_guard<std::mutex> lk(mu_);
    return mouse_mode_;
}

template <typename AccessFn, typename DevFn>
ArbiterResult HidArbiter::dispatch_serialized(AccessFn&& access_check, const char* fail_msg, DevFn&& dev_fn) {
    std::lock_guard<std::mutex> op_lk(op_mu_);
    std::shared_ptr<IHidDevice> dev;
    {
        std::lock_guard<std::mutex> lk(mu_);
        const auto ar = access_check();
        if (!ar.ok) return ar;
        dev = device_;
    }
    if (!dev || !dev->connected()) return {false, "backend_disconnected", "HID 设备未连接"};
    if (!dev_fn(*dev)) return {false, "backend_disconnected", fail_msg};
    return {true, "", ""};
}

ArbiterResult HidArbiter::send_key(ArbiterCaller caller, uint8_t hid_usage, bool pressed, bool force) {
    if (hid_usage == 0) return {false, "bad_args", "无效 HID 键码"};
    return dispatch_serialized(
        [&]() { return check_access_locked(caller, force); },
        "HID 发送按键失败",
        [&](IHidDevice& d) { return d.send_key(hid_usage, pressed); });
}

ArbiterResult HidArbiter::send_key_web(ArbiterCaller caller, const std::string& web_code, bool pressed, bool force) {
    const uint8_t usage = web_code_to_hid_usage(web_code);
    if (usage == 0) return {false, "bad_key", "无法识别的键码: " + web_code};
    return send_key(caller, usage, pressed, force);
}

ArbiterResult HidArbiter::send_mouse_button(ArbiterCaller caller, uint8_t mask, bool pressed, bool force) {
    if (mask == 0) return {false, "bad_args", "无效鼠标按键掩码"};
    return dispatch_serialized(
        [&]() { return check_access_locked(caller, force); },
        "HID 发送鼠标按键失败",
        [&](IHidDevice& d) { return d.send_mouse_button(mask, pressed); });
}

ArbiterResult HidArbiter::send_mouse_abs(ArbiterCaller caller, int16_t ax, int16_t ay, bool force) {
    return dispatch_serialized(
        [&]() { return check_access_locked(caller, force); },
        "HID 发送绝对坐标失败",
        [&](IHidDevice& d) { return d.send_mouse_abs(ax, ay); });
}

ArbiterResult HidArbiter::send_mouse_px(ArbiterCaller caller, double x, double y, int width, int height, bool force) {
    if (width <= 0 || height <= 0 || !std::isfinite(x) || !std::isfinite(y)) {
        return {false, "bad_args", "无效画面坐标或分辨率"};
    }
    const int w = std::max(1, width);
    const int h = std::max(1, height);
    const int ix = static_cast<int>(std::llround(std::clamp(x, 0.0, static_cast<double>(w - 1))));
    const int iy = static_cast<int>(std::llround(std::clamp(y, 0.0, static_cast<double>(h - 1))));
    const auto [ax, ay] = pixel_to_abs(x, y, w, h);
    return dispatch_serialized(
        [&]() {
            const auto ar = check_access_locked(caller, force);
            if (ar.ok) last_cursor_px_ = {ix, iy};
            return ar;
        },
        "HID 发送像素移动失败",
        [&](IHidDevice& d) { return d.send_mouse_abs(ax, ay); });
}

ArbiterResult HidArbiter::send_mouse_rel(ArbiterCaller caller, int16_t dx, int16_t dy, bool force) {
    return dispatch_serialized(
        [&]() { return check_access_locked(caller, force); },
        "HID 发送相对移动失败",
        [&](IHidDevice& d) { return d.send_mouse_rel(dx, dy); });
}

ArbiterResult HidArbiter::send_mouse_wheel(ArbiterCaller caller, int8_t dx, int8_t dy, bool force) {
    return dispatch_serialized(
        [&]() { return check_access_locked(caller, force); },
        "HID 发送滚轮失败",
        [&](IHidDevice& d) { return d.send_mouse_wheel(dx, dy); });
}

ArbiterResult HidArbiter::release_all(ArbiterCaller caller, bool force) {
    return dispatch_serialized(
        [&]() -> ArbiterResult {
            return (caller == ArbiterCaller::Human) ? ArbiterResult{true, "", ""} : check_access_locked(caller, force);
        },
        "HID 释放全部按键失败",
        [](IHidDevice& d) { return d.release_all(); });
}

HidPingResult HidArbiter::ping(int timeout_ms) {
    auto dev = device();
    if (!dev) return {.ok = false, .error = "HID 设备未初始化"};
    return dev->ping(timeout_ms);
}

ArbiterSnapshot HidArbiter::snapshot() const {
    ArbiterSnapshot snap{};
    std::shared_ptr<IHidDevice> dev;
    {
        std::lock_guard<std::mutex> lk(mu_);
        snap.active_owner = compute_owner_locked();
        snap.human_passthrough = human_passthrough_;
        snap.takeover_active = takeover_active_;
        snap.emergency_stopped = emergency_stopped_;
        snap.human_priority = human_priority_;
        snap.mouse_mode = mouse_mode_;
        snap.pre_takeover_mode = pre_takeover_mode_;
        snap.last_cursor_px = last_cursor_px_;
        snap.last_estop_reason = last_estop_reason_;
        snap.takeover_events = takeover_events_;
        snap.rejected_gateway_count = rejected_gateway_count_;
        dev = device_;
    }
    if (dev) {
        snap.hid_status = dev->status();
    }
    return snap;
}

} // namespace lkvm::hid
