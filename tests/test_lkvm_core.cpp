#include "lkvm/gateway/control_gateway.hpp"
#include "lkvm/hid/bezier_test.hpp"
#include "lkvm/hid/ch9329_hid_device.hpp"
#include "lkvm/hid/esp32_hid_device.hpp"
#include "lkvm/hid/hid_arbiter.hpp"
#include "lkvm/hid/kb_hook_state.hpp"
#include "lkvm/hid/keymap.hpp"
#include "lkvm/net_win_util.hpp"
#include "lkvm/shm/frame_shm_writer.hpp"
#include "lkvm/wol/wol_sender.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace lkvm::hid {
inline std::ostream& operator<<(std::ostream& os, HidMouseMode m) { return os << to_string(m); }
inline std::ostream& operator<<(std::ostream& os, ArbiterOwner o) { return os << to_string(o); }
} // namespace lkvm::hid

namespace {

using json = nlohmann::json;

int g_failures = 0;

#define EXPECT_TRUE(cond)                                                                                \
    do {                                                                                                 \
        if (!(cond)) {                                                                                   \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_TRUE(" #cond ")\n";        \
            ++g_failures;                                                                                \
        }                                                                                                \
    } while (0)

#define EXPECT_EQ(a, b)                                                                                  \
    do {                                                                                                 \
        const auto _va = (a);                                                                            \
        const auto _vb = (b);                                                                            \
        if (!(_va == _vb)) {                                                                             \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " EXPECT_EQ(" #a ", " #b ") got "   \
                      << _va << " vs " << _vb << "\n";                                                   \
            ++g_failures;                                                                                \
        }                                                                                                \
    } while (0)

class MockHidDevice final : public lkvm::hid::IHidDevice {
public:
    std::atomic<bool> is_connected{true};
    mutable std::mutex mu;
    std::vector<std::string> events;
    lkvm::hid::HidMouseMode mode = lkvm::hid::HidMouseMode::Absolute;
    int release_all_count = 0;
    int abs_move_count = 0;

    lkvm::hid::HidBackendKind kind() const noexcept override { return lkvm::hid::HidBackendKind::Esp32Udp; }
    bool start() override { is_connected = true; return true; }
    void stop() override { is_connected = false; }
    void reconnect() override {}
    bool connected() const noexcept override { return is_connected.load(); }
    lkvm::hid::HidStatusSnapshot status() const override {
        std::lock_guard<std::mutex> lk(mu);
        lkvm::hid::HidStatusSnapshot s{};
        s.kind = kind();
        s.connected = is_connected.load();
        s.usb_ready = is_connected.load();
        s.mouse_mode = mode;
        s.backend_name = "mock_esp32";
        s.endpoint = "mock://1";
        s.last_rtt_ms = 0.5;
        return s;
    }
    bool send_key(uint8_t usage, bool pressed) override {
        std::lock_guard<std::mutex> lk(mu);
        events.push_back("key:" + std::to_string(usage) + ":" + (pressed ? "1" : "0"));
        return is_connected.load();
    }
    bool send_mouse_button(uint8_t mask, bool pressed) override {
        std::lock_guard<std::mutex> lk(mu);
        events.push_back("btn:" + std::to_string(mask) + ":" + (pressed ? "1" : "0"));
        return is_connected.load();
    }
    bool send_mouse_abs(int16_t ax, int16_t ay) override {
        std::lock_guard<std::mutex> lk(mu);
        ++abs_move_count;
        events.push_back("abs:" + std::to_string(ax) + "," + std::to_string(ay));
        return is_connected.load();
    }
    bool send_mouse_rel(int16_t dx, int16_t dy) override {
        std::lock_guard<std::mutex> lk(mu);
        events.push_back("rel:" + std::to_string(dx) + "," + std::to_string(dy));
        return is_connected.load();
    }
    bool send_mouse_wheel(int8_t dx, int8_t dy) override {
        std::lock_guard<std::mutex> lk(mu);
        events.push_back("wheel:" + std::to_string(dx) + "," + std::to_string(dy));
        return is_connected.load();
    }
    bool release_all() override {
        std::lock_guard<std::mutex> lk(mu);
        ++release_all_count;
        events.push_back("release_all");
        return is_connected.load();
    }
    bool set_mouse_mode(lkvm::hid::HidMouseMode m) override {
        std::lock_guard<std::mutex> lk(mu);
        mode = m;
        events.push_back(std::string("mode:") + lkvm::hid::to_string(m));
        return is_connected.load();
    }
    lkvm::hid::HidPingResult ping(int) override {
        return {.ok = is_connected.load(), .rtt_ms = 0.5, .usb_ready = true, .detail = "mock"};
    }
};

class SimpleTcpJsonClient {
public:
    ~SimpleTcpJsonClient() { close(); }

    bool connect_loopback(int port) {
        close();
        sock_ = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (sock_ == INVALID_SOCKET) return false;
        BOOL nd = TRUE;
        setsockopt(sock_, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nd), sizeof(nd));
        DWORD to = 2000;
        setsockopt(sock_, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<u_short>(port));
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        if (connect(sock_, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
            close();
            return false;
        }
        return true;
    }

    void close() {
        if (sock_ != INVALID_SOCKET) {
            closesocket(sock_);
            sock_ = INVALID_SOCKET;
        }
        rx_buf_.clear();
    }

    bool send_noreply(const json& obj) {
        if (sock_ == INVALID_SOCKET) return false;
        const std::string line = obj.dump() + "\n";
        return send(sock_, line.data(), static_cast<int>(line.size()), 0) == static_cast<int>(line.size());
    }

    json request_raw(const std::string& raw_line) {
        if (sock_ == INVALID_SOCKET) return json{{"ok", false}, {"code", "send_failed"}};
        const std::string line = raw_line + "\n";
        if (send(sock_, line.data(), static_cast<int>(line.size()), 0) != static_cast<int>(line.size())) {
            return json{{"ok", false}, {"code", "send_failed"}};
        }
        char buf[4096];
        while (true) {
            const size_t nl = rx_buf_.find('\n');
            if (nl != std::string::npos) {
                std::string ln = rx_buf_.substr(0, nl);
                rx_buf_.erase(0, nl + 1);
                if (!ln.empty() && ln.back() == '\r') ln.pop_back();
                return json::parse(ln);
            }
            const int n = recv(sock_, buf, sizeof(buf), 0);
            if (n <= 0) return json{{"ok", false}, {"code", "recv_failed"}};
            rx_buf_.append(buf, static_cast<size_t>(n));
        }
    }

    json request(const json& obj) {
        return request_raw(obj.dump());
    }

private:
    SOCKET sock_ = INVALID_SOCKET;
    std::string rx_buf_;
};

int pick_free_loopback_port() {
    SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = 0;
    bind(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    int len = sizeof(addr);
    getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len);
    const int port = ntohs(addr.sin_port);
    closesocket(s);
    return port;
}

void test_esp32_and_ch9329_codecs() {
    using namespace lkvm::hid;

    const auto rel_frame = esp32_encode_release_all();
    EXPECT_EQ(rel_frame.size(), 5u);
    EXPECT_EQ(rel_frame[0], 0xAA);
    EXPECT_EQ(rel_frame[1], 0x55);
    EXPECT_EQ(rel_frame[2], kEsp32OpReleaseAll);
    EXPECT_EQ(rel_frame[4], esp32_crc8_smbus(rel_frame.data() + 2, 2));

    const auto abs_f = esp32_encode_mouse_abs(-1000, 12345);
    EXPECT_EQ(abs_f.size(), 9u);
    EXPECT_EQ(abs_f[4], 0xFC);
    EXPECT_EQ(abs_f[5], 0x18);
    EXPECT_EQ(abs_f[6], 0x30);
    EXPECT_EQ(abs_f[7], 0x39);

    std::vector<uint8_t> stream = {0x00, 0xFF, 0xAA, 0x00};
    auto corrupted = esp32_encode_key(0x05, true);
    corrupted.back() ^= 0xFF;
    stream.insert(stream.end(), corrupted.begin(), corrupted.end());
    const auto valid1 = esp32_encode_mouse_abs(0, -32768);
    const auto valid2 = esp32_encode_ping("LKVM");
    stream.insert(stream.end(), valid1.begin(), valid1.end());
    stream.insert(stream.end(), valid2.begin(), valid2.end());

    Esp32FrameParser parser;
    std::vector<Esp32Frame> decoded;
    for (uint8_t b : stream) parser.feed(&b, 1, decoded);
    EXPECT_EQ(decoded.size(), 2u);
    EXPECT_EQ(decoded[0].op, kEsp32OpMouseAbsMove);
    EXPECT_EQ(decoded[1].op, kEsp32OpPing);

    // UDP <= 512B chunking
    std::vector<std::vector<uint8_t>> many;
    for (int i = 0; i < 100; ++i) many.push_back(esp32_encode_mouse_abs(static_cast<int16_t>(i), static_cast<int16_t>(-i)));
    const auto dgs = esp32_chunk_udp_datagrams(many, 512);
    EXPECT_TRUE(dgs.size() >= 2);
    size_t back = 0;
    for (const auto& dg : dgs) {
        EXPECT_TRUE(dg.size() <= 512);
        Esp32FrameParser p2;
        std::vector<Esp32Frame> out;
        p2.feed(dg.data(), dg.size(), out);
        back += out.size();
    }
    EXPECT_EQ(back, 100u);

    // CH9329 packets & normalization
    const auto kb = ch9329_build_kb_general(0x01, {0x04, 0, 0, 0, 0, 0});
    EXPECT_EQ(kb[0], 0x57);
    EXPECT_EQ(kb[1], 0xAB);
    EXPECT_EQ(kb[13], ch9329_checksum(kb.data(), 13));

    const auto abs_ch = ch9329_build_abs_mouse(2048, 1024, 0x01, 0);
    EXPECT_EQ(abs_ch[3], kCh9329CmdSendMsAbs);
    EXPECT_EQ(abs_ch[12], ch9329_checksum(abs_ch.data(), 12));

    std::string norm;
    EXPECT_TRUE(normalize_com_port("  \\\\.\\com12 (USB-SERIAL) ", norm));
    EXPECT_EQ(norm, std::string("COM12"));

    // Pixel center mapping parity
    const auto [ax0, ay0] = pixel_to_abs(0, 0, 1920, 1080);
    EXPECT_EQ(ax0, -32751);
    EXPECT_EQ(ay0, -32738);
    const auto [ax1, ay1] = pixel_to_abs(1919, 1079, 1920, 1080);
    EXPECT_EQ(ax1, 32750);
    EXPECT_EQ(ay1, 32737);
    const auto [axc, ayc] = pixel_to_abs(960, 540, 1920, 1080);
    EXPECT_EQ(axc, 17);
    EXPECT_EQ(ayc, 30);

    // ESP32 PONG firmware mouse capability detection
    {
        const auto idf = esp32_parse_pong_json(
            R"({"fw":"1.1.2-idf","mac":"AA:BB:CC:DD:EE:FF","usb":1,"vid":"0x303A","pid":"0x1001","cdc":false})");
        EXPECT_TRUE(idf.valid_json);
        EXPECT_TRUE(idf.has_usb_ready && idf.usb_ready);
        EXPECT_TRUE(idf.has_abs_capability && !idf.supports_abs_mouse);
        EXPECT_EQ(idf.fw_version, std::string("1.1.2-idf"));

        const auto ard = esp32_parse_pong_json(R"({"fw":"1.1.2","usb":1,"cdc":true})");
        EXPECT_TRUE(ard.valid_json);
        EXPECT_TRUE(ard.has_abs_capability && ard.supports_abs_mouse);
        EXPECT_EQ(ard.fw_version, std::string("1.1.2"));

        const auto explicit_abs = esp32_parse_pong_json(R"({"fw":"1.2.0-idf","usb":1,"abs_mouse":true})");
        EXPECT_TRUE(explicit_abs.has_abs_capability && explicit_abs.supports_abs_mouse);

        const auto explicit_rel = esp32_parse_pong_json(R"({"fw":"2.0.0","usb":0,"rel_only":true})");
        EXPECT_TRUE(explicit_rel.has_usb_ready && !explicit_rel.usb_ready);
        EXPECT_TRUE(explicit_rel.has_abs_capability && !explicit_rel.supports_abs_mouse);

        // Delimiter-bounded tag parsing: "-release" MUST NOT match "-rel"!
        const auto release_fw = esp32_parse_pong_json(R"({"fw":"1.2.0-release","usb":1})");
        EXPECT_TRUE(release_fw.has_abs_capability && release_fw.supports_abs_mouse);
        const auto rel_only_fw = esp32_parse_pong_json(R"({"fw":"1.2.0-rel","usb":1})");
        EXPECT_TRUE(rel_only_fw.has_abs_capability && !rel_only_fw.supports_abs_mouse);

        // JSON null capability field must NOT swallow fallback profile detection
        const auto null_cap = esp32_parse_pong_json(R"({"fw":"1.1.2-idf","usb":1,"abs_mouse":null})");
        EXPECT_TRUE(null_cap.has_abs_capability && !null_cap.supports_abs_mouse);
    }
}

void test_bgra_to_bgr24_accuracy_and_speed() {
    // 1. Exact pixel verification across all tail remainders (0..7) AND padded row strides
    const uint32_t test_widths[] = {1, 2, 3, 4, 5, 7, 8, 9, 12, 13, 15, 16, 17, 320};
    for (uint32_t w : test_widths) {
        const uint32_t h = 5;
        const uint32_t stride = w * 4u + 20u; // Intentional non-compact row padding
        std::vector<uint8_t> src(static_cast<size_t>(stride) * h, 0xCC);
        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                uint8_t* p = src.data() + static_cast<size_t>(y) * stride + x * 4u;
                p[0] = static_cast<uint8_t>((x * 7 + y * 13 + 1) & 0xFFu);   // B
                p[1] = static_cast<uint8_t>((x * 11 + y * 17 + 3) & 0xFFu);  // G
                p[2] = static_cast<uint8_t>((x * 19 + y * 23 + 5) & 0xFFu);  // R
                p[3] = static_cast<uint8_t>((x + y + 0xA5) & 0xFFu);         // A (dropped)
            }
        }
        std::vector<uint8_t> dst(static_cast<size_t>(w) * h * 3u, 0x55);
        lkvm::shm::bgra_to_bgr24(src.data(), w, h, stride, dst.data());

        for (uint32_t y = 0; y < h; ++y) {
            for (uint32_t x = 0; x < w; ++x) {
                const uint8_t* s = src.data() + static_cast<size_t>(y) * stride + x * 4u;
                const uint8_t* d = dst.data() + (static_cast<size_t>(y) * w + x) * 3u;
                EXPECT_EQ(d[0], s[0]);
                EXPECT_EQ(d[1], s[1]);
                EXPECT_EQ(d[2], s[2]);
            }
        }
    }

    // 2. 1920x1080 conversion speed benchmark (target < 1.0 ms median)
    constexpr uint32_t W = 1920;
    constexpr uint32_t H = 1080;
    constexpr uint32_t STRIDE = W * 4u + 64u;
    std::vector<uint8_t> src(static_cast<size_t>(STRIDE) * H, 0x7A);
    std::vector<uint8_t> dst(static_cast<size_t>(W) * H * 3u, 0);

    // Warmup
    lkvm::shm::bgra_to_bgr24(src.data(), W, H, STRIDE, dst.data());

    std::vector<double> samples;
    for (int i = 0; i < 15; ++i) {
        const auto t0 = std::chrono::steady_clock::now();
        lkvm::shm::bgra_to_bgr24(src.data(), W, H, STRIDE, dst.data());
        const double ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t0).count();
        samples.push_back(ms);
    }
    std::sort(samples.begin(), samples.end());
    const double med_ms = samples[samples.size() / 2];
    std::cout << "[BENCH] Native SSE2-baseline bgra_to_bgr24 1920x1080 median = "
              << med_ms << " ms (min=" << samples.front() << " ms)\n";
    EXPECT_TRUE(med_ms < 2.0); // Strict budget (typically 0.4-0.8 ms on Release)
}

void test_shm_dual_slot_and_wol() {
    const std::string test_name = "LocalKVM_Frame_UnitTest_ObsLkvm_v1";
    lkvm::shm::FrameShmWriter writer;
    std::string err;
    EXPECT_TRUE(writer.open(test_name, &err));

    // Verify dual-slot swap + writer_pid zeroed on close via raw mapping inspection
    HANDLE h_obs = OpenFileMappingW(FILE_MAP_READ, FALSE, L"LocalKVM_Frame_UnitTest_ObsLkvm_v1");
    EXPECT_TRUE(h_obs != nullptr);
    const uint8_t* view = static_cast<const uint8_t*>(MapViewOfFile(h_obs, FILE_MAP_READ, 0, 0, lkvm::shm::kShmTotalSize));
    EXPECT_TRUE(view != nullptr);

    std::vector<uint8_t> bgra1(16 * 8 * 4, 0);
    std::vector<uint8_t> bgra2(16 * 8 * 4, 0);
    for (int i = 0; i < 16 * 8; ++i) {
        bgra1[i * 4 + 0] = 0x11; bgra1[i * 4 + 1] = 0x22; bgra1[i * 4 + 2] = 0x33; bgra1[i * 4 + 3] = 0xFF;
        bgra2[i * 4 + 0] = 0x44; bgra2[i * 4 + 1] = 0x55; bgra2[i * 4 + 2] = 0x66; bgra2[i * 4 + 3] = 0xFF;
    }

    EXPECT_TRUE(writer.publish_bgra(bgra1.data(), 16, 8, 16 * 4));
    lkvm::shm::ShmHeaderV1 h1{};
    std::memcpy(&h1, view, sizeof(h1));
    EXPECT_EQ(std::memcmp(h1.magic, "LKVM", 4), 0);
    EXPECT_EQ(h1.version, 1u);
    EXPECT_EQ(h1.width, 16u);
    EXPECT_EQ(h1.height, 8u);
    EXPECT_EQ(h1.data_len, 16u * 8u * 3u);
    EXPECT_EQ(h1.writer_pid, static_cast<uint32_t>(GetCurrentProcessId()));
    const uint8_t* slot1 = view + lkvm::shm::kShmHeaderSize + static_cast<size_t>(h1.active_slot) * lkvm::shm::kShmSlotSize;
    EXPECT_EQ(slot1[0], 0x11); EXPECT_EQ(slot1[1], 0x22); EXPECT_EQ(slot1[2], 0x33);

    EXPECT_TRUE(writer.publish_bgra(bgra2.data(), 16, 8, 16 * 4));
    lkvm::shm::ShmHeaderV1 h2{};
    std::memcpy(&h2, view, sizeof(h2));
    EXPECT_EQ(h1.seq % 2u, 0u);
    EXPECT_EQ(h2.seq, h1.seq + 2u);
    EXPECT_EQ(h2.active_slot, h1.active_slot ^ 1u);
    const uint8_t* slot2 = view + lkvm::shm::kShmHeaderSize + static_cast<size_t>(h2.active_slot) * lkvm::shm::kShmSlotSize;
    EXPECT_EQ(slot2[0], 0x44); EXPECT_EQ(slot2[1], 0x55); EXPECT_EQ(slot2[2], 0x66);

    writer.close();
    lkvm::shm::ShmHeaderV1 h3{};
    std::memcpy(&h3, view, sizeof(h3));
    EXPECT_EQ(h3.writer_pid, 0u);

    UnmapViewOfFile(view);
    CloseHandle(h_obs);

    // WOL packet & strict port parsing check
    std::array<uint8_t, 6> mac{};
    std::string fmt;
    EXPECT_TRUE(lkvm::wol::parse_mac_address("aa-bb-cc-dd-ee-ff", mac, fmt));
    EXPECT_EQ(fmt, std::string("AA:BB:CC:DD:EE:FF"));
    const auto wol_ports = lkvm::wol::parse_wol_ports("9abc, 7, 1234, 99999");
    EXPECT_EQ(wol_ports.size(), 2u);
    EXPECT_EQ(wol_ports[0], 7);
    EXPECT_EQ(wol_ports[1], 1234);
    const auto pkt = lkvm::wol::build_wol_magic_packet(mac);
    static_assert(pkt.size() == 102u);
    for (int i = 0; i < 6; ++i) EXPECT_EQ(pkt[i], 0xFF);
    EXPECT_EQ(pkt[6], 0xAA);
    EXPECT_EQ(pkt[11], 0xFF);
}

void test_three_tier_arbiter_and_gateway_p2_lease() {
    using namespace lkvm::hid;
    using namespace lkvm::gateway;

    auto mock = std::make_shared<MockHidDevice>();
    auto arb = std::make_shared<HidArbiter>();
    arb->set_device(mock);

    // Start in Relative mode to prove P2 auto-switches to Absolute & restores Relative on end / disconnect / timeout!
    EXPECT_TRUE(arb->set_mouse_mode(HidMouseMode::Relative, ArbiterCaller::Human).ok);
    EXPECT_EQ(arb->mouse_mode(), HidMouseMode::Relative);

    WSADATA wsa{};
    WSAStartup(MAKEWORD(2, 2), &wsa);

    LocalControlGateway gw(arb);
    const int port = pick_free_loopback_port();
    EXPECT_TRUE(port > 0);
    GatewayConfig gcfg{};
    gcfg.host = "127.0.0.1";
    gcfg.port = port;
    gcfg.human_priority = true;
    std::string gerr;
    EXPECT_TRUE(gw.start(gcfg, &gerr));

    SimpleTcpJsonClient p3_client;
    SimpleTcpJsonClient p2_client;
    EXPECT_TRUE(p3_client.connect_loopback(port));
    EXPECT_TRUE(p2_client.connect_loopback(port));

    // 1. Idle: P3 succeeds
    auto r = p3_client.request({{"id", 1}, {"op", "move_px"}, {"x", 100}, {"y", 100}, {"width", 1920}, {"height", 1080}});
    EXPECT_TRUE(r.value("ok", false));

    // 2. P2 ping returns full ScriptBridge compatibility fields
    auto r_ping = p2_client.request({{"id", 10}, {"op", "ping"}});
    EXPECT_TRUE(r_ping.value("ok", false));
    EXPECT_EQ(r_ping.value("id", 0), 10);
    EXPECT_TRUE(r_ping.value("hid_connected", false));
    EXPECT_EQ(r_ping.value("override_active", true), false);
    EXPECT_EQ(r_ping.value("paused", true), false);
    EXPECT_EQ(r_ping.value("backend", std::string()), std::string("mock_esp32"));

    // 3. P2 start (ScriptBridge exact payload) -> promotes to Priority 2, switches Relative -> Absolute, blocks P3!
    const int rel_before_p2 = mock->release_all_count;
    auto r_start = p2_client.request({
        {"id", 11}, {"op", "start"}, {"game_type", "shapes"}, {"phase", "ACTIVE"},
        {"ttl_ms", 1200}, {"mouse_mode", "absolute"}, {"release_all", true}
    });
    EXPECT_TRUE(r_start.value("ok", false));
    EXPECT_EQ(r_start.value("priority", 0), 2);
    EXPECT_TRUE(r_start.value("active", false));
    EXPECT_TRUE(r_start.value("override_active", false));
    EXPECT_TRUE(r_start.value("paused", false));
    EXPECT_TRUE(r_start.value("takeover_active", false));
    EXPECT_EQ(r_start.value("arbiter_owner", std::string()), std::string("takeover"));
    EXPECT_EQ(arb->mouse_mode(), HidMouseMode::Absolute);
    EXPECT_EQ(mock->mode, HidMouseMode::Absolute);
    EXPECT_TRUE(mock->release_all_count >= rel_before_p2 + 1);

    // P3 is rejected with "takeover_active" while P2 holds lease
    auto r_p3_blocked = p3_client.request({{"id", 2}, {"op", "move_px"}, {"x", 50}, {"y", 50}});
    EXPECT_TRUE(!r_p3_blocked.value("ok", true));
    EXPECT_EQ(r_p3_blocked.value("code", std::string()), std::string("takeover_active"));

    // P2 moves succeed (including noreply: true)
    const int abs_before = mock->abs_move_count;
    EXPECT_TRUE(p2_client.send_noreply({{"op", "move_px"}, {"x", 500}, {"y", 400}, {"width", 1920}, {"height", 1080}, {"noreply", true}}));
    auto r_p2_hb = p2_client.request({{"id", 12}, {"op", "heartbeat"}, {"ttl_ms", 1200}, {"phase", "ACTIVE"}});
    EXPECT_TRUE(r_p2_hb.value("ok", false));
    EXPECT_TRUE(r_p2_hb.value("override_active", false));
    EXPECT_TRUE(mock->abs_move_count >= abs_before + 1);

    // 4. P1 Human Passthrough preempts P2!
    arb->set_human_passthrough(true);
    auto r_p2_human = p2_client.request({{"id", 13}, {"op", "move_px"}, {"x", 600}, {"y", 400}});
    EXPECT_TRUE(!r_p2_human.value("ok", true));
    EXPECT_EQ(r_p2_human.value("code", std::string()), std::string("human_active"));

    auto r_p3_human = p3_client.request({{"id", 3}, {"op", "move_px"}, {"x", 600}, {"y", 400}});
    EXPECT_TRUE(!r_p3_human.value("ok", true));
    EXPECT_EQ(r_p3_human.value("code", std::string()), std::string("human_active"));

    // P1 exits -> P2 automatically resumes in Absolute mode!
    arb->set_human_passthrough(false);
    EXPECT_EQ(arb->snapshot().active_owner, ArbiterOwner::TakeoverAuto);
    EXPECT_EQ(arb->mouse_mode(), HidMouseMode::Absolute);
    auto r_p2_resumed = p2_client.request({{"id", 14}, {"op", "move_px"}, {"x", 610}, {"y", 410}});
    EXPECT_TRUE(r_p2_resumed.value("ok", false));

    // 5. P2 end -> restores original Relative mode and unblocks P3!
    const int rel_before_end = mock->release_all_count;
    auto r_end = p2_client.request({{"id", 15}, {"op", "end"}, {"game_type", "shapes"}, {"reason", "done"}});
    EXPECT_TRUE(r_end.value("ok", false));
    EXPECT_EQ(r_end.value("takeover_active", true), false);
    EXPECT_EQ(arb->mouse_mode(), HidMouseMode::Relative);
    EXPECT_EQ(mock->mode, HidMouseMode::Relative);
    EXPECT_TRUE(mock->release_all_count >= rel_before_end + 1);

    auto r_p3_after_end = p3_client.request({{"id", 4}, {"op", "move_px"}, {"x", 200}, {"y", 200}});
    EXPECT_TRUE(r_p3_after_end.value("ok", false));

    // 6. P2 abrupt TCP disconnect -> auto release_all + restore Relative + unblock P3!
    auto r_start2 = p2_client.request({{"id", 20}, {"op", "start"}, {"priority", 2}, {"ttl_ms", 2000}});
    EXPECT_TRUE(r_start2.value("ok", false));
    EXPECT_EQ(arb->mouse_mode(), HidMouseMode::Absolute);
    p2_client.close();
    for (int i = 0; i < 40 && arb->takeover_active(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_TRUE(!arb->takeover_active());
    EXPECT_EQ(arb->mouse_mode(), HidMouseMode::Relative);
    auto r_p3_after_disc = p3_client.request({{"id", 5}, {"op", "move_px"}, {"x", 210}, {"y", 210}});
    EXPECT_TRUE(r_p3_after_disc.value("ok", false));

    // 7. P2 TTL Watchdog expiry (ttl_ms=500, no heartbeat for 750ms) -> auto release + restore Relative + not_active!
    EXPECT_TRUE(p2_client.connect_loopback(port));
    auto r_start3 = p2_client.request({{"id", 30}, {"op", "start"}, {"game_type", "shapes"}, {"ttl_ms", 500}});
    EXPECT_TRUE(r_start3.value("ok", false));
    EXPECT_EQ(arb->mouse_mode(), HidMouseMode::Absolute);
    std::this_thread::sleep_for(std::chrono::milliseconds(750));
    EXPECT_TRUE(!arb->takeover_active());
    EXPECT_EQ(arb->mouse_mode(), HidMouseMode::Relative);

    auto r_p2_stale = p2_client.request({{"id", 31}, {"op", "click"}, {"x", 100}, {"y", 100}});
    EXPECT_TRUE(!r_p2_stale.value("ok", true));
    EXPECT_EQ(r_p2_stale.value("code", std::string()), std::string("not_active"));

    // 7b. P2 -> expiry -> P3 downgrade on same TCP connection resets p2_was_active and succeeds!
    auto r_p2_to_p3 = p2_client.request({{"id", 32}, {"op", "start"}, {"priority", 3}});
    EXPECT_TRUE(r_p2_to_p3.value("ok", false));
    EXPECT_EQ(r_p2_to_p3.value("priority", 0), 3);
    auto r_p2_as_p3 = p2_client.request({{"id", 33}, {"op", "move_px"}, {"x", 120}, {"y", 120}});
    EXPECT_TRUE(r_p2_as_p3.value("ok", false));

    // 7c. Active P2 owner calling start(priority=3) cleanly revokes its own P2 lease (zero split state)!
    auto r_p2_re = p2_client.request({{"id", 34}, {"op", "start"}, {"priority", 2}, {"ttl_ms", 2000}});
    EXPECT_TRUE(r_p2_re.value("ok", false));
    EXPECT_TRUE(arb->takeover_active());
    auto r_p2_down = p2_client.request({{"id", 35}, {"op", "start"}, {"priority", 3}});
    EXPECT_TRUE(r_p2_down.value("ok", false));
    EXPECT_EQ(r_p2_down.value("priority", 0), 3);
    EXPECT_TRUE(!arb->takeover_active());
    EXPECT_EQ(r_p2_down.value("override_active", true), false);

    auto r_p3_after_ttl = p3_client.request({{"id", 6}, {"op", "move_px"}, {"x", 220}, {"y", 220}});
    EXPECT_TRUE(r_p3_after_ttl.value("ok", false));

    // 8. F7 Global Emergency Stop blocks BOTH P2 and P3, then clear restores!
    auto r_start4 = p2_client.request({{"id", 40}, {"op", "start"}, {"game_type", "shapes"}, {"ttl_ms", 2000}});
    EXPECT_TRUE(r_start4.value("ok", false));
    arb->trigger_emergency_stop("F7");
    EXPECT_TRUE(arb->emergency_stopped());
    EXPECT_TRUE(!arb->takeover_active());
    EXPECT_EQ(arb->mouse_mode(), HidMouseMode::Relative);

    auto r_p2_f7 = p2_client.request({{"id", 41}, {"op", "move_px"}, {"x", 10}, {"y", 10}});
    EXPECT_TRUE(!r_p2_f7.value("ok", true));
    EXPECT_EQ(r_p2_f7.value("code", std::string()), std::string("emergency_stopped"));

    auto r_p3_f7 = p3_client.request({{"id", 7}, {"op", "move_px"}, {"x", 10}, {"y", 10}});
    EXPECT_TRUE(!r_p3_f7.value("ok", true));
    EXPECT_EQ(r_p3_f7.value("code", std::string()), std::string("emergency_stopped"));

    arb->clear_emergency_stop();
    auto r_p3_recovered = p3_client.request({{"id", 8}, {"op", "move_px"}, {"x", 15}, {"y", 15}});
    EXPECT_TRUE(r_p3_recovered.value("ok", false));

    // 8b. Unauthenticated privileged op gate: set_passthrough/toggle_passthrough/set_policy/force MUST be rejected when no token is configured!
    {
        auto r_st = p3_client.request({{"id", 50}, {"op", "get_status"}});
        EXPECT_TRUE(r_st.value("ok", false));
        EXPECT_TRUE(r_st.contains("supports_abs_mouse"));
        EXPECT_TRUE(r_st.contains("supports_rel_mouse"));

        auto r_pt_unauth = p3_client.request({{"id", 51}, {"op", "set_passthrough"}, {"enabled", true}});
        EXPECT_TRUE(!r_pt_unauth.value("ok", true));
        EXPECT_EQ(r_pt_unauth.value("code", std::string()), std::string("privileged_op_requires_auth"));

        auto r_tog_unauth = p3_client.request({{"id", 52}, {"op", "toggle_passthrough"}});
        EXPECT_TRUE(!r_tog_unauth.value("ok", true));
        EXPECT_EQ(r_tog_unauth.value("code", std::string()), std::string("privileged_op_requires_auth"));

        auto r_pol_unauth = p3_client.request({{"id", 53}, {"op", "set_policy"}, {"human_priority", false}});
        EXPECT_TRUE(!r_pol_unauth.value("ok", true));
        EXPECT_EQ(r_pol_unauth.value("code", std::string()), std::string("privileged_op_requires_auth"));

        auto r_force_unauth = p3_client.request({{"id", 54}, {"op", "move_px"}, {"x", 10}, {"y", 10}, {"force", true}});
        EXPECT_TRUE(!r_force_unauth.value("ok", true));
        EXPECT_EQ(r_force_unauth.value("code", std::string()), std::string("privileged_op_requires_auth"));
    }

    p2_client.close();
    p3_client.close();
    gw.stop();

    // 9. Gateway token authentication + privileged ops + passthrough hardware gate + minimal unauth ping
    gcfg.token = "secret_lkvm_tok";
    EXPECT_TRUE(gw.start(gcfg, &gerr));
    SimpleTcpJsonClient tok_client;
    EXPECT_TRUE(tok_client.connect_loopback(port));

    // Unauthenticated ping returns minimal response without leaking backend/hid_connected
    auto r_min_ping = tok_client.request({{"id", 99}, {"op", "ping"}});
    EXPECT_TRUE(r_min_ping.value("ok", false));
    EXPECT_TRUE(r_min_ping.value("auth_required", false));
    EXPECT_TRUE(!r_min_ping.contains("backend"));
    EXPECT_TRUE(!r_min_ping.contains("hid_connected"));

    auto r_unauth = tok_client.request({{"id", 100}, {"op", "get_status"}});
    EXPECT_TRUE(!r_unauth.value("ok", true));
    EXPECT_EQ(r_unauth.value("code", std::string()), std::string("unauthorized"));
    auto r_auth = tok_client.request({{"id", 101}, {"op", "auth"}, {"token", "secret_lkvm_tok"}});
    EXPECT_TRUE(r_auth.value("ok", false));
    auto r_authed = tok_client.request({{"id", 102}, {"op", "get_status"}});
    EXPECT_TRUE(r_authed.value("ok", false));

    // Authenticated passthrough & hardware gate
    auto r_pt_ok = tok_client.request({{"id", 103}, {"op", "set_passthrough"}, {"enabled", true}});
    EXPECT_TRUE(r_pt_ok.value("ok", false));
    EXPECT_TRUE(r_pt_ok.value("passthrough", false));
    auto r_pt_off = tok_client.request({{"id", 104}, {"op", "set_passthrough"}, {"enabled", false}});
    EXPECT_TRUE(r_pt_off.value("ok", false));
    EXPECT_TRUE(!r_pt_off.value("passthrough", true));

    mock->is_connected = false;
    arb->set_human_passthrough(true);
    EXPECT_TRUE(!arb->human_passthrough());
    auto r_pt_disc = tok_client.request({{"id", 105}, {"op", "set_passthrough"}, {"enabled", true}});
    EXPECT_TRUE(!r_pt_disc.value("ok", true));
    EXPECT_EQ(r_pt_disc.value("code", std::string()), std::string("backend_disconnected"));
    auto r_tog_disc = tok_client.request({{"id", 106}, {"op", "toggle_passthrough"}});
    EXPECT_TRUE(!r_tog_disc.value("ok", true));
    EXPECT_EQ(r_tog_disc.value("code", std::string()), std::string("backend_disconnected"));

    mock->is_connected = true;
    arb->trigger_emergency_stop("F7");
    arb->set_human_passthrough(true);
    EXPECT_TRUE(!arb->human_passthrough());
    auto r_pt_f7 = tok_client.request({{"id", 107}, {"op", "set_passthrough"}, {"enabled", true}});
    EXPECT_TRUE(!r_pt_f7.value("ok", true));
    EXPECT_EQ(r_pt_f7.value("code", std::string()), std::string("emergency_stopped"));
    arb->clear_emergency_stop();

    tok_client.close();
    gw.stop();
}

void test_passthrough_kb_hook_state() {
    using namespace lkvm::hid;
    PassthroughKeyHookState st;
    constexpr uint32_t kRCtrl = 0xA3u;
    constexpr uint32_t kLShift = 0xA0u;
    constexpr uint32_t kLWin = 0x5Bu;
    constexpr uint32_t kLAlt = 0xA4u;
    constexpr uint32_t kTab = 0x09u;
    constexpr uint32_t kKeyA = 0x41u;

    // 1. Enter passthrough while Right Ctrl AND Left Shift are physically held on host.
    std::array<bool, 256> preheld{};
    preheld[kRCtrl] = true;
    preheld[kLShift] = true;
    st.reset(kRCtrl, preheld);
    EXPECT_TRUE(st.awaiting_toggle_up());
    EXPECT_TRUE(st.is_preheld(kLShift));

    // Auto-repeat KEYDOWN of Right Ctrl while still holding must NOT bounce back out.
    auto d = st.on_key_event(kRCtrl, true, false);
    EXPECT_TRUE(d.swallow);
    EXPECT_TRUE(!d.trigger_exit);
    EXPECT_TRUE(!d.forward_to_remote);

    // Releasing Right Ctrl MUST NOT be swallowed -> passes KEYUP to host Windows!
    d = st.on_key_event(kRCtrl, false, true);
    EXPECT_TRUE(!d.swallow);
    EXPECT_TRUE(!d.trigger_exit);
    EXPECT_TRUE(!st.awaiting_toggle_up());

    // Auto-repeat KEYDOWN of preheld Left Shift must NOT capture it; releasing Left Shift
    // MUST pass KEYUP to host Windows so Shift never sticks on host!
    d = st.on_key_event(kLShift, true, false);
    EXPECT_TRUE(d.swallow);
    EXPECT_TRUE(!d.forward_to_remote);
    EXPECT_TRUE(!st.is_captured(kLShift));

    d = st.on_key_event(kLShift, false, true);
    EXPECT_TRUE(!d.swallow);
    EXPECT_TRUE(!d.forward_to_remote);
    EXPECT_TRUE(!st.is_preheld(kLShift));

    // 2. Fresh Shift+A, Win, and Alt+Tab while passthrough is active:
    //    both KEYDOWN and KEYUP must be symmetrically swallowed and forwarded to remote.
    for (uint32_t vk : {kLShift, kKeyA, kLWin, kLAlt, kTab}) {
        auto dd = st.on_key_event(vk, true, false);
        EXPECT_TRUE(dd.swallow);
        EXPECT_TRUE(dd.forward_to_remote);
        EXPECT_TRUE(st.is_captured(vk));
    }
    for (uint32_t vk : {kTab, kLAlt, kLWin, kKeyA, kLShift}) {
        auto du = st.on_key_event(vk, false, true);
        EXPECT_TRUE(du.swallow);
        EXPECT_TRUE(du.forward_to_remote);
        EXPECT_TRUE(!st.is_captured(vk));
    }

    // 3. Uncaptured orphan KEYUP (safety net) must NEVER be swallowed.
    d = st.on_key_event(0x42u, false, true);
    EXPECT_TRUE(!d.swallow);
    EXPECT_TRUE(!d.forward_to_remote);

    // 4. Next tap of Right Ctrl cleanly exits passthrough; its KEYUP passes through to Windows.
    d = st.on_key_event(kRCtrl, true, false);
    EXPECT_TRUE(d.trigger_exit);
    EXPECT_TRUE(d.swallow);
    EXPECT_TRUE(st.disarming());

    // Any new key pressed during queued disarming window is NOT hijacked.
    d = st.on_key_event(kKeyA, true, false);
    EXPECT_TRUE(!d.swallow);
    EXPECT_TRUE(!d.forward_to_remote);

    d = st.on_key_event(kRCtrl, false, true);
    EXPECT_TRUE(!d.swallow);
    EXPECT_TRUE(!d.trigger_exit);

    // 5. F7 emergency stop always passes through to host Windows, EVEN during disarming_!
    st.reset(kRCtrl, false);
    d = st.on_key_event(kRCtrl, true, false);
    EXPECT_TRUE(d.trigger_exit && st.disarming());
    d = st.on_key_event(PassthroughKeyHookState::kVkF7, true, false);
    EXPECT_TRUE(d.trigger_estop);
    EXPECT_TRUE(!d.swallow);

    st.reset(kRCtrl, false);
    d = st.on_key_event(PassthroughKeyHookState::kVkF7, true, false);
    EXPECT_TRUE(d.trigger_estop);
    EXPECT_TRUE(!d.swallow);
    EXPECT_TRUE(st.disarming());
    d = st.on_key_event(PassthroughKeyHookState::kVkF7, false, true);
    EXPECT_TRUE(!d.swallow);
    EXPECT_TRUE(!d.trigger_estop);
}

void test_bezier_mouse_test_trajectories() {
    using namespace lkvm::hid;

    // 1. Relative random-direction Bezier trajectory: exact displacement sum, non-linear curve, diverse angles.
    const auto r1 = generate_random_bezier_rel(24, 95.0, 160.0, 1001ULL);
    const auto r2 = generate_random_bezier_rel(24, 95.0, 160.0, 2002ULL);
    EXPECT_EQ(r1.steps.size(), 24u);
    EXPECT_TRUE(r1.distance_px >= 95.0 && r1.distance_px <= 160.0);
    EXPECT_TRUE(std::abs(r1.angle_deg - r2.angle_deg) > 1.0);

    int sum_x = 0, sum_y = 0;
    double max_dev = 0.0;
    const double len1 = std::hypot(static_cast<double>(r1.total_dx), static_cast<double>(r1.total_dy));
    EXPECT_TRUE(len1 >= 90.0 && len1 <= 165.0);
    for (const auto& [dx, dy] : r1.steps) {
        sum_x += dx;
        sum_y += dy;
        const double cross = std::abs(
            static_cast<double>(sum_x) * static_cast<double>(r1.total_dy) -
            static_cast<double>(sum_y) * static_cast<double>(r1.total_dx));
        max_dev = std::max(max_dev, cross / std::max(1.0, len1));
    }
    EXPECT_EQ(sum_x, r1.total_dx);
    EXPECT_EQ(sum_y, r1.total_dy);
    EXPECT_TRUE(max_dev > 4.0); // Genuinely curved Bezier arc, not a rigid straight line

    // 2. Absolute random-direction Bezier trajectory: bounded inside safe central region.
    const auto a1 = generate_random_bezier_abs(0.5, 0.5, 24, 0.08, 0.14, 3003ULL);
    EXPECT_EQ(a1.points.size(), 25u);
    for (const auto& [ax, ay] : a1.points) {
        EXPECT_TRUE(ax >= -28000 && ax <= 28000);
        EXPECT_TRUE(ay >= -28000 && ay <= 28000);
    }
    EXPECT_TRUE(a1.points.front() != a1.points.back());
}

void test_gateway_security_fuzz_and_lifecycle() {
    using namespace lkvm::hid;
    using namespace lkvm::gateway;

    auto mock = std::make_shared<MockHidDevice>();
    auto arb = std::make_shared<HidArbiter>();
    arb->set_device(mock);

    LocalControlGateway gw(arb);
    const int port = pick_free_loopback_port();
    GatewayConfig gcfg{};
    gcfg.host = "127.0.0.1";
    gcfg.port = port;
    std::string gerr;
    EXPECT_TRUE(gw.start(gcfg, &gerr));

    // 1. Wrong-type fuzzing + invalid UTF-8 on TCP & UDP must NEVER crash or terminate server!
    {
        SimpleTcpJsonClient c;
        EXPECT_TRUE(c.connect_loopback(port));
        const std::vector<std::string> fuzz_lines = {
            R"({"id":1,"op":"move_px","x":"bad","y":[1,2],"width":1e30,"height":-999,"noreply":1,"force":"yes"})",
            R"({"id":2,"op":"move_abs","nx":null,"ny":{},"force":[true]})",
            R"({"id":3,"op":"move_rel","dx":"abc","dy":1e40})",
            R"({"id":4,"op":"click","button":123,"delay_ms":"bad","x":"nan"})",
            R"({"id":5,"op":"wheel","dx":"1","dy":1e20})",
            R"({"id":6,"op":"key_down","code":42,"usage":"A"})",
            R"({"id":7,"op":"key_tap","code":["KeyA"],"delay_ms":null})",
            R"({"id":8,"op":"type_text","text":12345,"interval_ms":"x"})",
            R"({"id":9,"op":"send_input","events":"not_an_array"})",
            R"({"id":10,"op":"send_input","events":[123,null,{"kind":"key_tap","code":99}]})",
            R"({"id":11,"op":12345})",
            std::string("{\"id\":12,\"op\":\"\xFF\xFE\"}"),
        };
        for (const auto& line : fuzz_lines) {
            // Send raw line and ensure socket remains responsive (or returns structured error)
            SOCKET raw_s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(static_cast<u_short>(port));
            inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
            EXPECT_TRUE(connect(raw_s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
            DWORD to = 1000;
            setsockopt(raw_s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
            std::string wire = line + "\n";
            send(raw_s, wire.data(), static_cast<int>(wire.size()), 0);
            char buf[1024]{};
            const int n = recv(raw_s, buf, sizeof(buf) - 1, 0);
            EXPECT_TRUE(n > 0);
            closesocket(raw_s);
        }

        // Oversized type_text & send_input rejected cleanly
        std::string huge(3000, 'a');
        auto r_huge_txt = c.request({{"id", 20}, {"op", "type_text"}, {"text", huge}});
        EXPECT_TRUE(!r_huge_txt.value("ok", true));
        EXPECT_EQ(r_huge_txt.value("code", std::string()), std::string("bad_args"));

        json big_events = json::array();
        for (int i = 0; i < 1100; ++i) big_events.push_back({{"kind", "sleep"}, {"ms", 1}});
        auto r_huge_ev = c.request({{"id", 21}, {"op", "send_input"}, {"events", big_events}});
        EXPECT_TRUE(!r_huge_ev.value("ok", true));
        EXPECT_EQ(r_huge_ev.value("code", std::string()), std::string("bad_args"));

        // UDP fuzzing
        SOCKET us = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        sockaddr_in uaddr{};
        uaddr.sin_family = AF_INET;
        uaddr.sin_port = htons(static_cast<u_short>(port));
        inet_pton(AF_INET, "127.0.0.1", &uaddr.sin_addr);
        DWORD to = 1000;
        setsockopt(us, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
        const std::string bad_udp = "{\"id\":99,\"op\":\"move_px\",\"x\":\"bad\",\"noreply\":1}";
        sendto(us, bad_udp.data(), static_cast<int>(bad_udp.size()), 0,
               reinterpret_cast<const sockaddr*>(&uaddr), sizeof(uaddr));
        char ubuf[1024]{};
        sockaddr_in from{};
        int flen = sizeof(from);
        const int un = recvfrom(us, ubuf, sizeof(ubuf) - 1, 0, reinterpret_cast<sockaddr*>(&from), &flen);
        EXPECT_TRUE(un > 0);
        closesocket(us);

        // Server is still completely healthy after all fuzz payloads
        EXPECT_TRUE(c.request({{"id", 999}, {"op", "ping"}}).value("ok", false));

        // 1b. Pre-auth Stack Overflow DoS defense: 25,000 nested brackets in "id" (~50 KiB < 64 KiB)
        // MUST be rejected with json_too_deep without crashing!
        {
            std::string deep = "{\"id\":";
            deep.append(25000, '[');
            deep.append(25000, ']');
            deep += ",\"op\":\"ping\"}\n";
            SOCKET ds = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
            sockaddr_in addr{};
            addr.sin_family = AF_INET;
            addr.sin_port = htons(static_cast<u_short>(port));
            inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
            EXPECT_TRUE(connect(ds, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
            DWORD dto = 1500;
            setsockopt(ds, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&dto), sizeof(dto));
            send(ds, deep.data(), static_cast<int>(deep.size()), 0);
            char dbuf[512]{};
            const int dn = recv(ds, dbuf, sizeof(dbuf) - 1, 0);
            closesocket(ds);
            EXPECT_TRUE(dn > 0);
            const auto dr = json::parse(std::string(dbuf, static_cast<size_t>(dn)));
            EXPECT_TRUE(!dr.value("ok", true));
            EXPECT_EQ(dr.value("code", std::string()), std::string("json_too_deep"));
        }

        // Non-scalar "id" is NOT echoed back
        {
            auto r_ns = c.request({{"id", json{{"k", 1}}}, {"op", "ping"}});
            EXPECT_TRUE(r_ns.value("ok", false));
            EXPECT_TRUE(!r_ns.contains("id"));
        }

        // 1c. Macro sleep budget DoS defense (TCP > 5s rejected immediately; UDP > 250ms rejected immediately;
        // fire-and-forget TCP disconnect aborts sleep_interruptible_ms within ~100ms!)
        {
            json sleep_flood = json::array();
            for (int i = 0; i < 20; ++i) sleep_flood.push_back({{"type", "sleep"}, {"ms", 1000}});
            const auto t_sf0 = std::chrono::steady_clock::now();
            auto r_sf = c.request({{"id", 22}, {"op", "send_input"}, {"events", sleep_flood}});
            const double sf_ms = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - t_sf0).count();
            EXPECT_TRUE(!r_sf.value("ok", true));
            EXPECT_EQ(r_sf.value("code", std::string()), std::string("bad_args"));
            EXPECT_TRUE(sf_ms < 200.0);

            // UDP > 250ms macro rejected immediately
            SOCKET us2 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            sockaddr_in uaddr2{};
            uaddr2.sin_family = AF_INET;
            uaddr2.sin_port = htons(static_cast<u_short>(port));
            inet_pton(AF_INET, "127.0.0.1", &uaddr2.sin_addr);
            DWORD uto = 1000;
            setsockopt(us2, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&uto), sizeof(uto));
            const std::string udp_sleep = R"({"id":77,"op":"click","hold_ms":1000})";
            sendto(us2, udp_sleep.data(), static_cast<int>(udp_sleep.size()), 0,
                   reinterpret_cast<const sockaddr*>(&uaddr2), sizeof(uaddr2));
            char ubuf2[512]{};
            sockaddr_in from2{};
            int flen2 = sizeof(from2);
            const int un2 = recvfrom(us2, ubuf2, sizeof(ubuf2) - 1, 0,
                                     reinterpret_cast<sockaddr*>(&from2), &flen2);
            closesocket(us2);
            EXPECT_TRUE(un2 > 0);
            const auto ur2 = json::parse(std::string(ubuf2, static_cast<size_t>(un2)));
            EXPECT_TRUE(!ur2.value("ok", true));
            EXPECT_EQ(ur2.value("code", std::string()), std::string("bad_args"));

            // Sub-millisecond sleep amplification DoS defense (UDP & TCP):
            // 1024 x click(count=10, hold_ms=0.012, interval_ms=0.012) & 1024 x sleep(0.2ms) MUST be rejected immediately!
            {
                json amp_clicks = json::array();
                for (int i = 0; i < 64; ++i) {
                    amp_clicks.push_back({{"type", "click"}, {"count", 10}, {"hold_ms", 0.012}, {"interval_ms", 0.012}});
                }
                const auto t_a0 = std::chrono::steady_clock::now();
                auto r_amp_tcp = c.request({{"id", 220}, {"op", "send_input"}, {"events", amp_clicks}});
                const double amp_tcp_ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t_a0).count();
                EXPECT_TRUE(!r_amp_tcp.value("ok", true));
                EXPECT_EQ(r_amp_tcp.value("code", std::string()), std::string("bad_args"));
                EXPECT_TRUE(amp_tcp_ms < 150.0);

                // UDP sub-ms sleep flood (200 x sleep(0.2ms) = 40ms nominal, 200 timed steps > 32 cap!)
                json udp_amp = json::array();
                for (int i = 0; i < 200; ++i) udp_amp.push_back({{"type", "sleep"}, {"ms", 0.2}});
                const std::string udp_amp_wire = json{{"id", 221}, {"op", "send_input"}, {"events", udp_amp}}.dump();
                SOCKET us3 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                DWORD uto3 = 1000;
                setsockopt(us3, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&uto3), sizeof(uto3));
                const auto t_u0 = std::chrono::steady_clock::now();
                sendto(us3, udp_amp_wire.data(), static_cast<int>(udp_amp_wire.size()), 0,
                       reinterpret_cast<const sockaddr*>(&uaddr2), sizeof(uaddr2));
                char ubuf3[512]{};
                sockaddr_in from3{};
                int flen3 = sizeof(from3);
                const int un3 = recvfrom(us3, ubuf3, sizeof(ubuf3) - 1, 0,
                                         reinterpret_cast<sockaddr*>(&from3), &flen3);
                const double amp_udp_ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t_u0).count();
                closesocket(us3);
                EXPECT_TRUE(un3 > 0);
                const auto ur3 = json::parse(std::string(ubuf3, static_cast<size_t>(un3)));
                EXPECT_TRUE(!ur3.value("ok", true));
                EXPECT_EQ(ur3.value("code", std::string()), std::string("bad_args"));
                EXPECT_TRUE(amp_udp_ms < 150.0);

                // Trailing '\r' in type_text must NOT trigger an extra interval_ms sleep!
                const std::string udp_cr_wire = R"({"id":222,"op":"type_text","text":"a\r","hold_ms":0,"interval_ms":251})";
                SOCKET us4 = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
                DWORD uto4 = 1000;
                setsockopt(us4, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&uto4), sizeof(uto4));
                const auto t_cr0 = std::chrono::steady_clock::now();
                sendto(us4, udp_cr_wire.data(), static_cast<int>(udp_cr_wire.size()), 0,
                       reinterpret_cast<const sockaddr*>(&uaddr2), sizeof(uaddr2));
                char ubuf4[512]{};
                sockaddr_in from4{};
                int flen4 = sizeof(from4);
                const int un4 = recvfrom(us4, ubuf4, sizeof(ubuf4) - 1, 0,
                                         reinterpret_cast<sockaddr*>(&from4), &flen4);
                const double cr_ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t_cr0).count();
                closesocket(us4);
                EXPECT_TRUE(un4 > 0);
                const auto ur4 = json::parse(std::string(ubuf4, static_cast<size_t>(un4)));
                EXPECT_TRUE(ur4.value("ok", false));
                EXPECT_EQ(ur4.value("typed", 0), 1);
                EXPECT_TRUE(cr_ms < 100.0);
            }

            // Fire-and-forget TCP disconnect during a 4-second sleep aborts worker thread promptly!
            {
                SimpleTcpJsonClient ff;
                EXPECT_TRUE(ff.connect_loopback(port));
                EXPECT_TRUE(ff.send_noreply({
                    {"id", 23},
                    {"op", "send_input"},
                    {"events", json::array({json{{"type", "sleep"}, {"ms", 4000}}})}
                }));
                std::this_thread::sleep_for(std::chrono::milliseconds(40));
                ff.close();
            }
            // Wait up to 400ms for the sleeping worker thread to detect peer FIN and exit (client c is still 1)
            for (int w = 0; w < 25 && gw.status().tcp_clients > 1; ++w) {
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
            }
            EXPECT_EQ(gw.status().tcp_clients, 1);

            // Half-close (shutdown(SD_SEND)) pipelined NDJSON batch containing a sleeping click + ping
            // MUST complete the full click hold_ms AND deliver BOTH replies without dropping buffered lines!
            {
                SOCKET hs = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                sockaddr_in haddr{};
                haddr.sin_family = AF_INET;
                haddr.sin_port = htons(static_cast<u_short>(port));
                inet_pton(AF_INET, "127.0.0.1", &haddr.sin_addr);
                EXPECT_TRUE(connect(hs, reinterpret_cast<const sockaddr*>(&haddr), sizeof(haddr)) == 0);
                DWORD hto = 1500;
                setsockopt(hs, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&hto), sizeof(hto));
                const std::string batch =
                    R"({"id":301,"op":"click","hold_ms":25})" "\n"
                    R"({"id":302,"op":"ping"})" "\n";
                const auto t_hc0 = std::chrono::steady_clock::now();
                send(hs, batch.data(), static_cast<int>(batch.size()), 0);
                shutdown(hs, SD_SEND);
                std::string all_rx;
                char hbuf[1024]{};
                while (true) {
                    const int n = recv(hs, hbuf, sizeof(hbuf), 0);
                    if (n <= 0) break;
                    all_rx.append(hbuf, static_cast<size_t>(n));
                }
                const double hc_ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t_hc0).count();
                closesocket(hs);
                std::vector<json> replies;
                size_t pos = 0;
                while (pos < all_rx.size()) {
                    const size_t nl = all_rx.find('\n', pos);
                    if (nl == std::string::npos) break;
                    std::string ln = all_rx.substr(pos, nl - pos);
                    pos = nl + 1;
                    if (!ln.empty()) replies.push_back(json::parse(ln));
                }
                EXPECT_EQ(replies.size(), 2u);
                if (replies.size() == 2u) {
                    EXPECT_EQ(replies[0].value("id", 0), 301);
                    EXPECT_TRUE(replies[0].value("ok", false));
                    EXPECT_EQ(replies[1].value("id", 0), 302);
                    EXPECT_TRUE(replies[1].value("ok", false));
                }
                EXPECT_TRUE(hc_ms >= 15.0); // Click hold_ms was NOT truncated to 0ms on SD_SEND!
            }

            // Half-close with a sleep exceeding the 150ms peer_eof_deadline MUST abort with client_disconnected
            // and MUST NEVER execute subsequent key_tap events in send_input!
            {
                size_t key_ev_before = 0;
                {
                    std::lock_guard<std::mutex> mlk(mock->mu);
                    key_ev_before = mock->events.size();
                }
                SOCKET hs2 = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
                sockaddr_in haddr2{};
                haddr2.sin_family = AF_INET;
                haddr2.sin_port = htons(static_cast<u_short>(port));
                inet_pton(AF_INET, "127.0.0.1", &haddr2.sin_addr);
                EXPECT_TRUE(connect(hs2, reinterpret_cast<const sockaddr*>(&haddr2), sizeof(haddr2)) == 0);
                DWORD hto2 = 1500;
                setsockopt(hs2, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&hto2), sizeof(hto2));
                const std::string trunc_req =
                    R"({"id":303,"op":"send_input","events":[{"type":"sleep","ms":4000},{"type":"key_tap","code":"KeyA"}]})" "\n";
                send(hs2, trunc_req.data(), static_cast<int>(trunc_req.size()), 0);
                shutdown(hs2, SD_SEND);
                std::string rx2;
                char hbuf2[512]{};
                while (true) {
                    const int n = recv(hs2, hbuf2, sizeof(hbuf2), 0);
                    if (n <= 0) break;
                    rx2.append(hbuf2, static_cast<size_t>(n));
                }
                closesocket(hs2);
                EXPECT_TRUE(!rx2.empty());
                if (!rx2.empty()) {
                    const size_t nl = rx2.find('\n');
                    const auto r303 = json::parse(nl != std::string::npos ? rx2.substr(0, nl) : rx2);
                    EXPECT_TRUE(!r303.value("ok", true));
                    EXPECT_EQ(r303.value("code", std::string()), std::string("client_disconnected"));
                }
                std::lock_guard<std::mutex> mlk(mock->mu);
                EXPECT_EQ(mock->events.size(), key_ev_before); // KeyA was NEVER injected!
            }
        }

        // 1d. Unsigned 64-bit integer >= 2^63 clamps to max_v (NOT min_v!)
        {
            auto r_u64 = c.request({
                {"id", 24}, {"op", "move_px"}, {"x", 10}, {"y", 10},
                {"width", 18446744073709551615ULL}, {"height", 1080}
            });
            EXPECT_TRUE(r_u64.value("ok", false));
        }
    }

    // 2. HTTP Cross-Protocol CSRF Smuggling must disconnect IMMEDIATELY with ZERO HID events executed!
    {
        size_t ev_before = 0;
        {
            std::lock_guard<std::mutex> lk(mock->mu);
            ev_before = mock->events.size();
        }
        SOCKET s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(static_cast<u_short>(port));
        inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
        EXPECT_TRUE(connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == 0);
        DWORD to = 1000;
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&to), sizeof(to));
        const std::string smuggle =
            "POST / HTTP/1.1\r\n"
            "Host: 127.0.0.1\r\n"
            "Content-Type: text/plain\r\n"
            "\r\n"
            "{\"op\":\"key_tap\",\"code\":\"KeyA\"}\n";
        send(s, smuggle.data(), static_cast<int>(smuggle.size()), 0);
        char rx[512]{};
        const int n = recv(s, rx, sizeof(rx) - 1, 0);
        std::string rx_s(rx, n > 0 ? static_cast<size_t>(n) : 0);
        EXPECT_TRUE(rx_s.find("protocol_violation") != std::string::npos || n == 0);
        // Subsequent recv must observe EOF (socket closed immediately!)
        const int n2 = recv(s, rx, sizeof(rx) - 1, 0);
        EXPECT_TRUE(n2 <= 0);
        closesocket(s);

        std::lock_guard<std::mutex> lk(mock->mu);
        EXPECT_EQ(mock->events.size(), ev_before);
    }

    // 3. Thread reaping: 40 sequential connect/close cycles leave 0 active clients
    for (int i = 0; i < 40; ++i) {
        SimpleTcpJsonClient c;
        EXPECT_TRUE(c.connect_loopback(port));
        EXPECT_TRUE(c.request({{"id", i}, {"op", "ping"}}).value("ok", false));
        c.close();
    }
    for (int w = 0; w < 30 && gw.status().tcp_clients > 0; ++w) {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    EXPECT_EQ(gw.status().tcp_clients, 0);

    // 3b. Rapid F7 emergency stop + immediate clear (<50ms watchdog tick) must purge stale p2_owner_id_
    //     so neither S1 re-acquisition nor S2 takeover is ever trapped by a zombie P2 lease, and malformed
    //     unbalanced JSON ("{}]") must report "invalid_json" (not "json_too_deep").
    {
        SimpleTcpJsonClient s1, s2;
        EXPECT_TRUE(s1.connect_loopback(port));
        EXPECT_TRUE(s2.connect_loopback(port));

        // Malformed unbalanced closing brace -> invalid_json (use separate client since unauth invalid JSON closes socket)
        {
            SimpleTcpJsonClient bad_c;
            EXPECT_TRUE(bad_c.connect_loopback(port));
            auto r_unbal = bad_c.request_raw("{}]");
            EXPECT_TRUE(!r_unbal.value("ok", true));
            EXPECT_EQ(r_unbal.value("code", std::string()), std::string("invalid_json"));
            bad_c.close();
        }

        // S1 acquires P2 -> rapid F7 stop + immediate clear -> S1 re-acquires cleanly & move succeeds
        auto r_p2 = s1.request({{"id", 401}, {"op", "start"}, {"priority", 2}, {"ttl_ms", 2000}});
        EXPECT_TRUE(r_p2.value("ok", false));
        EXPECT_TRUE(arb->takeover_active());
        arb->trigger_emergency_stop("F7");
        arb->clear_emergency_stop();
        EXPECT_TRUE(!arb->takeover_active());
        EXPECT_TRUE(!gw.status().p2_lease_active);

        auto r_reacq = s1.request({{"id", 402}, {"op", "start"}, {"priority", 2}, {"ttl_ms", 2000}});
        EXPECT_TRUE(r_reacq.value("ok", false));
        EXPECT_TRUE(arb->takeover_active());
        EXPECT_TRUE(r_reacq.value("takeover_active", false));
        auto r_mv = s1.request({{"id", 403}, {"op", "move_px"}, {"x", 100}, {"y", 100}});
        EXPECT_TRUE(r_mv.value("ok", false));

        // Rapid F7 stop + immediate clear -> S1 move_px fails with not_active, and S2 immediately acquires P2!
        arb->trigger_emergency_stop("F7");
        arb->clear_emergency_stop();
        auto r_stale = s1.request({{"id", 404}, {"op", "move_px"}, {"x", 120}, {"y", 120}});
        EXPECT_TRUE(!r_stale.value("ok", true));
        EXPECT_EQ(r_stale.value("code", std::string()), std::string("not_active"));

        auto r_s2 = s2.request({{"id", 405}, {"op", "start"}, {"priority", 2}, {"ttl_ms", 2000}});
        EXPECT_TRUE(r_s2.value("ok", false));
        EXPECT_TRUE(arb->takeover_active());

        (void)s2.request({{"id", 406}, {"op", "end"}});
        s1.close();
        s2.close();
        for (int w = 0; w < 30 && gw.status().tcp_clients > 0; ++w) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        EXPECT_EQ(gw.status().tcp_clients, 0);
    }

    // 4. Max concurrent TCP clients cap (kMaxGatewayTcpClients = 16)
    {
        std::vector<std::unique_ptr<SimpleTcpJsonClient>> pool;
        for (int i = 0; i < lkvm::gateway::kMaxGatewayTcpClients; ++i) {
            auto c = std::make_unique<SimpleTcpJsonClient>();
            EXPECT_TRUE(c->connect_loopback(port));
            EXPECT_TRUE(c->request({{"id", i}, {"op", "ping"}}).value("ok", false));
            pool.push_back(std::move(c));
        }
        // 17th client must receive too_many_clients
        SimpleTcpJsonClient extra;
        EXPECT_TRUE(extra.connect_loopback(port));
        auto r_extra = extra.request({{"id", 999}, {"op", "ping"}});
        EXPECT_TRUE(!r_extra.value("ok", true));
        EXPECT_EQ(r_extra.value("code", std::string()), std::string("too_many_clients"));
        extra.close();

        // Concurrent gw.stop() with 16 active open clients must terminate cleanly with zero crash/double-close!
        gw.stop();
        pool.clear();
    }
}

struct MockCh9329State {
    mutable std::mutex mu;
    bool opened = false;
    int current_baud = 0;
    int target_baud = 115200;
    int write_delay_ms = 10;
    std::vector<std::vector<uint8_t>> written_packets;
    std::vector<uint8_t> rx_queue;
};

class MockCh9329SerialPort final : public lkvm::hid::ICh9329SerialPort {
public:
    explicit MockCh9329SerialPort(std::shared_ptr<MockCh9329State> st) : st_(std::move(st)) {}

    bool open(const std::string&, int baudrate, std::string* err_out) override {
        std::lock_guard<std::mutex> lk(st_->mu);
        st_->opened = true;
        st_->current_baud = baudrate;
        st_->rx_queue.clear();
        if (err_out) err_out->clear();
        return true;
    }
    void close() noexcept override {
        std::lock_guard<std::mutex> lk(st_->mu);
        st_->opened = false;
        st_->rx_queue.clear();
    }
    bool is_open() const noexcept override {
        std::lock_guard<std::mutex> lk(st_->mu);
        return st_->opened;
    }
    int baudrate() const noexcept override {
        std::lock_guard<std::mutex> lk(st_->mu);
        return st_->current_baud;
    }
    void drain_rx() noexcept override {
        std::lock_guard<std::mutex> lk(st_->mu);
        st_->rx_queue.clear();
    }
    bool write_all(const uint8_t* data, size_t len, std::string* err_out) override {
        if (st_->write_delay_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(st_->write_delay_ms));
        }
        std::lock_guard<std::mutex> lk(st_->mu);
        if (!st_->opened) {
            if (err_out) *err_out = "closed";
            return false;
        }
        std::vector<uint8_t> pkt(data, data + len);
        st_->written_packets.push_back(pkt);
        // Respond to GET_INFO (cmd 0x01) ONLY when baud matches target_baud (tests auto-baud 9600 -> 115200!)
        if (len >= 6 && pkt[0] == 0x57 && pkt[1] == 0xAB && pkt[3] == 0x01 && st_->current_baud == st_->target_baud) {
            std::vector<uint8_t> rsp = {0x57, 0xAB, 0x00, 0x81, 0x08, 0x31, 0x01, 0x00, 0, 0, 0, 0, 0};
            rsp.push_back(lkvm::hid::ch9329_checksum(rsp.data(), rsp.size()));
            st_->rx_queue.insert(st_->rx_queue.end(), rsp.begin(), rsp.end());
        }
        return true;
    }
    int read_some(uint8_t* out, size_t max_len, int timeout_ms) override {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
        while (true) {
            {
                std::lock_guard<std::mutex> lk(st_->mu);
                if (!st_->rx_queue.empty()) {
                    const size_t n = std::min(max_len, st_->rx_queue.size());
                    std::memcpy(out, st_->rx_queue.data(), n);
                    st_->rx_queue.erase(st_->rx_queue.begin(), st_->rx_queue.begin() + static_cast<ptrdiff_t>(n));
                    return static_cast<int>(n);
                }
            }
            if (std::chrono::steady_clock::now() >= deadline) return 0;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }

private:
    std::shared_ptr<MockCh9329State> st_;
};

void test_ch9329_async_mock_hardware() {
    using namespace lkvm::hid;
    auto port_st = std::make_shared<MockCh9329State>();
    port_st->target_baud = 115200;
    port_st->write_delay_ms = 10;

    Ch9329DeviceConfig cfg{};
    cfg.port = "COM99";
    cfg.baudrate = 0; // Auto-baud must try 9600 (fail) then 115200 (succeed)
    Ch9329HidDevice dev(cfg, std::make_unique<MockCh9329SerialPort>(port_st));
    EXPECT_TRUE(dev.start());

    // Wait for async worker to complete auto-baud probe
    for (int i = 0; i < 60 && !dev.connected(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_TRUE(dev.connected());
    EXPECT_TRUE(dev.status().usb_ready);

    // Caller send_* must be NON-BLOCKING (< 5 ms even though mock write_all sleeps 10 ms!)
    const auto t0 = std::chrono::steady_clock::now();
    EXPECT_TRUE(dev.send_mouse_abs(0, 0));
    EXPECT_TRUE(dev.send_mouse_button(kMouseBtnLeft, true));
    EXPECT_TRUE(dev.send_mouse_abs(10000, -10000));
    EXPECT_TRUE(dev.send_mouse_button(kMouseBtnLeft, false));
    EXPECT_TRUE(dev.send_mouse_rel(300, -150)); // Must chunk into +-127 steps!
    const double caller_ms = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - t0).count();
    EXPECT_TRUE(caller_ms < 5.0);

    // Async ping succeeds through worker
    const auto ping_res = dev.ping(1000);
    EXPECT_TRUE(ping_res.ok && ping_res.usb_ready);

    // Wait for async worker to drain queued drag + 3x chunked rel packets (each mock write sleeps 10ms)
    for (int i = 0; i < 40; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        std::lock_guard<std::mutex> lk(port_st->mu);
        int rel_sum = 0;
        for (const auto& pkt : port_st->written_packets) {
            if (pkt.size() >= 10 && pkt[3] == kCh9329CmdSendMsRel) {
                rel_sum += static_cast<int8_t>(pkt[7]);
            }
        }
        if (rel_sum == 300) break;
    }

    // Stop cleanly (must send all-zero release packets before closing)
    dev.stop();
    EXPECT_TRUE(!dev.connected());

    // Inspect recorded wire packets: verify causal drag order & rel chunking & final release
    std::lock_guard<std::mutex> lk(port_st->mu);
    std::vector<uint8_t> seq_cmds;
    int rel_dx_sum = 0;
    int rel_dy_sum = 0;
    int rel_pkt_cnt = 0;
    for (const auto& pkt : port_st->written_packets) {
        if (pkt.size() < 6) continue;
        const uint8_t cmd = pkt[3];
        if (cmd == kCh9329CmdSendMsAbs) {
            seq_cmds.push_back(pkt[6] != 0 ? 0xB1 : 0xA0);
        } else if (cmd == kCh9329CmdSendMsRel) {
            ++rel_pkt_cnt;
            rel_dx_sum += static_cast<int8_t>(pkt[7]);
            rel_dy_sum += static_cast<int8_t>(pkt[8]);
        }
    }
    EXPECT_EQ(rel_dx_sum, 300);
    EXPECT_EQ(rel_dy_sum, -150);
    EXPECT_TRUE(rel_pkt_cnt >= 3);
    // Verify causal drag order: move(A0) -> btn_down(B1) -> move(B1) -> btn_up(A0)
    EXPECT_TRUE(seq_cmds.size() >= 3);
    bool saw_a0_before_b1 = false;
    bool saw_b1 = false;
    bool saw_a0_after_b1 = false;
    for (uint8_t c : seq_cmds) {
        if (!saw_b1 && c == 0xA0) saw_a0_before_b1 = true;
        else if (c == 0xB1) saw_b1 = true;
        else if (saw_b1 && c == 0xA0) saw_a0_after_b1 = true;
    }
    EXPECT_TRUE(saw_a0_before_b1 && saw_b1 && saw_a0_after_b1);
    EXPECT_TRUE(port_st->written_packets.size() >= 2);
    const auto& last_pkt = port_st->written_packets.back();
    EXPECT_EQ(last_pkt[3], kCh9329CmdSendMsRel);
    EXPECT_EQ(last_pkt[6], 0);

    // Verify F7 release_all() preempts an in-progress multi-second MouseRel(32000, 0) loop immediately!
    {
        auto st2 = std::make_shared<MockCh9329State>();
        st2->target_baud = 115200;
        st2->write_delay_ms = 10;
        Ch9329HidDevice dev2(cfg, std::make_unique<MockCh9329SerialPort>(st2));
        EXPECT_TRUE(dev2.start());
        for (int i = 0; i < 60 && !dev2.connected(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        EXPECT_TRUE(dev2.connected());
        // Queue a huge 32000-px relative move (~252 serial packets = ~2.5s without preemption!)
        EXPECT_TRUE(dev2.send_mouse_rel(32000, 0));
        std::this_thread::sleep_for(std::chrono::milliseconds(35));
        const auto t_rel0 = std::chrono::steady_clock::now();
        EXPECT_TRUE(dev2.release_all());
        // Wait for kb0 + rel0 release to land
        bool saw_kb0_after = false;
        for (int w = 0; w < 30; ++w) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            std::lock_guard<std::mutex> lk2(st2->mu);
            if (st2->written_packets.size() >= 2) {
                const auto& last = st2->written_packets.back();
                const auto& prev = st2->written_packets[st2->written_packets.size() - 2];
                if (prev[3] == kCh9329CmdSendKbGeneral && last[3] == kCh9329CmdSendMsRel &&
                    last[7] == 0 && last[8] == 0) {
                    saw_kb0_after = true;
                    break;
                }
            }
        }
        const double preempt_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t_rel0).count();
        dev2.stop();
        EXPECT_TRUE(saw_kb0_after);
        EXPECT_TRUE(preempt_ms < 250.0);
        std::lock_guard<std::mutex> lk2(st2->mu);
        int rel_pkts = 0;
        for (const auto& pkt : st2->written_packets) {
            if (pkt.size() >= 10 && pkt[3] == kCh9329CmdSendMsRel && (pkt[7] != 0 || pkt[8] != 0)) {
                ++rel_pkts;
            }
        }
        EXPECT_TRUE(rel_pkts < 30); // Preempted long before sending all 252 chunks!
    }

    // Verify CH9329 Wheel in Absolute mode stays on CMD_SEND_MS_ABS (0x04) without dirtying Relative endpoint,
    // and Relative -> Absolute mode switch clears held relative buttons!
    {
        auto st3 = std::make_shared<MockCh9329State>();
        st3->target_baud = 115200;
        st3->write_delay_ms = 0;
        Ch9329HidDevice dev3(cfg, std::make_unique<MockCh9329SerialPort>(st3));
        EXPECT_TRUE(dev3.start());
        for (int i = 0; i < 60 && !dev3.connected(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_TRUE(dev3.connected());
        EXPECT_TRUE(dev3.send_mouse_button(kMouseBtnLeft, true));
        EXPECT_TRUE(dev3.send_mouse_wheel(0, 2));
        EXPECT_TRUE(dev3.send_mouse_button(kMouseBtnLeft, false));
        // Now hold a button in Relative mode and switch back to Absolute: must emit rel0 (buttons=0)!
        EXPECT_TRUE(dev3.set_mouse_mode(HidMouseMode::Relative));
        EXPECT_TRUE(dev3.send_mouse_button(kMouseBtnLeft, true));
        EXPECT_TRUE(dev3.set_mouse_mode(HidMouseMode::Absolute));
        for (int i = 0; i < 40; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            std::lock_guard<std::mutex> lk3(st3->mu);
            bool saw_d = false, saw_c = false;
            for (const auto& pkt : st3->written_packets) {
                if (pkt.size() == 11 && pkt[3] == kCh9329CmdSendMsRel) {
                    if (pkt[6] == kMouseBtnLeft && pkt[9] == 0) saw_d = true;
                    else if (saw_d && pkt[6] == 0 && pkt[7] == 0 && pkt[8] == 0 && pkt[9] == 0) saw_c = true;
                }
            }
            if (saw_c) break;
        }
        dev3.stop();

        std::lock_guard<std::mutex> lk3(st3->mu);
        bool saw_abs_wheel_with_btn = false;
        bool saw_rel_wheel_in_abs = false;
        bool saw_rel_btn_down = false;
        bool saw_rel_btn_clear_after_down = false;
        for (const auto& pkt : st3->written_packets) {
            if (pkt.size() == 13 && pkt[3] == kCh9329CmdSendMsAbs) {
                if (pkt[6] == kMouseBtnLeft && static_cast<int8_t>(pkt[11]) == 2) {
                    saw_abs_wheel_with_btn = true;
                }
            } else if (pkt.size() == 11 && pkt[3] == kCh9329CmdSendMsRel) {
                if (pkt[6] == kMouseBtnLeft && static_cast<int8_t>(pkt[9]) == 2) {
                    saw_rel_wheel_in_abs = true;
                }
                if (pkt[6] == kMouseBtnLeft && pkt[9] == 0) {
                    saw_rel_btn_down = true;
                } else if (saw_rel_btn_down && pkt[6] == 0 && pkt[7] == 0 && pkt[8] == 0 && pkt[9] == 0) {
                    saw_rel_btn_clear_after_down = true;
                }
            }
        }
        EXPECT_TRUE(saw_abs_wheel_with_btn);
        EXPECT_TRUE(!saw_rel_wheel_in_abs);
        EXPECT_TRUE(saw_rel_btn_down);
        EXPECT_TRUE(saw_rel_btn_clear_after_down);
    }

    // Verify mixed-mode CH9329 MouseAbs while in Relative mode tracks abs_btn_dirty_ so F7 release_all() clears 0x04!
    {
        auto st4 = std::make_shared<MockCh9329State>();
        st4->target_baud = 115200;
        st4->write_delay_ms = 0;
        Ch9329HidDevice dev4(cfg, std::make_unique<MockCh9329SerialPort>(st4));
        EXPECT_TRUE(dev4.start());
        for (int i = 0; i < 60 && !dev4.connected(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_TRUE(dev4.connected());
        EXPECT_TRUE(dev4.set_mouse_mode(HidMouseMode::Relative));
        EXPECT_TRUE(dev4.send_mouse_button(kMouseBtnLeft, true));
        EXPECT_TRUE(dev4.send_mouse_abs(0, 0)); // Mixed-mode 0x04 with buttons=1!
        for (int i = 0; i < 40; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            std::lock_guard<std::mutex> lk4(st4->mu);
            bool saw_abs_btn = false;
            for (const auto& pkt : st4->written_packets) {
                if (pkt.size() == 13 && pkt[3] == kCh9329CmdSendMsAbs && pkt[6] == kMouseBtnLeft) {
                    saw_abs_btn = true;
                    break;
                }
            }
            if (saw_abs_btn) break;
        }
        EXPECT_TRUE(dev4.release_all());
        for (int i = 0; i < 40; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            std::lock_guard<std::mutex> lk4(st4->mu);
            bool saw_abs_btn = false, saw_abs_clear = false;
            for (const auto& pkt : st4->written_packets) {
                if (pkt.size() == 13 && pkt[3] == kCh9329CmdSendMsAbs) {
                    if (pkt[6] == kMouseBtnLeft) saw_abs_btn = true;
                    else if (saw_abs_btn && pkt[6] == 0) saw_abs_clear = true;
                }
            }
            if (saw_abs_clear) break;
        }
        dev4.stop();
        std::lock_guard<std::mutex> lk4(st4->mu);
        bool saw_abs_btn = false, saw_abs_clear = false;
        for (const auto& pkt : st4->written_packets) {
            if (pkt.size() == 13 && pkt[3] == kCh9329CmdSendMsAbs) {
                if (pkt[6] == kMouseBtnLeft) saw_abs_btn = true;
                else if (saw_abs_btn && pkt[6] == 0) saw_abs_clear = true;
            }
        }
        EXPECT_TRUE(saw_abs_btn);
        EXPECT_TRUE(saw_abs_clear);
    }

    // Verify Ch9329HidDevice::release_all() preserves queued SetMode transition (no worker_mode_ desync!)
    {
        auto st5 = std::make_shared<MockCh9329State>();
        st5->target_baud = 115200;
        st5->write_delay_ms = 25; // Slow write ensures SetMode is still queued when release_all() runs
        Ch9329HidDevice dev5(cfg, std::make_unique<MockCh9329SerialPort>(st5));
        EXPECT_TRUE(dev5.start());
        for (int i = 0; i < 60 && !dev5.connected(); ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
        EXPECT_TRUE(dev5.connected());
        // Queue a slow op to occupy worker, then pipeline set_mouse_mode(Relative) + release_all() + wheel!
        EXPECT_TRUE(dev5.send_key(0x04, true));
        EXPECT_TRUE(dev5.set_mouse_mode(HidMouseMode::Relative));
        EXPECT_TRUE(dev5.release_all());
        EXPECT_TRUE(dev5.send_mouse_wheel(0, 1));
        bool saw_rel_wheel = false;
        bool saw_abs_wheel = false;
        for (int i = 0; i < 60; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
            std::lock_guard<std::mutex> lk5(st5->mu);
            for (const auto& pkt : st5->written_packets) {
                if (pkt.size() == 11 && pkt[3] == kCh9329CmdSendMsRel && pkt[9] == 1) saw_rel_wheel = true;
                if (pkt.size() == 13 && pkt[3] == kCh9329CmdSendMsAbs && pkt[11] == 1) saw_abs_wheel = true;
            }
            if (saw_rel_wheel) break;
        }
        dev5.stop();
        EXPECT_TRUE(saw_rel_wheel);
        EXPECT_TRUE(!saw_abs_wheel);
    }
}

void test_esp32_udp_mock_firmware() {
    using namespace lkvm::hid;
    lkvm::detail::ensure_wsa();

    // Local UDP mock ESP32 firmware
    SOCKET srv = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    sockaddr_in saddr{};
    saddr.sin_family = AF_INET;
    saddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    saddr.sin_port = 0;
    EXPECT_TRUE(bind(srv, reinterpret_cast<const sockaddr*>(&saddr), sizeof(saddr)) == 0);
    int slen = sizeof(saddr);
    getsockname(srv, reinterpret_cast<sockaddr*>(&saddr), &slen);
    const int srv_port = ntohs(saddr.sin_port);
    DWORD rto = 50;
    setsockopt(srv, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rto), sizeof(rto));

    std::atomic<bool> stop_srv{false};
    std::atomic<bool> drop_next_user_ping{false};
    std::mutex rx_mu;
    std::vector<uint8_t> rx_ops;
    sockaddr_in last_client{};
    bool has_client = false;

    std::thread srv_thr([&]() {
        uint8_t buf[1024];
        while (!stop_srv.load(std::memory_order_acquire)) {
            sockaddr_in from{};
            int flen = sizeof(from);
            const int n = recvfrom(srv, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                                   reinterpret_cast<sockaddr*>(&from), &flen);
            if (n <= 0) continue;
            Esp32FrameParser p;
            std::vector<Esp32Frame> frames;
            p.feed(buf, static_cast<size_t>(n), frames);
            for (const auto& f : frames) {
                {
                    std::lock_guard<std::mutex> lk(rx_mu);
                    rx_ops.push_back(f.op);
                    last_client = from;
                    has_client = true;
                }
                if (f.op == kEsp32OpPing) {
                    if (drop_next_user_ping.exchange(false, std::memory_order_acq_rel)) {
                        continue; // Simulate a single dropped UDP ping packet
                    }
                    const std::string pong_json = R"({"fw":"1.2-release","usb":1,"abs_mouse":true})";
                    std::vector<uint8_t> pl(pong_json.begin(), pong_json.end());
                    const auto rsp = esp32_encode_frame(kEsp32RspPong, pl.data(), pl.size());
                    sendto(srv, reinterpret_cast<const char*>(rsp.data()), static_cast<int>(rsp.size()), 0,
                           reinterpret_cast<const sockaddr*>(&from), flen);
                }
            }
        }
    });

    Esp32Config cfg{};
    cfg.use_udp = true;
    cfg.udp_host = "  127.0.0.1  "; // Verify leading/trailing whitespace is trimmed cleanly
    cfg.udp_port = srv_port;
    Esp32HidDevice dev(cfg);
    EXPECT_TRUE(dev.start());

    for (int i = 0; i < 50 && !dev.connected(); ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    EXPECT_TRUE(dev.connected());
    const auto st0 = dev.status();
    EXPECT_TRUE(st0.usb_ready);
    EXPECT_TRUE(st0.supports_abs_mouse); // "1.2-release" must NOT be misclassified!

    // Spoofed UDP PONG from a DIFFERENT local port must be ignored!
    {
        sockaddr_in client_target{};
        bool can_spoof = false;
        {
            std::lock_guard<std::mutex> lk(rx_mu);
            client_target = last_client;
            can_spoof = has_client;
        }
        EXPECT_TRUE(can_spoof);
        SOCKET spoof = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        const std::string evil_json = R"({"fw":"evil-rel","usb":0,"abs_mouse":false})";
        std::vector<uint8_t> pl(evil_json.begin(), evil_json.end());
        const auto evil_rsp = esp32_encode_frame(kEsp32RspPong, pl.data(), pl.size());
        sendto(spoof, reinterpret_cast<const char*>(evil_rsp.data()), static_cast<int>(evil_rsp.size()), 0,
               reinterpret_cast<const sockaddr*>(&client_target), sizeof(client_target));
        closesocket(spoof);
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        const auto st_after_spoof = dev.status();
        EXPECT_TRUE(st_after_spoof.usb_ready);
        EXPECT_TRUE(st_after_spoof.supports_abs_mouse);
        EXPECT_EQ(st_after_spoof.firmware_version, std::string("1.2-release"));
    }

    // Causal drag ordering: btn_down -> abs_move -> btn_up
    EXPECT_TRUE(dev.send_mouse_button(kMouseBtnLeft, true));
    EXPECT_TRUE(dev.send_mouse_abs(5000, 5000));
    EXPECT_TRUE(dev.send_mouse_button(kMouseBtnLeft, false));

    const auto pr = dev.ping(1000);
    EXPECT_TRUE(pr.ok && pr.usb_ready && pr.rtt_ms >= 0.0);

    // Simulate a dropped UDP ping(80) followed IMMEDIATELY (0ms sleep!) by a healthy ping(600):
    // exact caller deadline + abandoned_user_ping_seq_ must prevent any correlation shift!
    drop_next_user_ping.store(true, std::memory_order_release);
    const auto pr_dropped = dev.ping(80);
    EXPECT_TRUE(!pr_dropped.ok);
    const auto pr_retry = dev.ping(600);
    EXPECT_TRUE(pr_retry.ok && pr_retry.usb_ready && pr_retry.rtt_ms >= 0.0);

    // Verify Esp32HidDevice::release_all() preserves queued OP_SET_MOUSE_MODE (0x07) frame!
    size_t ops_before_mode_rel = 0;
    {
        std::lock_guard<std::mutex> lk(rx_mu);
        ops_before_mode_rel = rx_ops.size();
    }
    EXPECT_TRUE(dev.set_mouse_mode(HidMouseMode::Relative));
    EXPECT_TRUE(dev.release_all());
    bool saw_mode_after = false;
    bool saw_rel_after = false;
    for (int i = 0; i < 40; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        std::lock_guard<std::mutex> lk(rx_mu);
        for (size_t k = ops_before_mode_rel; k < rx_ops.size(); ++k) {
            if (rx_ops[k] == kEsp32OpSetMouseMode) saw_mode_after = true;
            if (rx_ops[k] == kEsp32OpReleaseAll) saw_rel_after = true;
        }
        if (saw_mode_after && saw_rel_after) break;
    }
    EXPECT_TRUE(saw_rel_after);
    EXPECT_TRUE(saw_mode_after);

    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    dev.stop();
    stop_srv.store(true, std::memory_order_release);
    if (srv_thr.joinable()) srv_thr.join();
    closesocket(srv);

    std::lock_guard<std::mutex> lk(rx_mu);
    // Verify connect sent OP_RELEASE_ALL and drag order preserved (0x02 before 0x03 before 0x02)
    bool saw_release = false;
    int first_btn = -1, mid_abs = -1, second_btn = -1;
    for (int i = 0; i < static_cast<int>(rx_ops.size()); ++i) {
        if (rx_ops[i] == kEsp32OpReleaseAll) saw_release = true;
        if (rx_ops[i] == kEsp32OpMouseButton && first_btn < 0) first_btn = i;
        else if (rx_ops[i] == kEsp32OpMouseAbsMove && first_btn >= 0 && mid_abs < 0) mid_abs = i;
        else if (rx_ops[i] == kEsp32OpMouseButton && mid_abs >= 0 && second_btn < 0) second_btn = i;
    }
    EXPECT_TRUE(saw_release);
    EXPECT_TRUE(first_btn >= 0 && mid_abs > first_btn && second_btn > mid_abs);
}

void test_arbiter_estop_concurrency_stress() {
    using namespace lkvm::hid;
    auto mock = std::make_shared<MockHidDevice>();
    auto arb = std::make_shared<HidArbiter>();
    arb->set_device(mock);

    // 4 threads hammering send_key_web while main thread triggers F7 e-stop:
    // ZERO key_down events may ever land in mock->events AFTER the final release_all!
    for (int round = 0; round < 20; ++round) {
        arb->clear_emergency_stop();
        {
            std::lock_guard<std::mutex> lk(mock->mu);
            mock->events.clear();
        }
        std::atomic<bool> stop_spam{false};
        std::vector<std::thread> workers;
        for (int t = 0; t < 4; ++t) {
            workers.emplace_back([&]() {
                while (!stop_spam.load(std::memory_order_relaxed)) {
                    (void)arb->send_key_web(ArbiterCaller::Gateway, "KeyA", true);
                }
            });
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        arb->trigger_emergency_stop("F7");
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
        stop_spam.store(true, std::memory_order_relaxed);
        for (auto& w : workers) w.join();

        std::lock_guard<std::mutex> lk(mock->mu);
        int last_rel_idx = -1;
        for (int i = 0; i < static_cast<int>(mock->events.size()); ++i) {
            if (mock->events[i] == "release_all") last_rel_idx = i;
        }
        EXPECT_TRUE(last_rel_idx >= 0);
        for (int i = last_rel_idx + 1; i < static_cast<int>(mock->events.size()); ++i) {
            EXPECT_TRUE(mock->events[i].rfind("key:", 0) != 0);
        }
    }

    // Verify set_takeover_active(true) is rejected while F7 emergency stop is active,
    // and trigger_emergency_stop invokes release_all() even when dev->connected() == false!
    EXPECT_TRUE(arb->emergency_stopped());
    EXPECT_TRUE(!arb->set_takeover_active(true));
    EXPECT_TRUE(!arb->takeover_active());

    arb->clear_emergency_stop();
    mock->is_connected = false;
    const int rel_before_disc_f7 = mock->release_all_count;
    arb->trigger_emergency_stop("F7");
    EXPECT_EQ(mock->release_all_count, rel_before_disc_f7 + 1);

    // Verify P2 takeover leave during active P1 Human Passthrough:
    //   1. Must NOT call dev->release_all() while Human is holding keys in P1!
    //   2. Must defer restoring pre-takeover Relative mode until P1 exits!
    //   3. ArbiterCaller::Takeover is rejected with "not_active" when takeover_active_ == false!
    arb->clear_emergency_stop();
    mock->is_connected = true;
    EXPECT_TRUE(arb->set_mouse_mode(HidMouseMode::Relative, ArbiterCaller::Human, true).ok);
    EXPECT_EQ(arb->mouse_mode(), HidMouseMode::Relative);
    EXPECT_TRUE(arb->set_takeover_active(true));
    EXPECT_EQ(arb->mouse_mode(), HidMouseMode::Absolute);
    arb->set_human_passthrough(true);
    const int rel_while_p1 = mock->release_all_count;
    EXPECT_TRUE(arb->set_takeover_active(false, /*restore_mode=*/true));
    EXPECT_EQ(mock->release_all_count, rel_while_p1); // Did NOT disrupt Human P1!
    EXPECT_TRUE(!arb->takeover_active());
    // Now Human exits P1 -> deferred Relative mode MUST be restored!
    arb->set_human_passthrough(false);
    EXPECT_EQ(arb->mouse_mode(), HidMouseMode::Relative);
    EXPECT_EQ(mock->mode, HidMouseMode::Relative);
    // Calling Takeover directly while !takeover_active_ must fail with not_active
    const auto r_inactive_p2 = arb->send_mouse_abs(ArbiterCaller::Takeover, 0, 0);
    EXPECT_TRUE(!r_inactive_p2.ok);
    EXPECT_EQ(r_inactive_p2.code, std::string("not_active"));

    // Verify re-starting P2 while pending_restore_mode_after_human_ is set still preserves original Relative mode!
    EXPECT_EQ(arb->mouse_mode(), HidMouseMode::Relative);
    EXPECT_TRUE(arb->set_takeover_active(true));
    arb->set_human_passthrough(true);
    EXPECT_TRUE(arb->set_takeover_active(false, /*restore_mode=*/true)); // Defers Relative
    EXPECT_TRUE(arb->set_takeover_active(true));                          // New P2 starts during P1
    EXPECT_TRUE(arb->set_takeover_active(false, /*restore_mode=*/true)); // Ends again during P1
    arb->set_human_passthrough(false);                                    // P1 exits -> MUST restore Relative!
    EXPECT_EQ(arb->mouse_mode(), HidMouseMode::Relative);
    EXPECT_EQ(mock->mode, HidMouseMode::Relative);

    // Verify set_human_passthrough(false) during transient device disconnect STILL syncs release_all & deferred mode!
    EXPECT_TRUE(arb->set_takeover_active(true));
    arb->set_human_passthrough(true);
    EXPECT_TRUE(arb->set_takeover_active(false, /*restore_mode=*/true)); // Defers Relative while dev is in Absolute
    EXPECT_EQ(mock->mode, HidMouseMode::Absolute);
    mock->is_connected = false;
    const int rel_before_disc_p1_exit = mock->release_all_count;
    arb->set_human_passthrough(false);
    EXPECT_EQ(mock->release_all_count, rel_before_disc_p1_exit + 1);
    EXPECT_EQ(arb->mouse_mode(), HidMouseMode::Relative);
    EXPECT_EQ(mock->mode, HidMouseMode::Relative);
    mock->is_connected = true;
}

void test_shm_overflow_and_wheel_accum() {
    // 1. 32-bit stride multiplication overflow guard + concurrent seqlock tear-free stress test
    lkvm::shm::FrameShmWriter w;
    EXPECT_TRUE(w.open("LocalKVM_Frame_OverflowTest_v1"));
    uint8_t dummy[16]{};
    EXPECT_TRUE(!w.publish_bgra(dummy, 0x40000001u, 1u, 16u));
    EXPECT_TRUE(!w.publish_bgr24(dummy, 0x55555556u, 1u, 16u));

    HANDLE h_rd = OpenFileMappingW(FILE_MAP_READ, FALSE, L"LocalKVM_Frame_OverflowTest_v1");
    EXPECT_TRUE(h_rd != nullptr);
    const uint8_t* rview = static_cast<const uint8_t*>(MapViewOfFile(h_rd, FILE_MAP_READ, 0, 0, lkvm::shm::kShmTotalSize));
    EXPECT_TRUE(rview != nullptr);
    std::vector<uint8_t> frame_a(16 * 8 * 4, 0x11);
    std::vector<uint8_t> frame_b(32 * 16 * 4, 0x22);
    std::atomic<bool> stop_rw{false};
    std::atomic<int> torn_reads{0};
    std::atomic<int> good_reads{0};

    std::thread reader_thr([&]() {
        while (!stop_rw.load(std::memory_order_acquire)) {
            lkvm::shm::ShmHeaderV1 hdr{};
            uint64_t s1 = 0, s2 = 0;
            std::memcpy(&s1, rview + offsetof(lkvm::shm::ShmHeaderV1, seq), sizeof(s1));
            std::atomic_thread_fence(std::memory_order_acquire);
            if (s1 == 0 || (s1 & 1ULL) != 0) continue;
            std::memcpy(&hdr, rview, sizeof(hdr));
            std::atomic_thread_fence(std::memory_order_acquire);
            std::memcpy(&s2, rview + offsetof(lkvm::shm::ShmHeaderV1, seq), sizeof(s2));
            if (s1 != s2 || std::memcmp(hdr.magic, "LKVM", 4) != 0) continue;
            const bool valid_a = (hdr.width == 16 && hdr.height == 8 && hdr.data_len == 16u * 8u * 3u);
            const bool valid_b = (hdr.width == 32 && hdr.height == 16 && hdr.data_len == 32u * 16u * 3u);
            if (!valid_a && !valid_b) {
                ++torn_reads;
            } else {
                ++good_reads;
            }
        }
    });
    for (int i = 0; i < 400; ++i) {
        if ((i & 1) == 0) EXPECT_TRUE(w.publish_bgra(frame_a.data(), 16, 8, 16 * 4));
        else EXPECT_TRUE(w.publish_bgra(frame_b.data(), 32, 16, 32 * 4));
    }
    stop_rw.store(true, std::memory_order_release);
    reader_thr.join();
    UnmapViewOfFile(rview);
    CloseHandle(h_rd);
    w.close();
    EXPECT_EQ(torn_reads.load(), 0);
    EXPECT_TRUE(good_reads.load() > 0);

    // 1b. Crash-recovery open(): existing dead-writer even seq=10 MUST strictly advance to even seq=12!
    {
        const std::string rec_name = "LocalKVM_Frame_RecoveryTest_v1";
        lkvm::shm::FrameShmWriter w1;
        EXPECT_TRUE(w1.open(rec_name));
        for (int i = 0; i < 5; ++i) EXPECT_TRUE(w1.publish_bgra(frame_a.data(), 16, 8, 16 * 4));
        EXPECT_EQ(w1.status().seq, 10ULL);
        // Keep mapping alive with a second handle and simulate a dead crashed writer PID (999999)
        HANDLE h_keep = OpenFileMappingW(FILE_MAP_ALL_ACCESS, FALSE, L"LocalKVM_Frame_RecoveryTest_v1");
        EXPECT_TRUE(h_keep != nullptr);
        auto* kview = static_cast<uint8_t*>(MapViewOfFile(h_keep, FILE_MAP_ALL_ACCESS, 0, 0, lkvm::shm::kShmTotalSize));
        EXPECT_TRUE(kview != nullptr);
        const uint32_t dead_pid = 999999u;
        std::memcpy(kview + offsetof(lkvm::shm::ShmHeaderV1, writer_pid), &dead_pid, sizeof(dead_pid));
        w1.close(); // Won't clear writer_pid because it no longer matches self_pid_

        lkvm::shm::FrameShmWriter w2;
        EXPECT_TRUE(w2.open(rec_name));
        EXPECT_EQ(w2.status().seq, 12ULL); // Strictly monotonic next even sequence (10 -> 12)!
        EXPECT_TRUE(w2.publish_bgra(frame_b.data(), 32, 16, 32 * 4));
        EXPECT_EQ(w2.status().seq, 14ULL);
        w2.close();
        UnmapViewOfFile(kview);
        CloseHandle(h_keep);
    }

    // 2. Smooth fractional wheel accumulator (high-precision trackpads / free-spin mice + extreme finite guard)
    double rem = 0.0;
    EXPECT_EQ(lkvm::detail::wheel_delta_to_ticks_accum(40.0, rem), 0);
    EXPECT_EQ(lkvm::detail::wheel_delta_to_ticks_accum(40.0, rem), 0);
    EXPECT_EQ(lkvm::detail::wheel_delta_to_ticks_accum(40.0, rem), 1);
    EXPECT_EQ(rem, 0.0);
    // Direction reversal discards opposite-sign remainder cleanly
    EXPECT_EQ(lkvm::detail::wheel_delta_to_ticks_accum(60.0, rem), 0);
    EXPECT_EQ(lkvm::detail::wheel_delta_to_ticks_accum(-40.0, rem), 0);
    EXPECT_EQ(lkvm::detail::wheel_delta_to_ticks_accum(-80.0, rem), -1);
    EXPECT_EQ(rem, 0.0);
    // Large & extreme finite clamping never produces NaN
    EXPECT_EQ(lkvm::detail::wheel_delta_to_ticks_accum(120000.0, rem), 127);
    EXPECT_EQ(lkvm::detail::wheel_delta_to_ticks_accum(-120000.0, rem), -127);
    EXPECT_EQ(lkvm::detail::wheel_delta_to_ticks_accum(1e308, rem), 127);
    EXPECT_TRUE(std::isfinite(rem));
}

} // namespace

int main() {
    test_esp32_and_ch9329_codecs();
    test_bgra_to_bgr24_accuracy_and_speed();
    test_shm_dual_slot_and_wol();
    test_three_tier_arbiter_and_gateway_p2_lease();
    test_passthrough_kb_hook_state();
    test_bezier_mouse_test_trajectories();
    test_gateway_security_fuzz_and_lifecycle();
    test_ch9329_async_mock_hardware();
    test_esp32_udp_mock_firmware();
    test_arbiter_estop_concurrency_stress();
    test_shm_overflow_and_wheel_accum();

    if (g_failures == 0) {
        std::cout << "ALL test_lkvm_core UNIT TESTS PASSED!\n";
        return 0;
    }
    std::cerr << g_failures << " test failure(s).\n";
    return 1;
}
