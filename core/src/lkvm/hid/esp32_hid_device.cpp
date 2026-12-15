#include "lkvm/hid/esp32_hid_device.hpp"
#include "lkvm/net_win_util.hpp"
#include "lkvm/time_util.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <cstring>

namespace lkvm::hid {

namespace {

using json = nlohmann::json;

constexpr SOCKET kInvalidSock = INVALID_SOCKET;

std::string trim_ascii_copy(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    size_t e = s.size();
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

// Match delimited profile tokens like "-rel", "_rel", "-idf", "_idf" without misclassifying "1.2-release".
bool has_fw_profile_tag(const std::string& fw_low, const char* tag) noexcept {
    const size_t tlen = std::strlen(tag);
    if (tlen == 0 || fw_low.size() < tlen) return false;
    size_t pos = 0;
    while ((pos = fw_low.find(tag, pos)) != std::string::npos) {
        const bool left_ok = (pos == 0) || fw_low[pos - 1] == '-' || fw_low[pos - 1] == '_' || fw_low[pos - 1] == '.';
        const size_t end = pos + tlen;
        const bool right_ok = (end == fw_low.size()) || fw_low[end] == '-' || fw_low[end] == '_' || fw_low[end] == '.';
        if (left_ok && right_ok) return true;
        pos += 1;
    }
    return false;
}

} // namespace

Esp32PongInfo esp32_parse_pong_json(const std::string& payload_str) {
    Esp32PongInfo out{};
    if (payload_str.empty()) return out;
    try {
        const auto j = json::parse(payload_str);
        if (!j.is_object()) return out;
        out.valid_json = true;

        auto parse_boolish = [](const json& v, bool fallback) -> bool {
            if (v.is_boolean()) return v.get<bool>();
            if (v.is_number_integer()) return v.get<int64_t>() != 0;
            if (v.is_string()) {
                const std::string s = detail::to_lower_ascii(v.get<std::string>());
                if (s == "true" || s == "1" || s == "yes") return true;
                if (s == "false" || s == "0" || s == "no") return false;
            }
            return fallback;
        };

        auto find_bool = [&](std::initializer_list<const char*> keys, bool& dst) -> bool {
            for (const char* k : keys) {
                const auto it = j.find(k);
                if (it != j.end() && (it->is_boolean() || it->is_number_integer() || it->is_string())) {
                    dst = parse_boolish(*it, dst);
                    return true;
                }
            }
            return false;
        };

        out.has_usb_ready = find_bool({"usb_ready", "usb"}, out.usb_ready);
        for (const char* k : {"fw", "fw_version"}) {
            if (j.contains(k) && j[k].is_string()) {
                out.fw_version = j[k].get<std::string>();
                break;
            }
        }

        // 1. Explicit capability flags (forward-compatible with any firmware)
        bool rel_only = false;
        if (find_bool({"abs_mouse", "supports_abs_mouse", "mouse_abs", "abs"}, out.supports_abs_mouse)) {
            out.has_abs_capability = true;
        } else if (find_bool({"rel_only", "relative_only"}, rel_only)) {
            out.supports_abs_mouse = !rel_only;
            out.has_abs_capability = true;
        } else if (!out.fw_version.empty()) {
            // 2. Fallback inference when firmware omits explicit capability fields:
            //    delimited "-rel" / "-idf" profile tags denote relative-only mouse profiles
            //    (while NOT misclassifying strings like "1.2-release").
            const std::string fw_low = detail::to_lower_ascii(out.fw_version);
            out.supports_abs_mouse = !has_fw_profile_tag(fw_low, "idf") && !has_fw_profile_tag(fw_low, "rel");
            out.has_abs_capability = true;
        }
    } catch (const std::exception&) {
    }
    return out;
}

uint8_t esp32_crc8_smbus(const uint8_t* data, size_t len) noexcept {
    uint8_t crc = 0x00;
    if (!data) return crc;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            if (crc & 0x80u) {
                crc = static_cast<uint8_t>(((crc << 1) ^ 0x07u) & 0xFFu);
            } else {
                crc = static_cast<uint8_t>((crc << 1) & 0xFFu);
            }
        }
    }
    return crc;
}

std::vector<uint8_t> esp32_encode_frame(uint8_t op, const uint8_t* payload, size_t len) {
    const size_t n = std::min<size_t>(len, kEsp32MaxPayload);
    std::vector<uint8_t> out;
    out.reserve(5 + n);
    out.push_back(kEsp32Sync0);
    out.push_back(kEsp32Sync1);
    out.push_back(op);
    out.push_back(static_cast<uint8_t>(n));
    if (n > 0 && payload) {
        out.insert(out.end(), payload, payload + n);
    }
    const uint8_t crc = esp32_crc8_smbus(out.data() + 2, 2 + n);
    out.push_back(crc);
    return out;
}

std::vector<uint8_t> esp32_encode_key(uint8_t hid_usage, bool pressed) {
    const uint8_t p[2] = {hid_usage, static_cast<uint8_t>(pressed ? 1u : 0u)};
    return esp32_encode_frame(kEsp32OpKeyEvent, p, sizeof(p));
}

std::vector<uint8_t> esp32_encode_mouse_button(uint8_t mask, bool pressed) {
    const uint8_t p[2] = {mask, static_cast<uint8_t>(pressed ? 1u : 0u)};
    return esp32_encode_frame(kEsp32OpMouseButton, p, sizeof(p));
}

namespace {
std::vector<uint8_t> encode_i16_pair(uint8_t op, int16_t a, int16_t b) {
    const auto ua = static_cast<uint16_t>(a);
    const auto ub = static_cast<uint16_t>(b);
    const uint8_t p[4] = {
        static_cast<uint8_t>((ua >> 8) & 0xFFu), static_cast<uint8_t>(ua & 0xFFu),
        static_cast<uint8_t>((ub >> 8) & 0xFFu), static_cast<uint8_t>(ub & 0xFFu),
    };
    return esp32_encode_frame(op, p, sizeof(p));
}
} // namespace

std::vector<uint8_t> esp32_encode_mouse_abs(int16_t ax, int16_t ay) {
    return encode_i16_pair(kEsp32OpMouseAbsMove, ax, ay);
}

std::vector<uint8_t> esp32_encode_mouse_rel(int16_t dx, int16_t dy) {
    return encode_i16_pair(kEsp32OpMouseRelMove, dx, dy);
}

std::vector<uint8_t> esp32_encode_mouse_wheel(int8_t dx, int8_t dy) {
    const uint8_t p[2] = {static_cast<uint8_t>(dx), static_cast<uint8_t>(dy)};
    return esp32_encode_frame(kEsp32OpMouseWheel, p, sizeof(p));
}

std::vector<uint8_t> esp32_encode_release_all() {
    return esp32_encode_frame(kEsp32OpReleaseAll, nullptr, 0);
}

std::vector<uint8_t> esp32_encode_set_mouse_mode(bool relative) {
    const uint8_t p[1] = {static_cast<uint8_t>(relative ? 1u : 0u)};
    return esp32_encode_frame(kEsp32OpSetMouseMode, p, sizeof(p));
}

std::vector<uint8_t> esp32_encode_ping(const std::string& tag) {
    return esp32_encode_frame(kEsp32OpPing, reinterpret_cast<const uint8_t*>(tag.data()), tag.size());
}

std::vector<std::vector<uint8_t>> esp32_chunk_udp_datagrams(
    const std::vector<std::vector<uint8_t>>& frames,
    size_t max_bytes) {
    const size_t limit = std::max<size_t>(16, max_bytes);
    std::vector<std::vector<uint8_t>> datagrams;
    std::vector<uint8_t> cur;
    cur.reserve(limit);
    for (const auto& f : frames) {
        if (f.empty()) continue;
        if (!cur.empty() && cur.size() + f.size() > limit) {
            datagrams.push_back(std::move(cur));
            cur.clear();
            cur.reserve(limit);
        }
        cur.insert(cur.end(), f.begin(), f.end());
    }
    if (!cur.empty()) {
        datagrams.push_back(std::move(cur));
    }
    return datagrams;
}

void Esp32FrameParser::feed(const uint8_t* data, size_t len, std::vector<Esp32Frame>& out_frames) {
    if (data && len > 0) {
        buf_.insert(buf_.end(), data, data + len);
    }
    while (buf_.size() >= 5) {
        size_t sync_pos = 0;
        while (sync_pos + 1 < buf_.size()) {
            if (buf_[sync_pos] == kEsp32Sync0 && buf_[sync_pos + 1] == kEsp32Sync1) break;
            ++sync_pos;
        }
        if (sync_pos > 0) {
            buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(sync_pos));
        }
        if (buf_.size() < 5) break;
        if (buf_[0] != kEsp32Sync0 || buf_[1] != kEsp32Sync1) {
            if (!buf_.empty() && buf_.back() == kEsp32Sync0) buf_.assign(1, kEsp32Sync0);
            else buf_.clear();
            break;
        }
        const uint8_t op = buf_[2];
        const uint8_t plen = buf_[3];
        const size_t total = 5u + static_cast<size_t>(plen);
        if (buf_.size() < total) break;

        const uint8_t expected = esp32_crc8_smbus(buf_.data() + 2, 2u + plen);
        const uint8_t actual = buf_[total - 1];
        if (expected != actual) {
            buf_.erase(buf_.begin(), buf_.begin() + 2);
            continue;
        }
        Esp32Frame f{};
        f.op = op;
        if (plen > 0) {
            f.payload.assign(buf_.begin() + 4, buf_.begin() + 4 + plen);
        }
        out_frames.push_back(std::move(f));
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(total));
    }
    if (buf_.size() > 4096) {
        buf_.erase(buf_.begin(), buf_.end() - 512);
    }
}

Esp32HidDevice::Esp32HidDevice(const Esp32Config& cfg) : cfg_(cfg) {
    detail::ensure_wsa();
    cfg_.udp_host = trim_ascii_copy(cfg_.udp_host);
    cfg_.udp_port = std::clamp(cfg_.udp_port > 0 ? cfg_.udp_port : kEsp32DefaultUdpPort, 1, 65535);
    cfg_.serial_baudrate = (cfg_.serial_baudrate > 0) ? cfg_.serial_baudrate : kEsp32DefaultBaudrate;
    cfg_.mouse_poll_hz = std::clamp(cfg_.mouse_poll_hz > 0 ? cfg_.mouse_poll_hz : 125, 30, 500);
    udp_sock_ = static_cast<std::uintptr_t>(kInvalidSock);
}

Esp32HidDevice::~Esp32HidDevice() {
    stop();
}

bool Esp32HidDevice::start() {
    if (running_.exchange(true)) return true;
    stop_requested_.store(false, std::memory_order_release);
    reconnect_requested_.store(false, std::memory_order_release);
    worker_thread_ = std::thread(&Esp32HidDevice::worker_loop, this);
    return true;
}

void Esp32HidDevice::stop() {
    if (!running_.exchange(false)) return;
    stop_requested_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        discrete_queue_.clear();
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
    supports_abs_mouse_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> slk(state_mu_);
        firmware_version_.clear();
    }
    {
        std::lock_guard<std::mutex> plk(ping_mu_);
    }
    ping_cv_.notify_all();
}

void Esp32HidDevice::reconnect() {
    reconnect_requested_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(q_mu_);
    }
    q_cv_.notify_one();
}

bool Esp32HidDevice::is_user_ping_abandoned(uint64_t seq) {
    std::lock_guard<std::mutex> plk(ping_mu_);
    return std::find(abandoned_user_ping_seqs_.begin(), abandoned_user_ping_seqs_.end(), seq) !=
           abandoned_user_ping_seqs_.end();
}

bool Esp32HidDevice::connected() const noexcept {
    return connected_.load(std::memory_order_acquire);
}

HidStatusSnapshot Esp32HidDevice::status() const {
    HidStatusSnapshot snap{};
    snap.kind = kind();
    snap.connected = connected_.load(std::memory_order_acquire);
    snap.usb_ready = usb_ready_.load(std::memory_order_acquire);
    snap.supports_abs_mouse = supports_abs_mouse_.load(std::memory_order_acquire);
    snap.supports_rel_mouse = true;
    snap.backend_name = cfg_.use_udp ? "esp32_udp" : "esp32_serial";
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        snap.mouse_mode = mouse_mode_;
    }
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        snap.endpoint = active_endpoint_;
        snap.firmware_version = firmware_version_;
        snap.last_rtt_ms = last_rtt_ms_;
        snap.last_error = last_error_;
        snap.tx_frames = tx_frames_;
        snap.coalesced_moves = coalesced_moves_;
    }
    return snap;
}

void Esp32HidDevice::set_last_error(const std::string& err) {
    std::lock_guard<std::mutex> slk(state_mu_);
    last_error_ = err;
}

void Esp32HidDevice::flush_pending_moves_into_queue_locked() {
    // Preserve exact causal order across drags ("down -> move -> up") AND clicks ("move -> down")
    // by flushing any pending coalesced mouse move into the ordered queue BEFORE appending a discrete event!
    if (has_pending_abs_) {
        discrete_queue_.push_back(QueuedFrame{esp32_encode_mouse_abs(pending_abs_x_, pending_abs_y_), false});
        has_pending_abs_ = false;
    }
    if (has_pending_rel_) {
        const int16_t dx = static_cast<int16_t>(std::clamp<int32_t>(pending_rel_dx_, -32768, 32767));
        const int16_t dy = static_cast<int16_t>(std::clamp<int32_t>(pending_rel_dy_, -32768, 32767));
        if (dx != 0 || dy != 0) {
            discrete_queue_.push_back(QueuedFrame{esp32_encode_mouse_rel(dx, dy), false});
        }
        has_pending_rel_ = false;
        pending_rel_dx_ = 0;
        pending_rel_dy_ = 0;
    }
}

void Esp32HidDevice::purge_pending_inputs_locked() {
    has_pending_abs_ = false;
    has_pending_rel_ = false;
    pending_rel_dx_ = 0;
    pending_rel_dy_ = 0;
    discrete_queue_.clear();
}

bool Esp32HidDevice::enqueue_discrete(std::vector<uint8_t> frame, bool is_user_ping, uint64_t user_ping_seq, double deadline_sec) {
    if (!running_.load(std::memory_order_acquire)) return false;
    if (!is_user_ping && !connected_.load(std::memory_order_acquire)) return false;
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        if (!is_user_ping && !connected_.load(std::memory_order_acquire)) return false;
        if (!is_user_ping) {
            flush_pending_moves_into_queue_locked();
        }
        if (discrete_queue_.size() > 512) discrete_queue_.pop_front();
        discrete_queue_.push_back(QueuedFrame{std::move(frame), is_user_ping, user_ping_seq, deadline_sec});
    }
    q_cv_.notify_one();
    return connected_.load(std::memory_order_acquire);
}

bool Esp32HidDevice::send_key(uint8_t hid_usage, bool pressed) {
    return hid_usage != 0 && enqueue_discrete(esp32_encode_key(hid_usage, pressed));
}

bool Esp32HidDevice::send_mouse_button(uint8_t mask, bool pressed) {
    return mask != 0 && enqueue_discrete(esp32_encode_mouse_button(mask, pressed));
}

bool Esp32HidDevice::send_mouse_abs(int16_t ax, int16_t ay) {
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

bool Esp32HidDevice::send_mouse_rel(int16_t dx, int16_t dy) {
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

bool Esp32HidDevice::send_mouse_wheel(int8_t dx, int8_t dy) {
    if (!running_.load(std::memory_order_acquire) || !connected_.load(std::memory_order_acquire)) return false;
    if (dx == 0 && dy == 0) return true;
    return enqueue_discrete(esp32_encode_mouse_wheel(dx, dy));
}

bool Esp32HidDevice::release_all() {
    auto frame = esp32_encode_release_all();
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        bool had_pending_mode = false;
        for (const auto& qf : discrete_queue_) {
            if (qf.bytes.size() >= 5 && qf.bytes[2] == kEsp32OpSetMouseMode) {
                had_pending_mode = true;
                break;
            }
        }
        purge_pending_inputs_locked();
        if (running_.load(std::memory_order_acquire) && connected_.load(std::memory_order_acquire)) {
            discrete_queue_.push_back(QueuedFrame{std::move(frame), false, 0, 0.0});
            if (had_pending_mode) {
                discrete_queue_.push_back(QueuedFrame{
                    esp32_encode_set_mouse_mode(mouse_mode_ == HidMouseMode::Relative), false, 0, 0.0});
            }
        }
    }
    q_cv_.notify_one();
    return connected_.load(std::memory_order_acquire);
}

bool Esp32HidDevice::set_mouse_mode(HidMouseMode mode) {
    auto frame = esp32_encode_set_mouse_mode(mode == HidMouseMode::Relative);
    {
        std::lock_guard<std::mutex> lk(q_mu_);
        mouse_mode_ = mode;
        if (running_.load(std::memory_order_acquire) && connected_.load(std::memory_order_acquire)) {
            flush_pending_moves_into_queue_locked();
            if (discrete_queue_.size() > 512) discrete_queue_.pop_front();
            discrete_queue_.push_back(QueuedFrame{std::move(frame), false, 0, 0.0});
        }
    }
    q_cv_.notify_one();
    return connected_.load(std::memory_order_acquire);
}

HidPingResult Esp32HidDevice::ping(int timeout_ms) {
    HidPingResult res{};
    if (!running_.load(std::memory_order_acquire)) {
        res.error = "ESP32 驱动未启动";
        return res;
    }
    if (!connected_.load(std::memory_order_acquire)) {
        res.error = "ESP32 未连接";
        return res;
    }
    const int wait_ms = std::clamp(timeout_ms, 80, 3000);
    uint64_t target_seq = 0;
    {
        std::lock_guard<std::mutex> plk(ping_mu_);
        target_seq = ++user_ping_seq_;
    }
    const double t0 = monotonic_now_sec();
    const double caller_deadline = t0 + static_cast<double>(wait_ms) / 1000.0;
    (void)enqueue_discrete(esp32_encode_ping("LKVM"), /*is_user_ping=*/true, target_seq, caller_deadline);

    std::unique_lock<std::mutex> plk(ping_mu_);
    const bool got = ping_cv_.wait_for(
        plk,
        std::chrono::milliseconds(wait_ms),
        [&]() {
            return user_pong_seq_ >= target_seq ||
                   stop_requested_.load(std::memory_order_acquire) ||
                   !connected_.load(std::memory_order_acquire);
        });

    if (got && user_pong_seq_ >= target_seq && !stop_requested_.load(std::memory_order_acquire)) {
        const double rtt = (last_user_pong_rtt_ms_ >= 0.0)
                               ? last_user_pong_rtt_ms_
                               : std::round((monotonic_now_sec() - t0) * 100000.0) / 100.0;
        res.ok = true;
        res.rtt_ms = rtt;
        res.usb_ready = usb_ready_.load(std::memory_order_acquire);
        res.detail = last_pong_json_;
        {
            std::lock_guard<std::mutex> slk(state_mu_);
            last_rtt_ms_ = rtt;
            last_error_.clear();
        }
    } else {
        if (abandoned_user_ping_seqs_.size() >= 64) {
            abandoned_user_ping_seqs_.pop_front();
        }
        abandoned_user_ping_seqs_.push_back(target_seq);
        res.ok = false;
        std::lock_guard<std::mutex> slk(state_mu_);
        res.error = last_error_.empty() ? "ESP32 Ping 超时（未收到 0x90 PONG）" : last_error_;
    }
    return res;
}

bool Esp32HidDevice::send_discovery_pings_locked(std::string& err_out) {
    SOCKET s = static_cast<SOCKET>(udp_sock_);
    if (s == INVALID_SOCKET) {
        err_out = "UDP socket 未打开";
        return false;
    }
    const auto ping_pkt = esp32_encode_ping("DISC");
    const auto nics = detail::enumerate_physical_ipv4_nics();
    bool sent_any = false;

    auto send_to_ip = [&](uint32_t dst_ip_be) {
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(static_cast<u_short>(cfg_.udp_port));
        dst.sin_addr.s_addr = dst_ip_be;
        const int rc = sendto(s, reinterpret_cast<const char*>(ping_pkt.data()),
                              static_cast<int>(ping_pkt.size()), 0,
                              reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
        if (rc == static_cast<int>(ping_pkt.size())) sent_any = true;
    };

    // Send subnet-directed broadcast on each physical LAN NIC + global 255.255.255.255 fallback
    for (const auto& nic : nics) {
        send_to_ip(nic.broadcast_ip_be);
    }
    send_to_ip(INADDR_BROADCAST);
    if (!sent_any) {
        err_out = "UDP 广播发现发送失败 (WSA=" + std::to_string(WSAGetLastError()) + ")";
        return false;
    }
    return true;
}

bool Esp32HidDevice::wait_initial_pong_locked(const std::string& tag,
                                              const std::string& endpoint,
                                              const std::string& label,
                                              int poll_ms,
                                              std::string& err_out) {
    inflight_pings_.clear();
    if (cfg_.use_udp && discovery_pending_) {
        if (!send_discovery_pings_locked(err_out)) {
            close_transport_locked();
            return false;
        }
    } else if (!write_frames_locked({esp32_encode_ping(tag)}, err_out)) {
        close_transport_locked();
        return false;
    }
    const double t0 = monotonic_now_sec();
    uint64_t before_pong = 0;
    {
        std::lock_guard<std::mutex> plk(ping_mu_);
        before_pong = any_pong_seq_;
    }
    while (!stop_requested_.load(std::memory_order_acquire) && (monotonic_now_sec() - t0) < 0.80) {
        if (cfg_.use_udp ? (udp_sock_ == static_cast<std::uintptr_t>(kInvalidSock)) : (serial_handle_ == nullptr)) {
            break;
        }
        poll_rx_locked(poll_ms);
        if (cfg_.use_udp ? (udp_sock_ == static_cast<std::uintptr_t>(kInvalidSock)) : (serial_handle_ == nullptr)) {
            break;
        }
        std::lock_guard<std::mutex> plk(ping_mu_);
        if (any_pong_seq_ > before_pong && (!cfg_.use_udp || !discovery_pending_)) {
            const double rtt = std::round((monotonic_now_sec() - t0) * 100000.0) / 100.0;
            std::lock_guard<std::mutex> slk(state_mu_);
            active_endpoint_ = cfg_.use_udp ? (resolved_udp_ip_ + ":" + std::to_string(cfg_.udp_port)) : endpoint;
            last_rtt_ms_ = rtt;
            last_error_.clear();
            return true;
        }
    }
    err_out = label + " (" + (cfg_.use_udp ? (resolved_udp_ip_ + ":" + std::to_string(cfg_.udp_port)) : endpoint) + ") 无 PONG 应答";
    close_transport_locked();
    return false;
}

bool Esp32HidDevice::open_transport_locked(std::string& err_out) {
    close_transport_locked();
    parser_.reset();

    if (cfg_.use_udp) {
        std::string host = cfg_.udp_host;
        const std::string low_h = detail::to_lower_ascii(host);
        const bool is_auto = host.empty() || low_h == "auto";
        if (is_auto) host = "255.255.255.255";

        SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) {
            err_out = "创建 UDP socket 失败 (WSA=" + std::to_string(WSAGetLastError()) + ")";
            return false;
        }
        BOOL bcast = TRUE;
        setsockopt(s, SOL_SOCKET, SO_BROADCAST, reinterpret_cast<const char*>(&bcast), sizeof(bcast));
        u_long nb = 1;
        ioctlsocket(s, FIONBIO, &nb);

        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = INADDR_ANY;
        bind(s, reinterpret_cast<const sockaddr*>(&local), sizeof(local));

        if (is_auto) {
            resolved_udp_ip_ = "255.255.255.255";
            resolved_udp_ip_be_ = INADDR_BROADCAST;
            discovery_pending_ = true;
        } else {
            addrinfo hints{};
            hints.ai_family = AF_INET;
            hints.ai_socktype = SOCK_DGRAM;
            addrinfo* res = nullptr;
            const std::string port_s = std::to_string(cfg_.udp_port);
            if (getaddrinfo(host.c_str(), port_s.c_str(), &hints, &res) != 0 || !res) {
                closesocket(s);
                err_out = "无法解析 ESP32 UDP 地址: " + host;
                return false;
            }
            const auto* sin = reinterpret_cast<const sockaddr_in*>(res->ai_addr);
            char ipbuf[64] = {};
            inet_ntop(AF_INET, &sin->sin_addr, ipbuf, sizeof(ipbuf));
            resolved_udp_ip_ = ipbuf;
            resolved_udp_ip_be_ = sin->sin_addr.s_addr;
            bool is_bcast = (resolved_udp_ip_be_ == INADDR_BROADCAST);
            if (!is_bcast) {
                for (const auto& nic : detail::enumerate_physical_ipv4_nics()) {
                    if (nic.broadcast_ip_be == resolved_udp_ip_be_) {
                        is_bcast = true;
                        break;
                    }
                }
            }
            discovery_pending_ = is_bcast;
            freeaddrinfo(res);
        }

        udp_sock_ = static_cast<std::uintptr_t>(s);
        const std::string tag = discovery_pending_ ? "DISC" : "LKVM";
        return wait_initial_pong_locked(tag, "", "ESP32-UDP", 40, err_out);
    }

    // USB-UART Serial transport (921600 baud, DTR=ON, RTS=OFF for TinyUSB CDC)
    std::string chosen_port;
    if (!cfg_.serial_port.empty()) {
        if (!normalize_com_port(cfg_.serial_port, chosen_port, &err_out)) return false;
    } else {
        for (const auto& p : enumerate_com_ports_detailed()) {
            if (p.esp32_preferred) { chosen_port = p.port; break; }
        }
        if (chosen_port.empty()) {
            err_out = "未检测到 ESP32 USB-UART 串口（请手动选择 COM 口）";
            return false;
        }
    }

    HANDLE h = detail::open_win32_serial_port(chosen_port, cfg_.serial_baudrate, /*rts_enable=*/false, 8192, 8192, &err_out);
    if (h == INVALID_HANDLE_VALUE) return false;

    COMMTIMEOUTS cto{MAXDWORD, 0, 0, 0, 200};
    SetCommTimeouts(h, &cto);
    serial_handle_ = h;
    return wait_initial_pong_locked("LKVM", chosen_port + "@" + std::to_string(cfg_.serial_baudrate), "ESP32-Serial", 20, err_out);
}

void Esp32HidDevice::close_transport_locked() noexcept {
    if (udp_sock_ != static_cast<std::uintptr_t>(kInvalidSock)) {
        closesocket(static_cast<SOCKET>(udp_sock_));
        udp_sock_ = static_cast<std::uintptr_t>(kInvalidSock);
    }
    if (serial_handle_ != nullptr) {
        HANDLE h = static_cast<HANDLE>(serial_handle_);
        PurgeComm(h, PURGE_RXABORT | PURGE_TXABORT);
        CloseHandle(h);
        serial_handle_ = nullptr;
    }
    inflight_pings_.clear();
    discovery_pending_ = false;
    resolved_udp_ip_be_ = 0;
    connected_.store(false, std::memory_order_release);
    usb_ready_.store(false, std::memory_order_release);
    supports_abs_mouse_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> qlk(q_mu_);
        purge_pending_inputs_locked();
    }
    {
        std::lock_guard<std::mutex> slk(state_mu_);
        firmware_version_.clear();
    }
    {
        std::lock_guard<std::mutex> plk(ping_mu_);
        abandoned_user_ping_seqs_.clear();
    }
    ping_cv_.notify_all();
}

bool Esp32HidDevice::write_frames_locked(const std::vector<std::vector<uint8_t>>& frames, std::string& err_out) {
    if (frames.empty()) return true;
    if (cfg_.use_udp) {
        SOCKET s = static_cast<SOCKET>(udp_sock_);
        if (s == INVALID_SOCKET) {
            err_out = "UDP socket 未打开";
            return false;
        }
        sockaddr_in dst{};
        dst.sin_family = AF_INET;
        dst.sin_port = htons(static_cast<u_short>(cfg_.udp_port));
        dst.sin_addr.s_addr = resolved_udp_ip_be_;

        const auto datagrams = esp32_chunk_udp_datagrams(frames, kEsp32MaxUdpDatagram);
        for (const auto& dg : datagrams) {
            const int rc = sendto(s, reinterpret_cast<const char*>(dg.data()),
                                  static_cast<int>(dg.size()), 0,
                                  reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
            if (rc == SOCKET_ERROR) {
                err_out = "UDP 发送失败 (WSA=" + std::to_string(WSAGetLastError()) + ")";
                return false;
            }
        }
    } else {
        HANDLE h = static_cast<HANDLE>(serial_handle_);
        if (!h || h == INVALID_HANDLE_VALUE) {
            err_out = "串口未打开";
            return false;
        }
        std::vector<uint8_t> merged;
        for (const auto& f : frames) merged.insert(merged.end(), f.begin(), f.end());
        size_t sent = 0;
        while (sent < merged.size()) {
            DWORD written = 0;
            if (!WriteFile(h, merged.data() + sent, static_cast<DWORD>(merged.size() - sent), &written, nullptr)) {
                err_out = "串口写入失败 (Win32=" + std::to_string(GetLastError()) + ")";
                return false;
            }
            if (written == 0) {
                err_out = "串口写入超时";
                return false;
            }
            sent += static_cast<size_t>(written);
        }
    }
    {
        std::lock_guard<std::mutex> slk(state_mu_);
        tx_frames_ += frames.size();
    }
    return true;
}

void Esp32HidDevice::poll_rx_locked(int wait_ms) {
    std::vector<Esp32Frame> parsed;
    if (cfg_.use_udp) {
        SOCKET s = static_cast<SOCKET>(udp_sock_);
        if (s == INVALID_SOCKET) return;
        if (wait_ms > 0) {
            fd_set rfds;
            FD_ZERO(&rfds);
            FD_SET(s, &rfds);
            timeval tv{};
            tv.tv_sec = wait_ms / 1000;
            tv.tv_usec = (wait_ms % 1000) * 1000;
            if (select(0, &rfds, nullptr, nullptr, &tv) <= 0) return;
        }
        uint8_t buf[1024];
        for (int iter = 0; iter < 128; ++iter) {
            sockaddr_in from{};
            int flen = sizeof(from);
            const int n = recvfrom(s, reinterpret_cast<char*>(buf), sizeof(buf), 0,
                                   reinterpret_cast<sockaddr*>(&from), &flen);
            if (n < 0) {
                if (WSAGetLastError() == WSAEMSGSIZE) continue;
                break;
            }
            if (n == 0) {
                continue; // Valid 0-byte UDP datagram; keep draining queued packets.
            }

            // Validate peer source port and IP (strictly reject spoofed packets once locked!)
            if (ntohs(from.sin_port) != static_cast<uint16_t>(cfg_.udp_port)) {
                continue;
            }
            if (!discovery_pending_) {
                if (from.sin_addr.s_addr != resolved_udp_ip_be_) {
                    continue;
                }
                // ESP32 UDP never splits frames across datagrams: parse each datagram in isolation
                // so a single truncated/corrupted packet can never desync subsequent PONG replies.
                Esp32FrameParser pkt_parser;
                pkt_parser.feed(buf, static_cast<size_t>(n), parsed);
            } else {
                // In discovery mode, parse each datagram in isolation and ONLY lock IP on valid RSP_PONG!
                Esp32FrameParser disc_parser;
                std::vector<Esp32Frame> disc_frames;
                disc_parser.feed(buf, static_cast<size_t>(n), disc_frames);
                bool valid_pong = false;
                for (const auto& df : disc_frames) {
                    if (df.op == kEsp32RspPong) {
                        const std::string ps(reinterpret_cast<const char*>(df.payload.data()), df.payload.size());
                        if (esp32_parse_pong_json(ps).valid_json || ps.empty()) {
                            valid_pong = true;
                            break;
                        }
                    }
                }
                if (valid_pong) {
                    char ipbuf[64] = {};
                    inet_ntop(AF_INET, &from.sin_addr, ipbuf, sizeof(ipbuf));
                    resolved_udp_ip_ = ipbuf;
                    resolved_udp_ip_be_ = from.sin_addr.s_addr;
                    discovery_pending_ = false;
                    for (auto& df : disc_frames) parsed.push_back(std::move(df));
                }
            }
        }
    } else {
        HANDLE h = static_cast<HANDLE>(serial_handle_);
        if (!h || h == INVALID_HANDLE_VALUE) return;
        if (wait_ms > 0) {
            Sleep(static_cast<DWORD>(std::min(wait_ms, 20)));
        }
        uint8_t buf[512];
        DWORD got = 0;
        for (int iter = 0; iter < 64 && !stop_requested_.load(std::memory_order_acquire); ++iter) {
            got = 0;
            if (!ReadFile(h, buf, sizeof(buf), &got, nullptr)) {
                const DWORD gle = GetLastError();
                if (gle == ERROR_OPERATION_ABORTED || gle == ERROR_GEN_FAILURE ||
                    gle == ERROR_ACCESS_DENIED || gle == ERROR_BAD_COMMAND ||
                    gle == ERROR_DEVICE_NOT_CONNECTED || gle == ERROR_INVALID_HANDLE ||
                    gle == ERROR_NO_SUCH_DEVICE || gle == ERROR_NOT_READY) {
                    set_last_error("ESP32 串口读取失败 (Win32=" + std::to_string(gle) + ")");
                    close_transport_locked();
                    return;
                }
                break;
            }
            if (got == 0) break;
            parser_.feed(buf, static_cast<size_t>(got), parsed);
            if (got < sizeof(buf)) break;
        }
    }
    for (const auto& f : parsed) {
        handle_rx_frame(f);
    }
}

void Esp32HidDevice::handle_rx_frame(const Esp32Frame& frame) {
    const double now = monotonic_now_sec();
    last_rx_mono_sec_ = now;

    if (frame.op == kEsp32RspPong || frame.op == kEsp32RspDiag || frame.op == kEsp32RspConfig) {
        std::string payload_str(reinterpret_cast<const char*>(frame.payload.data()), frame.payload.size());
        const Esp32PongInfo info = esp32_parse_pong_json(payload_str);
        if (info.has_usb_ready) {
            usb_ready_.store(info.usb_ready, std::memory_order_release);
        }
        if (info.has_abs_capability) {
            supports_abs_mouse_.store(info.supports_abs_mouse, std::memory_order_release);
        }
        if (!info.fw_version.empty()) {
            std::lock_guard<std::mutex> slk(state_mu_);
            firmware_version_ = info.fw_version;
        }
        if (frame.op == kEsp32RspPong) {
            // Expire any timed-out or caller-abandoned probes using each probe's exact caller deadline.
            while (!inflight_pings_.empty() &&
                   (now > inflight_pings_.front().deadline_sec ||
                    (inflight_pings_.front().is_user && is_user_ping_abandoned(inflight_pings_.front().seq)))) {
                inflight_pings_.pop_front();
            }
            // Never let an unacked/dropped background keepalive ("KA") steal the PONG of an active user ping().
            const bool has_active_user_ping = std::any_of(
                inflight_pings_.begin(), inflight_pings_.end(),
                [](const InflightPing& p) { return p.is_user; });
            if (has_active_user_ping) {
                while (!inflight_pings_.empty() && !inflight_pings_.front().is_user) {
                    inflight_pings_.pop_front();
                }
            }
            bool is_user = false;
            uint64_t matched_seq = 0;
            double rtt_ms = -1.0;
            if (!inflight_pings_.empty()) {
                const InflightPing top = inflight_pings_.front();
                inflight_pings_.pop_front();
                is_user = top.is_user;
                matched_seq = top.seq;
                const double rtt = std::round((now - top.sent_sec) * 100000.0) / 100.0;
                if (rtt >= 0.0 && rtt < 5000.0) {
                    rtt_ms = rtt;
                }
            }
            if (rtt_ms >= 0.0) {
                std::lock_guard<std::mutex> slk(state_mu_);
                last_rtt_ms_ = rtt_ms;
            }
            {
                std::lock_guard<std::mutex> plk(ping_mu_);
                ++any_pong_seq_;
                last_pong_json_ = payload_str;
                if (is_user && matched_seq > user_pong_seq_) {
                    last_user_pong_rtt_ms_ = rtt_ms;
                    user_pong_seq_ = matched_seq;
                }
            }
            if (is_user) {
                ping_cv_.notify_all();
            }
        }
    }
}

bool Esp32HidDevice::collect_pending_batch(std::vector<QueuedFrame>& out_frames, bool mouse_due, bool& drained_mouse_out) {
    out_frames.clear();
    drained_mouse_out = false;
    std::lock_guard<std::mutex> lk(q_mu_);

    // 1. Drain ordered discrete events FIRST (any prior mouse move was already flushed ahead of them!)
    while (!discrete_queue_.empty() && out_frames.size() < 64) {
        out_frames.push_back(std::move(discrete_queue_.front()));
        discrete_queue_.pop_front();
    }
    // 2. Append trailing coalesced mouse move only when mouse_due (preserves drag & click ordering!)
    if (mouse_due && out_frames.size() < 64) {
        if (has_pending_abs_) {
            out_frames.push_back(QueuedFrame{esp32_encode_mouse_abs(pending_abs_x_, pending_abs_y_), false, 0, 0.0});
            has_pending_abs_ = false;
            drained_mouse_out = true;
        }
        if (has_pending_rel_) {
            const int16_t dx = static_cast<int16_t>(std::clamp<int32_t>(pending_rel_dx_, -32768, 32767));
            const int16_t dy = static_cast<int16_t>(std::clamp<int32_t>(pending_rel_dy_, -32768, 32767));
            if (dx != 0 || dy != 0) {
                out_frames.push_back(QueuedFrame{esp32_encode_mouse_rel(dx, dy), false, 0, 0.0});
                drained_mouse_out = true;
            }
            has_pending_rel_ = false;
            pending_rel_dx_ = 0;
            pending_rel_dy_ = 0;
        }
    }
    return !out_frames.empty();
}

void Esp32HidDevice::worker_loop() {
    const double mouse_interval_sec = 1.0 / static_cast<double>(cfg_.mouse_poll_hz);
    constexpr double kKeepaliveIntervalSec = 2.5;
    constexpr double kKeepaliveTimeoutSec = 8.5;

    double backoff_sec = 0.5;
    double last_mouse_send = 0.0;

    while (!stop_requested_.load(std::memory_order_acquire)) {
        if (reconnect_requested_.exchange(false, std::memory_order_acq_rel) || !connected_.load(std::memory_order_acquire)) {
            close_transport_locked();
            std::string oerr;
            if (!open_transport_locked(oerr)) {
                set_last_error(oerr);
                std::unique_lock<std::mutex> lk(q_mu_);
                q_cv_.wait_for(lk, std::chrono::milliseconds(static_cast<int>(backoff_sec * 1000.0)), [&]() {
                    return stop_requested_.load(std::memory_order_acquire) ||
                           reconnect_requested_.load(std::memory_order_acquire);
                });
                backoff_sec = std::min(backoff_sec * 1.6, 5.0);
                continue;
            }
            backoff_sec = 0.5;
            HidMouseMode m{};
            {
                std::lock_guard<std::mutex> lk(q_mu_);
                // Purge any stale pre-reconnect inputs BEFORE opening the connected gate!
                purge_pending_inputs_locked();
                m = mouse_mode_;
                connected_.store(true, std::memory_order_release);
            }
            last_rx_mono_sec_ = monotonic_now_sec();
            last_ping_sent_sec_ = last_rx_mono_sec_;
            // Always send release_all + set_mouse_mode on connect/reconnect to prevent stuck keys!
            std::string werr;
            if (!write_frames_locked(
                    {esp32_encode_release_all(), esp32_encode_set_mouse_mode(m == HidMouseMode::Relative)}, werr)) {
                set_last_error(werr);
                close_transport_locked();
                continue;
            }
        }

        const double now = monotonic_now_sec();
        const bool mouse_due = (now - last_mouse_send) >= mouse_interval_sec;

        std::vector<QueuedFrame> batch;
        bool drained_mouse = false;
        if (collect_pending_batch(batch, mouse_due, drained_mouse)) {
            if (drained_mouse) last_mouse_send = now;
            std::vector<std::vector<uint8_t>> raw_frames;
            raw_frames.reserve(batch.size());
            std::vector<std::pair<uint64_t, double>> user_pings;
            const double pre_now = monotonic_now_sec();
            for (auto& qf : batch) {
                if (qf.is_user_ping) {
                    if (is_user_ping_abandoned(qf.user_ping_seq) ||
                        (qf.deadline_sec > 0.0 && pre_now >= qf.deadline_sec)) {
                        continue; // Caller already timed out before transmit
                    }
                    user_pings.emplace_back(qf.user_ping_seq, qf.deadline_sec);
                }
                raw_frames.push_back(std::move(qf.bytes));
            }
            if (!raw_frames.empty()) {
                std::string werr;
                if (!write_frames_locked(raw_frames, werr)) {
                    set_last_error(werr);
                    close_transport_locked();
                    continue;
                }
            }
            const double sent_now = monotonic_now_sec();
            if (!user_pings.empty()) {
                // Purge expired/abandoned probes and any unacked prior keepalive entries before queuing user ping.
                while (!inflight_pings_.empty() &&
                       (sent_now > inflight_pings_.front().deadline_sec ||
                        !inflight_pings_.front().is_user ||
                        (inflight_pings_.front().is_user && is_user_ping_abandoned(inflight_pings_.front().seq)))) {
                    inflight_pings_.pop_front();
                }
                for (const auto& [pseq, caller_dl] : user_pings) {
                    if (inflight_pings_.size() >= 16) inflight_pings_.pop_front();
                    const double dl = (caller_dl > 0.0) ? caller_dl : (sent_now + 0.60);
                    inflight_pings_.push_back(InflightPing{true, pseq, sent_now, dl});
                }
                last_ping_sent_sec_ = sent_now;
            }
        }

        if ((now - last_ping_sent_sec_) >= kKeepaliveIntervalSec) {
            last_ping_sent_sec_ = now;
            std::string werr;
            if (!write_frames_locked({esp32_encode_ping("KA")}, werr)) {
                set_last_error(werr);
                close_transport_locked();
                continue;
            }
            const double ka_sent = monotonic_now_sec();
            while (!inflight_pings_.empty() && ka_sent > inflight_pings_.front().deadline_sec) {
                inflight_pings_.pop_front();
            }
            if (inflight_pings_.size() >= 16) inflight_pings_.pop_front();
            inflight_pings_.push_back(InflightPing{false, 0, ka_sent, ka_sent + 0.50});
        }

        poll_rx_locked(0);

        if ((monotonic_now_sec() - last_rx_mono_sec_) > kKeepaliveTimeoutSec) {
            set_last_error("ESP32 心跳超时，正在自动重连");
            close_transport_locked();
            continue;
        }

        std::unique_lock<std::mutex> lk(q_mu_);
        q_cv_.wait_for(lk, std::chrono::milliseconds(4), [&]() {
            return stop_requested_.load(std::memory_order_acquire) ||
                   reconnect_requested_.load(std::memory_order_acquire) ||
                   !discrete_queue_.empty() ||
                   ((has_pending_abs_ || has_pending_rel_) &&
                    (monotonic_now_sec() - last_mouse_send) >= mouse_interval_sec);
        });
    }

    if (connected_.load(std::memory_order_acquire)) {
        std::string ignored;
        write_frames_locked({esp32_encode_release_all()}, ignored);
    }
    close_transport_locked();
}

} // namespace lkvm::hid
