#pragma once

#include "lkvm/hid/hid_arbiter.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace lkvm::gateway {

constexpr int kGatewayProtocolVersion = 1;
constexpr int kDefaultGatewayPort = 24901;
constexpr size_t kMaxGatewayLineBytes = 65536;
constexpr int kMaxGatewayTcpClients = 16;
constexpr int kDefaultP2LeaseTtlMs = 2000;
constexpr int kMinP2LeaseTtlMs = 500;
constexpr int kMaxP2LeaseTtlMs = 10000;

struct GatewayConfig {
    std::string host = "127.0.0.1"; // Strictly loopback-only!
    int port = kDefaultGatewayPort;
    std::string token;              // Optional auth token (empty = standard local input allowed; privileged ops gated)
    bool human_priority = true;
    // Security gate: privileged ops (force:true, set_policy, set_passthrough, toggle_passthrough)
    // require either a configured & authenticated token OR explicit opt-in here.
    bool allow_unauthenticated_privileged = false;
};

struct GatewayExternalStatus {
    bool passthrough = false;
    std::string mouse_mode = "absolute";
    int frame_width = 0;
    int frame_height = 0;
    std::string shm_name;
    bool shm_open = false;
    uint64_t shm_seq = 0;
    bool takeover_active = false;
    bool emergency_stopped = false;
    std::string arbiter_owner = "idle";
};

struct GatewayRuntimeStatus {
    bool running = false;
    std::string host = "127.0.0.1";
    int port = kDefaultGatewayPort;
    std::string state = "stopped"; // "stopped", "listening", "error"
    std::string last_error;
    int tcp_clients = 0;
    uint64_t total_requests = 0;
    bool p2_lease_active = false;
    int p2_ttl_ms = 0;
    std::string p2_label;
};

// Local-only TCP NDJSON + UDP JSON control gateway (default 127.0.0.1:24901).
// - Strictly loopback-only with SO_EXCLUSIVEADDRUSE and cross-protocol HTTP request rejection.
// - Full LKVM control gateway protocol support (ping/get_status/set_policy/set_passthrough/
//   toggle_passthrough/set_mouse_mode/release_all/move_px/move_abs/move_rel/mouse_down/
//   mouse_up/click/wheel/key_down/key_up/key_tap/type_text/send_input).
// - Automatic Priority 2 Takeover Lease on TCP `start` (when `priority: 2` OR ScriptBridge-style
//   `game_type`/`ttl_ms` without `priority: 3`), complete with TTL watchdog & disconnect cleanup.
class LocalControlGateway {
public:
    using StatusProvider = std::function<GatewayExternalStatus()>;
    using FrameSizeProvider = std::function<std::pair<int, int>()>;
    using PassthroughHandler = std::function<bool(bool set_explicit, bool desired_enabled)>;
    using MouseModeHandler = std::function<bool(hid::HidMouseMode mode)>;

    explicit LocalControlGateway(std::shared_ptr<hid::HidArbiter> arbiter);
    ~LocalControlGateway();

    LocalControlGateway(const LocalControlGateway&) = delete;
    LocalControlGateway& operator=(const LocalControlGateway&) = delete;

    void set_status_provider(StatusProvider fn);
    void set_frame_size_provider(FrameSizeProvider fn);
    void set_passthrough_handler(PassthroughHandler fn);
    void set_mouse_mode_handler(MouseModeHandler fn);

    bool start(const GatewayConfig& cfg, std::string* err_out = nullptr);
    void stop();

    [[nodiscard]] bool is_running() const noexcept { return running_.load(std::memory_order_acquire); }
    [[nodiscard]] GatewayRuntimeStatus status() const;

private:
    struct ClientSession;
    struct ClientRecord;

    void stop_locked();
    void reap_finished_clients();
    void tcp_accept_loop();
    void handle_tcp_client(std::shared_ptr<ClientRecord> rec);
    void udp_recv_loop();
    void p2_watchdog_loop();
    std::string dispatch_json_line(const std::string& raw_line,
                                   ClientSession& session,
                                   const GatewayConfig& cfg_snap,
                                   bool& suppress_reply,
                                   bool& close_connection);
    bool is_p2_owner_and_touch(ClientSession& session, bool refresh_activity);
    void purge_stale_p2_lease_locked();
    bool resolve_caller_for_step(ClientSession& session,
                                 hid::ArbiterCaller& caller_out,
                                 std::string& fail_code,
                                 std::string& fail_err);
    void revoke_p2_lease_if_owner(uint64_t session_id, bool sync_arbiter);
    void cleanup_session_held_inputs(ClientSession& session);
    bool sleep_interruptible_ms(double ms,
                                ClientSession& session,
                                std::chrono::steady_clock::time_point request_deadline,
                                std::string* abort_code_out = nullptr,
                                std::string* abort_err_out = nullptr) const;
    GatewayConfig config_snapshot() const;

    std::shared_ptr<hid::HidArbiter> arbiter_;
    std::mutex lifecycle_mu_;

    mutable std::mutex cb_mu_;
    StatusProvider status_provider_;
    FrameSizeProvider frame_size_provider_;
    PassthroughHandler passthrough_handler_;
    MouseModeHandler mouse_mode_handler_;

    std::atomic<bool> running_{false};
    std::atomic<bool> stop_requested_{false};
    std::atomic<int> tcp_client_count_{0};
    std::atomic<uint64_t> total_requests_{0};
    std::atomic<uint64_t> next_session_id_{1};

    mutable std::mutex state_mu_;
    GatewayConfig cfg_{};
    std::string state_ = "stopped";
    std::string last_error_;

    // Single-owner Priority 2 Takeover Lease state + TTL watchdog
    mutable std::mutex p2_mu_;
    std::condition_variable p2_cv_;
    uint64_t p2_owner_id_ = 0;
    int p2_ttl_ms_ = kDefaultP2LeaseTtlMs;
    std::chrono::steady_clock::time_point p2_last_activity_{};
    std::string p2_label_;
    std::string p2_phase_;

    std::uintptr_t tcp_listen_sock_ = static_cast<std::uintptr_t>(~0ULL);
    std::uintptr_t udp_sock_ = static_cast<std::uintptr_t>(~0ULL);
    std::thread tcp_thread_;
    std::thread udp_thread_;
    std::thread watchdog_thread_;

    std::mutex clients_mu_;
    std::vector<std::shared_ptr<ClientRecord>> active_clients_;
};

} // namespace lkvm::gateway
