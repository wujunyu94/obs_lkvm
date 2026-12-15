#pragma once

#include "lkvm/hid/keymap.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace lkvm::hid {

enum class HidBackendKind : uint8_t {
    ObserveOnly  = 0,
    Esp32Udp     = 1,
    Esp32Serial  = 2,
    Ch9329Serial = 3,
};

[[nodiscard]] const char* to_string(HidBackendKind kind) noexcept;
[[nodiscard]] HidBackendKind hid_backend_from_string(const std::string& s) noexcept;

enum class HidMouseMode : uint8_t {
    Absolute = 0,
    Relative = 1,
};

[[nodiscard]] inline const char* to_string(HidMouseMode m) noexcept {
    return m == HidMouseMode::Relative ? "relative" : "absolute";
}

struct ComPortInfo {
    std::string port;        // e.g. "COM5"
    uint16_t vid = 0;        // e.g. 0x303A (Espressif), 0x1A86 (WCH), 0x10C4 (CP210x), 0x0403 (FTDI)
    uint16_t pid = 0;
    std::string description; // Friendly name from SetupAPI
    bool esp32_preferred = false;
};

// Normalize user-entered COM port strings ("com3", " COM12 ", "\\\\.\\COM12", "COM3 (USB)") -> "COM3".
bool normalize_com_port(const std::string& port_in,
                        std::string& port_out,
                        std::string* err_out = nullptr);

// Enumerate Windows COM ports via HKLM\HARDWARE\DEVICEMAP\SERIALCOMM, sorted numerically.
[[nodiscard]] std::vector<std::string> enumerate_windows_com_ports();

// Enumerate Windows COM ports enriched with USB VID/PID & description via SetupAPI.
// Ports matching ESP32 USB-UART VIDs (0x303A, 0x1A86, 0x10C4, 0x0403) are sorted first.
[[nodiscard]] std::vector<ComPortInfo> enumerate_com_ports_detailed();

struct HidPingResult {
    bool ok = false;
    double rtt_ms = 0.0;
    bool usb_ready = false;
    std::string detail;
    std::string error;
};

struct HidStatusSnapshot {
    HidBackendKind kind = HidBackendKind::ObserveOnly;
    bool connected = false;
    bool usb_ready = false;
    bool supports_abs_mouse = true;
    bool supports_rel_mouse = true;
    HidMouseMode mouse_mode = HidMouseMode::Absolute;
    std::string backend_name = "observe";
    std::string endpoint;
    std::string firmware_version;
    double last_rtt_ms = -1.0;
    std::string last_error;
    uint64_t tx_frames = 0;
    uint64_t coalesced_moves = 0;
};

// Unified pure C++20 HID hardware device abstraction (ESP32-S3 UDP/Serial, CH9329 Serial, ObserveOnly).
// Thread-safe for concurrent submissions from HidArbiter (Human / Takeover / Gateway).
class IHidDevice {
public:
    virtual ~IHidDevice() = default;

    [[nodiscard]] virtual HidBackendKind kind() const noexcept = 0;
    virtual bool start() = 0;
    virtual void stop() = 0;
    virtual void reconnect() = 0;

    [[nodiscard]] virtual bool connected() const noexcept = 0;
    [[nodiscard]] virtual HidStatusSnapshot status() const = 0;

    virtual bool send_key(uint8_t hid_usage, bool pressed) = 0;
    virtual bool send_mouse_button(uint8_t mask, bool pressed) = 0;
    virtual bool send_mouse_abs(int16_t ax, int16_t ay) = 0;
    virtual bool send_mouse_rel(int16_t dx, int16_t dy) = 0;
    virtual bool send_mouse_wheel(int8_t dx, int8_t dy) = 0;
    virtual bool release_all() = 0;
    virtual bool set_mouse_mode(HidMouseMode mode) = 0;
    virtual HidPingResult ping(int timeout_ms = 600) = 0;

    bool send_key_web(const std::string& web_code, bool pressed) {
        const uint8_t usage = web_code_to_hid_usage(web_code);
        if (usage == 0) return false;
        return send_key(usage, pressed);
    }

    bool send_mouse_button_name(const std::string& btn_name, bool pressed) {
        const std::string canonical = resolve_mouse_button_name(btn_name);
        const uint8_t mask = mouse_button_name_to_mask(canonical);
        if (mask == 0) return false;
        return send_mouse_button(mask, pressed);
    }
};

// Safe no-op ObserveOnly HID implementation (never emits hardware events).
class NullHidDevice final : public IHidDevice {
public:
    [[nodiscard]] HidBackendKind kind() const noexcept override { return HidBackendKind::ObserveOnly; }
    bool start() override { return true; }
    void stop() override {}
    void reconnect() override {}
    [[nodiscard]] bool connected() const noexcept override { return false; }
    [[nodiscard]] HidStatusSnapshot status() const override {
        HidStatusSnapshot s{};
        s.kind = HidBackendKind::ObserveOnly;
        s.connected = false;
        s.supports_abs_mouse = false;
        s.supports_rel_mouse = false;
        s.backend_name = "observe";
        s.endpoint = "none";
        return s;
    }
    bool send_key(uint8_t, bool) override { return false; }
    bool send_mouse_button(uint8_t, bool) override { return false; }
    bool send_mouse_abs(int16_t, int16_t) override { return false; }
    bool send_mouse_rel(int16_t, int16_t) override { return false; }
    bool send_mouse_wheel(int8_t, int8_t) override { return false; }
    bool release_all() override { return true; }
    bool set_mouse_mode(HidMouseMode) override { return true; }
    HidPingResult ping(int) override {
        return HidPingResult{.ok = false, .error = "Observe 模式无物理 HID 设备"};
    }
};

} // namespace lkvm::hid
