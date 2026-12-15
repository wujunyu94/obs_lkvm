#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace lkvm::detail {

struct SharedWsaGuard {
    SharedWsaGuard() noexcept {
        WSADATA wsa{};
        (void)WSAStartup(MAKEWORD(2, 2), &wsa);
    }
    ~SharedWsaGuard() = default;
};

inline void ensure_wsa() noexcept {
    static SharedWsaGuard s;
    (void)s;
}

inline std::string to_lower_ascii(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

inline std::string wide_to_utf8(const wchar_t* ws, size_t max_chars) {
    if (!ws || max_chars == 0) return {};
    size_t len = 0;
    while (len < max_chars && ws[len] != L'\0') ++len;
    if (len == 0) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, ws, static_cast<int>(len), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(static_cast<size_t>(n), '\0');
    WideCharToMultiByte(CP_UTF8, 0, ws, static_cast<int>(len), out.data(), n, nullptr, nullptr);
    return out;
}

inline std::string wide_to_utf8(const wchar_t* ws) {
    if (!ws || !*ws) return {};
    return wide_to_utf8(ws, std::wcslen(ws));
}

inline std::string wide_to_utf8(const std::wstring& ws) {
    return wide_to_utf8(ws.c_str(), ws.size());
}

inline std::wstring utf8_to_wide(const std::string& s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), static_cast<int>(s.size()), out.data(), n);
    return out;
}

// Convert Win32/Qt wheel angle delta (120 units = 1 notch) into HID wheel ticks.
// Accumulates sub-notch deltas (high-precision touchpads / smooth wheels) so micro-scrolls
// do not over-scroll by forcing +/-1 on every event.
inline int wheel_delta_to_ticks_accum(double delta, double& remainder) noexcept {
    if (!std::isfinite(delta) || delta == 0.0) return 0;
    if (!std::isfinite(remainder)) remainder = 0.0;
    delta = std::clamp(delta, -1000000.0, 1000000.0);
    // Reset stale opposite-direction sub-notch remainder on direction reversal
    if ((remainder > 0.0 && delta < 0.0) || (remainder < 0.0 && delta > 0.0)) {
        remainder = 0.0;
    }
    const double total = remainder + delta;
    const double raw_ticks = std::trunc(total / 120.0);
    remainder = total - raw_ticks * 120.0;
    if (raw_ticks == 0.0) return 0;
    const double clamped = std::clamp(raw_ticks, -127.0, 127.0);
    return static_cast<int>(clamped);
}

// Stateless conversion for one-shot JSON gateway wheel_delta requests.
inline int wheel_delta_to_ticks(double delta) noexcept {
    if (!std::isfinite(delta) || delta == 0.0) return 0;
    const double raw = delta / 120.0;
    const double clamped = std::clamp(std::round(raw), -127.0, 127.0);
    int ticks = static_cast<int>(clamped);
    if (ticks == 0) ticks = (delta > 0.0) ? 1 : -1;
    return ticks;
}

inline bool is_virtual_adapter_name(const std::string& name_or_desc) {
    const std::string low = to_lower_ascii(name_or_desc);
    static const char* kBadTokens[] = {
        "mihomo", "meta tunnel", "clash", "sing-box", "wireguard", "wintun",
        "vmware", "virtualbox", "vbox", "tap-windows", "openvpn", "tailscale",
        "zerotier", "hamachi", "loopback", "hyper-v", "vethernet", "virtual",
        "npcap", "bluetooth",
    };
    for (const char* tok : kBadTokens) {
        if (low.find(tok) != std::string::npos) return true;
    }
    return false;
}

inline bool is_disallowed_ipv4(uint32_t ip_host_order) noexcept {
    const uint8_t b0 = static_cast<uint8_t>((ip_host_order >> 24) & 0xFFu);
    const uint8_t b1 = static_cast<uint8_t>((ip_host_order >> 16) & 0xFFu);
    if (b0 == 127) return true;
    if (b0 == 169 && b1 == 254) return true;
    if (b0 == 198 && (b1 == 18 || b1 == 19)) return true;
    if (b0 == 0) return true;
    return false;
}

struct PhysicalIpv4Nic {
    uint32_t local_ip_be = 0;
    uint32_t broadcast_ip_be = 0;
    std::string local_ip_str;
    std::string broadcast_ip_str;
};

inline std::vector<PhysicalIpv4Nic> enumerate_physical_ipv4_nics() {
    std::vector<PhysicalIpv4Nic> out;
    std::vector<uint8_t> buf(16384);
    ULONG buf_len = static_cast<ULONG>(buf.size());
    constexpr ULONG kFlags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
    ULONG rc = GetAdaptersAddresses(AF_INET, kFlags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &buf_len);
    if (rc == ERROR_BUFFER_OVERFLOW) {
        buf.resize(buf_len);
        rc = GetAdaptersAddresses(AF_INET, kFlags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()), &buf_len);
    }
    if (rc != NO_ERROR) return out;

    for (auto* aa = reinterpret_cast<IP_ADAPTER_ADDRESSES*>(buf.data()); aa != nullptr; aa = aa->Next) {
        if (aa->OperStatus != IfOperStatusUp) continue;
        if (aa->IfType == IF_TYPE_SOFTWARE_LOOPBACK || aa->IfType == IF_TYPE_TUNNEL) continue;
        const std::string friendly = wide_to_utf8(aa->FriendlyName);
        const std::string desc = wide_to_utf8(aa->Description);
        if (is_virtual_adapter_name(friendly) || is_virtual_adapter_name(desc)) continue;

        for (auto* ua = aa->FirstUnicastAddress; ua != nullptr; ua = ua->Next) {
            if (!ua->Address.lpSockaddr || ua->Address.lpSockaddr->sa_family != AF_INET) continue;
            auto* sin = reinterpret_cast<sockaddr_in*>(ua->Address.lpSockaddr);
            const uint32_t ip_be = sin->sin_addr.s_addr;
            const uint32_t ip_ho = ntohl(ip_be);
            if (is_disallowed_ipv4(ip_ho)) continue;

            const uint8_t prefix = std::min<uint8_t>(ua->OnLinkPrefixLength, 32);
            const uint32_t mask_ho = (prefix == 0) ? 0u : (~0u << (32 - prefix));
            const uint32_t bcast_ho = ip_ho | (~mask_ho);
            const uint32_t bcast_be = htonl(bcast_ho);

            char lip[64] = {};
            char bip[64] = {};
            in_addr la{}, ba{};
            la.s_addr = ip_be;
            ba.s_addr = bcast_be;
            inet_ntop(AF_INET, &la, lip, sizeof(lip));
            inet_ntop(AF_INET, &ba, bip, sizeof(bip));
            out.push_back(PhysicalIpv4Nic{ip_be, bcast_be, lip, bip});
        }
    }
    return out;
}

// Shared Win32 COM port opener for ESP32-Serial (RTS=DISABLE) and CH9329 (RTS=ENABLE).
inline HANDLE open_win32_serial_port(const std::string& norm_port,
                                     int baudrate,
                                     bool rts_enable,
                                     DWORD in_queue,
                                     DWORD out_queue,
                                     std::string* err_out) {
    const std::string dev_ansi = "\\\\.\\" + norm_port;
    const std::wstring dev_w(dev_ansi.begin(), dev_ansi.end());
    HANDLE h = CreateFileW(
        dev_w.c_str(),
        GENERIC_READ | GENERIC_WRITE,
        0,
        nullptr,
        OPEN_EXISTING,
        FILE_ATTRIBUTE_NORMAL,
        nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD gle = GetLastError();
        if (err_out) {
            if (gle == ERROR_ACCESS_DENIED) *err_out = norm_port + " 被占用 (ACCESS_DENIED)";
            else if (gle == ERROR_FILE_NOT_FOUND || gle == ERROR_PATH_NOT_FOUND) *err_out = norm_port + " 不存在或已断开";
            else *err_out = "打开 " + norm_port + " 失败 (Win32=" + std::to_string(gle) + ")";
        }
        return INVALID_HANDLE_VALUE;
    }

    SetupComm(h, in_queue, out_queue);
    DCB dcb{};
    dcb.DCBlength = sizeof(dcb);
    if (!GetCommState(h, &dcb)) {
        const DWORD gle = GetLastError();
        CloseHandle(h);
        if (err_out) *err_out = "GetCommState 失败 (Win32=" + std::to_string(gle) + ")";
        return INVALID_HANDLE_VALUE;
    }
    dcb.BaudRate = static_cast<DWORD>(baudrate);
    dcb.ByteSize = 8;
    dcb.Parity = NOPARITY;
    dcb.StopBits = ONESTOPBIT;
    dcb.fBinary = TRUE;
    dcb.fParity = FALSE;
    dcb.fOutxCtsFlow = FALSE;
    dcb.fOutxDsrFlow = FALSE;
    dcb.fDtrControl = DTR_CONTROL_ENABLE;
    dcb.fRtsControl = rts_enable ? RTS_CONTROL_ENABLE : RTS_CONTROL_DISABLE;
    dcb.fDsrSensitivity = FALSE;
    dcb.fOutX = FALSE;
    dcb.fInX = FALSE;
    dcb.fErrorChar = FALSE;
    dcb.fNull = FALSE;
    dcb.fAbortOnError = FALSE;
    if (!SetCommState(h, &dcb)) {
        const DWORD gle = GetLastError();
        CloseHandle(h);
        if (err_out) {
            *err_out = "SetCommState 失败 (baud=" + std::to_string(baudrate) + ", Win32=" + std::to_string(gle) + ")";
        }
        return INVALID_HANDLE_VALUE;
    }
    PurgeComm(h, PURGE_RXCLEAR | PURGE_TXCLEAR | PURGE_RXABORT | PURGE_TXABORT);
    return h;
}

} // namespace lkvm::detail
