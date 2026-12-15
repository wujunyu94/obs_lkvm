#include "lkvm_bridge.hpp"
#include "lkvm/hid/ch9329_hid_device.hpp"
#include "lkvm/hid/esp32_hid_device.hpp"

#include <nlohmann/json.hpp>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>

#include <algorithm>
#include <fstream>

namespace obs_lkvm {

namespace {

using json = nlohmann::json;

std::filesystem::path resolve_local_app_data() {
    PWSTR wide_path = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &wide_path)) && wide_path) {
        std::filesystem::path p(wide_path);
        CoTaskMemFree(wide_path);
        return p / kConfigFolderName;
    }
    if (wide_path) CoTaskMemFree(wide_path);
    return std::filesystem::temp_directory_path() / kConfigFolderName;
}

} // namespace

LkvmBridge& LkvmBridge::instance() {
    static LkvmBridge s;
    return s;
}

LkvmBridge::LkvmBridge()
    : arbiter_(std::make_shared<lkvm::hid::HidArbiter>()),
      gateway_(std::make_unique<lkvm::gateway::LocalControlGateway>(arbiter_)) {}

LkvmBridge::~LkvmBridge() {
    shutdown();
}

void LkvmBridge::initialize(const std::string& plugin_dir_utf8) {
    LkvmConfig initial_cfg{};
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (initialized_) return;
        plugin_dir_ = plugin_dir_utf8;
        config_dir_ = resolve_local_app_data();
        std::error_code ec;
        std::filesystem::create_directories(config_dir_, ec);

        load_config_locked();
        initial_cfg = cfg_;
        initialized_ = true;
    }

    gateway_->set_status_provider([this]() -> lkvm::gateway::GatewayExternalStatus {
        const auto t = telemetry();
        lkvm::gateway::GatewayExternalStatus st{};
        st.passthrough = t.arbiter.human_passthrough;
        st.mouse_mode = lkvm::hid::to_string(t.arbiter.mouse_mode);
        st.frame_width = t.raw_width > 0 ? static_cast<int>(t.raw_width) : 1920;
        st.frame_height = t.raw_height > 0 ? static_cast<int>(t.raw_height) : 1080;
        st.shm_name = t.shm.name;
        st.shm_open = t.shm.open;
        st.shm_seq = t.shm.seq;
        st.takeover_active = t.arbiter.takeover_active;
        st.emergency_stopped = t.arbiter.emergency_stopped;
        st.arbiter_owner = lkvm::hid::to_string(t.arbiter.active_owner);
        return st;
    });

    gateway_->set_frame_size_provider([this]() -> std::pair<int, int> {
        const uint32_t w = live_frame_w_.load(std::memory_order_relaxed);
        const uint32_t h = live_frame_h_.load(std::memory_order_relaxed);
        return {w > 0 ? static_cast<int>(w) : 1920, h > 0 ? static_cast<int>(h) : 1080};
    });

    gateway_->set_passthrough_handler([this](bool set_explicit, bool desired_enabled) -> bool {
        UiPassthroughFn fn;
        {
            std::lock_guard<std::mutex> lk(ui_dispatch_mu_);
            if (!is_ui_sync_aborted() && kvm_passthrough_fn_) {
                fn = kvm_passthrough_fn_;
                ++in_flight_ui_hooks_;
            }
        }
        if (fn) {
            struct HookGuard {
                LkvmBridge* self;
                ~HookGuard() {
                    std::lock_guard<std::mutex> lk(self->ui_dispatch_mu_);
                    if (--self->in_flight_ui_hooks_ == 0) self->ui_hooks_cv_.notify_all();
                }
            } hg{this};
            return fn(set_explicit, desired_enabled);
        }
        arbiter_->set_human_passthrough(set_explicit ? desired_enabled : !arbiter_->human_passthrough());
        return arbiter_->human_passthrough();
    });

    gateway_->set_mouse_mode_handler([this](lkvm::hid::HidMouseMode mode) -> bool {
        UiMouseModeFn fn;
        {
            std::lock_guard<std::mutex> lk(ui_dispatch_mu_);
            if (!ui_closing_.load(std::memory_order_acquire) && kvm_mouse_mode_fn_) {
                fn = kvm_mouse_mode_fn_;
                ++in_flight_ui_hooks_;
            }
        }
        if (fn) {
            struct HookGuard {
                LkvmBridge* self;
                ~HookGuard() {
                    std::lock_guard<std::mutex> lk(self->ui_dispatch_mu_);
                    if (--self->in_flight_ui_hooks_ == 0) self->ui_hooks_cv_.notify_all();
                }
            } hg{this};
            return fn(mode);
        }
        return true;
    });

    async_stopping_.store(false, std::memory_order_release);
    ui_closing_.store(false, std::memory_order_release);
    ui_sync_abort_.store(false, std::memory_order_release);
    async_thread_ = std::thread(&LkvmBridge::async_worker_loop, this);

    f7_stopping_.store(false, std::memory_order_release);
    f7_thread_ = std::thread(&LkvmBridge::f7_monitor_loop, this);

    if (arbiter_) {
        (void)arbiter_->set_mouse_mode(
            initial_cfg.default_relative_mouse ? lkvm::hid::HidMouseMode::Relative
                                               : lkvm::hid::HidMouseMode::Absolute,
            lkvm::hid::ArbiterCaller::Human, true);
    }
    update_and_apply_config(initial_cfg, /*apply_hid=*/true, /*apply_shm=*/true, /*apply_gateway=*/true);
}

void LkvmBridge::notify_ui_sync_abort() noexcept {
    ui_sync_abort_.store(true, std::memory_order_release);
    std::vector<std::shared_ptr<UiSyncWaitState>> live;
    {
        std::lock_guard<std::mutex> lk(ui_sync_waiters_mu_);
        for (auto it = ui_sync_waiters_.begin(); it != ui_sync_waiters_.end();) {
            if (auto sp = it->lock()) {
                live.push_back(std::move(sp));
                ++it;
            } else {
                it = ui_sync_waiters_.erase(it);
            }
        }
    }
    for (auto& sp : live) {
        {
            std::lock_guard<std::mutex> lk(sp->mu);
        }
        sp->cv.notify_all();
    }
}

bool LkvmBridge::wait_ui_sync(const std::shared_ptr<UiSyncWaitState>& state, int timeout_ms) const {
    if (!state) return false;
    {
        std::lock_guard<std::mutex> lk(ui_sync_waiters_mu_);
        ui_sync_waiters_.erase(
            std::remove_if(ui_sync_waiters_.begin(), ui_sync_waiters_.end(),
                           [](const std::weak_ptr<UiSyncWaitState>& w) { return w.expired(); }),
            ui_sync_waiters_.end());
        ui_sync_waiters_.push_back(state);
    }
    std::unique_lock<std::mutex> lk(state->mu);
    const auto pred = [&]() { return state->done || is_ui_sync_aborted(); };
    if (!pred()) {
        state->cv.wait_for(lk, std::chrono::milliseconds(std::clamp(timeout_ms, 50, 5000)), pred);
    }
    return state->done && state->result;
}

void LkvmBridge::request_ui_shutdown() {
    {
        std::lock_guard<std::mutex> lk(ui_dispatch_mu_);
        ui_closing_.store(true, std::memory_order_release);
        kvm_passthrough_fn_ = nullptr;
        kvm_mouse_mode_fn_ = nullptr;
        kvm_estop_disarm_fn_ = nullptr;
    }
    notify_ui_sync_abort();
    // Wait for any in-flight gateway/F7 UI hook callbacks to exit BEFORE the Qt Dock is destroyed.
    {
        std::unique_lock<std::mutex> lk(ui_dispatch_mu_);
        ui_hooks_cv_.wait_for(lk, std::chrono::milliseconds(1500), [&]() {
            return in_flight_ui_hooks_ == 0;
        });
    }
    if (arbiter_) {
        arbiter_->set_human_passthrough(false);
    }
}

void LkvmBridge::shutdown() {
    request_ui_shutdown();

    // Signal async_thread_ to stop BEFORE stopping subsystems so no queued apply_hid/apply_shm/
    // apply_gateway job can launch new threads after shutdown begins.
    async_stopping_.store(true, std::memory_order_release);
    async_cv_.notify_all();

    f7_stopping_.store(true, std::memory_order_release);
    f7_cv_.notify_all();
    if (f7_thread_.joinable()) {
        f7_thread_.join();
    }

    // Stop active HID device BEFORE joining async_thread_ so any in-flight arbiter_->ping()
    // wakes up immediately instead of blocking OBS shutdown until ping timeout!
    if (arbiter_) {
        auto dev = arbiter_->device();
        arbiter_->set_device(nullptr);
        if (dev) dev->stop();
    }

    if (async_thread_.joinable()) {
        async_thread_.join();
    }

    // Now single-threaded (zero concurrent apply_* workers): stop gateway, any final HID device, and SHM.
    {
        std::lock_guard<std::mutex> glk(gw_apply_mu_);
        if (gateway_) {
            gateway_->stop();
        }
    }

    if (arbiter_) {
        auto dev2 = arbiter_->device();
        arbiter_->set_device(nullptr);
        if (dev2) dev2->stop();
    }

    shm_export_active_.store(false, std::memory_order_release);
    shm_writer_.close();

    std::vector<FilterEntry> leftover_filters;
    {
        std::lock_guard<std::mutex> lk(filter_mu_);
        leftover_filters.swap(active_filters_);
    }
    for (auto& e : leftover_filters) {
        if (e.parent_weak) obs_weak_source_release(e.parent_weak);
        if (e.filter_weak) obs_weak_source_release(e.filter_weak);
    }

    std::lock_guard<std::mutex> lk(mu_);
    initialized_ = false;
}

std::filesystem::path LkvmBridge::config_dir() const {
    std::lock_guard<std::mutex> lk(mu_);
    return config_dir_;
}

std::string LkvmBridge::plugin_dir() const {
    std::lock_guard<std::mutex> lk(mu_);
    return plugin_dir_;
}

LkvmConfig LkvmBridge::config() const {
    std::lock_guard<std::mutex> lk(mu_);
    return cfg_;
}

void LkvmBridge::load_config_locked() {
    const auto path = config_dir_ / "config.json";
    std::ifstream ifs(path);
    if (!ifs.is_open()) return;
    try {
        const auto j = json::parse(ifs);
        if (!j.is_object()) return;

        auto read_bool = [&](const char* k, bool def) -> bool {
            const auto it = j.find(k);
            return (it != j.end() && it->is_boolean()) ? it->get<bool>() : def;
        };
        auto read_str = [&](const char* k, const std::string& def) -> std::string {
            const auto it = j.find(k);
            return (it != j.end() && it->is_string()) ? it->get<std::string>() : def;
        };
        auto read_int = [&](const char* k, int def, int lo, int hi) -> int {
            const auto it = j.find(k);
            if (it == j.end() || !it->is_number_integer()) return def;
            const auto v = it->get<int64_t>();
            return static_cast<int>(std::clamp<int64_t>(v, lo, hi));
        };
        auto read_u32 = [&](const char* k, uint32_t def) -> uint32_t {
            const auto it = j.find(k);
            if (it == j.end() || !it->is_number_integer()) return def;
            const auto v = it->get<int64_t>();
            return (v > 0 && v <= 0xFF) ? static_cast<uint32_t>(v) : def;
        };

        LkvmConfig tmp = cfg_;
        tmp.hid_enabled = read_bool("hid_enabled", tmp.hid_enabled);
        if (const auto it = j.find("hid_backend"); it != j.end() && it->is_string()) {
            tmp.hid_backend = lkvm::hid::hid_backend_from_string(it->get<std::string>());
        }
        tmp.esp32_udp_host = read_str("esp32_udp_host", tmp.esp32_udp_host);
        tmp.esp32_udp_port = read_int("esp32_udp_port", tmp.esp32_udp_port, 1, 65535);
        tmp.serial_port = read_str("serial_port", tmp.serial_port);
        tmp.esp32_serial_baud = read_int("esp32_serial_baud", tmp.esp32_serial_baud, 1200, 4000000);
        tmp.ch9329_baud = read_int("ch9329_baud", tmp.ch9329_baud, 0, 1000000);
        tmp.shm_enabled = read_bool("shm_enabled", tmp.shm_enabled);
        tmp.shm_name = read_str("shm_name", tmp.shm_name);
        tmp.gateway_enabled = read_bool("gateway_enabled", tmp.gateway_enabled);
        tmp.gateway_port = read_int("gateway_port", tmp.gateway_port, 1024, 65535);
        tmp.gateway_token = read_str("gateway_token", tmp.gateway_token);
        tmp.allow_unauthenticated_privileged = read_bool("allow_unauthenticated_privileged",
                                                         tmp.allow_unauthenticated_privileged);
        tmp.human_priority = read_bool("human_priority", tmp.human_priority);
        tmp.kvm_popup_window = read_bool("kvm_popup_window", tmp.kvm_popup_window);
        tmp.passthrough_hotkey_vk = read_u32("passthrough_hotkey_vk", tmp.passthrough_hotkey_vk);
        tmp.default_relative_mouse = read_bool("default_relative_mouse", tmp.default_relative_mouse);
        tmp.wol_mac = read_str("wol_mac", tmp.wol_mac);
        tmp.wol_broadcast = read_str("wol_broadcast", tmp.wol_broadcast);
        tmp.wol_ports = read_str("wol_ports", tmp.wol_ports);
        cfg_ = std::move(tmp);
    } catch (const std::exception&) {
    }
}

void LkvmBridge::save_config_locked() const {
    const auto path = config_dir_ / "config.json";
    const auto tmp_path = config_dir_ / "config.json.tmp";
    try {
        const json j{
            {"hid_enabled", cfg_.hid_enabled},
            {"hid_backend", lkvm::hid::to_string(cfg_.hid_backend)},
            {"esp32_udp_host", cfg_.esp32_udp_host},
            {"esp32_udp_port", cfg_.esp32_udp_port},
            {"serial_port", cfg_.serial_port},
            {"esp32_serial_baud", cfg_.esp32_serial_baud},
            {"ch9329_baud", cfg_.ch9329_baud},
            {"shm_enabled", cfg_.shm_enabled},
            {"shm_name", cfg_.shm_name},
            {"gateway_enabled", cfg_.gateway_enabled},
            {"gateway_port", cfg_.gateway_port},
            {"gateway_token", cfg_.gateway_token},
            {"allow_unauthenticated_privileged", cfg_.allow_unauthenticated_privileged},
            {"human_priority", cfg_.human_priority},
            {"kvm_popup_window", cfg_.kvm_popup_window},
            {"passthrough_hotkey_vk", cfg_.passthrough_hotkey_vk},
            {"default_relative_mouse", cfg_.default_relative_mouse},
            {"wol_mac", cfg_.wol_mac},
            {"wol_broadcast", cfg_.wol_broadcast},
            {"wol_ports", cfg_.wol_ports},
        };
        const std::string body = j.dump(2, ' ', false, json::error_handler_t::replace);
        {
            std::ofstream ofs(tmp_path, std::ios::binary | std::ios::trunc);
            if (!ofs.is_open()) return;
            ofs.write(body.data(), static_cast<std::streamsize>(body.size()));
            ofs.flush();
            if (!ofs.good()) return;
        }
        const std::wstring src_w = tmp_path.wstring();
        const std::wstring dst_w = path.wstring();
        MoveFileExW(src_w.c_str(), dst_w.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
    } catch (const std::exception&) {
    }
}

void LkvmBridge::save_config() {
    std::lock_guard<std::mutex> lk(mu_);
    save_config_locked();
}

void LkvmBridge::apply_hid(const LkvmConfig& cfg) {
    std::lock_guard<std::mutex> alk(hid_apply_mu_);
    auto old_dev = arbiter_->device();
    std::shared_ptr<lkvm::hid::IHidDevice> new_dev;

    if (!cfg.hid_enabled || cfg.hid_backend == lkvm::hid::HidBackendKind::ObserveOnly) {
        new_dev = std::make_shared<lkvm::hid::NullHidDevice>();
    } else if (cfg.hid_backend == lkvm::hid::HidBackendKind::Esp32Udp) {
        lkvm::hid::Esp32Config ec{};
        ec.use_udp = true;
        ec.udp_host = cfg.esp32_udp_host;
        ec.udp_port = cfg.esp32_udp_port;
        new_dev = std::make_shared<lkvm::hid::Esp32HidDevice>(ec);
    } else if (cfg.hid_backend == lkvm::hid::HidBackendKind::Esp32Serial) {
        lkvm::hid::Esp32Config ec{};
        ec.use_udp = false;
        ec.serial_port = cfg.serial_port;
        ec.serial_baudrate = cfg.esp32_serial_baud;
        new_dev = std::make_shared<lkvm::hid::Esp32HidDevice>(ec);
    } else if (cfg.hid_backend == lkvm::hid::HidBackendKind::Ch9329Serial) {
        lkvm::hid::Ch9329DeviceConfig cc{};
        cc.port = cfg.serial_port;
        cc.baudrate = cfg.ch9329_baud;
        new_dev = std::make_shared<lkvm::hid::Ch9329HidDevice>(cc);
    } else {
        new_dev = std::make_shared<lkvm::hid::NullHidDevice>();
    }

    arbiter_->set_device(new_dev);
    if (old_dev) {
        old_dev->stop();
    }
    if (new_dev && !async_stopping_.load(std::memory_order_acquire)) {
        new_dev->start();
    }
}

void LkvmBridge::apply_shm(const LkvmConfig& cfg) {
    std::lock_guard<std::mutex> alk(shm_apply_mu_);
    if (!cfg.shm_enabled || async_stopping_.load(std::memory_order_acquire)) {
        shm_export_active_.store(false, std::memory_order_release);
        shm_writer_.close();
        return;
    }
    const std::string target_name = cfg.shm_name.empty() ? std::string(lkvm::shm::kDefaultShmName) : cfg.shm_name;
    const auto st = shm_writer_.status();
    if (st.open && st.name == target_name) {
        shm_export_active_.store(true, std::memory_order_release);
        return;
    }
    std::string err;
    if (!shm_writer_.open(target_name, &err)) {
        shm_export_active_.store(false, std::memory_order_release);
        blog(LOG_WARNING, "[obs-lkvm] SHM open failed (%s): %s", target_name.c_str(), err.c_str());
    } else {
        shm_export_active_.store(true, std::memory_order_release);
        blog(LOG_INFO, "[obs-lkvm] SHM writer opened: '%s' (33.5 MiB dual-slot)", target_name.c_str());
    }
}

void LkvmBridge::apply_gateway(const LkvmConfig& cfg) {
    std::lock_guard<std::mutex> alk(gw_apply_mu_);
    arbiter_->set_human_priority(cfg.human_priority);
    if (!cfg.gateway_enabled || async_stopping_.load(std::memory_order_acquire)) {
        notify_ui_sync_abort();
        gateway_->stop();
        if (!ui_closing_.load(std::memory_order_acquire)) {
            ui_sync_abort_.store(false, std::memory_order_release);
        }
        active_gw_token_.clear();
        active_gw_allow_unauth_priv_ = false;
        return;
    }
    const int target_port = std::clamp(cfg.gateway_port > 0 ? cfg.gateway_port : lkvm::gateway::kDefaultGatewayPort, 1, 65535);
    const auto st = gateway_->status();
    if (st.running && st.port == target_port &&
        active_gw_token_ == cfg.gateway_token &&
        active_gw_allow_unauth_priv_ == cfg.allow_unauthenticated_privileged) {
        return;
    }
    notify_ui_sync_abort();
    gateway_->stop();
    if (async_stopping_.load(std::memory_order_acquire)) {
        active_gw_token_.clear();
        active_gw_allow_unauth_priv_ = false;
        return;
    }
    if (!ui_closing_.load(std::memory_order_acquire)) {
        ui_sync_abort_.store(false, std::memory_order_release);
    }

    lkvm::gateway::GatewayConfig gc{};
    gc.host = "127.0.0.1";
    gc.port = target_port;
    gc.token = cfg.gateway_token;
    gc.allow_unauthenticated_privileged = cfg.allow_unauthenticated_privileged;
    gc.human_priority = cfg.human_priority;
    std::string err;
    if (!gateway_->start(gc, &err)) {
        blog(LOG_WARNING, "[obs-lkvm] Control Gateway failed on 127.0.0.1:%d: %s", gc.port, err.c_str());
    } else {
        active_gw_token_ = cfg.gateway_token;
        active_gw_allow_unauth_priv_ = cfg.allow_unauthenticated_privileged;
        blog(LOG_INFO, "[obs-lkvm] Control Gateway listening on 127.0.0.1:%d (TCP NDJSON + UDP JSON, token=%s)",
             gc.port, gc.token.empty() ? "OFF" : "ON");
    }
}

void LkvmBridge::update_and_apply_config(const LkvmConfig& new_cfg,
                                         bool apply_hid_flag,
                                         bool apply_shm_flag,
                                         bool apply_gateway_flag) {
    LkvmConfig snapshot_cfg;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cfg_ = new_cfg;
        save_config_locked();
        snapshot_cfg = cfg_;
    }

    if (apply_hid_flag) apply_hid(snapshot_cfg);
    if (apply_shm_flag) apply_shm(snapshot_cfg);
    if (apply_gateway_flag) apply_gateway(snapshot_cfg);
}

void LkvmBridge::update_and_apply_config_async(const LkvmConfig& new_cfg,
                                               bool apply_hid_flag,
                                               bool apply_shm_flag,
                                               bool apply_gateway_flag,
                                               std::function<void()> on_done) {
    LkvmConfig snapshot_cfg;
    {
        std::lock_guard<std::mutex> lk(mu_);
        cfg_ = new_cfg;
        save_config_locked();
        snapshot_cfg = cfg_;
    }
    if (async_stopping_.load(std::memory_order_acquire)) {
        return;
    }
    (void)post_async_task([this, snapshot_cfg, apply_hid_flag, apply_shm_flag, apply_gateway_flag,
                           on_done = std::move(on_done)]() {
        if (async_stopping_.load(std::memory_order_acquire)) return;
        if (apply_hid_flag) apply_hid(snapshot_cfg);
        if (apply_shm_flag) apply_shm(snapshot_cfg);
        if (apply_gateway_flag) apply_gateway(snapshot_cfg);
        if (on_done) on_done();
    });
}

bool LkvmBridge::post_async_task(std::function<void()> task) {
    if (async_stopping_.load(std::memory_order_acquire)) return false;
    {
        std::lock_guard<std::mutex> lk(async_mu_);
        if (async_stopping_.load(std::memory_order_acquire)) return false;
        async_queue_.push_back(std::move(task));
    }
    async_cv_.notify_one();
    return true;
}

void LkvmBridge::with_ui_dispatch_guard(const std::function<void()>& fn) const {
    std::lock_guard<std::mutex> lk(ui_dispatch_mu_);
    if (!ui_closing_.load(std::memory_order_acquire) && fn) {
        fn();
    }
}

void LkvmBridge::async_worker_loop() {
    while (true) {
        std::function<void()> job;
        {
            std::unique_lock<std::mutex> lk(async_mu_);
            async_cv_.wait(lk, [&]() {
                return async_stopping_.load(std::memory_order_acquire) || !async_queue_.empty();
            });
            if (async_stopping_.load(std::memory_order_acquire)) break;
            job = std::move(async_queue_.front());
            async_queue_.pop_front();
        }
        try {
            if (job) job();
        } catch (const std::exception& ex) {
            blog(LOG_ERROR, "[obs-lkvm] Async task exception: %s", ex.what());
        }
    }
}

void LkvmBridge::f7_monitor_loop() {
    bool prev_down = (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
    while (!f7_stopping_.load(std::memory_order_acquire)) {
        {
            std::unique_lock<std::mutex> lk(f7_mu_);
            f7_cv_.wait_for(lk, std::chrono::milliseconds(5), [&]() {
                return f7_stopping_.load(std::memory_order_acquire);
            });
            if (f7_stopping_.load(std::memory_order_acquire)) break;
        }
        const bool down = (GetAsyncKeyState(VK_F7) & 0x8000) != 0;
        if (down && !prev_down) {
            if (arbiter_ && !arbiter_->emergency_stopped()) {
                arbiter_->trigger_emergency_stop("F7");
                blog(LOG_WARNING, "[obs-lkvm] Global F7 emergency stop triggered.");
                UiEstopDisarmFn disarm_fn;
                {
                    std::lock_guard<std::mutex> lk(ui_dispatch_mu_);
                    if (!ui_closing_.load(std::memory_order_acquire) && kvm_estop_disarm_fn_) {
                        disarm_fn = kvm_estop_disarm_fn_;
                        ++in_flight_ui_hooks_;
                    }
                }
                if (disarm_fn) {
                    struct HookGuard {
                        LkvmBridge* self;
                        ~HookGuard() {
                            std::lock_guard<std::mutex> lk(self->ui_dispatch_mu_);
                            if (--self->in_flight_ui_hooks_ == 0) self->ui_hooks_cv_.notify_all();
                        }
                    } hg{this};
                    try { disarm_fn(); } catch (const std::exception&) {}
                }
            }
        }
        prev_down = down;
    }
}

void LkvmBridge::publish_filter_telemetry(const LkvmTelemetrySnapshot& filter_part) {
    live_frame_w_.store(filter_part.raw_width, std::memory_order_relaxed);
    live_frame_h_.store(filter_part.raw_height, std::memory_order_relaxed);
    std::lock_guard<std::mutex> lk(tele_mu_);
    filter_tele_ = filter_part;
}

LkvmTelemetrySnapshot LkvmBridge::telemetry() const {
    LkvmTelemetrySnapshot snap{};
    {
        std::lock_guard<std::mutex> lk(tele_mu_);
        snap = filter_tele_;
    }
    if (arbiter_) {
        snap.arbiter = arbiter_->snapshot();
    }
    snap.shm = shm_writer_.status();
    if (gateway_) {
        snap.gateway = gateway_->status();
    }
    return snap;
}

obs_source_t* LkvmBridge::get_primary_filter_ref_locked(std::vector<obs_source_t*>& discard_refs,
                                                        obs_weak_source_t** out_parent_weak) const {
    obs_source_t* fallback_flt = nullptr;
    obs_weak_source_t* fallback_parent = nullptr;
    for (const auto& e : active_filters_) {
        if (!e.filter_weak) continue;
        obs_source_t* ref = obs_weak_source_get_source(e.filter_weak);
        if (!ref) continue;
        if (obs_source_enabled(ref)) {
            if (fallback_flt) discard_refs.push_back(fallback_flt);
            if (out_parent_weak) *out_parent_weak = e.parent_weak;
            return ref;
        }
        if (!fallback_flt) {
            fallback_flt = ref;
            fallback_parent = e.parent_weak;
        } else {
            discard_refs.push_back(ref);
        }
    }
    if (out_parent_weak) *out_parent_weak = fallback_parent;
    return fallback_flt;
}

void LkvmBridge::register_filter(obs_source_t* filter_src) {
    if (!filter_src) return;
    obs_weak_source_t* ws = obs_source_get_weak_source(filter_src);
    if (!ws) return;
    std::lock_guard<std::mutex> lk(filter_mu_);
    active_filters_.push_back(FilterEntry{ws, nullptr});
}

void LkvmBridge::update_filter_parent(obs_source_t* filter_src, obs_source_t* parent_src) {
    if (!filter_src) return;
    obs_weak_source_t* new_pw = parent_src ? obs_source_get_weak_source(parent_src) : nullptr;
    obs_weak_source_t* old_pw = nullptr;
    std::vector<obs_source_t*> refs_to_release;
    {
        std::lock_guard<std::mutex> lk(filter_mu_);
        refs_to_release.reserve(active_filters_.size());
        for (auto& e : active_filters_) {
            obs_source_t* ref = e.filter_weak ? obs_weak_source_get_source(e.filter_weak) : nullptr;
            const bool match = (ref == filter_src);
            if (ref) refs_to_release.push_back(ref);
            if (match) {
                if (e.parent_weak != new_pw) {
                    old_pw = e.parent_weak;
                    e.parent_weak = new_pw;
                    new_pw = nullptr;
                }
                break;
            }
        }
    }
    for (obs_source_t* r : refs_to_release) obs_source_release(r);
    if (old_pw) obs_weak_source_release(old_pw);
    if (new_pw) obs_weak_source_release(new_pw);
}

void LkvmBridge::unregister_filter(obs_source_t* filter_src) {
    if (!filter_src) return;
    bool now_empty = false;
    std::vector<obs_source_t*> refs_to_release;
    std::vector<obs_weak_source_t*> weaks_to_release;
    {
        std::lock_guard<std::mutex> lk(filter_mu_);
        refs_to_release.reserve(active_filters_.size());
        for (auto it = active_filters_.begin(); it != active_filters_.end();) {
            obs_source_t* ref = it->filter_weak ? obs_weak_source_get_source(it->filter_weak) : nullptr;
            const bool match = (ref == filter_src) || (ref == nullptr);
            if (ref) refs_to_release.push_back(ref);
            if (match) {
                if (it->parent_weak) weaks_to_release.push_back(it->parent_weak);
                if (it->filter_weak) weaks_to_release.push_back(it->filter_weak);
                it = active_filters_.erase(it);
            } else {
                ++it;
            }
        }
        now_empty = active_filters_.empty();
    }
    for (obs_source_t* r : refs_to_release) obs_source_release(r);
    for (obs_weak_source_t* w : weaks_to_release) obs_weak_source_release(w);
    if (now_empty) {
        LkvmTelemetrySnapshot empty_tele{};
        empty_tele.filter_attached = false;
        publish_filter_telemetry(empty_tele);
    }
}

bool LkvmBridge::is_primary_shm_filter(obs_source_t* filter_src) const {
    if (!filter_src) return false;
    obs_source_t* primary = nullptr;
    std::vector<obs_source_t*> discard_refs;
    {
        std::lock_guard<std::mutex> lk(filter_mu_);
        primary = get_primary_filter_ref_locked(discard_refs);
    }
    for (obs_source_t* r : discard_refs) obs_source_release(r);
    if (!primary) return false;
    const bool match = (primary == filter_src) && obs_source_enabled(primary);
    obs_source_release(primary);
    return match;
}

bool LkvmBridge::detach_all_active_filters() {
    std::vector<std::pair<obs_source_t*, obs_source_t*>> to_remove;
    {
        std::lock_guard<std::mutex> lk(filter_mu_);
        for (const auto& e : active_filters_) {
            if (!e.filter_weak) continue;
            obs_source_t* flt = obs_weak_source_get_source(e.filter_weak);
            if (!flt) continue;
            obs_source_t* parent = e.parent_weak ? obs_weak_source_get_source(e.parent_weak) : nullptr;
            to_remove.emplace_back(flt, parent);
        }
    }
    bool removed_any = false;
    for (auto& [flt, parent] : to_remove) {
        obs_source_t* target_parent = parent;
        if (!target_parent) {
            // Documented fallback when parent_weak was not yet populated (avoid calling
            // obs_filter_get_parent outside filter callbacks).
            struct FindParentCtx {
                obs_source_t* target_flt = nullptr;
                obs_source_t* found_parent = nullptr;
            } find_ctx{flt, nullptr};
            obs_enum_all_sources(
                [](void* param, obs_source_t* src) -> bool {
                    auto* fc = static_cast<FindParentCtx*>(param);
                    if (fc->found_parent || !src) return false;
                    struct FilterCheckCtx {
                        obs_source_t* target_flt = nullptr;
                        bool matched = false;
                    } chk{fc->target_flt, false};
                    obs_source_enum_filters(
                        src,
                        [](obs_source_t* /*p*/, obs_source_t* f, void* p2) {
                            auto* c = static_cast<FilterCheckCtx*>(p2);
                            if (f == c->target_flt) c->matched = true;
                        },
                        &chk);
                    if (chk.matched) {
                        fc->found_parent = obs_source_get_ref(src);
                        return false;
                    }
                    return true;
                },
                &find_ctx);
            target_parent = find_ctx.found_parent;
        }
        if (target_parent) {
            obs_source_filter_remove(target_parent, flt);
            removed_any = true;
            blog(LOG_INFO, "[obs-lkvm] Detached filter '%s' from source '%s'.",
                 kFilterSourceId, obs_source_get_name(target_parent) ? obs_source_get_name(target_parent) : "");
            obs_source_release(target_parent);
        }
        obs_source_release(flt);
    }
    return removed_any;
}

obs_source_t* LkvmBridge::get_active_filter_ref() const {
    obs_source_t* flt = nullptr;
    std::vector<obs_source_t*> discard_refs;
    {
        std::lock_guard<std::mutex> lk(filter_mu_);
        flt = get_primary_filter_ref_locked(discard_refs);
    }
    for (obs_source_t* r : discard_refs) obs_source_release(r);
    return flt;
}

obs_source_t* LkvmBridge::get_active_parent_source_ref() const {
    obs_source_t* flt = nullptr;
    obs_source_t* parent_ref = nullptr;
    std::vector<obs_source_t*> discard_refs;
    {
        std::lock_guard<std::mutex> lk(filter_mu_);
        obs_weak_source_t* pw = nullptr;
        flt = get_primary_filter_ref_locked(discard_refs, &pw);
        if (pw) parent_ref = obs_weak_source_get_source(pw);
    }
    for (obs_source_t* r : discard_refs) obs_source_release(r);
    if (flt) obs_source_release(flt);
    return parent_ref;
}

void LkvmBridge::set_kvm_ui_hooks(UiPassthroughFn passthrough_fn,
                                  UiMouseModeFn mouse_mode_fn,
                                  UiEstopDisarmFn estop_disarm_fn) {
    std::lock_guard<std::mutex> lk(ui_dispatch_mu_);
    kvm_passthrough_fn_ = std::move(passthrough_fn);
    kvm_mouse_mode_fn_ = std::move(mouse_mode_fn);
    kvm_estop_disarm_fn_ = std::move(estop_disarm_fn);
}

void LkvmBridge::clear_kvm_ui_hooks() {
    {
        std::lock_guard<std::mutex> lk(ui_dispatch_mu_);
        kvm_passthrough_fn_ = nullptr;
        kvm_mouse_mode_fn_ = nullptr;
        kvm_estop_disarm_fn_ = nullptr;
    }
    notify_ui_sync_abort();
    std::unique_lock<std::mutex> lk(ui_dispatch_mu_);
    ui_hooks_cv_.wait_for(lk, std::chrono::milliseconds(1500), [&]() {
        return in_flight_ui_hooks_ == 0;
    });
}

} // namespace obs_lkvm
