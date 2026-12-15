#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace lkvm::wol {

struct WolConfig {
    std::string mac;                  // e.g. "AA:BB:CC:DD:EE:FF" or "AA-BB-CC-DD-EE-FF"
    std::string broadcast = "auto";   // "auto" or explicit IPv4 like "192.168.1.255"
    std::vector<int> ports = {9, 7};  // Standard WOL UDP ports
    int repeat = 2;                   // Repeat count per target
};

struct WolResult {
    bool ok = false;
    std::string normalized_mac;
    std::vector<std::string> targets_sent;
    std::string error;
};

bool parse_mac_address(const std::string& raw,
                       std::array<uint8_t, 6>& bytes_out,
                       std::string& formatted_out,
                       std::string* err_out = nullptr);

[[nodiscard]] std::array<uint8_t, 102> build_wol_magic_packet(const std::array<uint8_t, 6>& mac) noexcept;

[[nodiscard]] std::vector<int> parse_wol_ports(const std::string& raw);

[[nodiscard]] WolResult send_wol_packet(const WolConfig& cfg);

} // namespace lkvm::wol
