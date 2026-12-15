#include "lkvm/wol/wol_sender.hpp"
#include "lkvm/net_win_util.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <set>

namespace lkvm::wol {

bool parse_mac_address(const std::string& raw,
                       std::array<uint8_t, 6>& bytes_out,
                       std::string& formatted_out,
                       std::string* err_out) {
    std::string hex;
    hex.reserve(12);
    for (unsigned char c : raw) {
        if (std::isxdigit(c)) {
            hex.push_back(static_cast<char>(std::toupper(c)));
        } else if (c == ':' || c == '-' || c == '.' || std::isspace(c)) {
            continue;
        } else {
            if (err_out) *err_out = "MAC 地址包含非法字符: " + raw;
            return false;
        }
    }
    if (hex.size() != 12) {
        if (err_out) *err_out = "MAC 地址必须为 12 位十六进制字符（例如 AA:BB:CC:DD:EE:FF）";
        return false;
    }
    for (size_t i = 0; i < 6; ++i) {
        unsigned v = 0;
        if (std::sscanf(hex.c_str() + i * 2, "%2X", &v) != 1) {
            if (err_out) *err_out = "MAC 解析失败";
            return false;
        }
        bytes_out[i] = static_cast<uint8_t>(v & 0xFFu);
    }
    char buf[24] = {};
    std::snprintf(buf, sizeof(buf), "%02X:%02X:%02X:%02X:%02X:%02X",
                  bytes_out[0], bytes_out[1], bytes_out[2],
                  bytes_out[3], bytes_out[4], bytes_out[5]);
    formatted_out = buf;
    return true;
}

std::array<uint8_t, 102> build_wol_magic_packet(const std::array<uint8_t, 6>& mac) noexcept {
    std::array<uint8_t, 102> pkt{};
    std::memset(pkt.data(), 0xFF, 6);
    for (int i = 0; i < 16; ++i) {
        std::memcpy(pkt.data() + 6 + i * 6, mac.data(), 6);
    }
    return pkt;
}

std::vector<int> parse_wol_ports(const std::string& raw) {
    std::vector<int> out;
    std::string tok;
    for (size_t i = 0; i <= raw.size(); ++i) {
        const char c = (i < raw.size()) ? raw[i] : ',';
        if (c == ',' || c == ';' || std::isspace(static_cast<unsigned char>(c))) {
            if (!tok.empty()) {
                try {
                    size_t pos = 0;
                    const int p = std::stoi(tok, &pos);
                    if (pos == tok.size() && p >= 1 && p <= 65535 &&
                        std::find(out.begin(), out.end(), p) == out.end()) {
                        out.push_back(p);
                    }
                } catch (...) {
                }
                tok.clear();
            }
        } else {
            tok.push_back(c);
        }
    }
    if (out.empty()) out = {9, 7};
    return out;
}

WolResult send_wol_packet(const WolConfig& cfg) {
    detail::ensure_wsa();
    WolResult res{};
    std::array<uint8_t, 6> mac_bytes{};
    if (!parse_mac_address(cfg.mac, mac_bytes, res.normalized_mac, &res.error)) {
        return res;
    }

    const auto magic = build_wol_magic_packet(mac_bytes);
    const std::vector<int> ports = cfg.ports.empty() ? std::vector<int>{9, 7} : cfg.ports;
    const int repeat = std::clamp(cfg.repeat > 0 ? cfg.repeat : 2, 1, 5);

    std::string bcast_in = cfg.broadcast;
    while (!bcast_in.empty() && std::isspace(static_cast<unsigned char>(bcast_in.front()))) bcast_in.erase(bcast_in.begin());
    while (!bcast_in.empty() && std::isspace(static_cast<unsigned char>(bcast_in.back()))) bcast_in.pop_back();
    const bool auto_mode = bcast_in.empty() || detail::to_lower_ascii(bcast_in) == "auto";

    const auto nics = detail::enumerate_physical_ipv4_nics();
    std::set<std::string> recorded;

    auto send_via = [&](uint32_t bind_ip_be, const std::string& dst_ip, int port) -> bool {
        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) return false;
        BOOL bcast = TRUE;
        setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
        if (bind_ip_be != 0) {
            sockaddr_in local{};
            local.sin_family = AF_INET;
            local.sin_addr.s_addr = bind_ip_be;
            local.sin_port = 0;
            if (bind(s, reinterpret_cast<const sockaddr*>(&local), sizeof(local)) == SOCKET_ERROR) {
                closesocket(s);
                return false;
            }
        }
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(static_cast<u_short>(port));
        if (inet_pton(AF_INET, dst_ip.c_str(), &dst.sin_addr) != 1) {
            closesocket(s);
            return false;
        }
        bool any_ok = false;
        for (int r = 0; r < repeat; ++r) {
            const int rc = sendto(s, reinterpret_cast<const char*>(magic.data()),
                                  static_cast<int>(magic.size()), 0,
                                  reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
            if (rc == static_cast<int>(magic.size())) any_ok = true;
        }
        closesocket(s);
        return any_ok;
    };

    auto emit_target = [&](uint32_t bind_ip_be, const std::string& via_ip, const std::string& dst_ip) {
        for (int p : ports) {
            if (p < 1 || p > 65535) continue;
            if (send_via(bind_ip_be, dst_ip, p)) {
                recorded.insert(dst_ip + ":" + std::to_string(p) + (via_ip.empty() ? "" : (" (via " + via_ip + ")")));
            }
        }
    };

    if (auto_mode) {
        if (!nics.empty()) {
            for (const auto& nic : nics) {
                emit_target(nic.local_ip_be, nic.local_ip_str, nic.broadcast_ip_str);
                emit_target(nic.local_ip_be, nic.local_ip_str, "255.255.255.255");
            }
        } else {
            emit_target(0, "", "255.255.255.255");
        }
    } else {
        in_addr test{};
        if (inet_pton(AF_INET, bcast_in.c_str(), &test) != 1) {
            res.error = "无效广播 IPv4 地址: " + bcast_in;
            return res;
        }
        for (const auto& nic : nics) emit_target(nic.local_ip_be, nic.local_ip_str, bcast_in);
        if (recorded.empty()) emit_target(0, "", bcast_in);
    }

    res.targets_sent.assign(recorded.begin(), recorded.end());
    res.ok = !res.targets_sent.empty();
    if (!res.ok) {
        res.error = "未能通过任何网卡发送 WOL 魔术包";
    }
    return res;
}

} // namespace lkvm::wol
