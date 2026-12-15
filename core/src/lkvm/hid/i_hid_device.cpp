#include "lkvm/hid/i_hid_device.hpp"
#include "lkvm/net_win_util.hpp"

#include <setupapi.h>
#include <devguid.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <map>
#include <string>

namespace lkvm::hid {

namespace {

std::string trim_ascii(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

bool is_esp32_preferred_vid(uint16_t vid) noexcept {
    return vid == 0x303Au || vid == 0x1A86u || vid == 0x10C4u || vid == 0x0403u;
}

int parse_com_num(const std::string& port) noexcept {
    if (port.size() < 4) return 0;
    if ((port[0] != 'C' && port[0] != 'c') ||
        (port[1] != 'O' && port[1] != 'o') ||
        (port[2] != 'M' && port[2] != 'm')) {
        return 0;
    }
    int n = 0;
    for (size_t i = 3; i < port.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(port[i]))) return 0;
        n = n * 10 + (port[i] - '0');
        if (n > 256) return 0;
    }
    return n;
}

void parse_vid_pid_from_hwid(const std::string& hwid, uint16_t& vid_out, uint16_t& pid_out) {
    std::string up = hwid;
    for (char& c : up) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    const auto extract_hex4 = [&](const char* tag, uint16_t& dst) {
        const size_t pos = up.find(tag);
        if (pos == std::string::npos || pos + 8 > up.size()) return;
        unsigned val = 0;
        if (std::sscanf(up.c_str() + pos + 4, "%4X", &val) == 1) {
            dst = static_cast<uint16_t>(val & 0xFFFFu);
        }
    };
    extract_hex4("VID_", vid_out);
    extract_hex4("PID_", pid_out);
}

} // namespace

const char* to_string(HidBackendKind kind) noexcept {
    switch (kind) {
        case HidBackendKind::Esp32Udp:     return "esp32_udp";
        case HidBackendKind::Esp32Serial:  return "esp32_serial";
        case HidBackendKind::Ch9329Serial: return "ch9329";
        case HidBackendKind::ObserveOnly:
        default:                           return "observe";
    }
}

HidBackendKind hid_backend_from_string(const std::string& s) noexcept {
    std::string low;
    low.reserve(s.size());
    for (unsigned char c : s) low.push_back(static_cast<char>(std::tolower(c)));
    if (low == "esp32_udp" || low == "esp32-udp" || low == "udp") return HidBackendKind::Esp32Udp;
    if (low == "esp32_serial" || low == "esp32-serial" || low == "esp32") return HidBackendKind::Esp32Serial;
    if (low == "ch9329" || low == "ch9329_hid" || low == "ch9329_serial") return HidBackendKind::Ch9329Serial;
    return HidBackendKind::ObserveOnly;
}

bool normalize_com_port(const std::string& port_in,
                        std::string& port_out,
                        std::string* err_out) {
    std::string s = trim_ascii(port_in);
    if (s.empty()) {
        if (err_out) *err_out = "未设置串口号 (例如 COM3)";
        return false;
    }
    if (s.rfind("\\\\.\\", 0) == 0) {
        s = s.substr(4);
    }
    const size_t sp = s.find_first_of(" \t([");
    if (sp != std::string::npos) {
        s = s.substr(0, sp);
    }
    const int num = parse_com_num(s);
    if (num <= 0 || num > 256) {
        if (err_out) *err_out = "无效串口名: " + port_in + " (需形如 COM3)";
        return false;
    }
    port_out = "COM" + std::to_string(num);
    return true;
}

std::vector<std::string> enumerate_windows_com_ports() {
    std::vector<std::string> ports;
    HKEY hkey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"HARDWARE\\DEVICEMAP\\SERIALCOMM", 0, KEY_READ, &hkey) != ERROR_SUCCESS) {
        return ports;
    }

    DWORD index = 0;
    wchar_t val_name[256] = {};
    BYTE data_buf[256] = {};
    while (true) {
        DWORD name_len = 256;
        DWORD data_len = sizeof(data_buf);
        DWORD type = 0;
        const LSTATUS rc = RegEnumValueW(hkey, index++, val_name, &name_len, nullptr, &type, data_buf, &data_len);
        if (rc == ERROR_NO_MORE_ITEMS) break;
        if (rc != ERROR_SUCCESS || type != REG_SZ || data_len < sizeof(wchar_t)) continue;

        const size_t wlen = data_len / sizeof(wchar_t);
        std::wstring ws(reinterpret_cast<const wchar_t*>(data_buf), wlen);
        while (!ws.empty() && ws.back() == L'\0') ws.pop_back();
        std::string ansi;
        ansi.reserve(ws.size());
        bool ascii_ok = true;
        for (wchar_t ch : ws) {
            if (ch > 0x7F) {
                ascii_ok = false;
                break;
            }
            ansi.push_back(static_cast<char>(ch));
        }
        if (!ascii_ok) continue;
        std::string norm;
        if (normalize_com_port(ansi, norm)) {
            ports.push_back(std::move(norm));
        }
    }
    RegCloseKey(hkey);

    std::sort(ports.begin(), ports.end(), [](const std::string& a, const std::string& b) {
        return parse_com_num(a) < parse_com_num(b);
    });
    ports.erase(std::unique(ports.begin(), ports.end()), ports.end());
    return ports;
}

std::vector<ComPortInfo> enumerate_com_ports_detailed() {
    std::map<std::string, ComPortInfo> by_port;

    for (const auto& p : enumerate_windows_com_ports()) {
        ComPortInfo info{};
        info.port = p;
        by_port[p] = info;
    }

    HDEVINFO hdev = SetupDiGetClassDevsW(&GUID_DEVCLASS_PORTS, nullptr, nullptr, DIGCF_PRESENT);
    if (hdev != INVALID_HANDLE_VALUE) {
        SP_DEVINFO_DATA dev_data{};
        dev_data.cbSize = sizeof(dev_data);
        for (DWORD idx = 0; SetupDiEnumDeviceInfo(hdev, idx, &dev_data); ++idx) {
            std::string port_name;

            HKEY hkey = SetupDiOpenDevRegKey(hdev, &dev_data, DICS_FLAG_GLOBAL, 0, DIREG_DEV, KEY_READ);
            if (hkey != INVALID_HANDLE_VALUE) {
                wchar_t pbuf[64] = {};
                DWORD plen = sizeof(pbuf) - sizeof(wchar_t);
                DWORD ptype = 0;
                if (RegQueryValueExW(hkey, L"PortName", nullptr, &ptype,
                                     reinterpret_cast<LPBYTE>(pbuf), &plen) == ERROR_SUCCESS &&
                    ptype == REG_SZ) {
                    const size_t nchars = std::min<size_t>(plen / sizeof(wchar_t), std::size(pbuf) - 1);
                    pbuf[nchars] = L'\0';
                    std::string raw = detail::wide_to_utf8(pbuf, nchars);
                    std::string norm;
                    if (normalize_com_port(raw, norm)) {
                        port_name = norm;
                    }
                }
                RegCloseKey(hkey);
            }

            if (port_name.empty()) continue;

            ComPortInfo& info = by_port[port_name];
            info.port = port_name;

            wchar_t desc_buf[512] = {};
            DWORD req_bytes = 0;
            if (SetupDiGetDeviceRegistryPropertyW(hdev, &dev_data, SPDRP_FRIENDLYNAME, nullptr,
                                                  reinterpret_cast<PBYTE>(desc_buf),
                                                  static_cast<DWORD>(sizeof(desc_buf) - sizeof(wchar_t)),
                                                  &req_bytes) ||
                SetupDiGetDeviceRegistryPropertyW(hdev, &dev_data, SPDRP_DEVICEDESC, nullptr,
                                                  reinterpret_cast<PBYTE>(desc_buf),
                                                  static_cast<DWORD>(sizeof(desc_buf) - sizeof(wchar_t)),
                                                  &req_bytes)) {
                desc_buf[std::size(desc_buf) - 1] = L'\0';
                info.description = detail::wide_to_utf8(desc_buf, std::size(desc_buf) - 1);
            }

            wchar_t hwid_buf[1024] = {};
            if (SetupDiGetDeviceRegistryPropertyW(hdev, &dev_data, SPDRP_HARDWAREID, nullptr,
                                                  reinterpret_cast<PBYTE>(hwid_buf),
                                                  static_cast<DWORD>(sizeof(hwid_buf) - sizeof(wchar_t)),
                                                  nullptr)) {
                hwid_buf[std::size(hwid_buf) - 1] = L'\0';
                const std::string hwid = detail::wide_to_utf8(hwid_buf, std::size(hwid_buf) - 1);
                parse_vid_pid_from_hwid(hwid, info.vid, info.pid);
                info.esp32_preferred = is_esp32_preferred_vid(info.vid);
            }
        }
        SetupDiDestroyDeviceInfoList(hdev);
    }

    std::vector<ComPortInfo> result;
    result.reserve(by_port.size());
    for (auto& kv : by_port) {
        result.push_back(std::move(kv.second));
    }

    std::sort(result.begin(), result.end(), [](const ComPortInfo& a, const ComPortInfo& b) {
        if (a.esp32_preferred != b.esp32_preferred) {
            return a.esp32_preferred > b.esp32_preferred;
        }
        if (a.esp32_preferred && b.esp32_preferred) {
            const bool a_esp = (a.vid == 0x303Au);
            const bool b_esp = (b.vid == 0x303Au);
            if (a_esp != b_esp) return a_esp > b_esp;
        }
        const int na = parse_com_num(a.port);
        const int nb = parse_com_num(b.port);
        return (na > 0 ? na : 9999) < (nb > 0 ? nb : 9999);
    });
    return result;
}

} // namespace lkvm::hid
