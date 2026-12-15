#pragma once

#include "lkvm/hid/i_hid_device.hpp"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace lkvm::hid {

// Official WCH CH9329 UART protocol constants (factory default Mode 00: Standard USB HID).
constexpr uint8_t kCh9329Head0            = 0x57;
constexpr uint8_t kCh9329Head1            = 0xAB;
constexpr uint8_t kCh9329DefaultAddr      = 0x00;
constexpr uint8_t kCh9329CmdGetInfo       = 0x01;
constexpr uint8_t kCh9329CmdSendKbGeneral = 0x02;
constexpr uint8_t kCh9329CmdSendMsAbs     = 0x04;
constexpr uint8_t kCh9329CmdSendMsRel     = 0x05;
constexpr uint8_t kCh9329RespGetInfo      = 0x81;
constexpr uint8_t kCh9329AbsReportPrefix  = 0x02;
constexpr uint16_t kCh9329AbsCoordMax     = 4095;

struct Ch9329Info {
    uint8_t chip_ver = 0;
    bool usb_connected = false;
    uint8_t led_mask = 0;
};

// Pure deterministic CH9329 wire-protocol builders (zero Win32 dependency, unit-testable)
[[nodiscard]] uint8_t ch9329_checksum(const uint8_t* data, size_t len) noexcept;
[[nodiscard]] std::array<uint8_t, 6> ch9329_build_get_info(uint8_t addr = kCh9329DefaultAddr) noexcept;
[[nodiscard]] std::array<uint8_t, 13> ch9329_build_abs_mouse(
    uint16_t ax,
    uint16_t ay,
    uint8_t buttons = 0,
    int8_t wheel = 0,
    uint8_t addr = kCh9329DefaultAddr) noexcept;
[[nodiscard]] std::array<uint8_t, 14> ch9329_build_kb_general(
    uint8_t modifiers,
    const std::array<uint8_t, 6>& keys,
    uint8_t addr = kCh9329DefaultAddr) noexcept;
[[nodiscard]] std::array<uint8_t, 11> ch9329_build_rel_mouse(
    uint8_t buttons,
    int8_t dx,
    int8_t dy,
    int8_t wheel = 0,
    uint8_t addr = kCh9329DefaultAddr) noexcept;
[[nodiscard]] bool ch9329_parse_get_info_response(const uint8_t* data, size_t len, Ch9329Info& out) noexcept;
[[nodiscard]] std::string ch9329_format_chip_version(uint8_t chip_ver);

// Injectable serial transport interface for headless testing.
class ICh9329SerialPort {
public:
    virtual ~ICh9329SerialPort() = default;
    virtual bool open(const std::string& com_port, int baudrate, std::string* err_out = nullptr) = 0;
    virtual void close() noexcept = 0;
    [[nodiscard]] virtual bool is_open() const noexcept = 0;
    [[nodiscard]] virtual int baudrate() const noexcept = 0;
    virtual bool write_all(const uint8_t* data, size_t len, std::string* err_out = nullptr) = 0;
    virtual int read_some(uint8_t* buf, size_t max_len, int timeout_ms) = 0;
    virtual void drain_rx() noexcept = 0;
};

[[nodiscard]] std::unique_ptr<ICh9329SerialPort> create_win32_ch9329_serial_port();

struct Ch9329DeviceConfig {
    std::string port;                 // e.g. "COM3"
    int baudrate = 0;                 // 0 = auto-probe (9600 -> 115200)
    uint8_t addr = kCh9329DefaultAddr;
    int ping_timeout_ms = 260;
    int mouse_poll_hz = 125;          // Coalescing cadence for high-rate mouse moves
};

// Self-contained async CH9329 UART HID driver (Mode 00 stock firmware):
// Dedicated worker thread owns ALL serial I/O; caller methods (send_key / send_mouse_* /
// release_all / status) NEVER block on serial writes or baud probing!
class Ch9329HidDevice final : public IHidDevice {
public:
    explicit Ch9329HidDevice(const Ch9329DeviceConfig& cfg = {},
                             std::unique_ptr<ICh9329SerialPort> serial = nullptr);
    ~Ch9329HidDevice() override;

    Ch9329HidDevice(const Ch9329HidDevice&) = delete;
    Ch9329HidDevice& operator=(const Ch9329HidDevice&) = delete;

    [[nodiscard]] HidBackendKind kind() const noexcept override { return HidBackendKind::Ch9329Serial; }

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
    struct QueuedOp {
        enum class Kind : uint8_t { Key, MouseButton, MouseAbs, MouseRel, Wheel, ReleaseAll, SetMode };
        Kind kind = Kind::ReleaseAll;
        uint8_t u8 = 0;
        bool flag = false;
        int16_t a = 0;
        int16_t b = 0;
        int8_t w = 0;
    };

    void flush_pending_moves_into_queue_locked();
    void enqueue_op_locked(const QueuedOp& op);
    void worker_loop();
    bool probe_open_worker(int timeout_ms, Ch9329Info& info_out, int& baud_out, std::string& err_out);
    bool write_packet_worker(const uint8_t* data, size_t len, bool drain_first = true);
    bool send_release_all_worker();
    bool execute_op_worker(const QueuedOp& op, uint64_t batch_gen);
    void publish_state_snapshot();

    Ch9329DeviceConfig cfg_;
    std::unique_ptr<ICh9329SerialPort> serial_;

    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<bool> reconnect_requested_{false};
    std::atomic<uint64_t> release_gen_{0};
    std::atomic<bool> connected_{false};
    std::atomic<bool> usb_ready_{false};

    // Ultra-fast caller-facing queue lock (NEVER held across serial I/O!)
    mutable std::mutex q_mu_;
    std::condition_variable q_cv_;
    bool has_pending_abs_ = false;
    int16_t pending_abs_x_ = 0;
    int16_t pending_abs_y_ = 0;
    bool has_pending_rel_ = false;
    int32_t pending_rel_dx_ = 0;
    int32_t pending_rel_dy_ = 0;
    std::deque<QueuedOp> op_queue_;
    HidMouseMode desired_mode_ = HidMouseMode::Absolute;

    // Async ping request/response channel served by worker_thread_
    std::mutex ping_mu_;
    std::condition_variable ping_cv_;
    bool ping_pending_ = false;
    int ping_req_timeout_ms_ = 260;
    uint64_t ping_req_seq_ = 0;
    uint64_t ping_done_seq_ = 0;
    HidPingResult ping_result_{};

    // Lightweight snapshot lock for non-blocking status()
    mutable std::mutex state_mu_;
    int active_baud_ = 0;
    int last_working_baud_ = 9600;
    uint8_t chip_ver_ = 0;
    HidMouseMode status_mode_ = HidMouseMode::Absolute;
    double last_rtt_ms_ = -1.0;
    uint64_t tx_frames_ = 0;
    uint64_t coalesced_moves_ = 0;
    std::string last_error_;

    // Worker-thread-only protocol state (zero lock needed inside worker_loop!)
    HidMouseMode worker_mode_ = HidMouseMode::Absolute;
    uint8_t mod_mask_ = 0;
    std::array<uint8_t, 6> pressed_keys_{};
    uint8_t mouse_buttons_ = 0;
    bool abs_btn_dirty_ = false;
    bool rel_btn_dirty_ = false;
    uint16_t last_ax_ = 2048;
    uint16_t last_ay_ = 2048;

    std::thread worker_thread_;
};

} // namespace lkvm::hid
