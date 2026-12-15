#include "lkvm/gateway/control_gateway.hpp"
#include "lkvm/hid/keymap.hpp"
#include "lkvm/net_win_util.hpp"
#include "lkvm/shm/frame_shm_writer.hpp"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <limits>
#include <set>

namespace lkvm::gateway {

namespace {

using json = nlohmann::json;

std::string safe_dump(const json& j) {
    return j.dump(-1, ' ', false, json::error_handler_t::replace);
}

bool is_loopback_host(const std::string& host) {
    std::string low;
    for (unsigned char c : host) {
        if (!std::isspace(c)) low.push_back(static_cast<char>(std::tolower(c)));
    }
    return low.empty() || low == "127.0.0.1" || low == "localhost";
}

constexpr int kMaxJsonNestingDepth = 16;
constexpr double kMaxTcpMacroBudgetMs = 5000.0;
constexpr double kMaxUdpMacroBudgetMs = 250.0;
constexpr int kMaxTcpTimedSteps = 512;
constexpr int kMaxUdpTimedSteps = 32;
constexpr double kMinBilledSleepMs = 1.0;

inline double bill_sleep_ms(double ms) noexcept {
    return (ms > 0.0) ? std::max(ms, kMinBilledSleepMs) : 0.0;
}

inline int count_sleep_step(double ms) noexcept {
    return (ms > 0.0) ? 1 : 0;
}

// Pre-parse JSON depth check prevents pre-auth stack overflow in recursive nlohmann copy/dump.
bool validate_json_max_depth(std::string_view sv, int max_depth = kMaxJsonNestingDepth) noexcept {
    int depth = 0;
    bool in_str = false;
    bool esc = false;
    for (char ch : sv) {
        if (in_str) {
            if (esc) esc = false;
            else if (ch == '\\') esc = true;
            else if (ch == '"') in_str = false;
            continue;
        }
        if (ch == '"') {
            in_str = true;
        } else if (ch == '{' || ch == '[') {
            if (++depth > max_depth) return false;
        } else if (ch == '}' || ch == ']') {
            // Unbalanced closing token is a syntax error, not a nesting overflow;
            // let nlohmann::json::parse reject it immediately with "invalid_json".
            if (--depth < 0) return true;
        }
    }
    return true;
}

bool constant_time_eq(const std::string& a, const std::string& b) noexcept {
    const size_t max_len = std::max(a.size(), b.size());
    unsigned char diff = (a.size() == b.size()) ? 0u : 1u;
    for (size_t i = 0; i < max_len; ++i) {
        const unsigned char ca = (i < a.size()) ? static_cast<unsigned char>(a[i]) : 0u;
        const unsigned char cb = (i < b.size()) ? static_cast<unsigned char>(b[i]) : 0u;
        diff |= static_cast<unsigned char>(ca ^ cb);
    }
    return diff == 0;
}

bool looks_like_http_smuggling(const std::string& line) noexcept {
    size_t i = 0;
    while (i < line.size() && std::isspace(static_cast<unsigned char>(line[i]))) ++i;
    if (i >= line.size()) return false;
    const std::string_view sv(line.data() + i, line.size() - i);

    auto starts_icase = [&](const char* prefix) noexcept -> bool {
        const size_t n = std::strlen(prefix);
        if (sv.size() < n) return false;
        for (size_t k = 0; k < n; ++k) {
            const auto a = static_cast<unsigned char>(sv[k]);
            const auto b = static_cast<unsigned char>(prefix[k]);
            if (std::tolower(a) != std::tolower(b)) return false;
        }
        return true;
    };

    static constexpr const char* kHttpPrefixes[] = {
        "GET ", "POST ", "PUT ", "DELETE ", "HEAD ", "OPTIONS ", "PATCH ", "CONNECT ", "TRACE ",
        "Host:", "Origin:", "Referer:", "User-Agent:", "Content-Length:", "Content-Type:",
        "Sec-Fetch-", "Cookie:", "Authorization:", "HTTP/",
    };
    for (const char* p : kHttpPrefixes) {
        if (starts_icase(p)) return true;
    }
    return false;
}

// Strict type-safe JSON field accessors (NEVER throw nlohmann::type_error or invoke float->int UB)
bool json_bool(const json& obj, const char* key, bool def_val) noexcept {
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_boolean()) return def_val;
    return it->get<bool>();
}

double json_double(const json& obj, const char* key, double def_val) noexcept {
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_number()) return def_val;
    const double v = it->get<double>();
    return std::isfinite(v) ? v : def_val;
}

int json_int_clamped(const json& obj, const char* key, int def_val, int min_v, int max_v) noexcept {
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_number()) return def_val;
    // Check unsigned BEFORE is_number_integer() because nlohmann::json::is_number_integer()
    // returns true for number_unsigned (which would wrap values >= 2^63 to negative int64_t).
    if (it->is_number_unsigned()) {
        const uint64_t v = it->get<uint64_t>();
        if (max_v <= 0) return std::clamp(0, min_v, max_v);
        if (v > static_cast<uint64_t>(max_v)) return max_v;
        return std::max(min_v, static_cast<int>(v));
    }
    if (it->is_number_integer()) {
        const int64_t v = it->get<int64_t>();
        return static_cast<int>(std::clamp<int64_t>(v, min_v, max_v));
    }
    const double d = it->get<double>();
    if (!std::isfinite(d)) return def_val;
    const double clamped = std::clamp(std::trunc(d), static_cast<double>(min_v), static_cast<double>(max_v));
    return static_cast<int>(clamped);
}

std::string json_string(const json& obj, const char* key, const std::string& def_val, size_t max_len = 256) {
    const auto it = obj.find(key);
    if (it == obj.end() || !it->is_string()) return def_val;
    std::string s = it->get<std::string>();
    if (s.size() > max_len) s.resize(max_len);
    return s;
}

double clamp_ms(const json& obj, const char* key, double def_ms, double max_ms) noexcept {
    const double v = json_double(obj, key, def_ms);
    if (!std::isfinite(v)) return def_ms;
    return std::clamp(v, 0.0, max_ms);
}

std::string resolve_key_from_json(const json& obj) {
    std::optional<std::string> code;
    std::optional<int> vk;
    std::optional<int> scan;
    bool ext = false;
    std::optional<std::string> key;

    if (const auto it = obj.find("code"); it != obj.end() && it->is_string()) code = it->get<std::string>();
    if (const auto it = obj.find("vk"); it != obj.end() && it->is_number_integer()) {
        vk = json_int_clamped(obj, "vk", 0, 0, 0xFFFF);
    }
    if (const auto it = obj.find("scan"); it != obj.end() && it->is_number_integer()) {
        scan = json_int_clamped(obj, "scan", 0, 0, 0xFFFF);
    }
    ext = json_bool(obj, "extended", false);
    if (const auto it = obj.find("key"); it != obj.end() && it->is_string()) key = it->get<std::string>();

    return hid::resolve_web_code_args(code, vk, scan, ext, key);
}

bool send_all_tcp(SOCKET s, const std::string& data) noexcept {
    size_t sent = 0;
    while (sent < data.size()) {
        const int n = send(s, data.data() + sent, static_cast<int>(data.size() - sent), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

bool wait_socket_readable(SOCKET s, int timeout_ms) noexcept {
    if (s == INVALID_SOCKET) return false;
    fd_set rfds;
    FD_ZERO(&rfds);
    FD_SET(s, &rfds);
    timeval tv{};
    tv.tv_sec = timeout_ms / 1000;
    tv.tv_usec = (timeout_ms % 1000) * 1000;
    return select(0, &rfds, nullptr, nullptr, &tv) > 0 && FD_ISSET(s, &rfds);
}

enum class TcpPeerState : uint8_t { Alive, PeerEof, PeerError };

TcpPeerState probe_tcp_peer_state(SOCKET s) noexcept {
    if (s == INVALID_SOCKET) return TcpPeerState::Alive;
    fd_set rfds, efds;
    FD_ZERO(&rfds);
    FD_ZERO(&efds);
    FD_SET(s, &rfds);
    FD_SET(s, &efds);
    timeval tv{0, 0};
    const int sel = select(0, &rfds, nullptr, &efds, &tv);
    if (sel <= 0) return TcpPeerState::Alive;
    if (FD_ISSET(s, &efds)) return TcpPeerState::PeerError;
    if (FD_ISSET(s, &rfds)) {
        char b = 0;
        const int pn = recv(s, &b, 1, MSG_PEEK);
        if (pn == 0) return TcpPeerState::PeerEof;
        if (pn == SOCKET_ERROR) {
            const int werr = WSAGetLastError();
            if (werr != WSAEWOULDBLOCK) return TcpPeerState::PeerError;
        }
    }
    return TcpPeerState::Alive;
}

} // namespace

struct LocalControlGateway::ClientSession {
    uint64_t session_id = 0; // Non-zero for TCP sessions; 0 for stateless UDP
    std::uintptr_t client_sock = static_cast<std::uintptr_t>(INVALID_SOCKET);
    bool authed = false;
    bool authed_via_token = false; // True only when a non-empty token was configured & verified
    bool saw_valid_json = false;
    bool script_bridge_active = false;
    bool p2_was_active = false; // True while session expects P2 lease (detects watchdog expiry)
    bool has_buffered_lines = false;
    bool cur_suppress_reply = false;
    bool peer_eof_seen = false;
    std::chrono::steady_clock::time_point peer_eof_deadline{};
    std::set<std::string> held_keys;
    std::set<uint8_t> held_buttons;
    std::atomic<bool> closed{false};
};

struct LocalControlGateway::ClientRecord {
    std::uintptr_t sock = static_cast<std::uintptr_t>(INVALID_SOCKET);
    std::atomic<bool> done{false};
    std::thread thr;
};

LocalControlGateway::LocalControlGateway(std::shared_ptr<hid::HidArbiter> arbiter)
    : arbiter_(std::move(arbiter)) {
    detail::ensure_wsa();
    tcp_listen_sock_ = static_cast<std::uintptr_t>(INVALID_SOCKET);
    udp_sock_ = static_cast<std::uintptr_t>(INVALID_SOCKET);
}

LocalControlGateway::~LocalControlGateway() {
    stop();
}

void LocalControlGateway::set_status_provider(StatusProvider fn) {
    std::lock_guard<std::mutex> lk(cb_mu_);
    status_provider_ = std::move(fn);
}

void LocalControlGateway::set_frame_size_provider(FrameSizeProvider fn) {
    std::lock_guard<std::mutex> lk(cb_mu_);
    frame_size_provider_ = std::move(fn);
}

void LocalControlGateway::set_passthrough_handler(PassthroughHandler fn) {
    std::lock_guard<std::mutex> lk(cb_mu_);
    passthrough_handler_ = std::move(fn);
}

void LocalControlGateway::set_mouse_mode_handler(MouseModeHandler fn) {
    std::lock_guard<std::mutex> lk(cb_mu_);
    mouse_mode_handler_ = std::move(fn);
}

GatewayConfig LocalControlGateway::config_snapshot() const {
    std::lock_guard<std::mutex> lk(state_mu_);
    return cfg_;
}

void LocalControlGateway::reap_finished_clients() {
    std::vector<std::shared_ptr<ClientRecord>> finished;
    {
        std::lock_guard<std::mutex> lk(clients_mu_);
        for (auto it = active_clients_.begin(); it != active_clients_.end();) {
            if ((*it)->done.load(std::memory_order_acquire)) {
                finished.push_back(std::move(*it));
                it = active_clients_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& rec : finished) {
        if (rec->thr.joinable()) {
            rec->thr.join();
        }
    }
}

bool LocalControlGateway::start(const GatewayConfig& cfg, std::string* err_out) {
    std::lock_guard<std::mutex> life_lk(lifecycle_mu_);
    stop_locked();

    auto fail_start = [&](const std::string& err, SOCKET s1 = INVALID_SOCKET, SOCKET s2 = INVALID_SOCKET) {
        if (s1 != INVALID_SOCKET) closesocket(s1);
        if (s2 != INVALID_SOCKET) closesocket(s2);
        std::lock_guard<std::mutex> lk(state_mu_);
        state_ = "error";
        last_error_ = err;
        if (err_out) *err_out = err;
        return false;
    };

    if (!is_loopback_host(cfg.host)) {
        return fail_start("控制网关仅允许绑定本地回环地址 (127.0.0.1 / localhost)，已拒绝: " + cfg.host);
    }

    GatewayConfig norm = cfg;
    norm.host = "127.0.0.1";
    norm.port = std::clamp(cfg.port > 0 ? cfg.port : kDefaultGatewayPort, 1, 65535);
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        cfg_ = norm;
    }
    if (arbiter_) arbiter_->set_human_priority(norm.human_priority);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(norm.port));
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    // Bind TCP & UDP listeners on 127.0.0.1 with SO_EXCLUSIVEADDRUSE (NEVER SO_REUSEADDR)
    BOOL excl = TRUE;
    SOCKET ts = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (ts == INVALID_SOCKET) {
        return fail_start("创建网关 TCP socket 失败 (WSA=" + std::to_string(WSAGetLastError()) + ")");
    }
    setsockopt(ts, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
    if (bind(ts, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR || listen(ts, 16) == SOCKET_ERROR) {
        return fail_start("监听 127.0.0.1:" + std::to_string(norm.port) +
                          " (TCP) 失败，端口可能已被其他程序占用 (WSA=" + std::to_string(WSAGetLastError()) + ")", ts);
    }

    SOCKET us = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (us == INVALID_SOCKET) {
        return fail_start("创建网关 UDP socket 失败 (WSA=" + std::to_string(WSAGetLastError()) + ")", ts);
    }
    setsockopt(us, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&excl), sizeof(excl));
    if (bind(us, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) == SOCKET_ERROR) {
        return fail_start("监听 127.0.0.1:" + std::to_string(norm.port) +
                          " (UDP) 失败 (WSA=" + std::to_string(WSAGetLastError()) + ")", us, ts);
    }

    tcp_listen_sock_ = static_cast<std::uintptr_t>(ts);
    udp_sock_ = static_cast<std::uintptr_t>(us);
    stop_requested_.store(false, std::memory_order_release);
    running_.store(true, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        state_ = "listening";
        last_error_.clear();
    }

    tcp_thread_ = std::thread(&LocalControlGateway::tcp_accept_loop, this);
    udp_thread_ = std::thread(&LocalControlGateway::udp_recv_loop, this);
    watchdog_thread_ = std::thread(&LocalControlGateway::p2_watchdog_loop, this);
    return true;
}

void LocalControlGateway::stop() {
    std::lock_guard<std::mutex> life_lk(lifecycle_mu_);
    stop_locked();
}

void LocalControlGateway::stop_locked() {
    {
        std::lock_guard<std::mutex> lk(p2_mu_);
        stop_requested_.store(true, std::memory_order_release);
        running_.store(false, std::memory_order_release);
    }
    p2_cv_.notify_all();

    // Signal active client sockets via shutdown(SD_BOTH) ONLY; each client thread solely owns
    // closesocket() of its own handle to eliminate double-close / HANDLE-reuse races!
    {
        std::lock_guard<std::mutex> lk(clients_mu_);
        for (const auto& rec : active_clients_) {
            if (!rec->done.load(std::memory_order_acquire) &&
                rec->sock != static_cast<std::uintptr_t>(INVALID_SOCKET)) {
                shutdown(static_cast<SOCKET>(rec->sock), SD_BOTH);
            }
        }
    }

    // tcp_accept_loop and udp_recv_loop poll via select(50ms), so join BEFORE closing listener/UDP sockets!
    if (tcp_thread_.joinable()) tcp_thread_.join();
    if (udp_thread_.joinable()) udp_thread_.join();
    if (watchdog_thread_.joinable()) watchdog_thread_.join();

    if (tcp_listen_sock_ != static_cast<std::uintptr_t>(INVALID_SOCKET)) {
        closesocket(static_cast<SOCKET>(tcp_listen_sock_));
        tcp_listen_sock_ = static_cast<std::uintptr_t>(INVALID_SOCKET);
    }
    if (udp_sock_ != static_cast<std::uintptr_t>(INVALID_SOCKET)) {
        closesocket(static_cast<SOCKET>(udp_sock_));
        udp_sock_ = static_cast<std::uintptr_t>(INVALID_SOCKET);
    }

    std::vector<std::shared_ptr<ClientRecord>> to_join;
    {
        std::lock_guard<std::mutex> lk(clients_mu_);
        to_join.swap(active_clients_);
    }
    for (auto& rec : to_join) {
        if (rec->thr.joinable()) rec->thr.join();
    }

    // Revoke any dangling P2 lease on gateway shutdown
    bool had_p2 = false;
    {
        std::lock_guard<std::mutex> lk(p2_mu_);
        had_p2 = (p2_owner_id_ != 0);
        p2_owner_id_ = 0;
        p2_label_.clear();
        p2_phase_.clear();
    }
    if (had_p2 && arbiter_) {
        arbiter_->set_takeover_active(false);
    }

    tcp_client_count_.store(0, std::memory_order_release);
    std::lock_guard<std::mutex> lk(state_mu_);
    state_ = "stopped";
}

GatewayRuntimeStatus LocalControlGateway::status() const {
    GatewayRuntimeStatus s{};
    s.running = running_.load(std::memory_order_acquire);
    s.tcp_clients = tcp_client_count_.load(std::memory_order_relaxed);
    s.total_requests = total_requests_.load(std::memory_order_relaxed);
    {
        std::lock_guard<std::mutex> lk(state_mu_);
        s.host = cfg_.host;
        s.port = cfg_.port;
        s.state = state_;
        s.last_error = last_error_;
    }
    {
        std::lock_guard<std::mutex> lk(p2_mu_);
        const bool live_p2 = (p2_owner_id_ != 0) &&
                             (!arbiter_ || (!arbiter_->emergency_stopped() && arbiter_->takeover_active()));
        s.p2_lease_active = live_p2;
        s.p2_ttl_ms = live_p2 ? p2_ttl_ms_ : 0;
        s.p2_label = live_p2 ? p2_label_ : std::string{};
    }
    return s;
}

void LocalControlGateway::purge_stale_p2_lease_locked() {
    // Caller MUST hold p2_mu_. Enforces invariant (p2_owner_id_ != 0 => arbiter_->takeover_active() && !emergency_stopped()).
    if (p2_owner_id_ == 0 || !arbiter_) return;
    if (arbiter_->emergency_stopped()) {
        p2_owner_id_ = 0;
        p2_label_.clear();
        p2_phase_.clear();
        (void)arbiter_->set_takeover_active(false, /*restore_mode=*/false);
    } else if (!arbiter_->takeover_active()) {
        p2_owner_id_ = 0;
        p2_label_.clear();
        p2_phase_.clear();
    }
}

bool LocalControlGateway::is_p2_owner_and_touch(ClientSession& session, bool refresh_activity) {
    if (session.session_id == 0) return false;
    // Strict lock order: p2_mu_ -> arbiter_(op_mu_ -> mu_). HidArbiter NEVER acquires p2_mu_.
    std::lock_guard<std::mutex> lk(p2_mu_);
    purge_stale_p2_lease_locked();
    if (p2_owner_id_ == session.session_id) {
        if (refresh_activity) {
            p2_last_activity_ = std::chrono::steady_clock::now();
        }
        return true;
    }
    return false;
}

bool LocalControlGateway::resolve_caller_for_step(ClientSession& session,
                                                  hid::ArbiterCaller& caller_out,
                                                  std::string& fail_code,
                                                  std::string& fail_err) {
    const bool owns_p2 = is_p2_owner_and_touch(session, /*refresh_activity=*/true);
    if (!owns_p2 && session.p2_was_active) {
        // Hardware inputs were already released on P2 lease expiry or F7 e-stop.
        session.held_keys.clear();
        session.held_buttons.clear();
        if (arbiter_ && arbiter_->emergency_stopped()) {
            fail_code = "emergency_stopped";
            fail_err = "F7 全局急停已触发";
        } else {
            fail_code = "not_active";
            fail_err = "自动接管租约已超时释放，请重新 start";
        }
        return false;
    }
    caller_out = owns_p2 ? hid::ArbiterCaller::Takeover : hid::ArbiterCaller::Gateway;
    return true;
}

void LocalControlGateway::revoke_p2_lease_if_owner(uint64_t session_id, bool sync_arbiter) {
    if (session_id == 0) return;
    // Keep p2_mu_ held across arbiter_->set_takeover_active(false) so another session's start()
    // cannot interleave and have its freshly acquired takeover_active_ cleared by a delayed revoke!
    std::lock_guard<std::mutex> lk(p2_mu_);
    if (p2_owner_id_ == session_id) {
        p2_owner_id_ = 0;
        p2_label_.clear();
        p2_phase_.clear();
        if (sync_arbiter && arbiter_) {
            (void)arbiter_->set_takeover_active(false);
        }
    }
}

void LocalControlGateway::p2_watchdog_loop() {
    try {
        while (!stop_requested_.load(std::memory_order_acquire)) {
            {
                std::unique_lock<std::mutex> lk(p2_mu_);
                p2_cv_.wait_for(lk, std::chrono::milliseconds(50), [&]() {
                    return stop_requested_.load(std::memory_order_acquire);
                });
                if (stop_requested_.load(std::memory_order_acquire)) break;

                purge_stale_p2_lease_locked();
                if (p2_owner_id_ != 0) {
                    const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - p2_last_activity_).count();
                    if (elapsed_ms > p2_ttl_ms_) {
                        p2_owner_id_ = 0;
                        p2_label_.clear();
                        p2_phase_.clear();
                        if (arbiter_) {
                            (void)arbiter_->set_takeover_active(false, /*restore_mode=*/true);
                        }
                    }
                }
            }
        }
    } catch (...) {
    }
}

bool LocalControlGateway::sleep_interruptible_ms(double ms,
                                                 ClientSession& session,
                                                 std::chrono::steady_clock::time_point request_deadline,
                                                 std::string* abort_code_out,
                                                 std::string* abort_err_out) const {
    auto set_abort = [&](const char* code, const char* err) noexcept {
        if (abort_code_out) *abort_code_out = code;
        if (abort_err_out) *abort_err_out = err;
    };

    if (ms <= 0.0) return true;
    const auto now = std::chrono::steady_clock::now();
    if (now >= request_deadline) {
        set_abort("macro_timeout", "单次请求执行时间超出安全上限");
        return false;
    }

    const SOCKET cs = static_cast<SOCKET>(session.client_sock);
    auto check_aborted = [&](std::chrono::steady_clock::time_point cur_tp) noexcept -> bool {
        if (stop_requested_.load(std::memory_order_acquire)) {
            set_abort("gateway_stopped", "控制网关已停止");
            return true;
        }
        if (session.closed.load(std::memory_order_acquire)) {
            set_abort("client_disconnected", "客户端连接已关闭");
            return true;
        }
        if (arbiter_ && arbiter_->emergency_stopped()) {
            set_abort("emergency_stopped", "F7 全局急停已触发");
            return true;
        }
        if (cs != INVALID_SOCKET) {
            const TcpPeerState pst = probe_tcp_peer_state(cs);
            if (pst == TcpPeerState::PeerError) {
                session.closed.store(true, std::memory_order_release);
                set_abort("client_disconnected", "客户端连接异常断开");
                return true;
            }
            if (pst == TcpPeerState::PeerEof) {
                if (!session.peer_eof_seen) {
                    session.peer_eof_seen = true;
                    // Allow short half-closed (shutdown(SD_SEND)) pipelined macros to complete,
                    // while bounding fire-and-forget closesocket() sleepers to <= 150 ms total.
                    session.peer_eof_deadline = cur_tp + std::chrono::milliseconds(150);
                }
                if ((session.cur_suppress_reply && !session.has_buffered_lines) ||
                    cur_tp >= session.peer_eof_deadline) {
                    session.closed.store(true, std::memory_order_release);
                    set_abort("client_disconnected", "客户端已关闭连接");
                    return true;
                }
            }
        }
        return false;
    };

    if (check_aborted(now)) return false;
    // Never call OS sleep_for(1ms) for sub-millisecond requests (prevents Windows 1-15.6ms timer amplification).
    if (ms < 1.0) {
        if (std::chrono::steady_clock::now() >= request_deadline) {
            set_abort("macro_timeout", "单次请求执行时间超出安全上限");
            return false;
        }
        return true;
    }

    const auto req_target = now + std::chrono::microseconds(static_cast<int64_t>(ms * 1000.0));
    auto target = std::min(req_target, request_deadline);
    auto cur = now;
    while (cur < target) {
        if (check_aborted(cur)) return false;
        if (session.peer_eof_seen && session.peer_eof_deadline < target) {
            target = session.peer_eof_deadline;
        }
        if (cur >= target) break;
        const int64_t rem_ms = std::chrono::duration_cast<std::chrono::milliseconds>(target - cur).count();
        if (rem_ms <= 0) {
            // Only skip a sub-millisecond remainder when finishing the requested duration itself;
            // if truncated by peer_eof_deadline or request_deadline, step past the deadline deterministically.
            if (target == req_target) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(std::clamp<int64_t>(rem_ms, 1, 10)));
        }
        cur = std::chrono::steady_clock::now();
        if (cur >= request_deadline && req_target > request_deadline) {
            set_abort("macro_timeout", "单次请求执行时间超出安全上限");
            return false;
        }
    }
    const auto fin = std::chrono::steady_clock::now();
    if (check_aborted(fin)) return false;
    if (session.peer_eof_seen && req_target > session.peer_eof_deadline) {
        session.closed.store(true, std::memory_order_release);
        set_abort("client_disconnected", "客户端已关闭连接");
        return false;
    }
    if (req_target > request_deadline) {
        set_abort("macro_timeout", "单次请求执行时间超出安全上限");
        return false;
    }
    return true;
}

void LocalControlGateway::cleanup_session_held_inputs(ClientSession& session) {
    // Hold p2_mu_ across P2 ownership verification + held-key release + lease revocation
    // (strict acyclic lock order: p2_mu_ -> arbiter::op_mu_ -> arbiter::mu_) so a newly
    // started P2 session cannot interleave between ownership check and key release.
    if (session.session_id != 0) {
        std::lock_guard<std::mutex> lk(p2_mu_);
        purge_stale_p2_lease_locked();
        const bool owns_p2 = (p2_owner_id_ == session.session_id);
        // If this session's P2 lease already expired/stopped, HidArbiter already issued release_all();
        // do NOT emit stale Gateway-tier releases that could interfere with another active P3 client.
        const bool p2_expired = (!owns_p2 && session.p2_was_active);
        if (arbiter_ && !p2_expired) {
            const auto caller = owns_p2 ? hid::ArbiterCaller::Takeover : hid::ArbiterCaller::Gateway;
            for (const auto& code : session.held_keys) {
                (void)arbiter_->send_key_web(caller, code, false, /*force=*/false);
            }
            for (uint8_t mask : session.held_buttons) {
                (void)arbiter_->send_mouse_button(caller, mask, false, /*force=*/false);
            }
        }
        if (owns_p2) {
            p2_owner_id_ = 0;
            p2_label_.clear();
            p2_phase_.clear();
            if (arbiter_) {
                (void)arbiter_->set_takeover_active(false);
            }
        }
    } else if (arbiter_) {
        for (const auto& code : session.held_keys) {
            (void)arbiter_->send_key_web(hid::ArbiterCaller::Gateway, code, false, /*force=*/false);
        }
        for (uint8_t mask : session.held_buttons) {
            (void)arbiter_->send_mouse_button(hid::ArbiterCaller::Gateway, mask, false, /*force=*/false);
        }
    }
    session.held_keys.clear();
    session.held_buttons.clear();
    session.script_bridge_active = false;
    session.p2_was_active = false;
}

void LocalControlGateway::tcp_accept_loop() {
    try {
        SOCKET ls = static_cast<SOCKET>(tcp_listen_sock_);
        while (!stop_requested_.load(std::memory_order_acquire)) {
            reap_finished_clients();
            if (!wait_socket_readable(ls, 50)) {
                continue;
            }
            if (stop_requested_.load(std::memory_order_acquire)) break;

            sockaddr_in peer{};
            int plen = sizeof(peer);
            SOCKET cs = accept(ls, reinterpret_cast<sockaddr*>(&peer), &plen);
            if (cs == INVALID_SOCKET) {
                if (stop_requested_.load(std::memory_order_acquire)) break;
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                continue;
            }

            BOOL nodelay = TRUE;
            setsockopt(cs, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
            DWORD rcv_to = 500;
            setsockopt(cs, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rcv_to), sizeof(rcv_to));
            DWORD snd_to = 1000;
            setsockopt(cs, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&snd_to), sizeof(snd_to));

            reap_finished_clients();
            bool rejected_busy = false;
            {
                std::lock_guard<std::mutex> lk(clients_mu_);
                if (stop_requested_.load(std::memory_order_acquire)) {
                    closesocket(cs);
                    break;
                }
                int live_count = 0;
                for (const auto& c : active_clients_) {
                    if (!c->done.load(std::memory_order_acquire)) ++live_count;
                }
                if (live_count >= kMaxGatewayTcpClients) {
                    rejected_busy = true;
                } else {
                    auto rec = std::make_shared<ClientRecord>();
                    rec->sock = static_cast<std::uintptr_t>(cs);
                    rec->thr = std::thread(&LocalControlGateway::handle_tcp_client, this, rec);
                    active_clients_.push_back(std::move(rec));
                }
            }
            if (rejected_busy) {
                const std::string busy = safe_dump(json{
                    {"ok", false},
                    {"code", "too_many_clients"},
                    {"error", "客户端连接数已达上限 (" + std::to_string(kMaxGatewayTcpClients) + ")"}
                }) + "\n";
                (void)send_all_tcp(cs, busy);
                shutdown(cs, SD_BOTH);
                closesocket(cs);
                continue;
            }
        }
    } catch (...) {
    }
}

void LocalControlGateway::handle_tcp_client(std::shared_ptr<ClientRecord> rec) {
    SOCKET cs = static_cast<SOCKET>(rec->sock);
    tcp_client_count_.fetch_add(1, std::memory_order_relaxed);
    ClientSession session{};
    session.session_id = next_session_id_.fetch_add(1, std::memory_order_relaxed);
    session.client_sock = static_cast<std::uintptr_t>(cs);
    const GatewayConfig cfg_snap = config_snapshot();
    session.authed = cfg_snap.token.empty();
    session.authed_via_token = false;

    try {
        std::string rx_buf;
        rx_buf.reserve(4096);
        char chunk[4096];
        const auto unauth_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);

        while (!stop_requested_.load(std::memory_order_acquire)) {
            const int n = recv(cs, chunk, sizeof(chunk), 0);
            if (n == 0) break;
            if (n < 0) {
                const int err = WSAGetLastError();
                if (err == WSAETIMEDOUT) {
                    if ((!session.saw_valid_json || !session.authed) &&
                        std::chrono::steady_clock::now() >= unauth_deadline) {
                        break;
                    }
                    continue;
                }
                break;
            }
            if ((!session.saw_valid_json || !session.authed) &&
                std::chrono::steady_clock::now() >= unauth_deadline) {
                break;
            }
            rx_buf.append(chunk, static_cast<size_t>(n));
            if (rx_buf.size() > kMaxGatewayLineBytes * 2) {
                const std::string err_reply = safe_dump(json{
                    {"ok", false}, {"code", "line_too_long"}, {"error", "单行 JSON 超过 64 KiB 上限"}
                }) + "\n";
                (void)send_all_tcp(cs, err_reply);
                break;
            }

            size_t pos = 0;
            size_t nl = 0;
            bool should_close = false;
            while (!stop_requested_.load(std::memory_order_acquire) &&
                   !session.closed.load(std::memory_order_acquire) &&
                   (nl = rx_buf.find('\n', pos)) != std::string::npos) {
                std::string line = rx_buf.substr(pos, nl - pos);
                pos = nl + 1;
                if (!line.empty() && line.back() == '\r') line.pop_back();
                if (line.empty()) continue;

                // Cross-protocol HTTP / browser fetch() smuggling defense: drop immediately!
                if (looks_like_http_smuggling(line)) {
                    should_close = true;
                    break;
                }
                if (!session.saw_valid_json) {
                    size_t first_nb = 0;
                    while (first_nb < line.size() && std::isspace(static_cast<unsigned char>(line[first_nb]))) {
                        ++first_nb;
                    }
                    if (first_nb < line.size() && line[first_nb] != '{') {
                        const std::string err_reply = safe_dump(json{
                            {"ok", false}, {"code", "invalid_json"}, {"error", "请求必须是 JSON 对象"}
                        }) + "\n";
                        (void)send_all_tcp(cs, err_reply);
                        should_close = true;
                        break;
                    }
                }

                if (line.size() > kMaxGatewayLineBytes) {
                    const std::string err_reply = safe_dump(json{
                        {"ok", false}, {"code", "line_too_long"}, {"error", "单行 JSON 超过 64 KiB 上限"}
                    }) + "\n";
                    if (!send_all_tcp(cs, err_reply)) {
                        should_close = true;
                        break;
                    }
                    continue;
                }

                bool suppress = false;
                bool close_req = false;
                session.has_buffered_lines = (rx_buf.find('\n', pos) != std::string::npos);
                std::string reply = dispatch_json_line(line, session, cfg_snap, suppress, close_req);
                if (!suppress && !reply.empty()) {
                    reply.push_back('\n');
                    if (!send_all_tcp(cs, reply)) {
                        should_close = true;
                        break;
                    }
                }
                if (close_req) {
                    should_close = true;
                    break;
                }
            }
            if (pos > 0) rx_buf.erase(0, pos);
            if (should_close || session.closed.load(std::memory_order_acquire)) break;
        }
    } catch (...) {
    }

    session.closed.store(true, std::memory_order_release);
    try {
        cleanup_session_held_inputs(session);
    } catch (...) {
    }

    // Mark done & invalidate socket under clients_mu_ BEFORE closesocket() so stop() can NEVER
    // call shutdown() on a reused SOCKET handle!
    {
        std::lock_guard<std::mutex> lk(clients_mu_);
        rec->done.store(true, std::memory_order_release);
        rec->sock = static_cast<std::uintptr_t>(INVALID_SOCKET);
    }
    closesocket(cs);
    tcp_client_count_.fetch_sub(1, std::memory_order_relaxed);
}

void LocalControlGateway::udp_recv_loop() {
    try {
        SOCKET us = static_cast<SOCKET>(udp_sock_);
        const GatewayConfig cfg_snap = config_snapshot();
        std::vector<char> buf(65536);

        while (!stop_requested_.load(std::memory_order_acquire)) {
            if (!wait_socket_readable(us, 50)) {
                continue;
            }
            if (stop_requested_.load(std::memory_order_acquire)) break;

            sockaddr_in peer{};
            int plen = sizeof(peer);
            const int n = recvfrom(us, buf.data(), static_cast<int>(buf.size() - 1), 0,
                                   reinterpret_cast<sockaddr*>(&peer), &plen);
            if (n <= 0) {
                if (stop_requested_.load(std::memory_order_acquire)) break;
                continue;
            }
            std::string line(buf.data(), static_cast<size_t>(n));
            if (looks_like_http_smuggling(line)) continue;

            ClientSession udp_session{};
            udp_session.session_id = 0; // Stateless UDP cannot claim persistent P2 lease
            udp_session.authed = cfg_snap.token.empty();
            udp_session.authed_via_token = false;
            bool suppress = false;
            bool close_req = false;
            const std::string reply = dispatch_json_line(line, udp_session, cfg_snap, suppress, close_req);
            if (!suppress && !reply.empty()) {
                sendto(us, reply.data(), static_cast<int>(reply.size()), 0,
                       reinterpret_cast<const sockaddr*>(&peer), plen);
            }
        }
    } catch (...) {
    }
}

std::string LocalControlGateway::dispatch_json_line(const std::string& raw_line,
                                                    ClientSession& session,
                                                    const GatewayConfig& cfg_snap,
                                                    bool& suppress_reply,
                                                    bool& close_connection) {
    suppress_reply = false;
    close_connection = false;
    total_requests_.fetch_add(1, std::memory_order_relaxed);

    try {
        if (!validate_json_max_depth(raw_line, kMaxJsonNestingDepth)) {
            if (!session.saw_valid_json) close_connection = true;
            return safe_dump(json{
                {"ok", false},
                {"code", "json_too_deep"},
                {"error", "JSON 嵌套层级超出安全上限"}
            });
        }
        json req;
        try {
            req = json::parse(raw_line);
        } catch (const std::exception& ex) {
            if (!session.saw_valid_json) close_connection = true;
            return safe_dump(json{
                {"ok", false},
                {"code", "invalid_json"},
                {"error", std::string("JSON 解析失败: ") + ex.what()}
            });
        }
        if (!req.is_object()) {
            if (!session.saw_valid_json) close_connection = true;
            return safe_dump(json{{"ok", false}, {"code", "invalid_json"}, {"error", "请求必须是 JSON 对象"}});
        }
        session.saw_valid_json = true;

        // Only echo scalar JSON "id" values (prevents recursive copy/dump amplification).
        bool has_id = false;
        json req_id;
        if (const auto id_it = req.find("id"); id_it != req.end() &&
            (id_it->is_null() || id_it->is_boolean() || id_it->is_number() || id_it->is_string())) {
            has_id = true;
            req_id = *id_it;
        }
        suppress_reply = json_bool(req, "noreply", false);
        session.cur_suppress_reply = suppress_reply;

        auto finish = [&](json resp) -> std::string {
            if (has_id) resp["id"] = req_id;
            return safe_dump(resp);
        };
        auto fail = [&](const std::string& code, const std::string& err) -> std::string {
            return finish(json{{"ok", false}, {"code", code}, {"error", err}});
        };

        const std::string op = detail::to_lower_ascii(json_string(req, "op", "", 64));
        if (op.empty()) {
            return fail("missing_op", "缺少操作字段 op");
        }

        // Optional token authentication
        if (!cfg_snap.token.empty() && !session.authed) {
            const auto tok_it = req.find("token");
            if (tok_it != req.end() && tok_it->is_string() &&
                constant_time_eq(tok_it->get<std::string>(), cfg_snap.token)) {
                session.authed = true;
                session.authed_via_token = true;
                if (op == "auth") return finish(json{{"ok", true}});
            } else if (op == "auth") {
                return fail("unauthorized", "token 校验失败");
            } else if (op == "ping") {
                // Minimal liveness response without disclosing device/arbiter state before auth
                return finish(json{
                    {"ok", true},
                    {"ts_ns", shm::qpc_now_ns()},
                    {"protocol_version", kGatewayProtocolVersion},
                    {"auth_required", true},
                });
            } else {
                return fail("unauthorized", "需要有效 token 鉴权");
            }
        } else if (op == "auth") {
            if (!cfg_snap.token.empty()) {
                const auto tok_it = req.find("token");
                if (tok_it == req.end() || !tok_it->is_string() ||
                    !constant_time_eq(tok_it->get<std::string>(), cfg_snap.token)) {
                    return fail("unauthorized", "token 校验失败");
                }
            }
            return finish(json{{"ok", true}});
        }

        const bool privileged_allowed =
            session.authed_via_token || cfg_snap.allow_unauthenticated_privileged;

        const bool raw_force = json_bool(req, "force", false);
        if (raw_force && !privileged_allowed) {
            return fail("privileged_op_requires_auth",
                        "force 强制覆盖需要配置 Token 鉴权或在网关配置中显式允许");
        }
        const bool force = raw_force;

        auto get_ext_status = [&]() -> GatewayExternalStatus {
            StatusProvider sp;
            {
                std::lock_guard<std::mutex> lk(cb_mu_);
                sp = status_provider_;
            }
            if (sp) return sp();
            GatewayExternalStatus st{};
            if (arbiter_) {
                const auto as = arbiter_->snapshot();
                st.passthrough = as.human_passthrough;
                st.mouse_mode = hid::to_string(as.mouse_mode);
                st.takeover_active = as.takeover_active;
                st.emergency_stopped = as.emergency_stopped;
                st.arbiter_owner = hid::to_string(as.active_owner);
            }
            return st;
        };

        auto get_frame_size = [&]() -> std::pair<int, int> {
            FrameSizeProvider fsp;
            {
                std::lock_guard<std::mutex> lk(cb_mu_);
                fsp = frame_size_provider_;
            }
            if (fsp) {
                const auto [w, h] = fsp();
                return {w > 0 ? w : 1920, h > 0 ? h : 1080};
            }
            const auto ext = get_ext_status();
            return {ext.frame_width > 0 ? ext.frame_width : 1920,
                    ext.frame_height > 0 ? ext.frame_height : 1080};
        };

        // Helper: append standard open-source arbiter / takeover status fields
        auto attach_common_status = [&](json& obj, const hid::ArbiterSnapshot& as, bool session_owns_p2) {
            obj["hid_connected"] = as.hid_status.connected;
            obj["backend"] = as.hid_status.backend_name;
            obj["supports_abs_mouse"] = as.hid_status.supports_abs_mouse;
            obj["supports_rel_mouse"] = as.hid_status.supports_rel_mouse;
            if (!as.hid_status.firmware_version.empty()) {
                obj["firmware_version"] = as.hid_status.firmware_version;
            }
            obj["arbiter_owner"] = hid::to_string(as.active_owner);
            obj["takeover_active"] = as.takeover_active;
            obj["human_passthrough"] = as.human_passthrough;
            obj["emergency_stopped"] = as.emergency_stopped;
            obj["override_active"] = session_owns_p2;
            obj["paused"] = as.takeover_active;
            if (as.last_cursor_px.has_value()) {
                obj["cursor_px"] = json::array({as.last_cursor_px->first, as.last_cursor_px->second});
            }
        };

        // 1. Control & status ops
        if (op == "ping") {
            const bool owns_p2 = is_p2_owner_and_touch(session, /*refresh_activity=*/false);
            const auto as = arbiter_ ? arbiter_->snapshot() : hid::ArbiterSnapshot{};
            json resp{
                {"ok", true},
                {"ts_ns", shm::qpc_now_ns()},
                {"protocol_version", kGatewayProtocolVersion},
            };
            attach_common_status(resp, as, owns_p2);
            return finish(std::move(resp));
        }

        if (op == "get_status") {
            const bool owns_p2 = is_p2_owner_and_touch(session, /*refresh_activity=*/false);
            const auto ext = get_ext_status();
            const auto as = arbiter_ ? arbiter_->snapshot() : hid::ArbiterSnapshot{};
            const auto rt = status();
            json st{
                {"ok", true},
                {"connected", as.hid_status.connected},
                {"usb_ready", as.hid_status.usb_ready},
                {"endpoint", as.hid_status.endpoint},
                {"hid_rtt_ms", as.hid_status.last_rtt_ms},
                {"passthrough", as.human_passthrough},
                {"mouse_mode", hid::to_string(as.mouse_mode)},
                {"active", owns_p2 || (session.script_bridge_active && !session.p2_was_active)},
                {"width", ext.frame_width},
                {"height", ext.frame_height},
                {"shm_name", ext.shm_name},
                {"shm_open", ext.shm_open},
                {"shm_seq", ext.shm_seq},
                {"human_priority", as.human_priority},
                {"gateway_host", cfg_snap.host},
                {"gateway_port", cfg_snap.port},
                {"gateway_listening", running_.load(std::memory_order_acquire)},
                {"gateway_state", rt.state},
                {"tcp_clients", tcp_client_count_.load(std::memory_order_relaxed)},
                {"p2_lease_active", rt.p2_lease_active},
                {"p2_ttl_ms", rt.p2_ttl_ms},
                {"protocol_version", kGatewayProtocolVersion},
            };
            attach_common_status(st, as, owns_p2);
            return finish(std::move(st));
        }

        if (op == "set_policy") {
            if (!privileged_allowed) {
                return fail("privileged_op_requires_auth",
                            "set_policy 需要配置 Token 鉴权或在网关配置中显式允许");
            }
            if (const auto it = req.find("human_priority"); it != req.end() && it->is_boolean() && arbiter_) {
                arbiter_->set_human_priority(it->get<bool>());
            }
            const bool hp = arbiter_ ? arbiter_->human_priority() : cfg_snap.human_priority;
            return finish(json{{"ok", true}, {"human_priority", hp}});
        }

        auto exec_passthrough_cmd = [&](bool set_explicit, bool want) -> std::string {
            if (!privileged_allowed) {
                return fail("privileged_op_requires_auth",
                            "远程开关人工直通需要配置 Token 鉴权或在网关配置中显式允许");
            }
            const bool will_enable = set_explicit ? want : !(arbiter_ && arbiter_->human_passthrough());
            if (will_enable && arbiter_) {
                const auto as = arbiter_->snapshot();
                if (as.emergency_stopped) return fail("emergency_stopped", "F7 全局急停锁止中，请先解除急停");
                if (!as.hid_status.connected || as.hid_status.kind == hid::HidBackendKind::ObserveOnly) {
                    return fail("backend_disconnected", "未连接 HID 键鼠硬件，无法进入直通");
                }
            }
            PassthroughHandler fn;
            {
                std::lock_guard<std::mutex> lk(cb_mu_);
                fn = passthrough_handler_;
            }
            bool now_val = false;
            if (fn) {
                now_val = fn(set_explicit, want);
            } else if (arbiter_) {
                arbiter_->set_human_passthrough(set_explicit ? want : !arbiter_->human_passthrough());
                now_val = arbiter_->human_passthrough();
            }
            return finish(json{{"ok", true}, {"passthrough", now_val}});
        };

        if (op == "set_passthrough") {
            if (!privileged_allowed) {
                return fail("privileged_op_requires_auth",
                            "set_passthrough/toggle_passthrough 需要配置 Token 鉴权或在网关配置中显式允许");
            }
            if (!req.contains("enabled") || !req["enabled"].is_boolean()) {
                return fail("bad_args", "set_passthrough 需要布尔参数 enabled");
            }
            return exec_passthrough_cmd(/*set_explicit=*/true, req["enabled"].get<bool>());
        }
        if (op == "toggle_passthrough") {
            return exec_passthrough_cmd(/*set_explicit=*/false, false);
        }

        if (op == "set_mouse_mode") {
            if (!req.contains("mode") || !req["mode"].is_string()) {
                return fail("bad_args", "mode 必须是 'absolute' 或 'relative'");
            }
            const std::string m = detail::to_lower_ascii(req["mode"].get<std::string>());
            if (m != "absolute" && m != "relative") {
                return fail("bad_args", "mode 必须是 'absolute' 或 'relative'");
            }
            const auto mode = (m == "relative") ? hid::HidMouseMode::Relative : hid::HidMouseMode::Absolute;
            hid::ArbiterCaller caller = hid::ArbiterCaller::Gateway;
            std::string sc, se;
            if (!resolve_caller_for_step(session, caller, sc, se)) {
                return fail(sc, se);
            }
            if (arbiter_) {
                const auto r = arbiter_->set_mouse_mode(mode, caller, force);
                if (!r.ok) return fail(r.code, r.error);
            }
            MouseModeHandler fn;
            {
                std::lock_guard<std::mutex> lk(cb_mu_);
                fn = mouse_mode_handler_;
            }
            if (fn) (void)fn(mode);
            return finish(json{{"ok", true}, {"mouse_mode", m}});
        }

        // 2. Takeover / Script Bridge lifecycle ops (start / heartbeat / end)
        if (op == "start") {
            if (!arbiter_) return fail("backend_disconnected", "HID 仲裁器未初始化");
            const auto as0 = arbiter_->snapshot();
            if (as0.emergency_stopped) return fail("emergency_stopped", "F7 全局急停已触发");
            if (as0.human_passthrough && as0.human_priority && !force) {
                return fail("human_active", "当前处于人工直通控制中");
            }
            if (!as0.hid_status.connected) {
                return fail("backend_disconnected", "HID 后端未连接");
            }

            const int req_prio = json_int_clamped(req, "priority", 0, 0, 10);
            const bool want_p2 = (session.session_id != 0) &&
                                 ((req_prio == 2) ||
                                  ((req.contains("game_type") || req.contains("ttl_ms")) && req_prio != 3));

            if (want_p2) {
                const int ttl_ms = json_int_clamped(
                    req, "ttl_ms", kDefaultP2LeaseTtlMs, kMinP2LeaseTtlMs, kMaxP2LeaseTtlMs);
                {
                    // Synchronize p2_owner_id_ and arbiter_->set_takeover_active(true) atomically under p2_mu_
                    // so neither watchdog expiry nor F7 emergency stop can desynchronize lease state.
                    std::lock_guard<std::mutex> lk(p2_mu_);
                    purge_stale_p2_lease_locked();
                    if (arbiter_->emergency_stopped()) {
                        return fail("emergency_stopped", "F7 全局急停已触发");
                    }
                    if (arbiter_->human_passthrough() && arbiter_->human_priority() && !force) {
                        return fail("human_active", "当前处于人工直通控制中");
                    }
                    if (p2_owner_id_ != 0 && p2_owner_id_ != session.session_id) {
                        return fail("takeover_active", "已有其他高优先级自动接管会话生效中");
                    }
                    if (p2_owner_id_ == 0 && arbiter_->takeover_active() && !force) {
                        return fail("takeover_active", "高优先级自动接管生效中");
                    }
                    const bool newly_acquired = (p2_owner_id_ != session.session_id);
                    bool did_release_all = false;
                    if (newly_acquired) {
                        if (!arbiter_->set_takeover_active(true)) {
                            return fail("emergency_stopped", "F7 全局急停已触发");
                        }
                        did_release_all = true;
                    } else if (json_bool(req, "release_all", true)) {
                        (void)arbiter_->release_all(hid::ArbiterCaller::Takeover, force);
                        did_release_all = true;
                    }
                    if (did_release_all) {
                        session.held_keys.clear();
                        session.held_buttons.clear();
                    }
                    p2_owner_id_ = session.session_id;
                    p2_ttl_ms_ = ttl_ms;
                    p2_last_activity_ = std::chrono::steady_clock::now();
                    p2_label_ = json_string(req, "game_type", "takeover", 64);
                    p2_phase_ = json_string(req, "phase", "ACTIVE", 64);
                }

                session.p2_was_active = true;
                session.script_bridge_active = true;

                if (const auto it = req.find("mouse_mode"); it != req.end() && it->is_string()) {
                    const std::string mm = detail::to_lower_ascii(it->get<std::string>());
                    if (mm == "relative") {
                        (void)arbiter_->set_mouse_mode(hid::HidMouseMode::Relative, hid::ArbiterCaller::Takeover, force);
                    } else if (mm == "absolute" && arbiter_->mouse_mode() != hid::HidMouseMode::Absolute) {
                        (void)arbiter_->set_mouse_mode(hid::HidMouseMode::Absolute, hid::ArbiterCaller::Takeover, force);
                    }
                }

                const auto as1 = arbiter_->snapshot();
                json resp{
                    {"ok", true},
                    {"active", true},
                    {"priority", 2},
                    {"ttl_ms", ttl_ms},
                };
                attach_common_status(resp, as1, /*session_owns_p2=*/true);
                return finish(std::move(resp));
            }

            // Standard Priority 3 start (no P2 promotion)
            // If this very session already holds a P2 lease, cleanly revoke it before downgrading to P3.
            // Any P2-held keys/buttons have already been released (either by set_takeover_active(false)
            // or earlier by P1 set_human_passthrough(true)), so always clear them before entering P3.
            if (is_p2_owner_and_touch(session, /*refresh_activity=*/false)) {
                revoke_p2_lease_if_owner(session.session_id, /*sync_arbiter=*/true);
                session.held_keys.clear();
                session.held_buttons.clear();
            } else if (session.p2_was_active) {
                // Prior P2 lease already expired/stopped (hardware already released); drop stale P2 held records
                // so later P3 cleanup never emits spurious Gateway key-up events.
                session.held_keys.clear();
                session.held_buttons.clear();
            }
            const auto as_p3 = arbiter_->snapshot();
            if (as_p3.takeover_active && !force) {
                return fail("takeover_active", "高优先级自动接管生效中");
            }
            if (json_bool(req, "release_all", true)) {
                (void)arbiter_->release_all(hid::ArbiterCaller::Gateway, force);
                session.held_keys.clear();
                session.held_buttons.clear();
            }
            if (const auto it = req.find("mouse_mode"); it != req.end() && it->is_string()) {
                const std::string mm = detail::to_lower_ascii(it->get<std::string>());
                if (mm == "absolute" || mm == "relative") {
                    (void)arbiter_->set_mouse_mode(
                        mm == "relative" ? hid::HidMouseMode::Relative : hid::HidMouseMode::Absolute,
                        hid::ArbiterCaller::Gateway, force);
                }
            }
            session.p2_was_active = false;
            session.script_bridge_active = true;
            const auto as1 = arbiter_->snapshot();
            json resp{{"ok", true}, {"active", true}, {"priority", 3}};
            attach_common_status(resp, as1, /*session_owns_p2=*/false);
            return finish(std::move(resp));
        }

        if (op == "heartbeat") {
            bool owns_p2 = is_p2_owner_and_touch(session, /*refresh_activity=*/true);
            if (owns_p2) {
                std::lock_guard<std::mutex> lk(p2_mu_);
                purge_stale_p2_lease_locked();
                if (p2_owner_id_ == session.session_id) {
                    if (req.contains("ttl_ms") && req["ttl_ms"].is_number()) {
                        p2_ttl_ms_ = json_int_clamped(
                            req, "ttl_ms", p2_ttl_ms_, kMinP2LeaseTtlMs, kMaxP2LeaseTtlMs);
                    }
                    if (req.contains("phase") && req["phase"].is_string()) {
                        p2_phase_ = json_string(req, "phase", p2_phase_, 64);
                    }
                } else {
                    owns_p2 = false;
                }
            }
            const auto as = arbiter_ ? arbiter_->snapshot() : hid::ArbiterSnapshot{};
            json resp{
                {"ok", true},
                {"active", owns_p2 || (session.script_bridge_active && !session.p2_was_active)},
            };
            attach_common_status(resp, as, owns_p2);
            return finish(std::move(resp));
        }

        if (op == "end") {
            cleanup_session_held_inputs(session);
            const auto as = arbiter_ ? arbiter_->snapshot() : hid::ArbiterSnapshot{};
            json resp{
                {"ok", true},
                {"active", false},
            };
            attach_common_status(resp, as, /*session_owns_p2=*/false);
            return finish(std::move(resp));
        }

        // 3. Determine caller tier for all HID input ops (P2 if active lease owner, else P3)
        if (!arbiter_) return fail("backend_disconnected", "HID 仲裁器未初始化");

        hid::ArbiterCaller caller = hid::ArbiterCaller::Gateway;
        std::string tier_code, tier_err;
        if (!resolve_caller_for_step(session, caller, tier_code, tier_err)) {
            return fail(tier_code, tier_err);
        }

        if (op == "release_all") {
            const auto r = arbiter_->release_all(caller, force);
            if (!r.ok) return fail(r.code, r.error);
            session.held_keys.clear();
            session.held_buttons.clear();
            return finish(json{{"ok", true}});
        }

        auto move_pixel = [&](const json& obj, hid::ArbiterCaller cur_caller) -> hid::ArbiterResult {
            const auto it_x = obj.find("x");
            const auto it_y = obj.find("y");
            if (it_x == obj.end() || it_y == obj.end() || !it_x->is_number() || !it_y->is_number()) {
                return {false, "bad_args", "move_px 需要数值参数 x 和 y"};
            }
            const double x = it_x->get<double>();
            const double y = it_y->get<double>();
            if (!std::isfinite(x) || !std::isfinite(y)) {
                return {false, "bad_args", "move_px 参数 x/y 必须是有限数值"};
            }
            int w = 0, h = 0;
            const bool has_w = obj.contains("width") && obj["width"].is_number();
            const bool has_h = obj.contains("height") && obj["height"].is_number();
            if (has_w && has_h) {
                w = json_int_clamped(obj, "width", 1920, 1, 16384);
                h = json_int_clamped(obj, "height", 1080, 1, 16384);
            } else {
                const auto [fw, fh] = get_frame_size();
                w = has_w ? json_int_clamped(obj, "width", fw, 1, 16384) : fw;
                h = has_h ? json_int_clamped(obj, "height", fh, 1, 16384) : fh;
            }
            return arbiter_->send_mouse_px(cur_caller, x, y, w, h, force);
        };

        const double max_macro_budget_ms = (session.session_id == 0) ? kMaxUdpMacroBudgetMs : kMaxTcpMacroBudgetMs;
        const int max_timed_steps = (session.session_id == 0) ? kMaxUdpTimedSteps : kMaxTcpTimedSteps;
        // Include a small OS-timer scheduling margin (+150ms) so exact-budget requests (e.g. 250ms UDP / 5000ms TCP)
        // never falsely fail with macro_timeout while still hard-capping wall-clock duration.
        const auto request_deadline = std::chrono::steady_clock::now() +
                                      std::chrono::milliseconds(static_cast<int64_t>(max_macro_budget_ms) + 150);

        auto exec_click = [&](const json& obj) -> hid::ArbiterResult {
            const std::string btn_name = hid::resolve_mouse_button_name(json_string(obj, "button", "left", 32));
            const uint8_t mask = hid::mouse_button_name_to_mask(btn_name);
            if (mask == 0) return {false, "bad_button", "不支持的鼠标按键"};
            hid::ArbiterCaller cur_caller = caller;
            std::string sc, se;
            if (!resolve_caller_for_step(session, cur_caller, sc, se)) return {false, sc, se};

            const int count = json_int_clamped(obj, "count", 1, 1, 10);
            const double hold_ms = clamp_ms(obj, "hold_ms", 25.0, max_macro_budget_ms + 1.0);
            const double interval_ms = clamp_ms(obj, "interval_ms", 40.0, max_macro_budget_ms + 1.0);
            const double est_ms = static_cast<double>(count) * bill_sleep_ms(hold_ms) +
                                  static_cast<double>(std::max(0, count - 1)) * bill_sleep_ms(interval_ms);
            const int timed_steps = count * count_sleep_step(hold_ms) +
                                    std::max(0, count - 1) * count_sleep_step(interval_ms);
            if (est_ms > max_macro_budget_ms + 0.5 || timed_steps > max_timed_steps) {
                return {false, "bad_args", "单次请求累计延时超过安全上限"};
            }

            if (obj.contains("x") && obj.contains("y") && !obj["x"].is_null() && !obj["y"].is_null()) {
                const auto mr = move_pixel(obj, cur_caller);
                if (!mr.ok) return mr;
            }
            for (int i = 0; i < count; ++i) {
                if (!resolve_caller_for_step(session, cur_caller, sc, se)) return {false, sc, se};
                auto r = arbiter_->send_mouse_button(cur_caller, mask, true, force);
                if (!r.ok) return r;
                session.held_buttons.insert(mask);
                std::string abort_code, abort_err;
                const bool alive = sleep_interruptible_ms(hold_ms, session, request_deadline, &abort_code, &abort_err);
                hid::ArbiterCaller rel_caller = cur_caller;
                const bool can_release = resolve_caller_for_step(session, rel_caller, sc, se);
                if (can_release) {
                    (void)arbiter_->send_mouse_button(rel_caller, mask, false, force);
                }
                session.held_buttons.erase(mask);
                if (!can_release) return {false, sc, se};
                if (!alive) return {false, abort_code.empty() ? "aborted" : abort_code, abort_err};
                if (i + 1 < count && !sleep_interruptible_ms(interval_ms, session, request_deadline, &abort_code, &abort_err)) {
                    return {false, abort_code.empty() ? "aborted" : abort_code, abort_err};
                }
            }
            return {true, "", ""};
        };

        auto exec_key_tap = [&](const json& obj) -> hid::ArbiterResult {
            hid::ArbiterCaller cur_caller = caller;
            std::string sc, se;
            if (!resolve_caller_for_step(session, cur_caller, sc, se)) return {false, sc, se};

            std::vector<std::string> codes;
            if (const auto it = obj.find("modifiers"); it != obj.end() && it->is_array()) {
                for (const auto& m : *it) {
                    if (m.is_string()) {
                        const std::string c = hid::resolve_web_code(m.get<std::string>());
                        if (c.empty()) return {false, "bad_key", "无法识别修饰键"};
                        codes.push_back(c);
                    }
                }
            }
            if (const auto it = obj.find("keys"); it != obj.end() && it->is_array()) {
                for (const auto& k : *it) {
                    std::string c;
                    if (k.is_string()) c = hid::resolve_web_code(k.get<std::string>());
                    else if (k.is_object()) c = resolve_key_from_json(k);
                    if (c.empty()) return {false, "bad_key", "keys 包含无法识别的键码"};
                    codes.push_back(c);
                }
            } else {
                const std::string c = resolve_key_from_json(obj);
                if (c.empty()) return {false, "bad_key", "缺少或无法识别按键参数"};
                codes.push_back(c);
            }
            if (codes.empty()) return {false, "bad_args", "key_tap 缺少按键"};
            if (codes.size() > 16) return {false, "bad_args", "单次 key_tap 按键数量超出 16 上限"};

            const double hold_ms = clamp_ms(obj, "hold_ms", 25.0, max_macro_budget_ms + 1.0);
            if (bill_sleep_ms(hold_ms) > max_macro_budget_ms + 0.5) {
                return {false, "bad_args", "单次请求累计延时超过安全上限"};
            }
            std::vector<std::string> pressed;
            for (const auto& c : codes) {
                auto r = arbiter_->send_key_web(cur_caller, c, true, force);
                if (!r.ok) {
                    for (auto rit = pressed.rbegin(); rit != pressed.rend(); ++rit) {
                        (void)arbiter_->send_key_web(cur_caller, *rit, false, force);
                        session.held_keys.erase(*rit);
                    }
                    return r;
                }
                session.held_keys.insert(c);
                pressed.push_back(c);
            }
            std::string abort_code, abort_err;
            const bool alive = sleep_interruptible_ms(hold_ms, session, request_deadline, &abort_code, &abort_err);
            hid::ArbiterCaller rel_caller = cur_caller;
            const bool can_release = resolve_caller_for_step(session, rel_caller, sc, se);
            for (auto rit = pressed.rbegin(); rit != pressed.rend(); ++rit) {
                if (can_release) {
                    (void)arbiter_->send_key_web(rel_caller, *rit, false, force);
                }
                session.held_keys.erase(*rit);
            }
            if (!can_release) return {false, sc, se};
            if (!alive) return {false, abort_code.empty() ? "aborted" : abort_code, abort_err};
            return {true, "", ""};
        };

        auto exec_move_abs = [&](const json& obj, bool require_xy, hid::ArbiterCaller cur_caller) -> hid::ArbiterResult {
            if (require_xy && (!obj.contains("x") || !obj.contains("y") || !obj["x"].is_number() || !obj["y"].is_number())) {
                return {false, "bad_args", "move_abs 需要 x / y (-32768..32767)"};
            }
            const auto ax = static_cast<int16_t>(json_int_clamped(obj, "x", 0, -32768, 32767));
            const auto ay = static_cast<int16_t>(json_int_clamped(obj, "y", 0, -32768, 32767));
            return arbiter_->send_mouse_abs(cur_caller, ax, ay, force);
        };

        auto exec_move_rel = [&](const json& obj, bool require_dxy, hid::ArbiterCaller cur_caller) -> hid::ArbiterResult {
            if (require_dxy && (!obj.contains("dx") || !obj.contains("dy") || !obj["dx"].is_number() || !obj["dy"].is_number())) {
                return {false, "bad_args", "move_rel 需要 dx / dy"};
            }
            const auto dx = static_cast<int16_t>(json_int_clamped(obj, "dx", 0, -32768, 32767));
            const auto dy = static_cast<int16_t>(json_int_clamped(obj, "dy", 0, -32768, 32767));
            return arbiter_->send_mouse_rel(cur_caller, dx, dy, force);
        };

        auto exec_mouse_btn = [&](const json& obj, bool down, hid::ArbiterCaller cur_caller) -> hid::ArbiterResult {
            const uint8_t mask = hid::mouse_button_name_to_mask(
                hid::resolve_mouse_button_name(json_string(obj, "button", "left", 32)));
            if (mask == 0) return {false, "bad_button", "不支持的鼠标按键"};
            if (obj.contains("x") && obj.contains("y") && !obj["x"].is_null() && !obj["y"].is_null()) {
                const auto mr = move_pixel(obj, cur_caller);
                if (!mr.ok) return mr;
            }
            const auto r = arbiter_->send_mouse_button(cur_caller, mask, down, force);
            if (r.ok) {
                if (down) session.held_buttons.insert(mask);
                else session.held_buttons.erase(mask);
            }
            return r;
        };

        auto exec_wheel = [&](const json& obj, hid::ArbiterCaller cur_caller) -> hid::ArbiterResult {
            const auto dx = static_cast<int8_t>(json_int_clamped(obj, "dx", 0, -127, 127));
            const int dy_i = (obj.contains("wheel_delta") && !obj.contains("dy") && obj["wheel_delta"].is_number())
                                 ? detail::wheel_delta_to_ticks(json_double(obj, "wheel_delta", 0.0))
                                 : json_int_clamped(obj, "dy", 0, -127, 127);
            if (dx == 0 && dy_i == 0) return {true, "", ""};
            return arbiter_->send_mouse_wheel(cur_caller, dx, static_cast<int8_t>(dy_i), force);
        };

        auto exec_key_state = [&](const json& obj, bool down, hid::ArbiterCaller cur_caller,
                                  std::string* code_out = nullptr) -> hid::ArbiterResult {
            const std::string code = resolve_key_from_json(obj);
            if (code.empty()) return {false, "bad_key", "无法识别的键码"};
            const auto r = arbiter_->send_key_web(cur_caller, code, down, force);
            if (r.ok) {
                if (down) session.held_keys.insert(code);
                else session.held_keys.erase(code);
                if (code_out) *code_out = code;
            }
            return r;
        };

        auto reply_ar = [&](const hid::ArbiterResult& r) { return r.ok ? finish(json{{"ok", true}}) : fail(r.code, r.error); };

        if (op == "move_px")  return reply_ar(move_pixel(req, caller));
        if (op == "move_abs") return reply_ar(exec_move_abs(req, true, caller));
        if (op == "move_rel") return reply_ar(exec_move_rel(req, true, caller));
        if (op == "mouse_down" || op == "mouse_up") return reply_ar(exec_mouse_btn(req, op == "mouse_down", caller));
        if (op == "click")    return reply_ar(exec_click(req));
        if (op == "wheel")    return reply_ar(exec_wheel(req, caller));
        if (op == "key_tap")  return reply_ar(exec_key_tap(req));
        if (op == "key_down" || op == "key_up") {
            std::string code;
            const auto r = exec_key_state(req, op == "key_down", caller, &code);
            return r.ok ? finish(json{{"ok", true}, {"web_code", code}}) : fail(r.code, r.error);
        }

        if (op == "type_text") {
            if (!req.contains("text") || !req["text"].is_string()) {
                return fail("bad_args", "type_text 需要字符串参数 text");
            }
            const std::string text = req["text"].get<std::string>();
            if (text.size() > 2048) {
                return fail("bad_args", "type_text 文本长度超出 2048 上限");
            }
            const double hold_ms = clamp_ms(req, "hold_ms", 15.0, max_macro_budget_ms + 1.0);
            const double interval_ms = clamp_ms(req, "interval_ms", 15.0, max_macro_budget_ms + 1.0);
            size_t eff_chars = 0;
            for (char ch : text) {
                if (ch != '\r') ++eff_chars;
            }
            const double total_est_ms =
                static_cast<double>(eff_chars) * bill_sleep_ms(hold_ms) +
                static_cast<double>(eff_chars > 0 ? eff_chars - 1 : 0) * bill_sleep_ms(interval_ms);
            const size_t total_timed_steps =
                eff_chars * static_cast<size_t>(count_sleep_step(hold_ms)) +
                (eff_chars > 0 ? eff_chars - 1 : 0) * static_cast<size_t>(count_sleep_step(interval_ms));
            if (total_est_ms > max_macro_budget_ms + 0.5 ||
                total_timed_steps > static_cast<size_t>(max_timed_steps)) {
                return fail("bad_args", "type_text 累计延时超过单次请求安全上限");
            }
            int typed = 0;
            size_t typed_eff = 0;
            for (size_t i = 0; i < text.size(); ++i) {
                if (stop_requested_.load(std::memory_order_acquire)) return fail("gateway_stopped", "控制网关已停止");
                if (session.closed.load(std::memory_order_acquire)) return fail("client_disconnected", "客户端已关闭连接");
                if (std::chrono::steady_clock::now() >= request_deadline) return fail("macro_timeout", "单次请求执行时间超出安全上限");
                const char ch = text[i];
                if (ch == '\r') continue;
                const auto mapped = hid::ascii_char_to_web_shift(ch);
                if (!mapped.has_value()) return fail("unsupported_char", std::string("不支持的字符: ") + ch);
                json tap_req{{"code", mapped->first}, {"hold_ms", hold_ms}};
                if (mapped->second) tap_req["modifiers"] = json::array({"ShiftLeft"});
                const auto r = exec_key_tap(tap_req);
                if (!r.ok) return fail(r.code, r.error);
                ++typed;
                ++typed_eff;
                std::string abort_code, abort_err;
                if (typed_eff < eff_chars &&
                    !sleep_interruptible_ms(interval_ms, session, request_deadline, &abort_code, &abort_err)) {
                    return fail(abort_code.empty() ? "aborted" : abort_code, abort_err);
                }
            }
            return finish(json{{"ok", true}, {"typed", typed}});
        }

        if (op == "send_input") {
            if (!req.contains("events") || !req["events"].is_array()) {
                return fail("bad_args", "send_input 需要列表参数 events");
            }
            if (req["events"].size() > 1024) {
                return fail("bad_args", "send_input events 长度超出 1024 上限");
            }
            // Pre-validate cumulative sleep budget & timed-step count (billing >= 1ms per positive sleep)
            // before executing any HID action so sub-ms values cannot amplify OS sleep granularity!
            double est_total_ms = 0.0;
            int total_timed_steps = 0;
            int total_actions = 0;
            for (const auto& item : req["events"]) {
                if (!item.is_object()) return fail("bad_args", "events 项必须是 JSON 对象");
                const std::string ev_type = detail::to_lower_ascii(json_string(item, "type", "", 32));
                if (ev_type == "sleep") {
                    const double s_ms = clamp_ms(item, "ms", 0.0, max_macro_budget_ms + 1.0);
                    est_total_ms += bill_sleep_ms(s_ms);
                    total_timed_steps += count_sleep_step(s_ms);
                    ++total_actions;
                } else if (ev_type == "click") {
                    const int cnt = json_int_clamped(item, "count", 1, 1, 10);
                    const double h = clamp_ms(item, "hold_ms", 25.0, max_macro_budget_ms + 1.0);
                    const double iv = clamp_ms(item, "interval_ms", 40.0, max_macro_budget_ms + 1.0);
                    est_total_ms += static_cast<double>(cnt) * bill_sleep_ms(h) +
                                    static_cast<double>(std::max(0, cnt - 1)) * bill_sleep_ms(iv);
                    total_timed_steps += cnt * count_sleep_step(h) +
                                         std::max(0, cnt - 1) * count_sleep_step(iv);
                    total_actions += cnt;
                } else if (ev_type == "key_tap") {
                    const double h = clamp_ms(item, "hold_ms", 25.0, max_macro_budget_ms + 1.0);
                    est_total_ms += bill_sleep_ms(h);
                    total_timed_steps += count_sleep_step(h);
                    ++total_actions;
                } else {
                    ++total_actions;
                }
                if (est_total_ms > max_macro_budget_ms + 0.5 ||
                    total_timed_steps > max_timed_steps ||
                    total_actions > 1024) {
                    return fail("bad_args", "send_input 累计延时或动作次数超过单次请求安全上限");
                }
            }
            int executed = 0;
            for (const auto& item : req["events"]) {
                if (stop_requested_.load(std::memory_order_acquire)) return fail("gateway_stopped", "控制网关已停止");
                if (session.closed.load(std::memory_order_acquire)) return fail("client_disconnected", "客户端已关闭连接");
                if (std::chrono::steady_clock::now() >= request_deadline) return fail("macro_timeout", "单次请求执行时间超出安全上限");

                hid::ArbiterCaller step_caller = caller;
                std::string sc, se;
                if (!resolve_caller_for_step(session, step_caller, sc, se)) {
                    return fail(sc, se);
                }

                const std::string ev_type = detail::to_lower_ascii(json_string(item, "type", "", 32));
                hid::ArbiterResult r{true, "", ""};
                if (ev_type == "move_px" || ev_type == "mouse_move") r = move_pixel(item, step_caller);
                else if (ev_type == "move_abs") r = exec_move_abs(item, false, step_caller);
                else if (ev_type == "move_rel") r = exec_move_rel(item, false, step_caller);
                else if (ev_type == "mouse_down" || ev_type == "mouse_up" || ev_type == "mouse_btn") {
                    const bool down = (ev_type == "mouse_down") ? true : (ev_type == "mouse_up" ? false : json_bool(item, "down", true));
                    r = exec_mouse_btn(item, down, step_caller);
                }
                else if (ev_type == "click") r = exec_click(item);
                else if (ev_type == "wheel") r = exec_wheel(item, step_caller);
                else if (ev_type == "key" || ev_type == "key_down" || ev_type == "key_up") {
                    const bool down = (ev_type == "key_down") ? true : (ev_type == "key_up" ? false : json_bool(item, "down", true));
                    r = exec_key_state(item, down, step_caller);
                }
                else if (ev_type == "key_tap") r = exec_key_tap(item);
                else if (ev_type == "sleep") {
                    std::string abort_code, abort_err;
                    if (!sleep_interruptible_ms(clamp_ms(item, "ms", 0.0, max_macro_budget_ms),
                                                session, request_deadline, &abort_code, &abort_err)) {
                        return fail(abort_code.empty() ? "aborted" : abort_code, abort_err);
                    }
                } else {
                    return fail("bad_event_type", "未知 send_input 事件类型: " + ev_type);
                }

                if (!r.ok) return fail(r.code, r.error);
                ++executed;
            }
            return finish(json{{"ok", true}, {"executed", executed}});
        }

        return fail("unknown_op", "不支持的操作: " + op);
    } catch (const std::exception& ex) {
        return safe_dump(json{
            {"ok", false},
            {"code", "internal_error"},
            {"error", std::string("网关处理异常: ") + ex.what()}
        });
    } catch (...) {
        return safe_dump(json{
            {"ok", false},
            {"code", "internal_error"},
            {"error", "网关处理发生未知异常"}
        });
    }
}

} // namespace lkvm::gateway
