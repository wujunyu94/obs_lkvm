#include "lkvm/hid/keymap.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <unordered_map>

namespace lkvm::hid {

namespace {

std::string trim_copy(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string to_lower_copy(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char ch : s) out.push_back(static_cast<char>(std::tolower(ch)));
    return out;
}

const std::unordered_map<uint32_t, std::string>& vk_to_web_map() {
    static const std::unordered_map<uint32_t, std::string> m = {
        {0x08, "Backspace"}, {0x09, "Tab"}, {0x0D, "Enter"}, {0x13, "Pause"},
        {0x14, "CapsLock"}, {0x1B, "Escape"}, {0x20, "Space"}, {0x21, "PageUp"},
        {0x22, "PageDown"}, {0x23, "End"}, {0x24, "Home"}, {0x25, "ArrowLeft"},
        {0x26, "ArrowUp"}, {0x27, "ArrowRight"}, {0x28, "ArrowDown"}, {0x2C, "PrintScreen"},
        {0x2D, "Insert"}, {0x2E, "Delete"},
        {0x30, "Digit0"}, {0x31, "Digit1"}, {0x32, "Digit2"}, {0x33, "Digit3"}, {0x34, "Digit4"},
        {0x35, "Digit5"}, {0x36, "Digit6"}, {0x37, "Digit7"}, {0x38, "Digit8"}, {0x39, "Digit9"},
        {0x41, "KeyA"}, {0x42, "KeyB"}, {0x43, "KeyC"}, {0x44, "KeyD"}, {0x45, "KeyE"},
        {0x46, "KeyF"}, {0x47, "KeyG"}, {0x48, "KeyH"}, {0x49, "KeyI"}, {0x4A, "KeyJ"},
        {0x4B, "KeyK"}, {0x4C, "KeyL"}, {0x4D, "KeyM"}, {0x4E, "KeyN"}, {0x4F, "KeyO"},
        {0x50, "KeyP"}, {0x51, "KeyQ"}, {0x52, "KeyR"}, {0x53, "KeyS"}, {0x54, "KeyT"},
        {0x55, "KeyU"}, {0x56, "KeyV"}, {0x57, "KeyW"}, {0x58, "KeyX"}, {0x59, "KeyY"},
        {0x5A, "KeyZ"},
        {0x5B, "MetaLeft"}, {0x5C, "MetaRight"}, {0x5D, "ContextMenu"},
        {0x60, "Numpad0"}, {0x61, "Numpad1"}, {0x62, "Numpad2"}, {0x63, "Numpad3"}, {0x64, "Numpad4"},
        {0x65, "Numpad5"}, {0x66, "Numpad6"}, {0x67, "Numpad7"}, {0x68, "Numpad8"}, {0x69, "Numpad9"},
        {0x6A, "NumpadMultiply"}, {0x6B, "NumpadAdd"}, {0x6D, "NumpadSubtract"},
        {0x6E, "NumpadDecimal"}, {0x6F, "NumpadDivide"},
        {0x70, "F1"}, {0x71, "F2"}, {0x72, "F3"}, {0x73, "F4"},
        {0x74, "F5"}, {0x75, "F6"}, {0x76, "F7"}, {0x77, "F8"},
        {0x78, "F9"}, {0x79, "F10"}, {0x7A, "F11"}, {0x7B, "F12"},
        {0x90, "NumLock"}, {0x91, "ScrollLock"},
        {0xA0, "ShiftLeft"}, {0xA1, "ShiftRight"},
        {0xA2, "ControlLeft"}, {0xA3, "ControlRight"},
        {0xA4, "AltLeft"}, {0xA5, "AltRight"},
        {0xBA, "Semicolon"}, {0xBB, "Equal"}, {0xBC, "Comma"}, {0xBD, "Minus"},
        {0xBE, "Period"}, {0xBF, "Slash"}, {0xC0, "Backquote"},
        {0xDB, "BracketLeft"}, {0xDC, "Backslash"}, {0xDD, "BracketRight"}, {0xDE, "Quote"},
    };
    return m;
}

const std::unordered_map<std::string, uint8_t>& web_to_hid_map() {
    static const std::unordered_map<std::string, uint8_t> m = []() {
        struct Entry { const char* name; uint8_t usage; };
        static constexpr Entry kEntries[] = {
            {"KeyA", 0x04}, {"KeyB", 0x05}, {"KeyC", 0x06}, {"KeyD", 0x07}, {"KeyE", 0x08},
            {"KeyF", 0x09}, {"KeyG", 0x0A}, {"KeyH", 0x0B}, {"KeyI", 0x0C}, {"KeyJ", 0x0D},
            {"KeyK", 0x0E}, {"KeyL", 0x0F}, {"KeyM", 0x10}, {"KeyN", 0x11}, {"KeyO", 0x12},
            {"KeyP", 0x13}, {"KeyQ", 0x14}, {"KeyR", 0x15}, {"KeyS", 0x16}, {"KeyT", 0x17},
            {"KeyU", 0x18}, {"KeyV", 0x19}, {"KeyW", 0x1A}, {"KeyX", 0x1B}, {"KeyY", 0x1C},
            {"KeyZ", 0x1D},
            {"Digit1", 0x1E}, {"Digit2", 0x1F}, {"Digit3", 0x20}, {"Digit4", 0x21}, {"Digit5", 0x22},
            {"Digit6", 0x23}, {"Digit7", 0x24}, {"Digit8", 0x25}, {"Digit9", 0x26}, {"Digit0", 0x27},
            {"Enter", 0x28}, {"Escape", 0x29}, {"Backspace", 0x2A}, {"Tab", 0x2B}, {"Space", 0x2C},
            {"Minus", 0x2D}, {"Equal", 0x2E}, {"BracketLeft", 0x2F}, {"BracketRight", 0x30},
            {"Backslash", 0x31}, {"Semicolon", 0x33}, {"Quote", 0x34}, {"Backquote", 0x35},
            {"Comma", 0x36}, {"Period", 0x37}, {"Slash", 0x38}, {"CapsLock", 0x39},
            {"F1", 0x3A}, {"F2", 0x3B}, {"F3", 0x3C}, {"F4", 0x3D}, {"F5", 0x3E}, {"F6", 0x3F},
            {"F7", 0x40}, {"F8", 0x41}, {"F9", 0x42}, {"F10", 0x43}, {"F11", 0x44}, {"F12", 0x45},
            {"PrintScreen", 0x46}, {"ScrollLock", 0x47}, {"Pause", 0x48}, {"Insert", 0x49},
            {"Home", 0x4A}, {"PageUp", 0x4B}, {"Delete", 0x4C}, {"End", 0x4D}, {"PageDown", 0x4E},
            {"ArrowRight", 0x4F}, {"ArrowLeft", 0x50}, {"ArrowDown", 0x51}, {"ArrowUp", 0x52},
            {"NumLock", 0x53}, {"NumpadDivide", 0x54}, {"NumpadMultiply", 0x55},
            {"NumpadSubtract", 0x56}, {"NumpadAdd", 0x57}, {"NumpadEnter", 0x58},
            {"Numpad1", 0x59}, {"Numpad2", 0x5A}, {"Numpad3", 0x5B}, {"Numpad4", 0x5C}, {"Numpad5", 0x5D},
            {"Numpad6", 0x5E}, {"Numpad7", 0x5F}, {"Numpad8", 0x60}, {"Numpad9", 0x61}, {"Numpad0", 0x62},
            {"NumpadDecimal", 0x63}, {"ContextMenu", 0x65},
            {"ControlLeft", 0xE0}, {"ShiftLeft", 0xE1}, {"AltLeft", 0xE2}, {"MetaLeft", 0xE3},
            {"ControlRight", 0xE4}, {"ShiftRight", 0xE5}, {"AltRight", 0xE6}, {"MetaRight", 0xE7},
        };
        std::unordered_map<std::string, uint8_t> tbl;
        tbl.reserve(std::size(kEntries));
        for (const auto& e : kEntries) tbl.emplace(e.name, e.usage);
        return tbl;
    }();
    return m;
}

const std::unordered_map<uint32_t, std::string>& scan_to_web_map() {
    static const std::unordered_map<uint32_t, std::string> m = {
        {0x01, "Escape"},
        {0x02, "Digit1"}, {0x03, "Digit2"}, {0x04, "Digit3"}, {0x05, "Digit4"}, {0x06, "Digit5"},
        {0x07, "Digit6"}, {0x08, "Digit7"}, {0x09, "Digit8"}, {0x0A, "Digit9"}, {0x0B, "Digit0"},
        {0x0C, "Minus"}, {0x0D, "Equal"}, {0x0E, "Backspace"}, {0x0F, "Tab"},
        {0x10, "KeyQ"}, {0x11, "KeyW"}, {0x12, "KeyE"}, {0x13, "KeyR"}, {0x14, "KeyT"},
        {0x15, "KeyY"}, {0x16, "KeyU"}, {0x17, "KeyI"}, {0x18, "KeyO"}, {0x19, "KeyP"},
        {0x1A, "BracketLeft"}, {0x1B, "BracketRight"}, {0x1C, "Enter"}, {0x1D, "ControlLeft"},
        {0x1E, "KeyA"}, {0x1F, "KeyS"}, {0x20, "KeyD"}, {0x21, "KeyF"}, {0x22, "KeyG"},
        {0x23, "KeyH"}, {0x24, "KeyJ"}, {0x25, "KeyK"}, {0x26, "KeyL"},
        {0x27, "Semicolon"}, {0x28, "Quote"}, {0x29, "Backquote"}, {0x2A, "ShiftLeft"},
        {0x2B, "Backslash"}, {0x2C, "KeyZ"}, {0x2D, "KeyX"}, {0x2E, "KeyC"}, {0x2F, "KeyV"},
        {0x30, "KeyB"}, {0x31, "KeyN"}, {0x32, "KeyM"}, {0x33, "Comma"}, {0x34, "Period"},
        {0x35, "Slash"}, {0x36, "ShiftRight"}, {0x37, "NumpadMultiply"}, {0x38, "AltLeft"},
        {0x39, "Space"}, {0x3A, "CapsLock"},
        {0x3B, "F1"}, {0x3C, "F2"}, {0x3D, "F3"}, {0x3E, "F4"}, {0x3F, "F5"},
        {0x40, "F6"}, {0x41, "F7"}, {0x42, "F8"}, {0x43, "F9"}, {0x44, "F10"},
        {0x45, "NumLock"}, {0x46, "ScrollLock"},
        {0x47, "Numpad7"}, {0x48, "Numpad8"}, {0x49, "Numpad9"}, {0x4A, "NumpadSubtract"},
        {0x4B, "Numpad4"}, {0x4C, "Numpad5"}, {0x4D, "Numpad6"}, {0x4E, "NumpadAdd"},
        {0x4F, "Numpad1"}, {0x50, "Numpad2"}, {0x51, "Numpad3"}, {0x52, "Numpad0"},
        {0x53, "NumpadDecimal"}, {0x57, "F11"}, {0x58, "F12"},
    };
    return m;
}

const std::unordered_map<uint32_t, std::string>& ext_scan_to_web_map() {
    static const std::unordered_map<uint32_t, std::string> m = {
        {0x1C, "NumpadEnter"}, {0x1D, "ControlRight"}, {0x35, "NumpadDivide"},
        {0x37, "PrintScreen"}, {0x38, "AltRight"}, {0x47, "Home"}, {0x48, "ArrowUp"},
        {0x49, "PageUp"}, {0x4B, "ArrowLeft"}, {0x4D, "ArrowRight"}, {0x4F, "End"},
        {0x50, "ArrowDown"}, {0x51, "PageDown"}, {0x52, "Insert"}, {0x53, "Delete"},
        {0x5B, "MetaLeft"}, {0x5C, "MetaRight"}, {0x5D, "ContextMenu"},
    };
    return m;
}

const std::unordered_map<std::string, std::string>& alias_to_web_map() {
    static const std::unordered_map<std::string, std::string> m = []() {
        std::unordered_map<std::string, std::string> t = {
            {"enter", "Enter"}, {"return", "Enter"},
            {"esc", "Escape"}, {"escape", "Escape"},
            {"space", "Space"}, {" ", "Space"},
            {"tab", "Tab"}, {"backspace", "Backspace"}, {"bs", "Backspace"},
            {"del", "Delete"}, {"delete", "Delete"},
            {"ins", "Insert"}, {"insert", "Insert"},
            {"up", "ArrowUp"}, {"down", "ArrowDown"}, {"left", "ArrowLeft"}, {"right", "ArrowRight"},
            {"ctrl", "ControlLeft"}, {"control", "ControlLeft"}, {"lctrl", "ControlLeft"},
            {"rctrl", "ControlRight"},
            {"shift", "ShiftLeft"}, {"lshift", "ShiftLeft"}, {"rshift", "ShiftRight"},
            {"alt", "AltLeft"}, {"lalt", "AltLeft"}, {"ralt", "AltRight"},
            {"win", "MetaLeft"}, {"lwin", "MetaLeft"}, {"rwin", "MetaRight"},
            {"meta", "MetaLeft"}, {"cmd", "MetaLeft"},
            {"home", "Home"}, {"end", "End"},
            {"pageup", "PageUp"}, {"pgup", "PageUp"},
            {"pagedown", "PageDown"}, {"pgdn", "PageDown"},
            {"capslock", "CapsLock"}, {"numlock", "NumLock"}, {"scrolllock", "ScrollLock"},
            {"printscreen", "PrintScreen"}, {"prtsc", "PrintScreen"},
            {"pause", "Pause"}, {"menu", "ContextMenu"}, {"apps", "ContextMenu"},
            {"-", "Minus"}, {"minus", "Minus"}, {"=", "Equal"}, {"equal", "Equal"},
            {"[", "BracketLeft"}, {"]", "BracketRight"}, {"\\", "Backslash"},
            {";", "Semicolon"}, {"'", "Quote"}, {"`", "Backquote"},
            {",", "Comma"}, {".", "Period"}, {"/", "Slash"},
            {"numpadenter", "NumpadEnter"}, {"numpadadd", "NumpadAdd"},
            {"numpadsubtract", "NumpadSubtract"}, {"numpadmultiply", "NumpadMultiply"},
            {"numpaddivide", "NumpadDivide"}, {"numpaddecimal", "NumpadDecimal"},
        };
        for (int i = 0; i < 26; ++i) {
            std::string k(1, static_cast<char>('a' + i));
            std::string v = std::string("Key") + static_cast<char>('A' + i);
            t[k] = v;
        }
        for (int i = 0; i < 10; ++i) {
            const std::string d = std::to_string(i);
            t[d] = "Digit" + d;
            t["num" + d] = "Numpad" + d;
            t["numpad" + d] = "Numpad" + d;
        }
        for (int i = 1; i <= 12; ++i) {
            t["f" + std::to_string(i)] = "F" + std::to_string(i);
        }
        return t;
    }();
    return m;
}

const std::unordered_map<char, std::pair<std::string, bool>>& ascii_map() {
    static const std::unordered_map<char, std::pair<std::string, bool>> m = []() {
        std::unordered_map<char, std::pair<std::string, bool>> t = {
            {' ', {"Space", false}}, {'\n', {"Enter", false}}, {'\t', {"Tab", false}},
            {'!', {"Digit1", true}}, {'@', {"Digit2", true}}, {'#', {"Digit3", true}},
            {'$', {"Digit4", true}}, {'%', {"Digit5", true}}, {'^', {"Digit6", true}},
            {'&', {"Digit7", true}}, {'*', {"Digit8", true}}, {'(', {"Digit9", true}},
            {')', {"Digit0", true}},
            {'-', {"Minus", false}}, {'_', {"Minus", true}},
            {'=', {"Equal", false}}, {'+', {"Equal", true}},
            {'[', {"BracketLeft", false}}, {'{', {"BracketLeft", true}},
            {']', {"BracketRight", false}}, {'}', {"BracketRight", true}},
            {'\\', {"Backslash", false}}, {'|', {"Backslash", true}},
            {';', {"Semicolon", false}}, {':', {"Semicolon", true}},
            {'\'', {"Quote", false}}, {'"', {"Quote", true}},
            {'`', {"Backquote", false}}, {'~', {"Backquote", true}},
            {',', {"Comma", false}}, {'<', {"Comma", true}},
            {'.', {"Period", false}}, {'>', {"Period", true}},
            {'/', {"Slash", false}}, {'?', {"Slash", true}},
        };
        for (int i = 0; i < 26; ++i) {
            const std::string web = std::string("Key") + static_cast<char>('A' + i);
            t[static_cast<char>('a' + i)] = {web, false};
            t[static_cast<char>('A' + i)] = {web, true};
        }
        for (int i = 0; i < 10; ++i) {
            t[static_cast<char>('0' + i)] = {"Digit" + std::to_string(i), false};
        }
        return t;
    }();
    return m;
}

const std::unordered_map<std::string, std::string>& mouse_btn_alias_map() {
    static const std::unordered_map<std::string, std::string> m = {
        {"left", "left"}, {"l", "left"}, {"lmb", "left"},
        {"right", "right"}, {"r", "right"}, {"rmb", "right"},
        {"middle", "middle"}, {"m", "middle"}, {"mmb", "middle"},
        {"down", "down"}, {"back", "down"}, {"x1", "down"}, {"mb4", "down"},
        {"up", "up"}, {"forward", "up"}, {"x2", "up"}, {"mb5", "up"},
    };
    return m;
}

} // namespace

std::string vk_to_web_code(uint32_t vk, uint32_t scan, bool is_ext) {
    if (vk == 0x10) {
        return (scan == 0x36) ? "ShiftRight" : "ShiftLeft";
    }
    if (vk == 0x11) {
        return is_ext ? "ControlRight" : "ControlLeft";
    }
    if (vk == 0x12) {
        return is_ext ? "AltRight" : "AltLeft";
    }
    if (vk == 0x0D && is_ext) {
        return "NumpadEnter";
    }
    const auto& m = vk_to_web_map();
    const auto it = m.find(vk);
    return (it != m.end()) ? it->second : std::string{};
}

std::string scan_to_web_code(uint32_t scan, bool is_ext) {
    if (scan == 0) return {};
    const uint32_t hi = (scan >> 8) & 0xFFu;
    const bool ext = is_ext || (hi == 0xE0u || hi == 0xE1u);
    const uint32_t lo = scan & 0xFFu;
    const auto& tbl = ext ? ext_scan_to_web_map() : scan_to_web_map();
    const auto it = tbl.find(lo);
    return (it != tbl.end()) ? it->second : std::string{};
}

uint8_t web_code_to_hid_usage(const std::string& web_code) noexcept {
    const auto& m = web_to_hid_map();
    const auto it = m.find(web_code);
    return (it != m.end()) ? it->second : 0;
}

std::optional<std::pair<std::string, bool>> ascii_char_to_web_shift(char ch) {
    const auto& m = ascii_map();
    const auto it = m.find(ch);
    if (it == m.end()) return std::nullopt;
    return it->second;
}

std::string resolve_web_code_args(
    const std::optional<std::string>& code,
    std::optional<int> vk,
    std::optional<int> scan,
    bool extended,
    const std::optional<std::string>& key) {
    if (code.has_value()) {
        const std::string stripped = trim_copy(*code);
        if (web_code_to_hid_usage(stripped) != 0) {
            return stripped;
        }
    }
    if (vk.has_value() && *vk > 0) {
        const uint32_t sc = scan.has_value() ? (static_cast<uint32_t>(*scan) & 0xFFu) : 0u;
        const std::string res = vk_to_web_code(static_cast<uint32_t>(*vk), sc, extended);
        if (!res.empty()) return res;
    }
    if (scan.has_value() && *scan > 0) {
        const std::string res = scan_to_web_code(static_cast<uint32_t>(*scan), extended);
        if (!res.empty()) return res;
    }
    if (key.has_value() && !key->empty()) {
        if (web_code_to_hid_usage(*key) != 0) {
            return *key;
        }
        const std::string trimmed = trim_copy(*key);
        const std::string lookup = trimmed.empty() ? *key : to_lower_copy(trimmed);
        const auto& aliases = alias_to_web_map();
        const auto it = aliases.find(lookup);
        if (it != aliases.end()) {
            return it->second;
        }
        if (key->size() == 1) {
            const auto ac = ascii_char_to_web_shift((*key)[0]);
            if (ac.has_value()) return ac->first;
        }
    }
    return {};
}

std::string resolve_web_code(const std::string& raw) {
    return resolve_web_code_args(raw, std::nullopt, std::nullopt, false, raw);
}

std::string resolve_mouse_button_name(const std::string& raw) {
    const std::string low = to_lower_copy(trim_copy(raw));
    const auto& m = mouse_btn_alias_map();
    const auto it = m.find(low);
    return (it != m.end()) ? it->second : std::string{};
}

uint8_t mouse_button_name_to_mask(const std::string& canonical_name) noexcept {
    if (canonical_name == "left") return kMouseBtnLeft;
    if (canonical_name == "right") return kMouseBtnRight;
    if (canonical_name == "middle") return kMouseBtnMiddle;
    if (canonical_name == "down") return kMouseBtnBack;
    if (canonical_name == "up") return kMouseBtnForward;
    return 0;
}

std::pair<int16_t, int16_t> pixel_to_abs(double x, double y, int width, int height) noexcept {
    const int w = std::max(1, width);
    const int h = std::max(1, height);
    const double sx = std::isfinite(x) ? std::clamp(x, 0.0, static_cast<double>(w - 1)) : 0.0;
    const double sy = std::isfinite(y) ? std::clamp(y, 0.0, static_cast<double>(h - 1)) : 0.0;

    const double nx = (sx + 0.5) / static_cast<double>(w);
    const double ny = (sy + 0.5) / static_cast<double>(h);

    const long long ax = std::clamp<long long>(
        static_cast<long long>(std::nearbyint(nx * 65535.0)) - 32768LL, -32768LL, 32767LL);
    const long long ay = std::clamp<long long>(
        static_cast<long long>(std::nearbyint(ny * 65535.0)) - 32768LL, -32768LL, 32767LL);
    return {static_cast<int16_t>(ax), static_cast<int16_t>(ay)};
}

std::pair<uint16_t, uint16_t> abs_i16_to_ch9329(int16_t ax, int16_t ay) noexcept {
    const double ux = static_cast<double>(static_cast<int>(ax) + 32768) / 65535.0;
    const double uy = static_cast<double>(static_cast<int>(ay) + 32768) / 65535.0;
    const long long cx = std::clamp<long long>(static_cast<long long>(std::llround(ux * 4095.0)), 0LL, 4095LL);
    const long long cy = std::clamp<long long>(static_cast<long long>(std::llround(uy * 4095.0)), 0LL, 4095LL);
    return {static_cast<uint16_t>(cx), static_cast<uint16_t>(cy)};
}

} // namespace lkvm::hid
