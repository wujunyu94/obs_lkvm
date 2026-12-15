#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace lkvm::hid {

// Standard ESP32 / LKVM mouse button bitmasks
constexpr uint8_t kMouseBtnLeft    = 0x01;
constexpr uint8_t kMouseBtnRight   = 0x02;
constexpr uint8_t kMouseBtnMiddle  = 0x04;
constexpr uint8_t kMouseBtnBack    = 0x08; // "down" / "x1" / "back"
constexpr uint8_t kMouseBtnForward = 0x10; // "up" / "x2" / "forward"

// Map Windows Virtual-Key + PS/2 scan code + extended flag to standard W3C KeyboardEvent.code.
[[nodiscard]] std::string vk_to_web_code(uint32_t vk, uint32_t scan = 0, bool is_ext = false);

// Map PS/2 Set-1 scan code (+ extended flag / 0xE0xx prefix) to W3C KeyboardEvent.code.
[[nodiscard]] std::string scan_to_web_code(uint32_t scan, bool is_ext = false);

// Multi-source resolver (code -> vk -> scan -> key alias / ASCII char).
[[nodiscard]] std::string resolve_web_code_args(
    const std::optional<std::string>& code = std::nullopt,
    std::optional<int> vk = std::nullopt,
    std::optional<int> scan = std::nullopt,
    bool extended = false,
    const std::optional<std::string>& key = std::nullopt);

// Convenience resolver from single string (W3C code, alias like "enter"/"ctrl"/"f7", or single ASCII char).
[[nodiscard]] std::string resolve_web_code(const std::string& raw);

// Map canonical W3C KeyboardEvent.code to USB HID Usage Page 0x07 byte (includes 0xE0..0xE7 modifiers).
// Returns 0 if unknown.
[[nodiscard]] uint8_t web_code_to_hid_usage(const std::string& web_code) noexcept;

// Map printable US-ANSI ASCII char (plus '\n', '\t') to {web_code, needs_shift}.
[[nodiscard]] std::optional<std::pair<std::string, bool>> ascii_char_to_web_shift(char ch);

// Normalize mouse button name/alias into canonical LKVM name ("left"/"right"/"middle"/"down"/"up").
[[nodiscard]] std::string resolve_mouse_button_name(const std::string& raw);
[[nodiscard]] uint8_t mouse_button_name_to_mask(const std::string& canonical_name) noexcept;

// Exact pixel-center mapping matching LKVM control_gateway protocol:
//   cx = clamp(x, 0, w - 1), cy = clamp(y, 0, h - 1)
//   nx = (cx + 0.5) / w,     ny = (cy + 0.5) / h
//   ax = clamp(nearbyint(nx * 65535.0) - 32768, -32768, 32767)
[[nodiscard]] std::pair<int16_t, int16_t> pixel_to_abs(double x, double y, int width, int height) noexcept;

// Convert signed 16-bit [-32768..32767] absolute coordinates into CH9329 [0..4095] space.
[[nodiscard]] std::pair<uint16_t, uint16_t> abs_i16_to_ch9329(int16_t ax, int16_t ay) noexcept;

} // namespace lkvm::hid
