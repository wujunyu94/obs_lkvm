#include "lkvm/hid/ch9329_hid_device.hpp"
#include "lkvm/net_win_util.hpp"
#include "lkvm/time_util.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>

namespace lkvm::hid {

namespace {

class Win32Ch9329SerialPort final : public ICh9329SerialPort {
public:
    Win32Ch9329SerialPort() = default;
    ~Win32Ch9329SerialPort() override { close(); }

    bool open(const std::string& com_port, int baudrate, std::string* err_out) override {
        close();
        std::string norm;
        if (!normalize_com_port(com_port, norm, err_out)) return false;
        if (baudrate <= 0) baudrate = 9600;

        HANDLE h = detail::open_win32_serial_port(norm, baudrate, /*rts_enable=*/true, 4096, 4096, err_out);
        if (h == INVALID_HANDLE_VALUE) return false;
        handle_ = h;
        baudrate_ = baudrate;
        last_read_timeout_ms_ = -1;
        apply_timeouts(80);
        return true;
    }

    void close() noexcept override {
        if (handle_ != INVALID_HANDLE_VALUE) {
            PurgeComm(handle_, PURGE_RXABORT | PURGE_TXABORT);
            CloseHandle(handle_);
            handle_ = INVALID_HANDLE_VALUE;
        }
        baudrate_ = 0;
        last_read_timeout_ms_ = -1;
    }

    [[nodiscard]] bool is_open() const noexcept override { return handle_ != INVALID_HANDLE_VALUE; }
    [[nodiscard]] int baudrate() const noexcept override { return baudrate_; }

    bool write_all(const uint8_t* data, size_t len, std::string* err_out) override {
        if (handle_ == INVALID_HANDLE_VALUE) {
            if (err_out) *err_out = "串口未打开";
            return false;
        }
        if (!data || len == 0) return true;
        size_t sent = 0;
        while (sent < len) {
            DWORD written = 0;
            if (!WriteFile(handle_, data + sent, static_cast<DWORD>(len - sent), &written, nullptr)) {
                if (err_out) *err_out = "串口写入失败 (Win32=" + std::to_string(GetLastError()) + ")";
                return false;
            }
            if (written == 0) {
                if (err_out) *err_out = "串口写入超时";
                return false;
            }
            sent += static_cast<size_t>(written);
        }
        return true;
    }

    int read_some(uint8_t* buf, size_t max_len, int timeout_ms) override {
        if (handle_ == INVALID_HANDLE_VALUE || !buf || max_len == 0) return -1;
        apply_timeouts(std::clamp(timeout_ms, 1, 2000));
        DWORD got = 0;
        if (!ReadFile(handle_, buf, static_cast<DWORD>(max_len), &got, nullptr)) return -1;
        return static_cast<int>(got);
    }

    void drain_rx() noexcept override {
        if (handle_ == INVALID_HANDLE_VALUE) return;
        COMSTAT st{};
        DWORD errs = 0;
        if (!ClearCommError(handle_, &errs, &st)) return;
        if (st.cbInQue > 0 || errs != 0) {
            PurgeComm(handle_, PURGE_RXCLEAR);
        }
    }

private:
    void apply_timeouts(int read_timeout_ms) noexcept {
        if (handle_ == INVALID_HANDLE_VALUE || last_read_timeout_ms_ == read_timeout_ms) return;
        COMMTIMEOUTS cto{};
        cto.ReadIntervalTimeout = 15;
        cto.ReadTotalTimeoutMultiplier = 0;
        cto.ReadTotalTimeoutConstant = static_cast<DWORD>(read_timeout_ms);
        cto.WriteTotalTimeoutMultiplier = 0;
        cto.WriteTotalTimeoutConstant = 200;
        if (SetCommTimeouts(handle_, &cto)) {
            last_read_timeout_ms_ = read_timeout_ms;
        }
    }

    HANDLE handle_ = INVALID_HANDLE_VALUE;
    int baudrate_ = 0;
    int last_read_timeout_ms_ = -1;
};

} // namespace

uint8_t ch9329_checksum(const uint8_t* data, size_t len) noexcept {
    if (!data || len == 0) return 0;
    uint32_t sum = 0;
    for (size_t i = 0; i < len; ++i) sum += data[i];
    return static_cast<uint8_t>(sum & 0xFFu);
}

std::array<uint8_t, 6> ch9329_build_get_info(uint8_t addr) noexcept {
    std::array<uint8_t, 6> pkt{kCh9329Head0, kCh9329Head1, addr, kCh9329CmdGetInfo, 0x00, 0x00};
    pkt[5] = ch9329_checksum(pkt.data(), 5);
    return pkt;
}

std::array<uint8_t, 13> ch9329_build_abs_mouse(
    uint16_t ax,
    uint16_t ay,
    uint8_t buttons,
    int8_t wheel,
    uint8_t addr) noexcept {
    const uint16_t cx = std::min<uint16_t>(ax, kCh9329AbsCoordMax);
    const uint16_t cy = std::min<uint16_t>(ay, kCh9329AbsCoordMax);
    std::array<uint8_t, 13> pkt{
        kCh9329Head0,
        kCh9329Head1,
        addr,
        kCh9329CmdSendMsAbs,
        0x07,
        kCh9329AbsReportPrefix,
        static_cast<uint8_t>(buttons & 0x07u),
        static_cast<uint8_t>(cx & 0xFFu),
        static_cast<uint8_t>((cx >> 8) & 0xFFu),
        static_cast<uint8_t>(cy & 0xFFu),
        static_cast<uint8_t>((cy >> 8) & 0xFFu),
        static_cast<uint8_t>(wheel),
        0x00,
    };
    pkt[12] = ch9329_checksum(pkt.data(), 12);
    return pkt;
}

std::array<uint8_t, 14> ch9329_build_kb_general(
    uint8_t modifiers,
    const std::array<uint8_t, 6>& keys,
    uint8_t addr) noexcept {
    std::array<uint8_t, 14> pkt{
        kCh9329Head0,
        kCh9329Head1,
        addr,
        kCh9329CmdSendKbGeneral,
        0x08,
        modifiers,
        0x00,
        keys[0], keys[1], keys[2], keys[3], keys[4], keys[5],
        0x00,
    };
    pkt[13] = ch9329_checksum(pkt.data(), 13);
    return pkt;
}

std::array<uint8_t, 11> ch9329_build_rel_mouse(
    uint8_t buttons,
    int8_t dx,
    int8_t dy,
    int8_t wheel,
    uint8_t addr) noexcept {
    std::array<uint8_t, 11> pkt{
        kCh9329Head0,
        kCh9329Head1,
        addr,
        kCh9329CmdSendMsRel,
        0x05,
        0x01,
        static_cast<uint8_t>(buttons & 0x07u),
        static_cast<uint8_t>(dx),
        static_cast<uint8_t>(dy),
        static_cast<uint8_t>(wheel),
        0x00,
    };
    pkt[10] = ch9329_checksum(pkt.data(), 10);
    return pkt;
}

bool ch9329_parse_get_info_response(const uint8_t* data, size_t len, Ch9329Info& out) noexcept {
    constexpr size_t kReplyLen = 14;
    if (!data || len < kReplyLen) return false;
    for (size_t i = 0; i + kReplyLen <= len; ++i) {
        if (data[i] != kCh9329Head0 || data[i + 1] != kCh9329Head1) continue;
        if (data[i + 3] != kCh9329RespGetInfo || data[i + 4] != 0x08) continue;
        const uint8_t expected = ch9329_checksum(data + i, kReplyLen - 1);
        if (data[i + kReplyLen - 1] != expected) continue;
        out.chip_ver = data[i + 5];
        out.usb_connected = (data[i + 6] != 0);
        out.led_mask = data[i + 7];
        return true;
    }
    return false;
}

std::string ch9329_format_chip_version(uint8_t chip_ver) {
    char buf[32] = {};
    if (chip_ver >= 0x30 && chip_ver <= 0x3F) {
        const unsigned minor = static_cast<unsigned>(chip_ver - 0x30);
        std::snprintf(buf, sizeof(buf), "V1.%u (0x%02X)", minor, static_cast<unsigned>(chip_ver));
    } else {
        std::snprintf(buf, sizeof(buf), "0x%02X", static_cast<unsigned>(chip_ver));
    }
    return buf;
}

std::unique_ptr<ICh9329SerialPort> create_win32_ch9329_serial_port() {
    return std::make_unique<Win32Ch9329SerialPort>();
}

Ch9329HidDevice::Ch9329HidDevice(const Ch9329DeviceConfig& cfg,
                                 std::unique_ptr<ICh9329SerialPort> serial)
    : cfg_(cfg),
      serial_(serial ? std::move(serial) : create_win32_ch9329_serial_port()) {
    std::string norm;
    if (normalize_com_port(cfg_.port, norm)) {
        cfg_.port = norm;
    } else {
        cfg_.port.clear();
    }
    if (cfg_.baudrate > 0) {
        last_working_baud_ = cfg_.baudrate;
    }
    cfg_.ping_timeout_ms = std::clamp(cfg_.ping_timeout_ms, 80, 1500);
    cfg_.mouse_poll_hz = std::clamp(cfg_.mouse_poll_hz > 0 ? cfg_.mouse_poll_hz : 125, 30, 500);
}

Ch9329HidDevice::~Ch9329HidDevice() {
    stop();
}

bool Ch9329HidDevice::start() {
    if (running_.exchange(true)) return true;
    stop_requested_.store(false, std::memory_order_release);
    reconnect_requested_.store(false, std::memory_order_release);
    worker_thread_ = std::thread(&Ch9329HidDevice::worker_loop, this);
    return true;
}

void Ch9329HidDevice::stop() {
    if (!running_.exchange(false)) return;
    release_gen_.fetch_add(1, std::memory_order_acq_rel);
    stop_requested_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        op_queue_.clear();
        has_pending_abs_ = false;
        has_pending_rel_ = false;
        pending_rel_dx_ = 0;
        pending_rel_dy_ = 0;
    }
    q_cv_.notify_all();
    {
        std::lock_guard<std::mutex> plk(ping_mu_);
    }
    ping_cv_.notify_all();
    if (worker_thread_.joinable()) {
        worker_thread_.join();
    }
    connected_.store(false, std::memory_order_release);
    usb_ready_.store(false, std::memory_order_release);
    {
        std::lock_guard<std::mutex> slk(state_mu_);
        active_baud_ = 0;
    }
}

void Ch9329HidDevice::reconnect() {
    release_gen_.fetch_add(1, std::memory_order_acq_rel);
    reconnect_requested_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(q_mu_);
    }
    q_cv_.notify_one();
}

bool Ch9329HidDevice::connected() const noexcept {
    return connected_.load(std::memory_order_acquire);
}

HidStatusSnapshot Ch9329HidDevice::status() const {
    HidStatusSnapshot s{};
    s.kind = HidBackendKind::Ch9329Serial;
    s.connected = connected_.load(std::memory_order_acquire);
    s.usb_ready = usb_ready_.load(std::memory_order_acquire);
    s.supports_abs_mouse = true;
    s.supports_rel_mouse = true;
    s.backend_name = "ch9329";
    std::lock_guard<std::mutex> lk(state_mu_);
    s.mouse_mode = status_mode_;
    s.endpoint = cfg_.port.empty()
                     ? std::string("未选择COM口")
                     : (cfg_.port + "@" + std::to_string(active_baud_ > 0 ? active_baud_ : last_working_baud_));
    if (chip_ver_ != 0) {
        s.firmware_version = "CH9329 " + ch9329_format_chip_version(chip_ver_);
    }
    s.last_rtt_ms = last_rtt_ms_;
    s.last_error = last_error_;
    s.tx_frames = tx_frames_;
    s.coalesced_moves = coalesced_moves_;
    return s;
}

void Ch9329HidDevice::flush_pending_moves_into_queue_locked() {
    if (has_pending_abs_) {
        QueuedOp mv{};
        mv.kind = QueuedOp::Kind::MouseAbs;
        mv.a = pending_abs_x_;
        mv.b = pending_abs_y_;
        op_queue_.push_back(mv);
        has_pending_abs_ = false;
    }
    if (has_pending_rel_) {
        const int16_t dx = static_cast<int16_t>(std::clamp<int32_t>(pending_rel_dx_, -32768, 32767));
        const int16_t dy = static_cast<int16_t>(std::clamp<int32_t>(pending_rel_dy_, -32768, 32767));
        if (dx != 0 || dy != 0) {
            QueuedOp mv{};
            mv.kind = QueuedOp::Kind::MouseRel;
            mv.a = dx;
            mv.b = dy;
            op_queue_.push_back(mv);
        }
        has_pending_rel_ = false;
        pending_rel_dx_ = 0;
        pending_rel_dy_ = 0;
    }
}

void Ch9329HidDevice::enqueue_op_locked(const QueuedOp& op) {
    flush_pending_moves_into_queue_locked();
    if (op_queue_.size() > 512) op_queue_.pop_front();
    op_queue_.push_back(op);
}

bool Ch9329HidDevice::send_key(uint8_t hid_usage, bool pressed) {
    if (hid_usage == 0 || !running_.load(std::memory_order_acquire) || !connected_.load(std::memory_order_acquire)) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        if (!connected_.load(std::memory_order_acquire)) return false;
        QueuedOp op{};
        op.kind = QueuedOp::Kind::Key;
        op.u8 = hid_usage;
        op.flag = pressed;
        enqueue_op_locked(op);
    }
    q_cv_.notify_one();
    return connected_.load(std::memory_order_acquire);
}

bool Ch9329HidDevice::send_mouse_button(uint8_t mask, bool pressed) {
    if (mask == 0 || !running_.load(std::memory_order_acquire) || !connected_.load(std::memory_order_acquire)) {
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        if (!connected_.load(std::memory_order_acquire)) return false;
        QueuedOp op{};
        op.kind = QueuedOp::Kind::MouseButton;
        op.u8 = mask;
        op.flag = pressed;
        enqueue_op_locked(op);
    }
    q_cv_.notify_one();
    return connected_.load(std::memory_order_acquire);
}

bool Ch9329HidDevice::send_mouse_abs(int16_t ax, int16_t ay) {
    if (!running_.load(std::memory_order_acquire) || !connected_.load(std::memory_order_acquire)) return false;
    bool coalesced = false;
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        if (!connected_.load(std::memory_order_acquire)) return false;
        coalesced = has_pending_abs_;
        has_pending_abs_ = true;
        pending_abs_x_ = ax;
        pending_abs_y_ = ay;
    }
    if (coalesced) {
        std::lock_guard<std::mutex> slk(state_mu_);
        ++coalesced_moves_;
    }
    q_cv_.notify_one();
    return connected_.load(std::memory_order_acquire);
}

bool Ch9329HidDevice::send_mouse_rel(int16_t dx, int16_t dy) {
    if (!running_.load(std::memory_order_acquire) || !connected_.load(std::memory_order_acquire)) return false;
    if (dx == 0 && dy == 0) return true;
    bool coalesced = false;
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        if (!connected_.load(std::memory_order_acquire)) return false;
        coalesced = has_pending_rel_;
        has_pending_rel_ = true;
        pending_rel_dx_ = std::clamp<int32_t>(pending_rel_dx_ + static_cast<int32_t>(dx), -32768, 32767);
        pending_rel_dy_ = std::clamp<int32_t>(pending_rel_dy_ + static_cast<int32_t>(dy), -32768, 32767);
    }
    if (coalesced) {
        std::lock_guard<std::mutex> slk(state_mu_);
        ++coalesced_moves_;
    }
    q_cv_.notify_one();
    return connected_.load(std::memory_order_acquire);
}

bool Ch9329HidDevice::send_mouse_wheel(int8_t /*dx*/, int8_t dy) {
    if (!running_.load(std::memory_order_acquire) || !connected_.load(std::memory_order_acquire)) return false;
    if (dy == 0) return true;
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        if (!connected_.load(std::memory_order_acquire)) return false;
        QueuedOp op{};
        op.kind = QueuedOp::Kind::Wheel;
        op.w = dy;
        enqueue_op_locked(op);
    }
    q_cv_.notify_one();
    return connected_.load(std::memory_order_acquire);
}

bool Ch9329HidDevice::release_all() {
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        release_gen_.fetch_add(1, std::memory_order_acq_rel);
        op_queue_.clear();
        has_pending_abs_ = false;
        has_pending_rel_ = false;
        pending_rel_dx_ = 0;
        pending_rel_dy_ = 0;
        if (running_.load(std::memory_order_acquire) && connected_.load(std::memory_order_acquire)) {
            QueuedOp op{};
            op.kind = QueuedOp::Kind::ReleaseAll;
            // Preserve latest desired_mode_ across op_queue_.clear() so queued SetMode never drops.
            op.flag = (desired_mode_ == HidMouseMode::Relative);
            op_queue_.push_back(op);
        }
    }
    q_cv_.notify_one();
    return connected_.load(std::memory_order_acquire);
}

bool Ch9329HidDevice::set_mouse_mode(HidMouseMode mode) {
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        desired_mode_ = mode;
        if (running_.load(std::memory_order_acquire)) {
            flush_pending_moves_into_queue_locked();
            QueuedOp op{};
            op.kind = QueuedOp::Kind::SetMode;
            op.flag = (mode == HidMouseMode::Relative);
            if (op_queue_.size() > 512) op_queue_.pop_front();
            op_queue_.push_back(op);
        }
    }
    {
        std::lock_guard<std::mutex> slk(state_mu_);
        status_mode_ = mode;
    }
    q_cv_.notify_one();
    return connected_.load(std::memory_order_acquire);
}

HidPingResult Ch9329HidDevice::ping(int timeout_ms) {
    HidPingResult res{};
    if (!running_.load(std::memory_order_acquire)) {
        res.error = "CH9329 驱动未启动";
        return res;
    }
    const int clamped_to = std::clamp(timeout_ms, 80, 1500);
    uint64_t my_seq = 0;
    {
        std::lock_guard<std::mutex> plk(ping_mu_);
        ping_req_timeout_ms_ = clamped_to;
        ping_pending_ = true;
        my_seq = ++ping_req_seq_;
    }
    {
        std::lock_guard<std::mutex> qlk(q_mu_);
    }
    q_cv_.notify_one();

    std::unique_lock<std::mutex> plk(ping_mu_);
    const int wait_budget = clamped_to * 2 + 500;
    const bool done = ping_cv_.wait_for(
        plk,
        std::chrono::milliseconds(wait_budget),
        [&]() { return ping_done_seq_ >= my_seq || stop_requested_.load(std::memory_order_acquire); });
    if (done && !stop_requested_.load(std::memory_order_acquire)) {
        return ping_result_;
    }
    res.ok = false;
    res.error = "CH9329 Ping 超时";
    return res;
}

bool Ch9329HidDevice::probe_open_worker(int timeout_ms,
                                        Ch9329Info& info_out,
                                        int& baud_out,
                                        std::string& err_out) {
    if (cfg_.port.empty()) {
        err_out = "未选择 CH9329 串口 (COMx)";
        return false;
    }
    if (!serial_) {
        err_out = "CH9329 串口实例为空";
        return false;
    }

    int preferred_baud = 9600;
    {
        std::lock_guard<std::mutex> slk(state_mu_);
        preferred_baud = last_working_baud_;
    }

    std::vector<int> candidates;
    if (cfg_.baudrate > 0) {
        candidates.push_back(cfg_.baudrate);
    } else {
        const int first = (preferred_baud == 115200) ? 115200 : 9600;
        const int second = (first == 9600) ? 115200 : 9600;
        candidates.push_back(first);
        candidates.push_back(second);
    }

    for (int b : candidates) {
        if (stop_requested_.load(std::memory_order_acquire)) {
            err_out = "已停止";
            return false;
        }
        if (!serial_->is_open() || serial_->baudrate() != b) {
            if (serial_->is_open()) serial_->close();
            std::string oerr;
            if (!serial_->open(cfg_.port, b, &oerr)) {
                err_out = oerr.empty() ? ("无法打开 " + cfg_.port) : oerr;
                return false;
            }
        } else {
            serial_->drain_rx();
        }

        const auto cmd = ch9329_build_get_info(cfg_.addr);
        std::string werr;
        if (!serial_->write_all(cmd.data(), cmd.size(), &werr)) {
            err_out = werr.empty() ? "发送 CMD_GET_INFO 失败" : werr;
            serial_->close();
            return false;
        }

        std::vector<uint8_t> rx;
        const double deadline = monotonic_now_sec() + static_cast<double>(timeout_ms) / 1000.0;
        while (!stop_requested_.load(std::memory_order_acquire)) {
            const double rem_ms = (deadline - monotonic_now_sec()) * 1000.0;
            if (rem_ms <= 0.0) break;
            uint8_t buf[64] = {};
            const int slice = std::clamp(static_cast<int>(std::ceil(rem_ms)), 10, 60);
            const int n = serial_->read_some(buf, sizeof(buf), slice);
            if (n < 0) {
                err_out = "串口读取失败";
                serial_->close();
                return false;
            }
            if (n > 0) {
                rx.insert(rx.end(), buf, buf + n);
                if (ch9329_parse_get_info_response(rx.data(), rx.size(), info_out)) {
                    baud_out = b;
                    return true;
                }
            }
        }
        err_out = "CH9329 无应答 (baud=" + std::to_string(b) + ")";
    }
    if (serial_->is_open()) serial_->close();
    return false;
}

bool Ch9329HidDevice::write_packet_worker(const uint8_t* data, size_t len, bool drain_first) {
    if (!serial_ || !serial_->is_open()) return false;
    if (drain_first) serial_->drain_rx();
    std::string werr;
    if (!serial_->write_all(data, len, &werr)) {
        {
            std::lock_guard<std::mutex> slk(state_mu_);
            last_error_ = werr;
            active_baud_ = 0;
        }
        serial_->close();
        connected_.store(false, std::memory_order_release);
        usb_ready_.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> qlk(q_mu_);
            op_queue_.clear();
            has_pending_abs_ = false;
            has_pending_rel_ = false;
            pending_rel_dx_ = 0;
            pending_rel_dy_ = 0;
        }
        return false;
    }
    {
        std::lock_guard<std::mutex> slk(state_mu_);
        ++tx_frames_;
    }
    return true;
}

bool Ch9329HidDevice::send_release_all_worker() {
    mod_mask_ = 0;
    pressed_keys_.fill(0);
    mouse_buttons_ = 0;
    if (!serial_ || !serial_->is_open()) return false;
    const auto kb0 = ch9329_build_kb_general(0, pressed_keys_, cfg_.addr);
    const bool ok1 = write_packet_worker(kb0.data(), kb0.size(), /*drain_first=*/true);
    if (!ok1) return false;
    if (abs_btn_dirty_) {
        abs_btn_dirty_ = false;
        const auto abs0 = ch9329_build_abs_mouse(last_ax_, last_ay_, 0, 0, cfg_.addr);
        if (!write_packet_worker(abs0.data(), abs0.size(), /*drain_first=*/false)) return false;
    }
    rel_btn_dirty_ = false;
    const auto rel0 = ch9329_build_rel_mouse(0, 0, 0, 0, cfg_.addr);
    return write_packet_worker(rel0.data(), rel0.size(), /*drain_first=*/false);
}

bool Ch9329HidDevice::execute_op_worker(const QueuedOp& op, uint64_t batch_gen) {
    switch (op.kind) {
        case QueuedOp::Kind::SetMode: {
            const HidMouseMode new_mode = op.flag ? HidMouseMode::Relative : HidMouseMode::Absolute;
            if (new_mode != worker_mode_) {
                mouse_buttons_ = 0;
                if (abs_btn_dirty_) {
                    abs_btn_dirty_ = false;
                    const auto abs0 = ch9329_build_abs_mouse(last_ax_, last_ay_, 0, 0, cfg_.addr);
                    if (!write_packet_worker(abs0.data(), abs0.size(), /*drain_first=*/false)) {
                        return false;
                    }
                }
                if (rel_btn_dirty_) {
                    rel_btn_dirty_ = false;
                    const auto rel0 = ch9329_build_rel_mouse(0, 0, 0, 0, cfg_.addr);
                    if (!write_packet_worker(rel0.data(), rel0.size(), /*drain_first=*/false)) {
                        return false;
                    }
                }
            }
            worker_mode_ = new_mode;
            return true;
        }

        case QueuedOp::Kind::Key: {
            const uint8_t u = op.u8;
            if (u >= 0xE0 && u <= 0xE7) {
                const uint8_t bit = static_cast<uint8_t>(1u << (u - 0xE0));
                if (op.flag) mod_mask_ |= bit;
                else mod_mask_ &= static_cast<uint8_t>(~bit);
            } else if (op.flag) {
                if (std::find(pressed_keys_.begin(), pressed_keys_.end(), u) == pressed_keys_.end()) {
                    for (uint8_t& slot : pressed_keys_) {
                        if (slot == 0) { slot = u; break; }
                    }
                }
            } else {
                for (uint8_t& slot : pressed_keys_) {
                    if (slot == u) slot = 0;
                }
            }
            const auto pkt = ch9329_build_kb_general(mod_mask_, pressed_keys_, cfg_.addr);
            return write_packet_worker(pkt.data(), pkt.size());
        }

        case QueuedOp::Kind::MouseButton: {
            const uint8_t ch_bits = static_cast<uint8_t>(op.u8 & 0x07u);
            if (op.flag) mouse_buttons_ |= ch_bits;
            else mouse_buttons_ &= static_cast<uint8_t>(~ch_bits);
            if (worker_mode_ == HidMouseMode::Relative) {
                rel_btn_dirty_ = (mouse_buttons_ != 0);
                const auto pkt = ch9329_build_rel_mouse(mouse_buttons_, 0, 0, 0, cfg_.addr);
                if (!write_packet_worker(pkt.data(), pkt.size())) return false;
                if (!op.flag && abs_btn_dirty_) {
                    abs_btn_dirty_ = (mouse_buttons_ != 0);
                    const auto abs_pkt = ch9329_build_abs_mouse(last_ax_, last_ay_, mouse_buttons_, 0, cfg_.addr);
                    return write_packet_worker(abs_pkt.data(), abs_pkt.size(), /*drain_first=*/false);
                }
                return true;
            }
            abs_btn_dirty_ = (mouse_buttons_ != 0);
            const auto pkt = ch9329_build_abs_mouse(last_ax_, last_ay_, mouse_buttons_, 0, cfg_.addr);
            if (!write_packet_worker(pkt.data(), pkt.size())) return false;
            if (!op.flag && rel_btn_dirty_) {
                rel_btn_dirty_ = (mouse_buttons_ != 0);
                const auto rel_pkt = ch9329_build_rel_mouse(mouse_buttons_, 0, 0, 0, cfg_.addr);
                return write_packet_worker(rel_pkt.data(), rel_pkt.size(), /*drain_first=*/false);
            }
            return true;
        }

        case QueuedOp::Kind::MouseAbs: {
            const auto [cx, cy] = abs_i16_to_ch9329(op.a, op.b);
            last_ax_ = cx;
            last_ay_ = cy;
            if (mouse_buttons_ != 0) abs_btn_dirty_ = true;
            const auto pkt = ch9329_build_abs_mouse(cx, cy, mouse_buttons_, 0, cfg_.addr);
            return write_packet_worker(pkt.data(), pkt.size());
        }

        case QueuedOp::Kind::MouseRel: {
            int32_t rx = op.a;
            int32_t ry = op.b;
            if (serial_) serial_->drain_rx();
            while ((rx != 0 || ry != 0) &&
                   !stop_requested_.load(std::memory_order_acquire) &&
                   !reconnect_requested_.load(std::memory_order_acquire) &&
                   release_gen_.load(std::memory_order_acquire) == batch_gen) {
                const int8_t sx = static_cast<int8_t>(std::clamp<int32_t>(rx, -127, 127));
                const int8_t sy = static_cast<int8_t>(std::clamp<int32_t>(ry, -127, 127));
                rx -= sx;
                ry -= sy;
                if (mouse_buttons_ != 0) rel_btn_dirty_ = true;
                const auto pkt = ch9329_build_rel_mouse(mouse_buttons_, sx, sy, 0, cfg_.addr);
                if (!write_packet_worker(pkt.data(), pkt.size(), /*drain_first=*/false)) return false;
            }
            return true;
        }

        case QueuedOp::Kind::Wheel: {
            // In Absolute mode, carry wheel natively on CMD_SEND_MS_ABS (0x04) so we never
            // assert held button bits onto the separate Relative HID mouse collection!
            if (worker_mode_ == HidMouseMode::Absolute) {
                const auto pkt = ch9329_build_abs_mouse(last_ax_, last_ay_, mouse_buttons_, op.w, cfg_.addr);
                return write_packet_worker(pkt.data(), pkt.size());
            }
            const auto pkt = ch9329_build_rel_mouse(mouse_buttons_, 0, 0, op.w, cfg_.addr);
            return write_packet_worker(pkt.data(), pkt.size());
        }

        case QueuedOp::Kind::ReleaseAll: {
            if (!send_release_all_worker()) return false;
            worker_mode_ = op.flag ? HidMouseMode::Relative : HidMouseMode::Absolute;
            return true;
        }
    }
    return true;
}

void Ch9329HidDevice::worker_loop() {
    const double mouse_interval_sec = 1.0 / static_cast<double>(cfg_.mouse_poll_hz);
    double last_mouse_send = 0.0;
    double next_reconnect_sec = 0.0;

    auto run_probe = [&](int timeout_ms, bool send_initial_release) -> HidPingResult {
        HidPingResult res{};
        const double t0 = monotonic_now_sec();
        Ch9329Info info{};
        int baud = 0;
        std::string err;
        if (probe_open_worker(timeout_ms, info, baud, err)) {
            const double rtt = std::round((monotonic_now_sec() - t0) * 100000.0) / 100.0;
            {
                std::lock_guard<std::mutex> slk(state_mu_);
                active_baud_ = baud;
                last_working_baud_ = baud;
                chip_ver_ = info.chip_ver;
                last_rtt_ms_ = rtt;
                last_error_.clear();
            }
            bool init_ok = true;
            if (send_initial_release) {
                init_ok = send_release_all_worker();
            }
            if (init_ok) {
                if (send_initial_release) {
                    std::lock_guard<std::mutex> qlk(q_mu_);
                    op_queue_.clear();
                    has_pending_abs_ = false;
                    has_pending_rel_ = false;
                    pending_rel_dx_ = 0;
                    pending_rel_dy_ = 0;
                    worker_mode_ = desired_mode_;
                    usb_ready_.store(info.usb_connected, std::memory_order_release);
                    connected_.store(true, std::memory_order_release);
                } else {
                    usb_ready_.store(info.usb_connected, std::memory_order_release);
                    connected_.store(true, std::memory_order_release);
                }
                res.ok = true;
                res.rtt_ms = rtt;
                res.usb_ready = info.usb_connected;
                res.detail = "CH9329 " + ch9329_format_chip_version(info.chip_ver) +
                             " @ " + std::to_string(baud) + "bps";
            } else {
                connected_.store(false, std::memory_order_release);
                usb_ready_.store(false, std::memory_order_release);
                std::lock_guard<std::mutex> slk(state_mu_);
                res.ok = false;
                res.error = last_error_.empty() ? "CH9329 初始化释放失败" : last_error_;
            }
        } else {
            {
                std::lock_guard<std::mutex> slk(state_mu_);
                last_error_ = err;
                active_baud_ = 0;
            }
            connected_.store(false, std::memory_order_release);
            usb_ready_.store(false, std::memory_order_release);
            mod_mask_ = 0;
            pressed_keys_.fill(0);
            mouse_buttons_ = 0;
            abs_btn_dirty_ = false;
            rel_btn_dirty_ = false;
            {
                std::lock_guard<std::mutex> qlk(q_mu_);
                op_queue_.clear();
                has_pending_abs_ = false;
                has_pending_rel_ = false;
                pending_rel_dx_ = 0;
                pending_rel_dy_ = 0;
            }
            res.ok = false;
            res.error = err;
        }
        return res;
    };

    while (!stop_requested_.load(std::memory_order_acquire)) {
        // 1. Handle explicit reconnect request
        if (reconnect_requested_.exchange(false, std::memory_order_acq_rel)) {
            if (serial_ && serial_->is_open()) serial_->close();
            connected_.store(false, std::memory_order_release);
            {
                std::lock_guard<std::mutex> qlk(q_mu_);
                op_queue_.clear();
                has_pending_abs_ = false;
                has_pending_rel_ = false;
                pending_rel_dx_ = 0;
                pending_rel_dy_ = 0;
            }
            next_reconnect_sec = 0.0;
        }

        // 2. Service explicit user ping() request immediately on the worker thread
        bool do_ping = false;
        int ping_to = cfg_.ping_timeout_ms;
        uint64_t ping_seq = 0;
        {
            std::lock_guard<std::mutex> plk(ping_mu_);
            if (ping_pending_) {
                do_ping = true;
                ping_to = ping_req_timeout_ms_;
                ping_seq = ping_req_seq_;
                ping_pending_ = false;
            }
        }
        if (do_ping) {
            const bool was_connected = connected_.load(std::memory_order_acquire);
            HidPingResult pr = run_probe(ping_to, /*send_initial_release=*/!was_connected);
            {
                std::lock_guard<std::mutex> plk(ping_mu_);
                ping_result_ = std::move(pr);
                ping_done_seq_ = ping_seq;
            }
            ping_cv_.notify_all();
            if (!connected_.load(std::memory_order_acquire)) {
                next_reconnect_sec = monotonic_now_sec() + 1.5;
            }
            continue;
        }

        // 3. Auto-connect / reconnect when disconnected
        if (!connected_.load(std::memory_order_acquire)) {
            const double now = monotonic_now_sec();
            if (!cfg_.port.empty() && now >= next_reconnect_sec) {
                (void)run_probe(cfg_.ping_timeout_ms, /*send_initial_release=*/true);
                if (!connected_.load(std::memory_order_acquire)) {
                    next_reconnect_sec = monotonic_now_sec() + 1.5;
                }
            }
            std::unique_lock<std::mutex> lk(q_mu_);
            q_cv_.wait_for(lk, std::chrono::milliseconds(50), [&]() {
                if (stop_requested_.load(std::memory_order_acquire) ||
                    reconnect_requested_.load(std::memory_order_acquire)) {
                    return true;
                }
                std::lock_guard<std::mutex> plk(ping_mu_);
                return ping_pending_;
            });
            continue;
        }

        // 4. Drain ordered op_queue_ + coalesced mouse moves when due
        const double now = monotonic_now_sec();
        const bool mouse_due = (now - last_mouse_send) >= mouse_interval_sec;
        bool drained_mouse = false;
        uint64_t batch_gen = 0;
        std::vector<QueuedOp> batch;
        {
            std::lock_guard<std::mutex> lk(q_mu_);
            batch_gen = release_gen_.load(std::memory_order_acquire);
            while (!op_queue_.empty() && batch.size() < 64) {
                batch.push_back(op_queue_.front());
                op_queue_.pop_front();
            }
            if (mouse_due && op_queue_.empty() && (has_pending_abs_ || has_pending_rel_)) {
                if (has_pending_abs_) {
                    QueuedOp mv{};
                    mv.kind = QueuedOp::Kind::MouseAbs;
                    mv.a = pending_abs_x_;
                    mv.b = pending_abs_y_;
                    batch.push_back(mv);
                    has_pending_abs_ = false;
                    drained_mouse = true;
                }
                if (has_pending_rel_) {
                    const int16_t dx = static_cast<int16_t>(std::clamp<int32_t>(pending_rel_dx_, -32768, 32767));
                    const int16_t dy = static_cast<int16_t>(std::clamp<int32_t>(pending_rel_dy_, -32768, 32767));
                    if (dx != 0 || dy != 0) {
                        QueuedOp mv{};
                        mv.kind = QueuedOp::Kind::MouseRel;
                        mv.a = dx;
                        mv.b = dy;
                        batch.push_back(mv);
                        drained_mouse = true;
                    }
                    has_pending_rel_ = false;
                    pending_rel_dx_ = 0;
                    pending_rel_dy_ = 0;
                }
            }
        }

        if (!batch.empty()) {
            if (drained_mouse) last_mouse_send = now;
            for (const auto& op : batch) {
                if (stop_requested_.load(std::memory_order_acquire) ||
                    reconnect_requested_.load(std::memory_order_acquire) ||
                    release_gen_.load(std::memory_order_acquire) != batch_gen) {
                    break;
                }
                if (!execute_op_worker(op, batch_gen)) {
                    next_reconnect_sec = monotonic_now_sec() + 1.0;
                    break;
                }
            }
            continue;
        }

        std::unique_lock<std::mutex> lk(q_mu_);
        q_cv_.wait_for(lk, std::chrono::milliseconds(4), [&]() {
            if (stop_requested_.load(std::memory_order_acquire) ||
                reconnect_requested_.load(std::memory_order_acquire) ||
                !op_queue_.empty()) {
                return true;
            }
            if ((has_pending_abs_ || has_pending_rel_) &&
                (monotonic_now_sec() - last_mouse_send) >= mouse_interval_sec) {
                return true;
            }
            std::lock_guard<std::mutex> plk(ping_mu_);
            return ping_pending_;
        });
    }

    // Graceful shutdown: send all-zero keyboard + mouse release reports and close port
    if (serial_ && serial_->is_open()) {
        (void)send_release_all_worker();
        serial_->close();
    }
    connected_.store(false, std::memory_order_release);
    usb_ready_.store(false, std::memory_order_release);
}

} // namespace lkvm::hid
