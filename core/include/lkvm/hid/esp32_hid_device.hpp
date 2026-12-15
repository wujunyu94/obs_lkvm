#pragma once

#include "lkvm/hid/i_hid_device.hpp"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace lkvm::hid {

// Exact ESP32-S3 binary frame protocol constants
constexpr uint8_t kEsp32Sync0 = 0xAA;
constexpr uint8_t kEsp32Sync1 = 0x55;
constexpr size_t  kEsp32MaxPayload = 255;
constexpr size_t  kEsp32MaxUdpDatagram = 512;
constexpr int     kEsp32DefaultUdpPort = 24800;
constexpr int     kEsp32DefaultBaudrate = 921600;

// Host -> ESP32 Opcodes
constexpr uint8_t kEsp32OpKeyEvent      = 0x01; // [hid_usage:1B, pressed:1B]
constexpr uint8_t kEsp32OpMouseButton   = 0x02; // [mask:1B, pressed:1B]
constexpr uint8_t kEsp32OpMouseAbsMove  = 0x03; // [x:i16 BE, y:i16 BE] (-32768..32767)
constexpr uint8_t kEsp32OpMouseRelMove  = 0x04; // [dx:i16 BE, dy:i16 BE] (-32768..32767)
constexpr uint8_t kEsp32OpMouseWheel    = 0x05; // [dx:i8, dy:i8] (-127..127)
constexpr uint8_t kEsp32OpReleaseAll    = 0x06; // empty
constexpr uint8_t kEsp32OpSetMouseMode  = 0x07; // [relative:1B (1=rel, 0=abs)]
constexpr uint8_t kEsp32OpPing          = 0x10; // e.g. "LKVM"
constexpr uint8_t kEsp32OpGetDiag       = 0x15; // empty

// ESP32 -> Host Response Opcodes
constexpr uint8_t kEsp32RspPong         = 0x90;
constexpr uint8_t kEsp32RspConfig       = 0x91;
constexpr uint8_t kEsp32RspDiag         = 0x95;
constexpr uint8_t kEsp32RspErr          = 0xFF;

struct Esp32Frame {
    uint8_t op = 0;
    std::vector<uint8_t> payload;
};

struct Esp32PongInfo {
    bool valid_json = false;
    bool has_usb_ready = false;
    bool usb_ready = false;
    bool has_abs_capability = false;
    bool supports_abs_mouse = true;
    std::string fw_version;
};

// Pure deterministic protocol helpers (unit-testable without hardware)
[[nodiscard]] Esp32PongInfo esp32_parse_pong_json(const std::string& payload_str);
[[nodiscard]] uint8_t esp32_crc8_smbus(const uint8_t* data, size_t len) noexcept;
[[nodiscard]] std::vector<uint8_t> esp32_encode_frame(uint8_t op, const uint8_t* payload = nullptr, size_t len = 0);
[[nodiscard]] std::vector<uint8_t> esp32_encode_key(uint8_t hid_usage, bool pressed);
[[nodiscard]] std::vector<uint8_t> esp32_encode_mouse_button(uint8_t mask, bool pressed);
[[nodiscard]] std::vector<uint8_t> esp32_encode_mouse_abs(int16_t ax, int16_t ay);
[[nodiscard]] std::vector<uint8_t> esp32_encode_mouse_rel(int16_t dx, int16_t dy);
[[nodiscard]] std::vector<uint8_t> esp32_encode_mouse_wheel(int8_t dx, int8_t dy);
[[nodiscard]] std::vector<uint8_t> esp32_encode_release_all();
[[nodiscard]] std::vector<uint8_t> esp32_encode_set_mouse_mode(bool relative);
[[nodiscard]] std::vector<uint8_t> esp32_encode_ping(const std::string& tag = "LKVM");

// Packs complete frames into UDP datagrams each <= max_bytes (default 512 B).
[[nodiscard]] std::vector<std::vector<uint8_t>> esp32_chunk_udp_datagrams(
    const std::vector<std::vector<uint8_t>>& frames,
    size_t max_bytes = kEsp32MaxUdpDatagram);

// Streaming binary frame parser with automatic resynchronization on CRC mismatch.
class Esp32FrameParser {
public:
    void reset() noexcept { buf_.clear(); }
    void feed(const uint8_t* data, size_t len, std::vector<Esp32Frame>& out_frames);

private:
    std::vector<uint8_t> buf_;
};

struct Esp32Config {
    bool use_udp = true;                         // true = ESP32-UDP, false = ESP32-Serial
    std::string udp_host = "192.168.1.50";       // IP/hostname (empty or "auto" = LAN broadcast discovery)
    int udp_port = kEsp32DefaultUdpPort;         // Default 24800
    std::string serial_port;                     // e.g. "COM5" (empty = auto-pick preferred ESP32 VID port)
    int serial_baudrate = kEsp32DefaultBaudrate; // Default 921600
    int mouse_poll_hz = 125;                     // Default 125 Hz coalescing cadence
};

// Native C++20 ESP32-S3 HID driver supporting Wi-Fi UDP (<=512B chunks, port 24800)
// and USB-UART Serial (921600 baud, DTR=ON / RTS=OFF for TinyUSB CDC).
class Esp32HidDevice final : public IHidDevice {
public:
    explicit Esp32HidDevice(const Esp32Config& cfg = {});
    ~Esp32HidDevice() override;

    Esp32HidDevice(const Esp32HidDevice&) = delete;
    Esp32HidDevice& operator=(const Esp32HidDevice&) = delete;

    [[nodiscard]] HidBackendKind kind() const noexcept override {
        return cfg_.use_udp ? HidBackendKind::Esp32Udp : HidBackendKind::Esp32Serial;
    }

    bool start() override;
    void stop() override;
    void reconnect() override;

    [[nodiscard]] bool connected() const noexcept override;
    [[nodiscard]] HidStatusSnapshot status() const override;

    bool send_key(uint8_t hid_usage, bool pressed) override;
    bool send_mouse_button(uint8_t mask, bool pressed) override;
    bool send_mouse_abs(int16_t ax, int16_t ay) override;
    bool send_mouse_rel(int16_t dx, int16_t dy) override;
    bool send_mouse_wheel(int8_t dx, int8_t dy) override;
    bool release_all() override;
    bool set_mouse_mode(HidMouseMode mode) override;
    HidPingResult ping(int timeout_ms = 600) override;

private:
    struct QueuedFrame {
        std::vector<uint8_t> bytes;
        bool is_user_ping = false;
        uint64_t user_ping_seq = 0;
        double deadline_sec = 0.0;
    };

    struct InflightPing {
        bool is_user = false;
        uint64_t seq = 0;
        double sent_sec = 0.0;
        double deadline_sec = 0.0;
    };

    bool is_user_ping_abandoned(uint64_t seq);
    void flush_pending_moves_into_queue_locked();
    void purge_pending_inputs_locked();
    bool enqueue_discrete(std::vector<uint8_t> frame, bool is_user_ping = false, uint64_t user_ping_seq = 0, double deadline_sec = 0.0);
    bool send_discovery_pings_locked(std::string& err_out);
    bool wait_initial_pong_locked(const std::string& tag, const std::string& endpoint,
                                  const std::string& label, int poll_ms, std::string& err_out);
    void set_last_error(const std::string& err);
    void worker_loop();
    bool open_transport_locked(std::string& err_out);
    void close_transport_locked() noexcept;
    bool write_frames_locked(const std::vector<std::vector<uint8_t>>& frames, std::string& err_out);
    void poll_rx_locked(int wait_ms);
    void handle_rx_frame(const Esp32Frame& frame);
    bool collect_pending_batch(std::vector<QueuedFrame>& out_frames, bool mouse_due, bool& drained_mouse_out);

    Esp32Config cfg_;
    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> reconnect_requested_{false};
    std::atomic<bool> connected_{false};
    std::atomic<bool> usb_ready_{false};
    std::atomic<bool> supports_abs_mouse_{true};

    mutable std::mutex q_mu_;
    std::condition_variable q_cv_;
    bool has_pending_abs_ = false;
    int16_t pending_abs_x_ = 0;
    int16_t pending_abs_y_ = 0;
    bool has_pending_rel_ = false;
    int32_t pending_rel_dx_ = 0;
    int32_t pending_rel_dy_ = 0;
    std::deque<QueuedFrame> discrete_queue_;
    HidMouseMode mouse_mode_ = HidMouseMode::Absolute;

    mutable std::mutex state_mu_;
    std::string active_endpoint_;
    std::string firmware_version_;
    std::string last_error_;
    double last_rtt_ms_ = -1.0;
    uint64_t tx_frames_ = 0;
    uint64_t coalesced_moves_ = 0;

    std::mutex ping_mu_;
    std::condition_variable ping_cv_;
    uint64_t user_ping_seq_ = 0;
    uint64_t user_pong_seq_ = 0;
    std::deque<uint64_t> abandoned_user_ping_seqs_;
    uint64_t any_pong_seq_ = 0;
    std::string last_pong_json_;
    double last_user_pong_rtt_ms_ = -1.0;

    // Worker-only ping/keepalive correlation FIFO with sequence & staleness expiry
    std::deque<InflightPing> inflight_pings_;
    double last_rx_mono_sec_ = 0.0;
    double last_ping_sent_sec_ = 0.0;

    std::uintptr_t udp_sock_ = static_cast<std::uintptr_t>(~0ULL);
    void* serial_handle_ = nullptr;
    std::string resolved_udp_ip_;
    uint32_t resolved_udp_ip_be_ = 0;
    bool discovery_pending_ = false;
    Esp32FrameParser parser_;

    std::thread worker_thread_;
};

} // namespace lkvm::hid
