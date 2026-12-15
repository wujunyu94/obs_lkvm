#include "lkvm_filter.hpp"
#include "lkvm_bridge.hpp"
#include "seh_guard.hpp"

#include "lkvm/time_util.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr uint32_t kMaxObsFrameDim = 16384;

struct ObsGraphicsGuard {
    ObsGraphicsGuard() noexcept { obs_enter_graphics(); }
    ~ObsGraphicsGuard() noexcept { obs_leave_graphics(); }
    ObsGraphicsGuard(const ObsGraphicsGuard&) = delete;
    ObsGraphicsGuard& operator=(const ObsGraphicsGuard&) = delete;
};

struct GsTexRenderGuard {
    gs_texrender_t* tr = nullptr;
    bool active = false;
    GsTexRenderGuard(gs_texrender_t* t, uint32_t w, uint32_t h) noexcept : tr(t) {
        if (tr) active = gs_texrender_begin(tr, w, h);
    }
    ~GsTexRenderGuard() noexcept {
        if (active && tr) gs_texrender_end(tr);
    }
    GsTexRenderGuard(const GsTexRenderGuard&) = delete;
    GsTexRenderGuard& operator=(const GsTexRenderGuard&) = delete;
};

struct GsBlendStateGuard {
    GsBlendStateGuard() noexcept {
        gs_blend_state_push();
        gs_reset_blend_state();
    }
    ~GsBlendStateGuard() noexcept {
        gs_blend_state_pop();
    }
    GsBlendStateGuard(const GsBlendStateGuard&) = delete;
    GsBlendStateGuard& operator=(const GsBlendStateGuard&) = delete;
};

struct GsStageMapGuard {
    gs_stagesurf_t* surf = nullptr;
    bool mapped = false;
    uint8_t* ptr = nullptr;
    uint32_t linesize = 0;
    explicit GsStageMapGuard(gs_stagesurf_t* s) noexcept : surf(s) {
        if (surf) mapped = gs_stagesurface_map(surf, &ptr, &linesize);
    }
    ~GsStageMapGuard() noexcept {
        if (mapped && surf) gs_stagesurface_unmap(surf);
    }
    GsStageMapGuard(const GsStageMapGuard&) = delete;
    GsStageMapGuard& operator=(const GsStageMapGuard&) = delete;
};

struct LatencyRing {
    static constexpr size_t kCap = 120;
    std::vector<double> samples;
    size_t cursor = 0;

    LatencyRing() { samples.reserve(kCap); }
    void push(double ms) {
        if (samples.size() < kCap) samples.push_back(ms);
        else {
            samples[cursor] = ms;
            cursor = (cursor + 1) % kCap;
        }
    }
    void clear() noexcept {
        samples.clear();
        cursor = 0;
    }
    double median() const {
        if (samples.empty()) return 0.0;
        auto v = samples;
        std::sort(v.begin(), v.end());
        return v[v.size() / 2];
    }
};

struct BgraFrameBuffer {
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t stride_bytes = 0;
    std::vector<uint8_t> pixels;
};

// Lightweight triple-buffered overwrite mailbox (render thread NEVER blocks waiting on worker).
class LatestBgraMailbox {
public:
    enum class WaitStatus { GotFrame, Timeout, Stopped };

    void push_bgra(const uint8_t* data, uint32_t w, uint32_t h, uint32_t src_stride) {
        if (!data || w == 0 || h == 0 ||
            static_cast<uint64_t>(src_stride) < static_cast<uint64_t>(w) * 4ULL) {
            return;
        }
        const size_t row_bytes = static_cast<size_t>(w) * 4u;
        const size_t total_bytes = row_bytes * static_cast<size_t>(h);

        int slot_idx = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stopped_) return;
            slot_idx = write_slot_;
        }

        BgraFrameBuffer& dst = slots_[slot_idx];
        dst.width = w;
        dst.height = h;
        dst.stride_bytes = static_cast<uint32_t>(row_bytes);
        if (dst.pixels.size() != total_bytes) {
            dst.pixels.resize(total_bytes);
        }
        if (src_stride == row_bytes) {
            std::memcpy(dst.pixels.data(), data, total_bytes);
        } else {
            for (uint32_t y = 0; y < h; ++y) {
                std::memcpy(dst.pixels.data() + static_cast<size_t>(y) * row_bytes,
                            data + static_cast<size_t>(y) * static_cast<size_t>(src_stride),
                            row_bytes);
            }
        }

        {
            std::lock_guard<std::mutex> lk(mu_);
            if (stopped_) return;
            std::swap(write_slot_, ready_slot_);
            has_ready_ = true;
        }
        cv_.notify_one();
    }

    WaitStatus wait_take_for(BgraFrameBuffer*& out_ptr, int timeout_ms) {
        std::unique_lock<std::mutex> lk(mu_);
        if (!has_ready_ && !stopped_) {
            cv_.wait_for(lk, std::chrono::milliseconds(timeout_ms), [&]() {
                return stopped_ || has_ready_;
            });
        }
        if (stopped_) return WaitStatus::Stopped;
        if (!has_ready_) return WaitStatus::Timeout;
        std::swap(read_slot_, ready_slot_);
        has_ready_ = false;
        out_ptr = &slots_[read_slot_];
        return WaitStatus::GotFrame;
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lk(mu_);
            stopped_ = true;
        }
        cv_.notify_all();
    }

private:
    std::array<BgraFrameBuffer, 3> slots_{};
    int write_slot_ = 0;
    int ready_slot_ = 1;
    int read_slot_  = 2;
    bool has_ready_ = false;
    bool stopped_   = false;
    std::mutex mu_;
    std::condition_variable cv_;
};

struct LkvmFilterContext {
    obs_source_t* source = nullptr;

    // Graphics-thread-only ping-pong staging resources (allocated ONLY when SHM export is active)
    gs_texrender_t* texrender = nullptr;
    gs_stagesurf_t* stage[2] = {nullptr, nullptr};
    bool stage_pending[2] = {false, false};
    int write_idx = 0;
    uint32_t stage_w = 0;
    uint32_t stage_h = 0;
    bool processed_frame = false;
    bool fps_counted_this_tick = false;

    std::mutex parent_mu;
    obs_weak_source_t* parent_weak = nullptr;
    std::string parent_source_id;
    std::string parent_source_name;

    std::atomic<uint32_t> live_w{0};
    std::atomic<uint32_t> live_h{0};
    std::atomic<uint64_t> rendered_frames{0};
    std::deque<double> frame_ts_window;
    std::atomic<double> obs_canvas_fps{0.0};
    std::atomic<double> actual_capture_fps{0.0};
    LatencyRing readback_ms;
    std::atomic<double> readback_med_ms{0.0};
    std::chrono::steady_clock::time_point start_clock = std::chrono::steady_clock::now();

    LatestBgraMailbox mailbox;
    std::atomic<bool> stop_worker{false};
    std::thread worker_thread;
};

void destroy_gpu_resources_locked(LkvmFilterContext* ctx) noexcept {
    if (!ctx) return;
    for (int i = 0; i < 2; ++i) {
        if (ctx->stage[i]) {
            gs_stagesurface_destroy(ctx->stage[i]);
            ctx->stage[i] = nullptr;
        }
        ctx->stage_pending[i] = false;
    }
    if (ctx->texrender) {
        gs_texrender_destroy(ctx->texrender);
        ctx->texrender = nullptr;
    }
    ctx->stage_w = 0;
    ctx->stage_h = 0;
    ctx->write_idx = 0;
    ctx->processed_frame = false;
}

bool ensure_gpu_resources(LkvmFilterContext* ctx, uint32_t w, uint32_t h) noexcept {
    if (!ctx || w == 0 || h == 0 || w > kMaxObsFrameDim || h > kMaxObsFrameDim) return false;
    if (ctx->texrender && ctx->stage[0] && ctx->stage[1] && ctx->stage_w == w && ctx->stage_h == h) {
        return true;
    }
    for (int i = 0; i < 2; ++i) {
        if (ctx->stage[i]) {
            gs_stagesurface_destroy(ctx->stage[i]);
            ctx->stage[i] = nullptr;
        }
        ctx->stage_pending[i] = false;
    }
    if (!ctx->texrender) {
        ctx->texrender = gs_texrender_create(GS_BGRA, GS_ZS_NONE);
    }
    ctx->stage[0] = gs_stagesurface_create(w, h, GS_BGRA);
    ctx->stage[1] = gs_stagesurface_create(w, h, GS_BGRA);
    if (!ctx->texrender || !ctx->stage[0] || !ctx->stage[1]) {
        blog(LOG_ERROR, "[obs-lkvm] Failed creating GPU staging surfaces (%ux%u).", w, h);
        destroy_gpu_resources_locked(ctx);
        return false;
    }
    ctx->stage_w = w;
    ctx->stage_h = h;
    ctx->write_idx = 0;
    blog(LOG_INFO, "[obs-lkvm] Initialized ping-pong GS_BGRA staging surfaces: %ux%u", w, h);
    return true;
}

void draw_passthrough(LkvmFilterContext* ctx, uint32_t w, uint32_t h) noexcept {
    gs_texture_t* tex = ctx->texrender ? gs_texrender_get_texture(ctx->texrender) : nullptr;
    if (!tex) return;
    gs_effect_t* def_eff = obs_get_base_effect(OBS_EFFECT_DEFAULT);
    if (!def_eff) return;
    gs_eparam_t* img_param = gs_effect_get_param_by_name(def_eff, "image");
    if (!img_param) return;
    gs_effect_set_texture(img_param, tex);
    while (gs_effect_loop(def_eff, "Draw")) {
        gs_draw_sprite(tex, 0, w, h);
    }
}

void update_capture_fps_window(LkvmFilterContext* ctx, double now_sec) {
    ctx->frame_ts_window.push_back(now_sec);
    while (ctx->frame_ts_window.size() > 2 && (now_sec - ctx->frame_ts_window.front()) > 1.5) {
        ctx->frame_ts_window.pop_front();
    }
    if (ctx->frame_ts_window.size() >= 2) {
        const double span = ctx->frame_ts_window.back() - ctx->frame_ts_window.front();
        if (span > 0.05) {
            ctx->actual_capture_fps.store(
                static_cast<double>(ctx->frame_ts_window.size() - 1) / span,
                std::memory_order_relaxed);
        }
    }
}

void lkvm_worker_main(LkvmFilterContext* ctx) {
    obs_lkvm::safe_guard("lkvm_worker_main", [&]() {
        auto& bridge = obs_lkvm::LkvmBridge::instance();
        LatencyRing shm_conv_ring;
        double last_tele_pub_sec = 0.0;

        while (!ctx->stop_worker.load(std::memory_order_acquire)) {
            BgraFrameBuffer* frame = nullptr;
            const auto ws = ctx->mailbox.wait_take_for(frame, 100);
            if (ws == LatestBgraMailbox::WaitStatus::Stopped ||
                ctx->stop_worker.load(std::memory_order_acquire)) {
                break;
            }

            const bool is_primary = bridge.is_primary_shm_filter(ctx->source);
            if (ws == LatestBgraMailbox::WaitStatus::GotFrame && frame &&
                frame->width > 0 && frame->height > 0 && is_primary && bridge.is_shm_export_active()) {
                const auto t0 = std::chrono::steady_clock::now();
                bridge.shm_writer().publish_bgra(
                    frame->pixels.data(),
                    frame->width,
                    frame->height,
                    frame->stride_bytes);
                const double conv_ms = std::chrono::duration<double, std::milli>(
                    std::chrono::steady_clock::now() - t0).count();
                shm_conv_ring.push(conv_ms);
            }

            const double now_s = lkvm::monotonic_now_sec();
            if ((now_s - last_tele_pub_sec) >= 0.20) {
                last_tele_pub_sec = now_s;
                if (is_primary) {
                    obs_lkvm::LkvmTelemetrySnapshot tele{};
                    tele.filter_attached = true;
                    {
                        std::lock_guard<std::mutex> lk(ctx->parent_mu);
                        tele.parent_source_name = ctx->parent_source_name;
                        tele.parent_source_id = ctx->parent_source_id;
                    }
                    tele.raw_width = ctx->live_w.load(std::memory_order_relaxed);
                    tele.raw_height = ctx->live_h.load(std::memory_order_relaxed);
                    tele.obs_canvas_fps = ctx->obs_canvas_fps.load(std::memory_order_relaxed);
                    tele.actual_capture_fps = ctx->actual_capture_fps.load(std::memory_order_relaxed);
                    tele.readback_med_ms = bridge.is_shm_export_active()
                                               ? ctx->readback_med_ms.load(std::memory_order_relaxed)
                                               : 0.0;
                    tele.shm_convert_med_ms = bridge.is_shm_export_active() ? shm_conv_ring.median() : 0.0;
                    tele.rendered_frames = ctx->rendered_frames.load(std::memory_order_relaxed);
                    if (bridge.is_primary_shm_filter(ctx->source) &&
                        !ctx->stop_worker.load(std::memory_order_acquire)) {
                        bridge.publish_filter_telemetry(tele);
                    }
                } else {
                    // When all attached filters are disabled (unchecked in OBS Filters without removal),
                    // clear stale filter_attached/FPS telemetry so Dock & Diagnostics reflect live state.
                    obs_source_t* remaining = bridge.get_active_filter_ref();
                    const bool has_enabled = remaining && obs_source_enabled(remaining);
                    if (remaining) obs_source_release(remaining);
                    if (!has_enabled && bridge.telemetry().filter_attached) {
                        obs_lkvm::LkvmTelemetrySnapshot empty_tele{};
                        empty_tele.filter_attached = false;
                        bridge.publish_filter_telemetry(empty_tele);
                    }
                }
            }
        }

        {
            obs_source_t* remaining = bridge.get_active_filter_ref();
            const bool has_enabled = remaining && obs_source_enabled(remaining);
            if (remaining) obs_source_release(remaining);
            if (!has_enabled) {
                obs_lkvm::LkvmTelemetrySnapshot empty_tele{};
                empty_tele.filter_attached = false;
                bridge.publish_filter_telemetry(empty_tele);
            }
        }
    });
}

// ============================================================================
// OBS Filter Callbacks
// ============================================================================

const char* lkvm_filter_get_name(void* /*unused*/) {
    return obs_lkvm::kFilterDisplayName;
}

void* lkvm_filter_create(obs_data_t* /*settings*/, obs_source_t* source) {
    auto* ctx = new LkvmFilterContext();
    ctx->source = source;
    obs_lkvm::LkvmBridge::instance().register_filter(source);
    ctx->worker_thread = std::thread(lkvm_worker_main, ctx);
    blog(LOG_INFO, "[obs-lkvm] Created filter instance '%s'.", obs_lkvm::kFilterSourceId);
    return ctx;
}

void lkvm_filter_add(void* data, obs_source_t* parent) {
    auto* ctx = static_cast<LkvmFilterContext*>(data);
    if (!ctx) return;

    obs_lkvm::safe_guard("lkvm_filter_add", [&]() {
        obs_weak_source_t* new_pw = parent ? obs_source_get_weak_source(parent) : nullptr;
        obs_weak_source_t* old_pw = nullptr;
        const char* pid = parent ? obs_source_get_unversioned_id(parent) : nullptr;
        const char* pname = parent ? obs_source_get_name(parent) : nullptr;
        std::string pid_s = pid ? pid : "";
        std::string pname_s = pname ? pname : "";
        {
            std::lock_guard<std::mutex> lk(ctx->parent_mu);
            old_pw = ctx->parent_weak;
            ctx->parent_weak = new_pw;
            ctx->parent_source_id = std::move(pid_s);
            ctx->parent_source_name = std::move(pname_s);
        }
        if (old_pw) obs_weak_source_release(old_pw);
        obs_lkvm::LkvmBridge::instance().update_filter_parent(ctx->source, parent);
    });
}

void lkvm_filter_remove(void* data, obs_source_t* /*parent*/) {
    auto* ctx = static_cast<LkvmFilterContext*>(data);
    if (!ctx) return;

    obs_lkvm::safe_guard("lkvm_filter_remove", [&]() {
        auto& bridge = obs_lkvm::LkvmBridge::instance();
        bridge.unregister_filter(ctx->source);
        obs_weak_source_t* old_pw = nullptr;
        {
            std::lock_guard<std::mutex> lk(ctx->parent_mu);
            old_pw = ctx->parent_weak;
            ctx->parent_weak = nullptr;
            ctx->parent_source_name.clear();
            ctx->parent_source_id.clear();
        }
        if (old_pw) obs_weak_source_release(old_pw);
        {
            obs_source_t* remaining = bridge.get_active_filter_ref();
            const bool has_enabled = remaining && obs_source_enabled(remaining);
            if (remaining) obs_source_release(remaining);
            if (!has_enabled) {
                obs_lkvm::LkvmTelemetrySnapshot empty_tele{};
                empty_tele.filter_attached = false;
                bridge.publish_filter_telemetry(empty_tele);
            }
        }
    });
}

void lkvm_filter_destroy(void* data) {
    auto* ctx = static_cast<LkvmFilterContext*>(data);
    if (!ctx) return;

    obs_lkvm::safe_guard("lkvm_filter_destroy", [&]() {
        obs_lkvm::LkvmBridge::instance().unregister_filter(ctx->source);
        ctx->stop_worker.store(true, std::memory_order_release);
        ctx->mailbox.stop();
        if (ctx->worker_thread.joinable()) {
            ctx->worker_thread.join();
        }
        obs_weak_source_t* old_pw = nullptr;
        {
            std::lock_guard<std::mutex> lk(ctx->parent_mu);
            old_pw = ctx->parent_weak;
            ctx->parent_weak = nullptr;
        }
        if (old_pw) obs_weak_source_release(old_pw);
        {
            ObsGraphicsGuard gg;
            destroy_gpu_resources_locked(ctx);
        }
    });
    delete ctx;
    blog(LOG_INFO, "[obs-lkvm] Destroyed filter instance cleanly.");
}

void lkvm_filter_video_tick(void* data, float /*seconds*/) {
    auto* ctx = static_cast<LkvmFilterContext*>(data);
    if (!ctx || !ctx->source) return;
    ctx->processed_frame = false;
    ctx->fps_counted_this_tick = false;

    // Acquire a temporary strong ref from our filter_add-tracked weak parent reference
    // (avoid calling obs_filter_get_parent() outside libobs's documented guaranteed callbacks).
    obs_source_t* parent = nullptr;
    {
        std::lock_guard<std::mutex> lk(ctx->parent_mu);
        if (ctx->parent_weak) {
            parent = obs_weak_source_get_source(ctx->parent_weak);
        }
    }
    if (!parent) {
        ctx->live_w.store(0, std::memory_order_relaxed);
        ctx->live_h.store(0, std::memory_order_relaxed);
        return;
    }

    const uint32_t w = obs_source_get_base_width(parent);
    const uint32_t h = obs_source_get_base_height(parent);
    ctx->live_w.store(w, std::memory_order_relaxed);
    ctx->live_h.store(h, std::memory_order_relaxed);

    const char* pid = obs_source_get_unversioned_id(parent);
    const char* pname = obs_source_get_name(parent);
    std::string pid_s = pid ? pid : "";
    std::string pname_s = pname ? pname : "";
    {
        std::lock_guard<std::mutex> lk(ctx->parent_mu);
        if (ctx->parent_source_id != pid_s || ctx->parent_source_name != pname_s) {
            ctx->parent_source_id = std::move(pid_s);
            ctx->parent_source_name = std::move(pname_s);
        }
    }
    obs_source_release(parent);

    struct obs_video_info ovi{};
    if (obs_get_video_info(&ovi) && ovi.fps_den > 0) {
        ctx->obs_canvas_fps.store(static_cast<double>(ovi.fps_num) / static_cast<double>(ovi.fps_den),
                                  std::memory_order_relaxed);
    }
}

void lkvm_filter_video_render(void* data, gs_effect_t* /*effect*/) {
    auto* ctx = static_cast<LkvmFilterContext*>(data);
    if (!ctx || !ctx->source) return;

    obs_lkvm::safe_guard("lkvm_filter_video_render", [&]() {
        obs_source_t* target = obs_filter_get_target(ctx->source);
        obs_source_t* parent = obs_filter_get_parent(ctx->source);
        if (!target || !parent) {
            obs_source_skip_video_filter(ctx->source);
            return;
        }
        const uint32_t w = obs_source_get_base_width(target);
        const uint32_t h = obs_source_get_base_height(target);
        if (w < 8 || h < 8 || w > kMaxObsFrameDim || h > kMaxObsFrameDim) {
            obs_source_skip_video_filter(ctx->source);
            return;
        }
        ctx->live_w.store(w, std::memory_order_relaxed);
        ctx->live_h.store(h, std::memory_order_relaxed);

        // ZERO GPU readback overhead when SHM export is disabled OR this filter is not the primary SHM owner!
        // Standalone KVM window still renders zero-copy via obs_display directly on the parent source.
        auto& bridge = obs_lkvm::LkvmBridge::instance();
        if (!bridge.is_shm_export_active() || !bridge.is_primary_shm_filter(ctx->source)) {
            if (ctx->texrender || ctx->stage[0] || ctx->stage[1]) {
                destroy_gpu_resources_locked(ctx);
                ctx->readback_ms.clear();
                ctx->readback_med_ms.store(0.0, std::memory_order_relaxed);
            }
            if (!ctx->fps_counted_this_tick) {
                const double now_sec = std::chrono::duration<double>(
                    std::chrono::steady_clock::now() - ctx->start_clock).count();
                update_capture_fps_window(ctx, now_sec);
                ctx->rendered_frames.fetch_add(1, std::memory_order_relaxed);
                ctx->fps_counted_this_tick = true;
            }
            obs_source_skip_video_filter(ctx->source);
            return;
        }

        if (ctx->processed_frame && ctx->texrender) {
            draw_passthrough(ctx, w, h);
            return;
        }

        if (!ensure_gpu_resources(ctx, w, h)) {
            obs_source_skip_video_filter(ctx->source);
            return;
        }

        gs_texrender_reset(ctx->texrender);
        {
            GsTexRenderGuard trg(ctx->texrender, w, h);
            if (!trg.active) {
                obs_source_skip_video_filter(ctx->source);
                return;
            }
            struct vec4 clear_col;
            vec4_zero(&clear_col);
            gs_clear(GS_CLEAR_COLOR, &clear_col, 0.0f, 0);
            gs_ortho(0.0f, static_cast<float>(w), 0.0f, static_cast<float>(h), -100.0f, 100.0f);
            GsBlendStateGuard bsg;
            obs_source_video_render(target);
        }

        const auto t_rb0 = std::chrono::steady_clock::now();
        gs_texture_t* rendered_tex = gs_texrender_get_texture(ctx->texrender);
        const double now_sec = std::chrono::duration<double>(t_rb0 - ctx->start_clock).count();

        if (rendered_tex) {
            const int wi = ctx->write_idx;
            const int ri = wi ^ 1;

            gs_stage_texture(ctx->stage[wi], rendered_tex);
            ctx->stage_pending[wi] = true;

            if (ctx->stage_pending[ri]) {
                GsStageMapGuard map_guard(ctx->stage[ri]);
                if (map_guard.mapped && map_guard.ptr) {
                    ctx->mailbox.push_bgra(map_guard.ptr, w, h, map_guard.linesize);
                }
                ctx->stage_pending[ri] = false;
            }
            ctx->write_idx = ri;
        }

        const double rb_ms = std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - t_rb0).count();
        ctx->readback_ms.push(rb_ms);
        ctx->readback_med_ms.store(ctx->readback_ms.median(), std::memory_order_relaxed);
        if (!ctx->fps_counted_this_tick) {
            ctx->rendered_frames.fetch_add(1, std::memory_order_relaxed);
            update_capture_fps_window(ctx, now_sec);
            ctx->fps_counted_this_tick = true;
        }

        ctx->processed_frame = true;
        draw_passthrough(ctx, w, h);
    });
}

obs_properties_t* lkvm_filter_get_properties(void* /*data*/) {
    obs_properties_t* props = obs_properties_create();
    obs_properties_add_text(
        props,
        "lkvm_note",
        "所有参数（SHM 导出 / HID 后端 / 24901 控制网关 / KVM 操控窗口 / WOL）均在停靠窗口「OBS LKVM」中统一管理。建议将本滤镜放在视频源滤镜列表最顶部，确保导出原始干净画面。",
        OBS_TEXT_INFO);
    return props;
}

} // namespace

extern "C" void register_obs_lkvm_filter(void) {
    struct obs_source_info info{};
    info.id = obs_lkvm::kFilterSourceId;
    info.type = OBS_SOURCE_TYPE_FILTER;
    info.output_flags = OBS_SOURCE_VIDEO;
    info.get_name = lkvm_filter_get_name;
    info.create = lkvm_filter_create;
    info.destroy = lkvm_filter_destroy;
    info.filter_add = lkvm_filter_add;
    info.filter_remove = lkvm_filter_remove;
    info.video_tick = lkvm_filter_video_tick;
    info.video_render = lkvm_filter_video_render;
    info.get_properties = lkvm_filter_get_properties;
    obs_register_source(&info);
}
