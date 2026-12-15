#pragma once

#include "lkvm/gateway/control_gateway.hpp"
#include "lkvm/hid/hid_arbiter.hpp"
#include "lkvm/hid/i_hid_device.hpp"
#include "lkvm/shm/frame_shm_writer.hpp"
#include "lkvm/wol/wol_sender.hpp"

#include <obs-module.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace obs_lkvm {

// Independent OBS runtime identifiers
constexpr const char* kFilterSourceId    = "obs_lkvm_filter";
constexpr const char* kFilterDisplayName = "OBS LKVM (SHM & KVM)";
constexpr const char* kDockId            = "obs_lkvm_dock";
constexpr const char* kDockTitle         = "OBS LKVM";
constexpr const char* kConfigFolderName  = "ObsLkvm";

struct LkvmConfig {
    // HID backend
    bool hid_enabled = true;
    lkvm::hid::HidBackendKind hid_backend = lkvm::hid::HidBackendKind::ObserveOnly;
    std::string esp32_udp_host = "192.168.1.50";
    int esp32_udp_port = 24800;
    std::string serial_port;
    int esp32_serial_baud = 921600;
    int ch9329_baud = 0; // 0 = auto (9600/115200)

    // SHM frame exporter
    bool shm_enabled = true;
    std::string shm_name = lkvm::shm::kDefaultShmName;

    // 24901 Control Gateway
    bool gateway_enabled = true;
    int gateway_port = lkvm::gateway::kDefaultGatewayPort;
    std::string gateway_token; // Optional (default empty = non-privileged ops allowed)
    bool allow_unauthenticated_privileged = false;
    bool human_priority = true;

    // KVM passthrough control (false = inline OBS preview canvas, true = standalone popup window)
    bool kvm_popup_window = false;
    uint32_t passthrough_hotkey_vk = 0xA3; // VK_RCONTROL (Right Ctrl)
    bool default_relative_mouse = false;

    // Wake-on-LAN
    std::string wol_mac;
    std::string wol_broadcast = "auto";
    std::string wol_ports = "9,7";
};

struct LkvmTelemetrySnapshot {
    bool filter_attached = false;
    std::string parent_source_name;
    std::string parent_source_id;
    uint32_t raw_width = 0;
    uint32_t raw_height = 0;
    double obs_canvas_fps = 0.0;
    double actual_capture_fps = 0.0;
    double readback_med_ms = 0.0;
    double shm_convert_med_ms = 0.0;
    uint64_t rendered_frames = 0;

    // Live LKVM core snapshots
    lkvm::hid::ArbiterSnapshot arbiter{};
    lkvm::shm::ShmWriterStatus shm{};
    lkvm::gateway::GatewayRuntimeStatus gateway{};
};

// Plugin-wide singleton coordinator owning HidArbiter, active IHidDevice, FrameShmWriter,
// LocalControlGateway, persistent %LOCALAPPDATA%\ObsLkvm\config.json, and filter/KVM bindings.
class LkvmBridge {
public:
    static LkvmBridge& instance();

    void initialize(const std::string& plugin_dir_utf8);
    void request_ui_shutdown();
    void shutdown();

    [[nodiscard]] std::filesystem::path config_dir() const;
    [[nodiscard]] std::string plugin_dir() const;

    [[nodiscard]] LkvmConfig config() const;
    void update_and_apply_config(const LkvmConfig& new_cfg,
                                 bool apply_hid = true,
                                 bool apply_shm = true,
                                 bool apply_gateway = true);
    void update_and_apply_config_async(const LkvmConfig& new_cfg,
                                       bool apply_hid,
                                       bool apply_shm,
                                       bool apply_gateway,
                                       std::function<void()> on_done = {});
    void save_config();

    [[nodiscard]] std::shared_ptr<lkvm::hid::HidArbiter> arbiter() const { return arbiter_; }
    lkvm::shm::FrameShmWriter& shm_writer() noexcept { return shm_writer_; }
    lkvm::gateway::LocalControlGateway& gateway() noexcept { return *gateway_; }

    // Fast lock-free check used by OBS render thread to bypass GPU staging when SHM is off.
    [[nodiscard]] bool is_shm_export_active() const noexcept {
        return shm_export_active_.load(std::memory_order_acquire);
    }

    // Async joinable worker queue for UI blocking ops (Ping / WOL / Reconnect / HID switch)
    bool post_async_task(std::function<void()> task);
    [[nodiscard]] bool is_ui_closing() const noexcept { return ui_closing_.load(std::memory_order_acquire); }
    [[nodiscard]] bool is_ui_sync_aborted() const noexcept {
        return ui_closing_.load(std::memory_order_acquire) ||
               ui_sync_abort_.load(std::memory_order_acquire);
    }
    void with_ui_dispatch_guard(const std::function<void()>& fn) const;

    // Wait helper for non-blocking QueuedConnection UI round-trips (eliminates BlockingQueuedConnection deadlocks).
    struct UiSyncWaitState {
        std::mutex mu;
        std::condition_variable cv;
        bool done = false;
        bool result = false;
    };
    bool wait_ui_sync(const std::shared_ptr<UiSyncWaitState>& state, int timeout_ms) const;
    void notify_ui_sync_abort() noexcept;

    void publish_filter_telemetry(const LkvmTelemetrySnapshot& filter_part);
    [[nodiscard]] LkvmTelemetrySnapshot telemetry() const;

    // Active filter & parent source weak-ref registry (single canonical primary selection)
    void register_filter(obs_source_t* filter_src);
    void update_filter_parent(obs_source_t* filter_src, obs_source_t* parent_src);
    void unregister_filter(obs_source_t* filter_src);
    [[nodiscard]] bool is_primary_shm_filter(obs_source_t* filter_src) const;
    bool detach_all_active_filters();
    obs_source_t* get_active_filter_ref() const;
    // Returns addref'd parent video source of the primary active filter (caller MUST obs_source_release!)
    obs_source_t* get_active_parent_source_ref() const;

    // Gateway <-> KVM Window UI synchronization hooks
    using UiPassthroughFn = std::function<bool(bool set_explicit, bool desired_enabled)>;
    using UiMouseModeFn = std::function<bool(lkvm::hid::HidMouseMode mode)>;
    using UiEstopDisarmFn = std::function<void()>;
    void set_kvm_ui_hooks(UiPassthroughFn passthrough_fn,
                          UiMouseModeFn mouse_mode_fn,
                          UiEstopDisarmFn estop_disarm_fn = {});
    void clear_kvm_ui_hooks();

private:
    LkvmBridge();
    ~LkvmBridge();

    struct FilterEntry {
        obs_weak_source_t* filter_weak = nullptr;
        obs_weak_source_t* parent_weak = nullptr;
    };

    obs_source_t* get_primary_filter_ref_locked(std::vector<obs_source_t*>& discard_refs,
                                                obs_weak_source_t** out_parent_weak = nullptr) const;
    void load_config_locked();
    void save_config_locked() const;
    void apply_hid(const LkvmConfig& cfg);
    void apply_shm(const LkvmConfig& cfg);
    void apply_gateway(const LkvmConfig& cfg);
    void async_worker_loop();
    void f7_monitor_loop();

    mutable std::mutex mu_;
    mutable std::mutex hid_apply_mu_;
    mutable std::mutex shm_apply_mu_;
    mutable std::mutex gw_apply_mu_;
    bool initialized_ = false;
    std::string plugin_dir_;
    std::filesystem::path config_dir_;
    LkvmConfig cfg_{};
    std::string active_gw_token_;
    bool active_gw_allow_unauth_priv_ = false;

    std::shared_ptr<lkvm::hid::HidArbiter> arbiter_;
    lkvm::shm::FrameShmWriter shm_writer_;
    std::unique_ptr<lkvm::gateway::LocalControlGateway> gateway_;
    std::atomic<bool> shm_export_active_{false};

    mutable std::mutex ui_dispatch_mu_;
    mutable std::condition_variable ui_hooks_cv_;
    int in_flight_ui_hooks_ = 0;
    std::atomic<bool> ui_closing_{false};
    std::atomic<bool> ui_sync_abort_{false};
    mutable std::mutex ui_sync_waiters_mu_;
    mutable std::vector<std::weak_ptr<UiSyncWaitState>> ui_sync_waiters_;
    UiPassthroughFn kvm_passthrough_fn_;
    UiMouseModeFn kvm_mouse_mode_fn_;
    UiEstopDisarmFn kvm_estop_disarm_fn_;

    std::mutex async_mu_;
    std::condition_variable async_cv_;
    std::atomic<bool> async_stopping_{false};
    std::deque<std::function<void()>> async_queue_;
    std::thread async_thread_;

    std::mutex f7_mu_;
    std::condition_variable f7_cv_;
    std::atomic<bool> f7_stopping_{false};
    std::thread f7_thread_;

    mutable std::mutex tele_mu_;
    LkvmTelemetrySnapshot filter_tele_{};
    std::atomic<uint32_t> live_frame_w_{0};
    std::atomic<uint32_t> live_frame_h_{0};

    mutable std::mutex filter_mu_;
    std::vector<FilterEntry> active_filters_;
};

} // namespace obs_lkvm
