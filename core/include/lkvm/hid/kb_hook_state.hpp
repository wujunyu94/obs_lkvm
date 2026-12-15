#pragma once

#include <array>
#include <cstdint>

namespace lkvm::hid {

struct HookKeyDecision {
    bool swallow = false;           // true -> return 1 from WH_KEYBOARD_LL; false -> CallNextHookEx
    bool forward_to_remote = false; // true -> forward key event to remote HID
    bool trigger_exit = false;      // true -> exit passthrough (toggle hotkey pressed)
    bool trigger_estop = false;     // true -> trigger F7 emergency stop
};

// Pure state machine for WH_KEYBOARD_LL passthrough key filtering.
//
// Invariants guaranteed across every enter/exit/auto-repeat/pre-held sequence:
//   1. Toggle hotkey (e.g. Right Ctrl) KEYUP is NEVER swallowed, so host Windows
//      always receives the matching KEYUP and never sticks Ctrl/modifier state.
//   2. Keys already physically held on the host when passthrough arms (including
//      the toggle hotkey itself) are tracked in preheld_vks_ so their auto-repeat
//      KEYDOWN events are neither captured nor bounced, and their KEYUP always
//      passes through to host Windows cleanly.
//   3. Normal/system keys pressed AFTER passthrough arms (Win, Alt+Tab, Ctrl+C,
//      letters, etc.) are symmetrically swallowed on both KEYDOWN and KEYUP and
//      forwarded to the remote HID device.
class PassthroughKeyHookState {
public:
    static constexpr uint32_t kVkF7 = 0x76u;
    static constexpr uint32_t kVkRControl = 0xA3u;

    void reset(uint32_t toggle_vk, const std::array<bool, 256>& preheld_vks) noexcept {
        toggle_vk_ = toggle_vk ? toggle_vk : kVkRControl;
        preheld_vks_ = preheld_vks;
        await_toggle_up_ = (toggle_vk_ < preheld_vks_.size()) ? preheld_vks_[toggle_vk_] : false;
        disarming_ = false;
        captured_vks_.fill(false);
    }

    void reset(uint32_t toggle_vk, bool toggle_currently_down) noexcept {
        std::array<bool, 256> preheld{};
        const uint32_t tvk = toggle_vk ? toggle_vk : kVkRControl;
        if (toggle_currently_down && tvk < preheld.size()) {
            preheld[tvk] = true;
        }
        reset(tvk, preheld);
    }

    void set_toggle_vk(uint32_t toggle_vk) noexcept {
        toggle_vk_ = toggle_vk ? toggle_vk : kVkRControl;
    }

    void clear() noexcept {
        await_toggle_up_ = false;
        disarming_ = false;
        preheld_vks_.fill(false);
        captured_vks_.fill(false);
    }

    [[nodiscard]] HookKeyDecision on_key_event(uint32_t vk, bool is_down, bool is_up) noexcept {
        HookKeyDecision d{};
        if (!is_down && !is_up) {
            return d;
        }

        // 1. F7 emergency stop: ALWAYS triggers e-stop on keydown (even during disarming window!)
        //    and always passes through to Windows so F7 never sticks.
        if (vk == kVkF7) {
            if (is_down) {
                disarming_ = true;
                d.trigger_estop = true;
            }
            d.swallow = false;
            return d;
        }

        // 2. Toggle hotkey (e.g. Right Ctrl / ScrollLock / Pause / F8 / F9).
        if (vk == toggle_vk_) {
            if (is_up) {
                await_toggle_up_ = false;
                if (vk < preheld_vks_.size()) {
                    preheld_vks_[vk] = false;
                }
                d.swallow = false; // ALWAYS pass toggle KEYUP to host Windows!
                return d;
            }
            // is_down:
            if (await_toggle_up_ || disarming_) {
                // Still holding the initial enter press (auto-repeat) or already exiting.
                d.swallow = true;
                return d;
            }
            await_toggle_up_ = true;
            disarming_ = true;
            d.trigger_exit = true;
            d.swallow = true; // Swallow exit KEYDOWN so local window does not bounce back in
            return d;
        }

        // 3. Keys already held on host BEFORE passthrough armed:
        //    Do not capture their auto-repeat KEYDOWNs; pass their KEYUP to host Windows
        //    so host modifiers (Shift/Ctrl/Alt/Win) never stick.
        if (vk < preheld_vks_.size() && preheld_vks_[vk]) {
            if (is_up) {
                preheld_vks_[vk] = false;
                d.swallow = false;
                d.forward_to_remote = false;
                return d;
            }
            // Auto-repeat KEYDOWN of a host-preheld key: swallow without capturing so it
            // neither spams the local OBS window nor injects a half-press to remote.
            d.swallow = !disarming_;
            d.forward_to_remote = false;
            return d;
        }

        // 4. Normal and system keys pressed AFTER passthrough armed (Win, Alt+Tab, etc.).
        if (is_down) {
            if (disarming_) {
                d.swallow = false;
                return d;
            }
            if (vk < captured_vks_.size()) {
                captured_vks_[vk] = true;
            }
            d.swallow = true;
            d.forward_to_remote = true;
            return d;
        }

        // is_up:
        if (vk < captured_vks_.size() && captured_vks_[vk]) {
            captured_vks_[vk] = false;
            d.swallow = true;
            d.forward_to_remote = !disarming_;
            return d;
        }

        // Uncaptured KEYUP (safety net): never swallow an orphan KEYUP from the host!
        d.swallow = false;
        d.forward_to_remote = false;
        return d;
    }

    [[nodiscard]] bool is_captured(uint32_t vk) const noexcept {
        return vk < captured_vks_.size() && captured_vks_[vk];
    }

    [[nodiscard]] bool is_preheld(uint32_t vk) const noexcept {
        return vk < preheld_vks_.size() && preheld_vks_[vk];
    }

    [[nodiscard]] bool awaiting_toggle_up() const noexcept { return await_toggle_up_; }
    [[nodiscard]] bool disarming() const noexcept { return disarming_; }

private:
    uint32_t toggle_vk_ = kVkRControl;
    bool await_toggle_up_ = false;
    bool disarming_ = false;
    std::array<bool, 256> preheld_vks_{};
    std::array<bool, 256> captured_vks_{};
};

} // namespace lkvm::hid
