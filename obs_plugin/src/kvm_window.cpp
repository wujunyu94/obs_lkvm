#include "kvm_window.hpp"
#include "lkvm_bridge.hpp"
#include "seh_guard.hpp"

#include "lkvm/hid/kb_hook_state.hpp"
#include "lkvm/hid/keymap.hpp"
#include "lkvm/net_win_util.hpp"
#include "lkvm/wol/wol_sender.hpp"

#include <graphics/matrix4.h>
#include <obs-frontend-api.h>

#include <QAbstractSpinBox>
#include <QApplication>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QEvent>
#include <QKeyEvent>
#include <QLineEdit>
#include <QMessageBox>
#include <QMetaObject>
#include <QMouseEvent>
#include <QPainter>
#include <QPlainTextEdit>
#include <QPointer>
#include <QResizeEvent>
#include <QScreen>
#include <QScrollBar>
#include <QShowEvent>
#include <QSignalBlocker>
#include <QTextEdit>
#include <QWheelEvent>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <functional>
#include <thread>

namespace obs_lkvm {

namespace {

QPointer<QObject> g_hook_owner;
std::function<void(const char*, bool)> g_hook_disarm_fn;
HHOOK g_kb_hook = nullptr;
lkvm::hid::PassthroughKeyHookState g_hook_state{};

LRESULT CALLBACK shared_kb_hook_proc(int nCode, WPARAM wParam, LPARAM lParam) {
    if (nCode >= 0 && g_hook_owner != nullptr) {
        const auto* kb = reinterpret_cast<const KBDLLHOOKSTRUCT*>(lParam);
        if (kb && (kb->flags & LLKHF_INJECTED) == 0) {
            const uint32_t vk = static_cast<uint32_t>(kb->vkCode);
            const uint32_t scan = static_cast<uint32_t>(kb->scanCode);
            const bool is_ext = (kb->flags & LLKHF_EXTENDED) != 0;
            const bool is_down = (wParam == WM_KEYDOWN || wParam == WM_SYSKEYDOWN);
            const bool is_up = (wParam == WM_KEYUP || wParam == WM_SYSKEYUP);

            const auto decision = g_hook_state.on_key_event(vk, is_down, is_up);
            if (decision.trigger_estop) {
                // Trigger non-blocking async emergency stop IMMEDIATELY in the hook (~us)
                // so P1/P2/P3 are locked even before the queued Qt UI disarm runs.
                if (auto arb = LkvmBridge::instance().arbiter()) {
                    arb->trigger_emergency_stop("F7");
                }
                QPointer<QObject> rec = g_hook_owner;
                auto disarm_fn = g_hook_disarm_fn;
                if (rec) {
                    QMetaObject::invokeMethod(rec.data(), [rec, disarm_fn]() {
                        if (rec && disarm_fn) disarm_fn("F7", false);
                    }, Qt::QueuedConnection);
                }
            } else if (decision.trigger_exit) {
                QPointer<QObject> rec = g_hook_owner;
                auto disarm_fn = g_hook_disarm_fn;
                if (rec) {
                    QMetaObject::invokeMethod(rec.data(), [rec, disarm_fn]() {
                        if (rec && disarm_fn) disarm_fn("toggle_hotkey", true);
                    }, Qt::QueuedConnection);
                }
            } else if (decision.forward_to_remote) {
                const std::string web = lkvm::hid::vk_to_web_code(vk, scan, is_ext);
                if (!web.empty()) {
                    if (auto arb = LkvmBridge::instance().arbiter()) {
                        (void)arb->send_key_web(lkvm::hid::ArbiterCaller::Human, web, is_down);
                    }
                }
            }

            if (decision.swallow) {
                return 1;
            }
        }
    }
    return CallNextHookEx(g_kb_hook, nCode, wParam, lParam);
}

bool acquire_shared_kb_hook(QObject* owner,
                            uint32_t toggle_vk,
                            std::function<void(const char*, bool)> disarm_fn) {
    if (!owner) return false;
    if (g_hook_owner && g_hook_owner != owner && g_hook_disarm_fn) {
        auto prev_disarm = g_hook_disarm_fn;
        prev_disarm("preempted", false);
    }
    if (g_kb_hook != nullptr) {
        UnhookWindowsHookEx(g_kb_hook);
        g_kb_hook = nullptr;
    }

    g_hook_owner = owner;
    g_hook_disarm_fn = std::move(disarm_fn);

    // Snapshot every key already physically held on the host BEFORE arming the hook
    // (including the toggle hotkey used to enter passthrough) so their KEYUP events
    // always pass through to Windows and never leave phantom stuck modifiers.
    std::array<bool, 256> preheld{};
    for (int vk = 1; vk < 255; ++vk) {
        if ((GetAsyncKeyState(vk) & 0x8000) != 0) {
            preheld[static_cast<size_t>(vk)] = true;
        }
    }
    g_hook_state.reset(toggle_vk, preheld);

    HMODULE hmod = nullptr;
    GetModuleHandleExW(
        GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
        reinterpret_cast<LPCWSTR>(&shared_kb_hook_proc),
        &hmod);
    g_kb_hook = SetWindowsHookExW(WH_KEYBOARD_LL, &shared_kb_hook_proc, hmod, 0);
    if (!g_kb_hook) {
        g_kb_hook = SetWindowsHookExW(WH_KEYBOARD_LL, &shared_kb_hook_proc, nullptr, 0);
    }
    if (!g_kb_hook) {
        g_hook_owner = nullptr;
        g_hook_disarm_fn = nullptr;
        g_hook_state.clear();
        blog(LOG_WARNING, "[obs-lkvm] Failed installing WH_KEYBOARD_LL hook (Win32=%lu).", GetLastError());
        return false;
    }
    return true;
}

void release_shared_kb_hook(QObject* owner) {
    if (owner && g_hook_owner && g_hook_owner != owner) {
        return;
    }
    if (g_kb_hook != nullptr) {
        UnhookWindowsHookEx(g_kb_hook);
        g_kb_hook = nullptr;
    }
    g_hook_owner = nullptr;
    g_hook_disarm_fn = nullptr;
    g_hook_state.clear();
}

uint8_t qt_mouse_btn_to_mask(Qt::MouseButton btn) noexcept {
    switch (btn) {
        case Qt::LeftButton:    return lkvm::hid::kMouseBtnLeft;
        case Qt::RightButton:   return lkvm::hid::kMouseBtnRight;
        case Qt::MiddleButton:  return lkvm::hid::kMouseBtnMiddle;
        case Qt::BackButton:    return lkvm::hid::kMouseBtnBack;
        case Qt::ForwardButton: return lkvm::hid::kMouseBtnForward;
        default:                return 0;
    }
}

QString hotkey_vk_label(uint32_t vk) {
    switch (vk) {
        case VK_RCONTROL: return QString::fromUtf8("右 Ctrl");
        case VK_SCROLL:   return QString::fromUtf8("ScrollLock");
        case VK_PAUSE:    return QString::fromUtf8("Pause");
        case VK_F8:       return QString::fromUtf8("F8");
        case VK_F9:       return QString::fromUtf8("F9");
        default:          return QString::fromUtf8("右 Ctrl");
    }
}

uint32_t resolve_win32_vk(const MSG* msg) noexcept {
    const auto vk = static_cast<uint32_t>(msg->wParam);
    const bool is_ext = ((msg->lParam >> 24) & 1) != 0;
    return (vk == VK_CONTROL) ? (is_ext ? VK_RCONTROL : VK_LCONTROL) : vk;
}

bool qt_key_matches_toggle(const QKeyEvent* ev, uint32_t toggle_vk) noexcept {
    const uint32_t nvk = ev->nativeVirtualKey();
    const uint32_t nsc = ev->nativeScanCode();
    // Qt6 qwindows.dll encodes Win32 KF_EXTENDED as 0xE000 (e.g. Right Ctrl -> 0xE01D);
    // also accept 0x0100 (0x011D) for Win32/lParam-style extended scan codes.
    const bool is_ext_sc = ((nsc & 0xFF00u) == 0xE000u) || ((nsc & 0x0100u) != 0);
    return (toggle_vk == VK_RCONTROL)
               ? (nvk == VK_RCONTROL || (nvk == VK_CONTROL && is_ext_sc))
               : (nvk == toggle_vk);
}

bool clip_cursor_to_widget(QWidget* w) noexcept {
    if (!w) return false;
    HWND hwnd = reinterpret_cast<HWND>(w->winId());
    RECT rc{};
    if (!hwnd || !GetClientRect(hwnd, &rc)) return false;
    POINT tl{rc.left, rc.top}, br{rc.right, rc.bottom};
    if (!ClientToScreen(hwnd, &tl) || !ClientToScreen(hwnd, &br) || br.x <= tl.x || br.y <= tl.y) return false;
    RECT clip{tl.x, tl.y, br.x, br.y};
    return ClipCursor(&clip) != FALSE;
}

void set_relative_mouse_capture(HWND raw_hwnd, QWidget* clip_and_cursor_widget,
                                bool want_active, bool& raw_reg, bool& clipped) {
    if (want_active && raw_hwnd) {
        if (!raw_reg) {
            RAWINPUTDEVICE rid{0x01, 0x02, RIDEV_INPUTSINK, raw_hwnd};
            if (RegisterRawInputDevices(&rid, 1, sizeof(rid))) raw_reg = true;
        }
        if (clip_cursor_to_widget(clip_and_cursor_widget)) clipped = true;
        if (clip_and_cursor_widget) clip_and_cursor_widget->setCursor(Qt::BlankCursor);
    } else {
        if (clipped) {
            ClipCursor(nullptr);
            clipped = false;
        }
        if (raw_reg) {
            RAWINPUTDEVICE rid{0x01, 0x02, RIDEV_REMOVE, nullptr};
            RegisterRawInputDevices(&rid, 1, sizeof(rid));
            raw_reg = false;
        }
        if (clip_and_cursor_widget) clip_and_cursor_widget->unsetCursor();
    }
}

void forward_raw_mouse_input(LPARAM lParam) {
    UINT sz = sizeof(RAWINPUT);
    RAWINPUT raw{};
    if (GetRawInputData(reinterpret_cast<HRAWINPUT>(lParam), RID_INPUT,
                        &raw, &sz, sizeof(RAWINPUTHEADER)) != static_cast<UINT>(-1) &&
        raw.header.dwType == RIM_TYPEMOUSE &&
        (raw.data.mouse.usFlags & MOUSE_MOVE_ABSOLUTE) == 0) {
        const int dx = static_cast<int>(raw.data.mouse.lLastX);
        const int dy = static_cast<int>(raw.data.mouse.lLastY);
        if (dx != 0 || dy != 0) {
            if (auto arb = LkvmBridge::instance().arbiter()) {
                (void)arb->send_mouse_rel(
                    lkvm::hid::ArbiterCaller::Human,
                    static_cast<int16_t>(std::clamp(dx, -32768, 32767)),
                    static_cast<int16_t>(std::clamp(dy, -32768, 32767)));
            }
        }
    }
}

void dispatch_human_wheel(int dx, int dy, double& rem_x, double& rem_y) {
    const int8_t tx = static_cast<int8_t>(lkvm::detail::wheel_delta_to_ticks_accum(static_cast<double>(dx), rem_x));
    const int8_t ty = static_cast<int8_t>(lkvm::detail::wheel_delta_to_ticks_accum(static_cast<double>(dy), rem_y));
    if (tx != 0 || ty != 0) {
        if (auto arb = LkvmBridge::instance().arbiter()) {
            (void)arb->send_mouse_wheel(lkvm::hid::ArbiterCaller::Human, tx, ty);
        }
    }
}

} // namespace

// ============================================================================
// ObsDisplayCanvas (Direct obs_display_create + aspect-ratio raw source render)
// ============================================================================

ObsDisplayCanvas::ObsDisplayCanvas(QWidget* parent) : QWidget(parent) {
    setAttribute(Qt::WA_PaintOnScreen, true);
    setAttribute(Qt::WA_NativeWindow, true);
    setAttribute(Qt::WA_NoSystemBackground, true);
    setAttribute(Qt::WA_OpaquePaintEvent, true);
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setMinimumSize(320, 180);
}

ObsDisplayCanvas::~ObsDisplayCanvas() {
    teardown_display();
    set_source(nullptr);
}

void ObsDisplayCanvas::set_source(obs_source_t* parent_source) {
    obs_weak_source_t* old_weak = nullptr;
    bool old_showing = false;
    {
        std::lock_guard<std::mutex> lk(src_mu_);
        old_weak = weak_source_;
        old_showing = showing_incremented_;
        weak_source_ = nullptr;
        showing_incremented_ = false;
        if (parent_source && !teardown_done_) {
            weak_source_ = obs_source_get_weak_source(parent_source);
            obs_source_inc_showing(parent_source);
            showing_incremented_ = true;
        }
    }
    if (old_weak) {
        if (old_showing) {
            if (obs_source_t* s = obs_weak_source_get_source(old_weak)) {
                obs_source_dec_showing(s);
                obs_source_release(s);
            }
        }
        obs_weak_source_release(old_weak);
    }
}

void ObsDisplayCanvas::ensure_display() {
    if (teardown_done_ || display_ != nullptr || !isVisible()) return;
    if (width() <= 0 || height() <= 0) return;

    const double dpr = std::max(1.0, devicePixelRatioF());
    const uint32_t cx = static_cast<uint32_t>(std::max<long long>(2, std::llround(width() * dpr)));
    const uint32_t cy = static_cast<uint32_t>(std::max<long long>(2, std::llround(height() * dpr)));

    struct gs_init_data init{};
    init.window.hwnd = reinterpret_cast<void*>(winId());
    init.cx = cx;
    init.cy = cy;
    init.num_backbuffers = 2;
    init.format = GS_BGRA;
    init.zsformat = GS_ZS_NONE;
    init.adapter = 0;

    safe_guard("ObsDisplayCanvas::ensure_display", [&]() {
        display_ = obs_display_create(&init, 0xFF0E1117u);
        if (display_) {
            obs_display_add_draw_callback(display_, &ObsDisplayCanvas::on_obs_draw, this);
            blog(LOG_INFO, "[obs-lkvm] Created obs_display swapchain (%ux%u, dpr=%.2f).", cx, cy, dpr);
        } else {
            blog(LOG_ERROR, "[obs-lkvm] obs_display_create failed (%ux%u).", cx, cy);
        }
    });
}

void ObsDisplayCanvas::resize_display() {
    if (!display_ || teardown_done_) return;
    const double dpr = std::max(1.0, devicePixelRatioF());
    const uint32_t cx = static_cast<uint32_t>(std::max<long long>(2, std::llround(width() * dpr)));
    const uint32_t cy = static_cast<uint32_t>(std::max<long long>(2, std::llround(height() * dpr)));
    safe_guard("ObsDisplayCanvas::resize_display", [&]() {
        obs_display_resize(display_, cx, cy);
    });
}

void ObsDisplayCanvas::teardown_display() {
    if (teardown_done_) return;
    teardown_done_ = true;

    if (display_) {
        safe_guard("ObsDisplayCanvas::teardown_display", [&]() {
            obs_display_remove_draw_callback(display_, &ObsDisplayCanvas::on_obs_draw, this);
            obs_display_destroy(display_);
        });
        display_ = nullptr;
        blog(LOG_INFO, "[obs-lkvm] Destroyed obs_display swapchain cleanly.");
    }
    set_source(nullptr);
}

void ObsDisplayCanvas::set_passthrough_border(bool active) {
    passthrough_border_ = active;
}

void ObsDisplayCanvas::on_obs_draw(void* param, uint32_t cx, uint32_t cy) {
    auto* self = static_cast<ObsDisplayCanvas*>(param);
    if (!self || cx == 0 || cy == 0) return;

    obs_source_t* src = nullptr;
    {
        std::lock_guard<std::mutex> lk(self->src_mu_);
        if (self->weak_source_) {
            src = obs_weak_source_get_source(self->weak_source_);
        }
    }
    if (!src) {
        std::lock_guard<std::mutex> lk(self->vp_mu_);
        self->vp_.valid = false;
        self->vp_.disp_w = static_cast<int>(cx);
        self->vp_.disp_h = static_cast<int>(cy);
        return;
    }

    uint32_t sw = obs_source_get_width(src);
    uint32_t sh = obs_source_get_height(src);
    if (sw == 0 || sh == 0) {
        sw = obs_source_get_base_width(src);
        sh = obs_source_get_base_height(src);
    }

    if (sw > 0 && sh > 0) {
        const double scale = std::min(static_cast<double>(cx) / static_cast<double>(sw),
                                      static_cast<double>(cy) / static_cast<double>(sh));
        const int vp_w = std::max(1, static_cast<int>(std::llround(static_cast<double>(sw) * scale)));
        const int vp_h = std::max(1, static_cast<int>(std::llround(static_cast<double>(sh) * scale)));
        const int vp_x = (static_cast<int>(cx) - vp_w) / 2;
        const int vp_y = (static_cast<int>(cy) - vp_h) / 2;

        {
            std::lock_guard<std::mutex> lk(self->vp_mu_);
            self->vp_.vp_x = vp_x;
            self->vp_.vp_y = vp_y;
            self->vp_.vp_w = vp_w;
            self->vp_.vp_h = vp_h;
            self->vp_.src_w = static_cast<int>(sw);
            self->vp_.src_h = static_cast<int>(sh);
            self->vp_.disp_w = static_cast<int>(cx);
            self->vp_.disp_h = static_cast<int>(cy);
            self->vp_.valid = true;
        }

        gs_viewport_push();
        gs_projection_push();
        gs_matrix_push();

        gs_set_viewport(vp_x, vp_y, vp_w, vp_h);
        gs_ortho(0.0f, static_cast<float>(sw), 0.0f, static_cast<float>(sh), -100.0f, 100.0f);
        gs_matrix_identity();
        obs_source_video_render(src);

        gs_matrix_pop();
        gs_projection_pop();
        gs_viewport_pop();
    } else {
        std::lock_guard<std::mutex> lk(self->vp_mu_);
        self->vp_.valid = false;
        self->vp_.disp_w = static_cast<int>(cx);
        self->vp_.disp_h = static_cast<int>(cy);
    }

    obs_source_release(src);
}

bool ObsDisplayCanvas::map_to_source_px(const QPointF& logical_pos,
                                        double& out_x,
                                        double& out_y,
                                        int& out_w,
                                        int& out_h) const {
    ViewportMetrics m{};
    {
        std::lock_guard<std::mutex> lk(vp_mu_);
        m = vp_;
    }
    if (!m.valid || m.vp_w <= 0 || m.vp_h <= 0 || m.src_w <= 0 || m.src_h <= 0) {
        return false;
    }

    const double dpr = std::max(1.0, devicePixelRatioF());
    const double phys_x = logical_pos.x() * dpr;
    const double phys_y = logical_pos.y() * dpr;

    const double nx = std::clamp((phys_x - static_cast<double>(m.vp_x)) / static_cast<double>(m.vp_w), 0.0, 1.0);
    const double ny = std::clamp((phys_y - static_cast<double>(m.vp_y)) / static_cast<double>(m.vp_h), 0.0, 1.0);

    out_x = std::clamp(nx * static_cast<double>(m.src_w), 0.0, static_cast<double>(m.src_w - 1));
    out_y = std::clamp(ny * static_cast<double>(m.src_h), 0.0, static_cast<double>(m.src_h - 1));
    out_w = m.src_w;
    out_h = m.src_h;
    return true;
}

void ObsDisplayCanvas::showEvent(QShowEvent* event) {
    QWidget::showEvent(event);
    ensure_display();
}

void ObsDisplayCanvas::resizeEvent(QResizeEvent* event) {
    QWidget::resizeEvent(event);
    if (!display_) ensure_display();
    else resize_display();
}

void ObsDisplayCanvas::paintEvent(QPaintEvent* /*event*/) {}

void ObsDisplayCanvas::mouseMoveEvent(QMouseEvent* event) {
    emit canvas_mouse_move(event->position());
    event->accept();
}

void ObsDisplayCanvas::mousePressEvent(QMouseEvent* event) {
    setFocus();
    emit canvas_mouse_button(event->button(), true, event->position());
    event->accept();
}

void ObsDisplayCanvas::mouseDoubleClickEvent(QMouseEvent* event) {
    setFocus();
    emit canvas_mouse_button(event->button(), true, event->position());
    event->accept();
}

void ObsDisplayCanvas::mouseReleaseEvent(QMouseEvent* event) {
    emit canvas_mouse_button(event->button(), false, event->position());
    event->accept();
}

void ObsDisplayCanvas::wheelEvent(QWheelEvent* event) {
    const QPoint ad = event->angleDelta();
    emit canvas_wheel(ad.x(), ad.y());
    event->accept();
}

// ============================================================================
// KvmControlWindow
// ============================================================================

KvmControlWindow::KvmControlWindow(QWidget* parent)
    : QWidget(parent, Qt::Window) {
    setAttribute(Qt::WA_QuitOnClose, false);
    setWindowTitle(QString::fromUtf8("OBS LKVM 独立操控窗口"));
    resize(1280, 760);
    setMinimumSize(640, 400);

    const auto cfg = LkvmBridge::instance().config();
    toggle_hotkey_vk_ = cfg.passthrough_hotkey_vk ? cfg.passthrough_hotkey_vk : VK_RCONTROL;
    relative_mode_ = cfg.default_relative_mouse;
    if (auto arb = LkvmBridge::instance().arbiter()) {
        const auto as = arb->snapshot();
        if (!as.takeover_active) {
            relative_mode_ = (as.mouse_mode == lkvm::hid::HidMouseMode::Relative);
        }
    }

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(0, 0, 0, 0);
    root->setSpacing(0);

    toolbar_ = new QFrame(this);
    toolbar_->setObjectName("kvmToolbar");
    toolbar_->setFixedHeight(38);
    toolbar_->setStyleSheet(
        "#kvmToolbar { background: #181c24; border-bottom: 1px solid #2b3240; }"
        "QPushButton { background: #262c38; color: #e6ebf5; border: 1px solid #3a4354;"
        "  border-radius: 4px; padding: 3px 8px; font-size: 12px; }"
        "QPushButton:hover { background: #323b4d; }"
        "QComboBox { background: #262c38; color: #e6ebf5; border: 1px solid #3a4354;"
        "  border-radius: 4px; padding: 2px 6px; font-size: 12px; }"
        "QLabel { color: #b9c3d4; font-size: 12px; }");

    auto* tb = new QHBoxLayout(toolbar_);
    tb->setContentsMargins(8, 4, 8, 4);
    tb->setSpacing(6);

    passthrough_btn_ = new QPushButton(this);
    connect(passthrough_btn_, &QPushButton::clicked, this, [this]() { toggle_passthrough(); });
    tb->addWidget(passthrough_btn_);

    mouse_mode_btn_ = new QPushButton(this);
    connect(mouse_mode_btn_, &QPushButton::clicked, this, [this]() {
        set_mouse_mode(relative_mode_ ? lkvm::hid::HidMouseMode::Absolute : lkvm::hid::HidMouseMode::Relative);
    });
    tb->addWidget(mouse_mode_btn_);

    hotkey_combo_ = new QComboBox(this);
    hotkey_combo_->addItem(QString::fromUtf8("热键: 右Ctrl"), static_cast<uint>(VK_RCONTROL));
    hotkey_combo_->addItem(QString::fromUtf8("热键: ScrollLock"), static_cast<uint>(VK_SCROLL));
    hotkey_combo_->addItem(QString::fromUtf8("热键: Pause"), static_cast<uint>(VK_PAUSE));
    hotkey_combo_->addItem(QString::fromUtf8("热键: F8"), static_cast<uint>(VK_F8));
    hotkey_combo_->addItem(QString::fromUtf8("热键: F9"), static_cast<uint>(VK_F9));
    for (int i = 0; i < hotkey_combo_->count(); ++i) {
        if (hotkey_combo_->itemData(i).toUInt() == toggle_hotkey_vk_) {
            hotkey_combo_->setCurrentIndex(i);
            break;
        }
    }
    connect(hotkey_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int idx) {
        if (idx >= 0) set_toggle_hotkey_vk(hotkey_combo_->itemData(idx).toUInt());
    });
    tb->addWidget(hotkey_combo_);

    auto add_tb_btn = [&](const char* txt, auto fn) -> QPushButton* {
        auto* b = new QPushButton(QString::fromUtf8(txt), this);
        connect(b, &QPushButton::clicked, this, std::move(fn));
        tb->addWidget(b);
        return b;
    };
    cad_btn_ = add_tb_btn("Ctrl+Alt+Del", [this]() { send_quick_combo({"ControlLeft", "AltLeft", "Delete"}); });
    win_btn_ = add_tb_btn("Win", [this]() { send_quick_combo({"MetaLeft"}); });
    alttab_btn_ = add_tb_btn("Alt+Tab", [this]() { send_quick_combo({"AltLeft", "Tab"}); });
    release_btn_ = add_tb_btn("全键释放", []() {
        if (auto arb = LkvmBridge::instance().arbiter()) (void)arb->release_all(lkvm::hid::ArbiterCaller::Human, true);
    });
    wol_btn_ = add_tb_btn("WOL 唤醒", [this]() { on_wol_clicked(); });
    fullscreen_btn_ = add_tb_btn("全屏 (F11)", [this]() { on_fullscreen_toggled(); });
    pin_toolbar_btn_ = add_tb_btn("隐藏栏", [this]() { on_toolbar_pin_toggled(); });
    pin_toolbar_btn_->setToolTip(QString::fromUtf8("全屏时折叠/展开顶部工具栏"));
    tb->addStretch(1);

    status_lbl_ = new QLabel(QString::fromUtf8("等待视频源..."), this);
    tb->addWidget(status_lbl_);
    root->addWidget(toolbar_);

    canvas_frame_ = new QFrame(this);
    canvas_frame_->setObjectName("kvmCanvasFrame");
    auto* cf_lay = new QVBoxLayout(canvas_frame_);
    cf_lay->setContentsMargins(2, 2, 2, 2);
    cf_lay->setSpacing(0);

    canvas_ = new ObsDisplayCanvas(canvas_frame_);
    connect(canvas_, &ObsDisplayCanvas::canvas_mouse_move, this, &KvmControlWindow::on_canvas_mouse_move);
    connect(canvas_, &ObsDisplayCanvas::canvas_mouse_button, this, &KvmControlWindow::on_canvas_mouse_button);
    connect(canvas_, &ObsDisplayCanvas::canvas_wheel, this, &KvmControlWindow::on_canvas_wheel);
    cf_lay->addWidget(canvas_, 1);
    root->addWidget(canvas_frame_, 1);

    update_toolbar_visuals();
    bind_active_source();

    tele_timer_ = new QTimer(this);
    tele_timer_->setInterval(250);
    connect(tele_timer_, &QTimer::timeout, this, &KvmControlWindow::on_telemetry_tick);
    tele_timer_->start();
}

KvmControlWindow::~KvmControlWindow() {
    prepare_for_exit();
}

void KvmControlWindow::prepare_for_exit() {
    if (exiting_) return;
    exiting_ = true;
    if (tele_timer_) tele_timer_->stop();
    disarm_passthrough_immediately("exit");
    if (canvas_) {
        canvas_->teardown_display();
    }
}

void KvmControlWindow::bind_active_source() {
    if (!canvas_ || exiting_) return;
    obs_source_t* parent = LkvmBridge::instance().get_active_parent_source_ref();
    canvas_->set_source(parent);
    if (parent) {
        obs_source_release(parent);
    }
}

void KvmControlWindow::update_relative_capture(bool want_active) {
    set_relative_mouse_capture(reinterpret_cast<HWND>(winId()), canvas_,
                               want_active && passthrough_ && window_focused_,
                               raw_input_registered_, cursor_clipped_);
}

void KvmControlWindow::disarm_passthrough_immediately(const char* /*reason*/, bool from_toggle_hotkey) {
    release_shared_kb_hook(this);
    update_relative_capture(false);
    wheel_rem_x_ = 0.0;
    wheel_rem_y_ = 0.0;
    const bool was_on = passthrough_;
    passthrough_ = false;
    await_exit_toggle_release_ =
        from_toggle_hotkey && ((GetAsyncKeyState(static_cast<int>(toggle_hotkey_vk_)) & 0x8000) != 0);
    if (auto arb = LkvmBridge::instance().arbiter()) {
        if (was_on || g_hook_owner == nullptr || g_hook_owner == this) {
            arb->set_human_passthrough(false);
        }
        if (was_on) (void)arb->release_all(lkvm::hid::ArbiterCaller::Human, true);
    }
    if (!exiting_) {
        update_toolbar_visuals();
        if (was_on) emit passthrough_changed(false);
    }
}

bool KvmControlWindow::set_passthrough_enabled(bool enabled) {
    if (exiting_) return false;
    if (!enabled) {
        disarm_passthrough_immediately("user_off", false);
        return false;
    }

    const auto gate = check_passthrough_gate();
    if (!gate.allowed) {
        if (status_lbl_) status_lbl_->setText(gate.block_reason);
        update_toolbar_visuals(gate);
        return false;
    }

    await_exit_toggle_release_ = false;
    activateWindow();
    raise();
    if (canvas_) canvas_->setFocus();
    const HWND self_hwnd = reinterpret_cast<HWND>(winId());
    window_focused_ = isVisible() && !isMinimized() &&
                      (isActiveWindow() || QApplication::applicationState() == Qt::ApplicationActive) &&
                      QApplication::activeModalWidget() == nullptr &&
                      QApplication::activePopupWidget() == nullptr &&
                      self_hwnd != nullptr && (GetForegroundWindow() == self_hwnd);
    if (!window_focused_) {
        disarm_passthrough_immediately("no_focus");
        return false;
    }

    // Acquire shared hook BEFORE arming arbiter so any preempted owner disarms cleanly first.
    if (!acquire_shared_kb_hook(this, toggle_hotkey_vk_, [this](const char* reason, bool from_hotkey) {
            disarm_passthrough_immediately(reason, from_hotkey);
        })) {
        if (status_lbl_) status_lbl_->setText(QString::fromUtf8("⚠ 注册全局键盘钩子失败，无法开启直通"));
        update_toolbar_visuals(gate);
        return false;
    }

    wheel_rem_x_ = 0.0;
    wheel_rem_y_ = 0.0;
    passthrough_ = true;
    if (auto arb = LkvmBridge::instance().arbiter()) {
        arb->set_human_passthrough(true);
        (void)arb->set_mouse_mode(
            relative_mode_ ? lkvm::hid::HidMouseMode::Relative : lkvm::hid::HidMouseMode::Absolute,
            lkvm::hid::ArbiterCaller::Human, true);
    }
    update_relative_capture(relative_mode_);

    update_toolbar_visuals(gate);
    emit passthrough_changed(true);
    return passthrough_;
}

bool KvmControlWindow::toggle_passthrough() {
    return set_passthrough_enabled(!passthrough_);
}

void KvmControlWindow::set_mouse_mode(lkvm::hid::HidMouseMode mode) {
    relative_mode_ = (mode == lkvm::hid::HidMouseMode::Relative);
    auto cfg = LkvmBridge::instance().config();
    cfg.default_relative_mouse = relative_mode_;
    LkvmBridge::instance().update_and_apply_config(cfg, false, false, false);

    if (auto arb = LkvmBridge::instance().arbiter()) {
        (void)arb->set_mouse_mode(mode, lkvm::hid::ArbiterCaller::Human, true);
    }
    if (passthrough_ && window_focused_) {
        update_relative_capture(relative_mode_);
    } else {
        update_relative_capture(false);
    }
    update_toolbar_visuals();
    emit mouse_mode_changed(mode);
}

void KvmControlWindow::sync_mouse_mode_local(lkvm::hid::HidMouseMode mode) {
    relative_mode_ = (mode == lkvm::hid::HidMouseMode::Relative);
    if (passthrough_ && window_focused_) {
        update_relative_capture(relative_mode_);
    } else {
        update_relative_capture(false);
    }
    update_toolbar_visuals();
}

void KvmControlWindow::sync_toggle_hotkey_vk_local(uint32_t vk) {
    toggle_hotkey_vk_ = vk ? vk : VK_RCONTROL;
    await_exit_toggle_release_ = false;
    if (g_hook_owner == this) {
        g_hook_state.set_toggle_vk(toggle_hotkey_vk_);
    }
    if (hotkey_combo_) {
        QSignalBlocker b(hotkey_combo_);
        for (int i = 0; i < hotkey_combo_->count(); ++i) {
            if (hotkey_combo_->itemData(i).toUInt() == toggle_hotkey_vk_) {
                hotkey_combo_->setCurrentIndex(i);
                break;
            }
        }
    }
    update_toolbar_visuals();
}

void KvmControlWindow::set_toggle_hotkey_vk(uint32_t vk) {
    sync_toggle_hotkey_vk_local(vk);
    auto cfg = LkvmBridge::instance().config();
    cfg.passthrough_hotkey_vk = toggle_hotkey_vk_;
    LkvmBridge::instance().update_and_apply_config(cfg, false, false, false);
    emit hotkey_changed(toggle_hotkey_vk_);
}

void KvmControlWindow::update_toolbar_visuals() {
    update_toolbar_visuals(check_passthrough_gate());
}

void KvmControlWindow::update_toolbar_visuals(const PassthroughGateStatus& gate) {
    const QString hk = hotkey_vk_label(toggle_hotkey_vk_);
    const bool abs_unsupported = gate.hid_connected && !gate.supports_abs_mouse && !relative_mode_;

    if (passthrough_) {
        passthrough_btn_->setEnabled(true);
        if (abs_unsupported) {
            passthrough_btn_->setText(QString::fromUtf8("🟡 直通中(无绝对鼠) [%1 退出]").arg(hk));
            passthrough_btn_->setStyleSheet(
                "QPushButton { background: #7a5210; color: #fff4d6; border: 1px solid #f0b429; font-weight: bold; }");
            canvas_frame_->setStyleSheet("#kvmCanvasFrame { background: #f0b429; }");
            setWindowTitle(QString::fromUtf8("【直通中 - 当前固件无绝对鼠，请切相对(FPS) - 按 %1 或 F7 退出】OBS LKVM").arg(hk));
        } else {
            passthrough_btn_->setText(QString::fromUtf8("🟢 直通中 [%1 退出]").arg(hk));
            passthrough_btn_->setStyleSheet(
                "QPushButton { background: #1c6b3a; color: #ffffff; border: 1px solid #35d06e; font-weight: bold; }");
            canvas_frame_->setStyleSheet("#kvmCanvasFrame { background: #26e068; }");
            setWindowTitle(QString::fromUtf8("【直通控制中 - 按 %1 或 F7 退出】OBS LKVM 操控窗口").arg(hk));
        }
    } else if (!gate.allowed) {
        passthrough_btn_->setEnabled(false);
        passthrough_btn_->setText(gate.emergency_stopped
                                      ? QString::fromUtf8("🔴 F7 急停锁止")
                                      : QString::fromUtf8("⚪ 未连接 HID 硬件"));
        passthrough_btn_->setToolTip(gate.block_reason);
        passthrough_btn_->setStyleSheet("");
        canvas_frame_->setStyleSheet("#kvmCanvasFrame { background: #232a36; }");
        setWindowTitle(QString::fromUtf8("OBS LKVM 独立操控窗口"));
    } else {
        passthrough_btn_->setEnabled(true);
        passthrough_btn_->setText(QString::fromUtf8("⚪ 观察态 [%1 直通]").arg(hk));
        passthrough_btn_->setToolTip(QString::fromUtf8("点击或按 %1 进入键鼠直通").arg(hk));
        passthrough_btn_->setStyleSheet("");
        canvas_frame_->setStyleSheet("#kvmCanvasFrame { background: #232a36; }");
        setWindowTitle(QString::fromUtf8("OBS LKVM 独立操控窗口"));
    }

    if (relative_mode_) {
        mouse_mode_btn_->setText(QString::fromUtf8("鼠标: 相对(FPS)"));
        mouse_mode_btn_->setStyleSheet("");
        mouse_mode_btn_->setToolTip(QString::fromUtf8("当前使用相对位移（FPS）模式，支持所有 HID 固件"));
    } else if (abs_unsupported) {
        mouse_mode_btn_->setText(QString::fromUtf8("⚠ 绝对(固件不支持)"));
        mouse_mode_btn_->setStyleSheet(
            "QPushButton { background: #5c3d0c; color: #ffe7a8; border: 1px solid #d49b27; font-weight: bold; }");
        mouse_mode_btn_->setToolTip(
            QString::fromUtf8("当前硬件固件 (%1) 不支持绝对鼠标，点击切换为「相对(FPS)」")
                .arg(QString::fromUtf8(gate.firmware_version.empty() ? "纯相对鼠" : gate.firmware_version.c_str())));
    } else {
        mouse_mode_btn_->setText(QString::fromUtf8("鼠标: 绝对(桌面)"));
        mouse_mode_btn_->setStyleSheet("");
        mouse_mode_btn_->setToolTip(QString::fromUtf8("点击在绝对坐标与相对(FPS)之间切换"));
    }
    fullscreen_btn_->setText(isFullScreen() ? QString::fromUtf8("退出全屏")
                                            : QString::fromUtf8("全屏 (F11)"));
    if (canvas_) canvas_->set_passthrough_border(passthrough_);
}

bool KvmControlWindow::event(QEvent* ev) {
    if (ev->type() == QEvent::WindowActivate) {
        window_focused_ = true;
    } else if (ev->type() == QEvent::WindowDeactivate) {
        window_focused_ = false;
        if (passthrough_) {
            disarm_passthrough_immediately("window_deactivate");
        }
    }
    return QWidget::event(ev);
}

void KvmControlWindow::closeEvent(QCloseEvent* ev) {
    prepare_for_exit();
    QWidget::closeEvent(ev);
}

void KvmControlWindow::keyPressEvent(QKeyEvent* ev) {
    if (ev->key() == Qt::Key_F11) {
        on_fullscreen_toggled();
        ev->accept();
        return;
    }
    if (ev->key() == Qt::Key_F7) {
        disarm_passthrough_immediately("F7");
        if (auto arb = LkvmBridge::instance().arbiter()) {
            arb->trigger_emergency_stop("F7");
        }
        ev->accept();
        return;
    }
    if (!passthrough_ && !ev->isAutoRepeat() && qt_key_matches_toggle(ev, toggle_hotkey_vk_)) {
        if (!await_exit_toggle_release_) set_passthrough_enabled(true);
        ev->accept();
        return;
    }
    QWidget::keyPressEvent(ev);
}

void KvmControlWindow::keyReleaseEvent(QKeyEvent* ev) {
    if (await_exit_toggle_release_ && qt_key_matches_toggle(ev, toggle_hotkey_vk_)) {
        await_exit_toggle_release_ = false;
    }
    QWidget::keyReleaseEvent(ev);
}

void KvmControlWindow::moveEvent(QMoveEvent* ev) {
    QWidget::moveEvent(ev);
    if (passthrough_ && relative_mode_ && window_focused_ && clip_cursor_to_widget(canvas_)) cursor_clipped_ = true;
}

void KvmControlWindow::resizeEvent(QResizeEvent* ev) {
    QWidget::resizeEvent(ev);
    if (passthrough_ && relative_mode_ && window_focused_ && clip_cursor_to_widget(canvas_)) cursor_clipped_ = true;
}

bool KvmControlWindow::nativeEvent(const QByteArray& eventType, void* message, qintptr* result) {
    if (eventType == "windows_generic_MSG" && message) {
        const auto* msg = static_cast<const MSG*>(message);
        if (msg->message == WM_ACTIVATEAPP) {
            if (msg->wParam == FALSE) {
                window_focused_ = false;
                if (passthrough_) disarm_passthrough_immediately("WM_ACTIVATEAPP_0");
            }
        } else if (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN) {
            if (!passthrough_ && !exiting_ && resolve_win32_vk(msg) == toggle_hotkey_vk_) {
                if (((msg->lParam >> 30) & 1) == 0 && !await_exit_toggle_release_) set_passthrough_enabled(true);
                if (result) *result = 0;
                return true;
            }
        } else if (msg->message == WM_KEYUP || msg->message == WM_SYSKEYUP) {
            if (await_exit_toggle_release_ && resolve_win32_vk(msg) == toggle_hotkey_vk_) {
                await_exit_toggle_release_ = false;
            }
        } else if (msg->message == WM_INPUT && passthrough_ && relative_mode_ && raw_input_registered_) {
            forward_raw_mouse_input(msg->lParam);
        }
    }
    return QWidget::nativeEvent(eventType, message, result);
}

void KvmControlWindow::on_canvas_mouse_move(QPointF pos) {
    if (!toolbar_->isVisible() && pos.y() <= 6.0 && !passthrough_) {
        toolbar_->setVisible(true);
    }
    if (!passthrough_ || relative_mode_) return;
    double sx = 0.0, sy = 0.0;
    int sw = 0, sh = 0;
    if (canvas_ && canvas_->map_to_source_px(pos, sx, sy, sw, sh)) {
        if (auto arb = LkvmBridge::instance().arbiter()) {
            (void)arb->send_mouse_px(lkvm::hid::ArbiterCaller::Human, sx, sy, sw, sh);
        }
    }
}

void KvmControlWindow::on_canvas_mouse_button(Qt::MouseButton btn, bool pressed, QPointF pos) {
    if (!passthrough_) return;
    const uint8_t mask = qt_mouse_btn_to_mask(btn);
    if (mask == 0) return;
    auto arb = LkvmBridge::instance().arbiter();
    if (!arb) return;
    if (!relative_mode_) {
        double sx = 0.0, sy = 0.0;
        int sw = 0, sh = 0;
        if (canvas_ && canvas_->map_to_source_px(pos, sx, sy, sw, sh)) {
            (void)arb->send_mouse_px(lkvm::hid::ArbiterCaller::Human, sx, sy, sw, sh);
        }
    }
    (void)arb->send_mouse_button(lkvm::hid::ArbiterCaller::Human, mask, pressed);
}

void KvmControlWindow::on_canvas_wheel(int dx, int dy) {
    if (passthrough_) dispatch_human_wheel(dx, dy, wheel_rem_x_, wheel_rem_y_);
}

void KvmControlWindow::send_quick_combo(const std::vector<std::string>& web_codes) {
    auto arb = LkvmBridge::instance().arbiter();
    if (!arb) return;
    LkvmBridge::instance().post_async_task([arb, web_codes]() {
        for (const auto& c : web_codes) {
            (void)arb->send_key_web(lkvm::hid::ArbiterCaller::Human, c, true, true);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(40));
        for (auto it = web_codes.rbegin(); it != web_codes.rend(); ++it) {
            (void)arb->send_key_web(lkvm::hid::ArbiterCaller::Human, *it, false, true);
        }
    });
}

void KvmControlWindow::on_wol_clicked() {
    const auto cfg = LkvmBridge::instance().config();
    if (cfg.wol_mac.empty()) {
        if (status_lbl_) {
            status_lbl_->setText(QString::fromUtf8("⚠ WOL 未配置：请先在「OBS LKVM」中填写并保存 MAC 地址"));
        }
        return;
    }
    lkvm::wol::WolConfig wcfg{};
    wcfg.mac = cfg.wol_mac;
    wcfg.broadcast = cfg.wol_broadcast;
    wcfg.ports = lkvm::wol::parse_wol_ports(cfg.wol_ports);
    if (wol_btn_) wol_btn_->setEnabled(false);
    if (status_lbl_) status_lbl_->setText(QString::fromUtf8("⏳ 正在发送 WOL..."));

    QPointer<KvmControlWindow> self_ptr(this);
    const bool queued = LkvmBridge::instance().post_async_task([self_ptr, wcfg]() {
        const auto res = lkvm::wol::send_wol_packet(wcfg);
        LkvmBridge::instance().with_ui_dispatch_guard([&]() {
            if (auto* app = QCoreApplication::instance(); app && !QCoreApplication::closingDown()) {
                QMetaObject::invokeMethod(app, [self_ptr, res]() {
                    if (!self_ptr || self_ptr->exiting_) return;
                    if (self_ptr->wol_btn_) self_ptr->wol_btn_->setEnabled(true);
                    if (res.ok) {
                        if (self_ptr->status_lbl_) {
                            self_ptr->status_lbl_->setText(
                                QString::fromUtf8("⚡ 已发送 WOL -> %1").arg(QString::fromUtf8(res.normalized_mac.c_str())));
                        }
                    } else if (self_ptr->status_lbl_) {
                        self_ptr->status_lbl_->setText(
                            QString::fromUtf8("❌ WOL 发送失败: %1").arg(QString::fromUtf8(res.error.c_str())));
                    }
                }, Qt::QueuedConnection);
            }
        });
    });
    if (!queued && wol_btn_) wol_btn_->setEnabled(true);
}

void KvmControlWindow::on_fullscreen_toggled() {
    if (isFullScreen()) {
        showNormal();
        toolbar_->setVisible(true);
    } else {
        showFullScreen();
        if (!toolbar_pinned_in_fs_) {
            toolbar_->setVisible(false);
        }
    }
    update_toolbar_visuals();
}

void KvmControlWindow::on_toolbar_pin_toggled() {
    const bool want_vis = !toolbar_->isVisible();
    if (isFullScreen()) {
        toolbar_pinned_in_fs_ = want_vis;
    }
    toolbar_->setVisible(want_vis);
}

void KvmControlWindow::on_telemetry_tick() {
    if (exiting_) return;
    if (await_exit_toggle_release_ &&
        (GetAsyncKeyState(static_cast<int>(toggle_hotkey_vk_)) & 0x8000) == 0) {
        await_exit_toggle_release_ = false;
    }
    const auto t = LkvmBridge::instance().telemetry();
    if (!t.arbiter.takeover_active) {
        const bool live_rel = (t.arbiter.mouse_mode == lkvm::hid::HidMouseMode::Relative);
        if (relative_mode_ != live_rel) {
            relative_mode_ = live_rel;
            if (passthrough_ && window_focused_) {
                update_relative_capture(relative_mode_);
            }
        }
    }
    const auto gate = check_passthrough_gate(t.arbiter);
    if (passthrough_ && !gate.allowed) {
        disarm_passthrough_immediately("hid_unavailable", false);
    } else {
        update_toolbar_visuals(gate);
    }
    const QString res_s = (t.raw_width > 0 && t.raw_height > 0)
                              ? QString("%1x%2").arg(t.raw_width).arg(t.raw_height)
                              : QString::fromUtf8("无源");
    const QString hid_s = t.arbiter.hid_status.connected
                              ? QString("%1 (%2ms)")
                                    .arg(QString::fromUtf8(t.arbiter.hid_status.backend_name.c_str()))
                                    .arg(t.arbiter.hid_status.last_rtt_ms >= 0.0
                                             ? QString::number(t.arbiter.hid_status.last_rtt_ms, 'f', 1)
                                             : QString("-"))
                              : QString::fromUtf8("%1 (未连)")
                                    .arg(QString::fromUtf8(t.arbiter.hid_status.backend_name.c_str()));
    const QString owner_s = QString::fromUtf8(lkvm::hid::to_string(t.arbiter.active_owner)).toUpper();
    QString warn_s;
    if (!gate.allowed) {
        warn_s = QString::fromUtf8(" · ⚠ 未连HID");
    } else if (!gate.supports_abs_mouse && !relative_mode_) {
        warn_s = QString::fromUtf8(" · ⚠ 固件无绝对鼠，请切相对(FPS)");
    } else if (!gate.usb_ready) {
        warn_s = QString::fromUtf8(" · ⚠ 目标USB未就绪");
    }
    status_lbl_->setText(QString("%1 · %2 FPS · HID:%3 · %4%5")
                             .arg(res_s)
                             .arg(QString::number(t.actual_capture_fps, 'f', 1))
                             .arg(hid_s)
                             .arg(owner_s)
                             .arg(warn_s));
}

// ============================================================================
// PreviewBorderOverlay (Click-through neon border + pill on OBS main preview)
// ============================================================================

PreviewBorderOverlay::PreviewBorderOverlay(QWidget* parent)
    : QWidget(parent,
              Qt::Tool | Qt::FramelessWindowHint | Qt::WindowTransparentForInput |
                  Qt::WindowDoesNotAcceptFocus) {
    setAttribute(Qt::WA_TranslucentBackground, true);
    setAttribute(Qt::WA_TransparentForMouseEvents, true);
    setAttribute(Qt::WA_ShowWithoutActivating, true);
    setFocusPolicy(Qt::NoFocus);
}

void PreviewBorderOverlay::set_badge_text(const QString& text) {
    badge_text_ = text;
    update();
}

void PreviewBorderOverlay::set_warning_mode(bool warning) {
    if (warning_mode_ != warning) {
        warning_mode_ = warning;
        update();
    }
}

void PreviewBorderOverlay::sync_to_widget(QWidget* target) {
    if (!target || !target->isVisible() || target->width() <= 4 || target->height() <= 4) {
        hide();
        return;
    }
    const QPoint tl = target->mapToGlobal(QPoint(0, 0));
    setGeometry(QRect(tl, target->size()));
    if (!isVisible()) {
        show();
    }
    raise();
    update();
}

void PreviewBorderOverlay::paintEvent(QPaintEvent* /*event*/) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);

    const QColor border_col = warning_mode_ ? QColor(0xf5, 0xb0, 0x27, 240) : QColor(0x26, 0xe0, 0x68, 235);
    const QColor pill_bd    = warning_mode_ ? QColor(0xf5, 0xb0, 0x27, 240) : QColor(0x35, 0xd0, 0x6e, 235);
    const QColor pill_bg    = warning_mode_ ? QColor(0x47, 0x31, 0x09, 225) : QColor(0x11, 0x3b, 0x24, 215);
    const QColor pill_fg    = warning_mode_ ? QColor(0xff, 0xf2, 0xcc)      : QColor(0xeb, 0xff, 0xf2);

    QPen pen(border_col);
    pen.setWidth(3);
    p.setPen(pen);
    p.setBrush(Qt::NoBrush);
    p.drawRect(rect().adjusted(2, 2, -2, -2));

    if (!badge_text_.isEmpty()) {
        QFont f = font();
        f.setPointSize(9);
        f.setBold(true);
        p.setFont(f);
        const QFontMetrics fm(f);
        const int pad_x = 10;
        const int pad_y = 3;
        const int bw = fm.horizontalAdvance(badge_text_) + pad_x * 2;
        const int bh = fm.height() + pad_y * 2;
        const int bx = std::max(6, (width() - bw) / 2);
        const int by = 6;
        const QRect pill(bx, by, std::min(bw, std::max(20, width() - 12)), bh);
        p.setPen(QPen(pill_bd, 1));
        p.setBrush(pill_bg);
        p.drawRoundedRect(pill, 4, 4);
        p.setPen(pill_fg);
        p.drawText(pill, Qt::AlignCenter, badge_text_);
    }
}

PassthroughGateStatus check_passthrough_gate(const lkvm::hid::ArbiterSnapshot& snap) {
    PassthroughGateStatus st{};
    const auto& hs = snap.hid_status;
    st.emergency_stopped = snap.emergency_stopped;
    st.hid_connected = hs.connected && hs.kind != lkvm::hid::HidBackendKind::ObserveOnly;
    st.usb_ready = hs.usb_ready;
    st.supports_abs_mouse = hs.supports_abs_mouse;
    st.firmware_version = hs.firmware_version;

    if (st.emergency_stopped) {
        st.allowed = false;
        st.block_reason = QString::fromUtf8("🔴 F7 急停锁止中，请先点「解F7急停」恢复");
        return st;
    }
    if (!st.hid_connected) {
        st.allowed = false;
        st.block_reason = QString::fromUtf8("⚪ 未连接 HID 键鼠硬件，请先在卡片 2 连接后再开启直通");
        return st;
    }
    st.allowed = true;
    return st;
}

PassthroughGateStatus check_passthrough_gate() {
    auto arb = LkvmBridge::instance().arbiter();
    if (!arb) {
        PassthroughGateStatus st{};
        st.block_reason = QString::fromUtf8("⚪ HID 仲裁器未初始化");
        return st;
    }
    return check_passthrough_gate(arb->snapshot());
}

// ============================================================================
// PreviewKvmController (Inline OBS Preview Canvas KVM Passthrough)
// ============================================================================

namespace {

struct SceneItemLookup {
    obs_source_t* target = nullptr;
    bool found = false;
    struct obs_sceneitem_crop crop{};
    struct matrix4 parent_draw{};
    struct matrix4 world_draw{};
    int depth = 0;
};

bool find_sceneitem_recursive(obs_scene_t* /*scene*/, obs_sceneitem_t* item, void* param) {
    auto* st = static_cast<SceneItemLookup*>(param);
    if (!st || !item || st->depth > 8) return true;
    if (!obs_sceneitem_visible(item)) return true;
    obs_source_t* src = obs_sceneitem_get_source(item);
    if (src == st->target) {
        // obs_scene_enum_items traverses bottom-to-top: keep updating so the top-most visible
        // instance in Z-order wins if a source appears multiple times in the scene!
        // Copy draw_transform and crop while scene->video_mutex is held (never store raw obs_sceneitem_t*).
        struct matrix4 local_draw{};
        obs_sceneitem_get_draw_transform(item, &local_draw);
        matrix4_mul(&st->world_draw, &local_draw, &st->parent_draw);
        obs_sceneitem_get_crop(item, &st->crop);
        st->found = true;
        return true;
    }
    if (obs_sceneitem_is_group(item)) {
        const struct matrix4 saved = st->parent_draw;
        struct matrix4 grp_draw{};
        obs_sceneitem_get_draw_transform(item, &grp_draw);
        matrix4_mul(&st->parent_draw, &grp_draw, &saved);
        ++st->depth;
        obs_sceneitem_group_enum_items(item, &find_sceneitem_recursive, param);
        --st->depth;
        st->parent_draw = saved;
    } else if (src && obs_source_is_scene(src)) {
        if (obs_scene_t* sub_scene = obs_scene_from_source(src)) {
            const struct matrix4 saved = st->parent_draw;
            struct matrix4 sub_draw{};
            obs_sceneitem_get_draw_transform(item, &sub_draw);
            matrix4_mul(&st->parent_draw, &sub_draw, &saved);
            ++st->depth;
            obs_scene_enum_items(sub_scene, &find_sceneitem_recursive, param);
            --st->depth;
            st->parent_draw = saved;
        }
    }
    return true;
}

QWidget* locate_obs_preview_widget(QWidget* main_win) {
    if (!main_win) return nullptr;
    if (auto* w = main_win->findChild<QWidget*>("preview")) {
        if (w->width() > 20 && w->height() > 20) {
            return w;
        }
    }
    const auto children = main_win->findChildren<QWidget*>();
    QWidget* best = nullptr;
    int best_area = 0;
    for (QWidget* w : children) {
        if (!w || !w->isVisible()) continue;
        const QString cls = QString::fromLatin1(w->metaObject()->className());
        if (cls == "OBSBasicPreview" || cls == "OBSQTDisplay") {
            const int area = w->width() * w->height();
            if (area > best_area) {
                best_area = area;
                best = w;
            }
        }
    }
    return best;
}

} // namespace

PreviewKvmController::PreviewKvmController(QObject* parent) : QObject(parent) {
    const auto cfg = LkvmBridge::instance().config();
    relative_mode_ = cfg.default_relative_mouse;
    toggle_hotkey_vk_ = cfg.passthrough_hotkey_vk ? cfg.passthrough_hotkey_vk : VK_RCONTROL;
    hotkey_enabled_ = !cfg.kvm_popup_window;

    if (auto* app = QCoreApplication::instance()) {
        app->installNativeEventFilter(this);
        native_filter_installed_ = true;
    }
    ensure_bound_to_obs();
}

PreviewKvmController::~PreviewKvmController() {
    prepare_for_exit();
}

void PreviewKvmController::prepare_for_exit() {
    if (exiting_) return;
    exiting_ = true;
    disarm_passthrough_immediately("exit", false);
    if (native_filter_installed_) {
        if (auto* app = QCoreApplication::instance()) {
            app->removeNativeEventFilter(this);
        }
        native_filter_installed_ = false;
    }
    unbind_from_obs();
    if (overlay_) {
        overlay_->hide();
        delete overlay_.data();
        overlay_ = nullptr;
    }
    if (raw_input_sink_) {
        delete raw_input_sink_;
        raw_input_sink_ = nullptr;
    }
}

bool PreviewKvmController::ensure_bound_to_obs() {
    if (exiting_) return false;
    auto* mw = static_cast<QWidget*>(obs_frontend_get_main_window());
    if (!mw) return false;
    if (main_win_ != mw) {
        if (main_win_) main_win_->removeEventFilter(this);
        main_win_ = mw;
        main_win_->installEventFilter(this);
    }
    QWidget* pv = locate_obs_preview_widget(main_win_);
    if (pv && preview_ != pv) {
        if (preview_) preview_->removeEventFilter(this);
        preview_ = pv;
        preview_->installEventFilter(this);
    }
    return preview_ != nullptr;
}

void PreviewKvmController::unbind_from_obs() {
    if (preview_) {
        preview_->removeEventFilter(this);
        preview_ = nullptr;
    }
    if (main_win_) {
        main_win_->removeEventFilter(this);
        main_win_ = nullptr;
    }
}

void PreviewKvmController::set_hotkey_enabled(bool enabled) {
    hotkey_enabled_ = enabled;
    if (!enabled && passthrough_) {
        disarm_passthrough_immediately("switched_to_popup", false);
    }
}

void PreviewKvmController::poll_hotkey_release() {
    if (await_exit_toggle_release_ &&
        (GetAsyncKeyState(static_cast<int>(toggle_hotkey_vk_)) & 0x8000) == 0) {
        await_exit_toggle_release_ = false;
    }
    if (passthrough_) {
        if (!check_passthrough_gate().allowed) {
            disarm_passthrough_immediately("hid_unavailable", false);
            return;
        }
        sync_overlay();
    }
}

bool PreviewKvmController::install_kb_hook() {
    if (exiting_) return false;
    return acquire_shared_kb_hook(this, toggle_hotkey_vk_, [this](const char* reason, bool from_hotkey) {
        disarm_passthrough_immediately(reason, from_hotkey);
    });
}

void PreviewKvmController::uninstall_kb_hook() {
    release_shared_kb_hook(this);
}

void PreviewKvmController::apply_clip_cursor() {
    if (passthrough_ && relative_mode_ && clip_cursor_to_widget(preview_.data())) cursor_clipped_ = true;
}

void PreviewKvmController::update_relative_capture(bool want_active) {
    if (want_active && !raw_input_sink_) {
        raw_input_sink_ = new QWidget(nullptr);
        raw_input_sink_->setAttribute(Qt::WA_DontShowOnScreen, true);
        raw_input_sink_->resize(1, 1);
        (void)raw_input_sink_->winId();
    }
    HWND sink_hwnd = raw_input_sink_ ? reinterpret_cast<HWND>(raw_input_sink_->winId()) : nullptr;
    set_relative_mouse_capture(sink_hwnd, preview_.data(), want_active, raw_input_registered_, cursor_clipped_);
}

void PreviewKvmController::sync_overlay() {
    if (!passthrough_ || exiting_ || !preview_ || !preview_->isVisible()) {
        if (overlay_) overlay_->hide();
        return;
    }
    if (!overlay_) {
        overlay_ = new PreviewBorderOverlay(main_win_.data());
    }
    const QString hk = hotkey_vk_label(toggle_hotkey_vk_);
    const auto gate = check_passthrough_gate();
    const bool abs_unsupported = gate.hid_connected && !gate.supports_abs_mouse && !relative_mode_;
    if (abs_unsupported) {
        overlay_->set_warning_mode(true);
        overlay_->set_badge_text(
            QString::fromUtf8("⚠ 当前固件无绝对鼠标，光标无法移动 · 请切「相对(FPS)」 · 按 %1/F7 退出").arg(hk));
    } else if (!gate.usb_ready) {
        overlay_->set_warning_mode(true);
        const QString mode_s = relative_mode_ ? QString::fromUtf8("相对FPS") : QString::fromUtf8("绝对鼠标");
        overlay_->set_badge_text(
            QString::fromUtf8("⚠ KVM 预览直通 (%1) · 目标 USB 未就绪 · 按 %2/F7 退出").arg(mode_s, hk));
    } else {
        overlay_->set_warning_mode(false);
        const QString mode_s = relative_mode_ ? QString::fromUtf8("相对FPS") : QString::fromUtf8("绝对鼠标");
        overlay_->set_badge_text(QString::fromUtf8("🟢 KVM 预览直通中 (%1) · 按 %2 或 F7 退出").arg(mode_s, hk));
    }
    overlay_->sync_to_widget(preview_.data());
}

void PreviewKvmController::disarm_passthrough_immediately(const char* /*reason*/, bool from_toggle_hotkey) {
    uninstall_kb_hook();
    update_relative_capture(false);
    wheel_rem_x_ = 0.0;
    wheel_rem_y_ = 0.0;
    const bool was_on = passthrough_;
    passthrough_ = false;
    await_exit_toggle_release_ =
        from_toggle_hotkey &&
        ((GetAsyncKeyState(static_cast<int>(toggle_hotkey_vk_)) & 0x8000) != 0);
    if (was_on && preview_) {
        preview_->setMouseTracking(prev_mouse_tracking_);
    }
    if (overlay_) {
        overlay_->hide();
    }
    if (auto arb = LkvmBridge::instance().arbiter()) {
        if (was_on || g_hook_owner == nullptr || g_hook_owner == this) {
            arb->set_human_passthrough(false);
        }
        if (was_on) {
            (void)arb->release_all(lkvm::hid::ArbiterCaller::Human, true);
        }
    }
    if (was_on && !exiting_) {
        emit passthrough_changed(false);
    }
}

bool PreviewKvmController::set_passthrough_enabled(bool enabled) {
    if (exiting_) return false;
    if (!enabled) {
        last_block_reason_.clear();
        disarm_passthrough_immediately("user_off", false);
        return false;
    }
    const auto gate = check_passthrough_gate();
    if (!gate.allowed) {
        last_block_reason_ = gate.block_reason;
        blog(LOG_INFO, "[obs-lkvm] Inline preview passthrough blocked: HID unavailable or F7 e-stop.");
        return false;
    }
    if (!ensure_bound_to_obs() || !preview_ || !preview_->isVisible()) {
        last_block_reason_ = QString::fromUtf8("⚠ 未找到可见的 OBS 预览画面，请先开启 OBS 预览");
        blog(LOG_WARNING, "[obs-lkvm] Inline preview passthrough unavailable: OBS preview widget not visible.");
        return false;
    }
    last_block_reason_.clear();
    if (passthrough_) {
        sync_overlay();
        return true;
    }

    await_exit_toggle_release_ = false;
    if (main_win_) {
        main_win_->activateWindow();
        main_win_->raise();
    }
    preview_->setFocus(Qt::OtherFocusReason);

    // Require OBS main window to actually hold foreground focus with no modal dialog blocking it
    // before arming global WH_KEYBOARD_LL or ClipCursor (prevents background keystroke hijacking).
    const HWND main_hwnd = main_win_ ? reinterpret_cast<HWND>(main_win_->winId()) : nullptr;
    const bool obs_focused = main_win_ && main_win_->isVisible() && !main_win_->isMinimized() &&
                             (main_win_->isActiveWindow() ||
                              QApplication::applicationState() == Qt::ApplicationActive) &&
                             QApplication::activeModalWidget() == nullptr &&
                             QApplication::activePopupWidget() == nullptr &&
                             main_hwnd != nullptr && (GetForegroundWindow() == main_hwnd);
    if (!obs_focused) {
        last_block_reason_ = QString::fromUtf8("⚠ OBS 主窗口未处于前台聚焦态，已阻止开启全局键鼠直通");
        blog(LOG_INFO, "[obs-lkvm] Inline preview passthrough blocked: OBS main window is not foreground.");
        return false;
    }

    // Acquire shared hook BEFORE arming arbiter so any preempted owner disarms cleanly first.
    if (!install_kb_hook()) {
        last_block_reason_ = QString::fromUtf8("⚠ 注册全局键盘钩子失败，无法开启直通");
        return false;
    }

    wheel_rem_x_ = 0.0;
    wheel_rem_y_ = 0.0;
    prev_mouse_tracking_ = preview_->hasMouseTracking();
    preview_->setMouseTracking(true);
    passthrough_ = true;

    if (auto arb = LkvmBridge::instance().arbiter()) {
        arb->set_human_passthrough(true);
        (void)arb->set_mouse_mode(
            relative_mode_ ? lkvm::hid::HidMouseMode::Relative : lkvm::hid::HidMouseMode::Absolute,
            lkvm::hid::ArbiterCaller::Human, true);
    }

    update_relative_capture(relative_mode_);
    sync_overlay();
    emit passthrough_changed(true);
    return true;
}

bool PreviewKvmController::toggle_passthrough() {
    return set_passthrough_enabled(!passthrough_);
}

void PreviewKvmController::set_mouse_mode(lkvm::hid::HidMouseMode mode) {
    relative_mode_ = (mode == lkvm::hid::HidMouseMode::Relative);
    if (auto arb = LkvmBridge::instance().arbiter()) {
        (void)arb->set_mouse_mode(mode, lkvm::hid::ArbiterCaller::Human, true);
    }
    if (passthrough_) {
        update_relative_capture(relative_mode_);
        sync_overlay();
    }
}

void PreviewKvmController::sync_mouse_mode_local(lkvm::hid::HidMouseMode mode) {
    const bool want_rel = (mode == lkvm::hid::HidMouseMode::Relative);
    if (relative_mode_ == want_rel) return;
    relative_mode_ = want_rel;
    if (passthrough_) {
        update_relative_capture(relative_mode_);
        sync_overlay();
    }
}

void PreviewKvmController::set_toggle_hotkey_vk(uint32_t vk) {
    toggle_hotkey_vk_ = vk ? vk : VK_RCONTROL;
    await_exit_toggle_release_ = false;
    if (g_hook_owner == this) {
        g_hook_state.set_toggle_vk(toggle_hotkey_vk_);
    }
    if (passthrough_) {
        sync_overlay();
    }
}

bool PreviewKvmController::map_preview_pos_to_target_px(const QPointF& logical_pos,
                                                        double& out_x, double& out_y,
                                                        int& out_w, int& out_h) const {
    if (!preview_) return false;
    const double dpr = std::max(1.0, preview_->devicePixelRatioF());
    const double disp_w = std::max(1.0, std::round(preview_->width() * dpr));
    const double disp_h = std::max(1.0, std::round(preview_->height() * dpr));

    struct obs_video_info ovi{};
    double base_w = 1920.0;
    double base_h = 1080.0;
    if (obs_get_video_info(&ovi) && ovi.base_width > 0 && ovi.base_height > 0) {
        base_w = static_cast<double>(ovi.base_width);
        base_h = static_cast<double>(ovi.base_height);
    }

    // OBS Studio exact PREVIEW_EDGE_SIZE = 10 physical px on each side in Scale-to-Window mode.
    const double avail_w = std::max(1.0, disp_w - 20.0);
    const double avail_h = std::max(1.0, disp_h - 20.0);
    double scale = std::min(avail_w / base_w, avail_h / base_h);
    double vp_w = base_w * scale;
    double vp_h = base_h * scale;
    double vp_x = (disp_w - vp_w) * 0.5;
    double vp_y = (disp_h - vp_h) * 0.5;

    // Handle OBS Fixed Scaling (even without scrollbars!) and manually scrolled/zoomed previews.
    if (main_win_) {
        auto* hsb = main_win_->findChild<QScrollBar*>("previewXScrollBar");
        auto* vsb = main_win_->findChild<QScrollBar*>("previewYScrollBar");
        const bool h_zoom = hsb && hsb->isVisible() && (hsb->maximum() > hsb->minimum());
        const bool v_zoom = vsb && vsb->isVisible() && (vsb->maximum() > vsb->minimum());
        bool fixed_scale_applied = false;
        if (auto* pct_w = main_win_->findChild<QWidget*>("previewScalePercent")) {
            if (pct_w->isVisible() || h_zoom || v_zoom) {
                QString txt;
                if (auto* lbl = qobject_cast<QLabel*>(pct_w)) txt = lbl->text();
                else if (auto* btn = qobject_cast<QPushButton*>(pct_w)) txt = btn->text();
                txt.remove('%');
                bool ok_pct = false;
                const double pct = txt.trimmed().toDouble(&ok_pct);
                if (ok_pct && pct >= 10.0 && pct <= 2000.0) {
                    scale = pct / 100.0;
                    vp_w = base_w * scale;
                    vp_h = base_h * scale;
                    fixed_scale_applied = true;
                }
            }
        }
        if (fixed_scale_applied || h_zoom || v_zoom) {
            const double cx_off = h_zoom ? (hsb->value() - 0.5 * (hsb->minimum() + hsb->maximum())) : 0.0;
            const double cy_off = v_zoom ? (vsb->value() - 0.5 * (vsb->minimum() + vsb->maximum())) : 0.0;
            vp_x = (disp_w - vp_w) * 0.5 - cx_off * dpr;
            vp_y = (disp_h - vp_h) * 0.5 - cy_off * dpr;
        }
    }

    if (scale <= 1e-6) return false;
    const double px = logical_pos.x() * dpr;
    const double py = logical_pos.y() * dpr;
    const double canvas_x = (px - vp_x) / scale;
    const double canvas_y = (py - vp_y) / scale;

    // If an active LKVM filter is mounted on a source in the active preview scene (Studio Mode aware),
    // invert its composed draw_transform so bounded/letterboxed/cropped/grouped sources map 1:1 to exact target pixels!
    obs_source_t* parent = LkvmBridge::instance().get_active_parent_source_ref();
    obs_source_t* scene_src = obs_frontend_preview_program_mode_active()
                                  ? obs_frontend_get_current_preview_scene()
                                  : nullptr;
    if (!scene_src) {
        scene_src = obs_frontend_get_current_scene();
    }
    if (parent && scene_src) {
        obs_scene_t* scene = obs_scene_from_source(scene_src);
        if (scene) {
            SceneItemLookup lk{};
            lk.target = parent;
            matrix4_identity(&lk.parent_draw);
            matrix4_identity(&lk.world_draw);
            obs_scene_enum_items(scene, &find_sceneitem_recursive, &lk);
            if (lk.found) {
                const uint32_t sw = obs_source_get_base_width(parent);
                const uint32_t sh = obs_source_get_base_height(parent);
                if (sw > 0 && sh > 0) {
                    const double m00 = static_cast<double>(lk.world_draw.x.x);
                    const double m01 = static_cast<double>(lk.world_draw.y.x);
                    const double tx  = static_cast<double>(lk.world_draw.t.x);
                    const double m10 = static_cast<double>(lk.world_draw.x.y);
                    const double m11 = static_cast<double>(lk.world_draw.y.y);
                    const double ty  = static_cast<double>(lk.world_draw.t.y);
                    const double det = m00 * m11 - m01 * m10;
                    if (std::fabs(det) > 1e-6) {
                        const double vis_w = std::max(1.0, static_cast<double>(sw) - lk.crop.left - lk.crop.right);
                        const double vis_h = std::max(1.0, static_cast<double>(sh) - lk.crop.top - lk.crop.bottom);
                        const double dx = canvas_x - tx;
                        const double dy = canvas_y - ty;
                        const double vx = std::clamp((m11 * dx - m01 * dy) / det, 0.0, vis_w);
                        const double vy = std::clamp((-m10 * dx + m00 * dy) / det, 0.0, vis_h);
                        out_x = std::clamp(static_cast<double>(lk.crop.left) + vx, 0.0, static_cast<double>(sw - 1));
                        out_y = std::clamp(static_cast<double>(lk.crop.top) + vy, 0.0, static_cast<double>(sh - 1));
                        out_w = static_cast<int>(sw);
                        out_h = static_cast<int>(sh);
                        obs_source_release(scene_src);
                        obs_source_release(parent);
                        return true;
                    }
                }
            }
        }
    }
    if (scene_src) obs_source_release(scene_src);
    if (parent) obs_source_release(parent);

    // Fallback: full OBS canvas mapping (works even when SHM filter is not mounted!)
    out_w = static_cast<int>(std::llround(base_w));
    out_h = static_cast<int>(std::llround(base_h));
    out_x = std::clamp(canvas_x, 0.0, static_cast<double>(std::max(1, out_w - 1)));
    out_y = std::clamp(canvas_y, 0.0, static_cast<double>(std::max(1, out_h - 1)));
    return true;
}

bool PreviewKvmController::eventFilter(QObject* watched, QEvent* ev) {
    if (exiting_ || !ev) return false;

    if (watched == main_win_.data()) {
        switch (ev->type()) {
            case QEvent::WindowDeactivate:
            case QEvent::Hide:
            case QEvent::Close:
                if (passthrough_) disarm_passthrough_immediately("main_window_deactivate", false);
                break;
            case QEvent::Move:
            case QEvent::Resize:
                if (passthrough_) {
                    sync_overlay();
                    if (relative_mode_) apply_clip_cursor();
                }
                break;
            default:
                break;
        }
        return false;
    }

    if (watched == preview_.data()) {
        if (ev->type() == QEvent::Move || ev->type() == QEvent::Resize) {
            if (passthrough_) {
                sync_overlay();
                if (relative_mode_) apply_clip_cursor();
            }
            return false;
        }
        if (ev->type() == QEvent::Hide) {
            if (passthrough_) disarm_passthrough_immediately("preview_hidden", false);
            return false;
        }
        if (!passthrough_) {
            return false;
        }

        switch (ev->type()) {
            case QEvent::MouseMove: {
                if (!relative_mode_) {
                    const auto* me = static_cast<QMouseEvent*>(ev);
                    double sx = 0.0, sy = 0.0;
                    int sw = 0, sh = 0;
                    if (map_preview_pos_to_target_px(me->position(), sx, sy, sw, sh)) {
                        if (auto arb = LkvmBridge::instance().arbiter()) {
                            (void)arb->send_mouse_px(lkvm::hid::ArbiterCaller::Human, sx, sy, sw, sh);
                        }
                    }
                }
                return true;
            }
            case QEvent::MouseButtonPress:
            case QEvent::MouseButtonDblClick:
            case QEvent::MouseButtonRelease: {
                const auto* me = static_cast<QMouseEvent*>(ev);
                const bool pressed = (ev->type() != QEvent::MouseButtonRelease);
                const uint8_t mask = qt_mouse_btn_to_mask(me->button());
                if (mask != 0) {
                    if (auto arb = LkvmBridge::instance().arbiter()) {
                        if (!relative_mode_) {
                            double sx = 0.0, sy = 0.0;
                            int sw = 0, sh = 0;
                            if (map_preview_pos_to_target_px(me->position(), sx, sy, sw, sh)) {
                                (void)arb->send_mouse_px(lkvm::hid::ArbiterCaller::Human, sx, sy, sw, sh);
                            }
                        }
                        (void)arb->send_mouse_button(lkvm::hid::ArbiterCaller::Human, mask, pressed);
                    }
                }
                return true;
            }
            case QEvent::Wheel: {
                const QPoint delta = static_cast<QWheelEvent*>(ev)->angleDelta();
                dispatch_human_wheel(delta.x(), delta.y(), wheel_rem_x_, wheel_rem_y_);
                return true;
            }
            case QEvent::ContextMenu:
                return true;
            case QEvent::KeyPress: {
                const auto* ke = static_cast<QKeyEvent*>(ev);
                if (ke->key() == Qt::Key_F7) {
                    disarm_passthrough_immediately("F7", false);
                    if (auto arb = LkvmBridge::instance().arbiter()) {
                        arb->trigger_emergency_stop("F7");
                    }
                    return true;
                }
                break;
            }
            default:
                break;
        }
    }
    return false;
}

bool PreviewKvmController::nativeEventFilter(const QByteArray& eventType, void* message, qintptr* result) {
    if (exiting_ || eventType != "windows_generic_MSG" || !message) return false;
    const auto* msg = static_cast<const MSG*>(message);

    if (msg->message == WM_ACTIVATEAPP) {
        if (msg->wParam == FALSE && passthrough_) {
            disarm_passthrough_immediately("WM_ACTIVATEAPP_0", false);
        }
        return false;
    }

    if (msg->message == WM_INPUT && passthrough_ && relative_mode_ && raw_input_registered_) {
        if (raw_input_sink_ && msg->hwnd == reinterpret_cast<HWND>(raw_input_sink_->winId())) {
            forward_raw_mouse_input(msg->lParam);
        }
        return false;
    }

    if (!hotkey_enabled_) return false;

    if (msg->message == WM_KEYDOWN || msg->message == WM_SYSKEYDOWN) {
        if (!passthrough_ && resolve_win32_vk(msg) == toggle_hotkey_vk_ &&
            main_win_ && QApplication::activeModalWidget() == nullptr &&
            QApplication::activePopupWidget() == nullptr &&
            QApplication::activeWindow() == main_win_.data() &&
            ((msg->lParam >> 30) & 1) == 0 && !await_exit_toggle_release_) {
            // Do not hijack toggle hotkey (e.g. Right Ctrl+C/V) while user is editing text in a Dock field.
            QWidget* fw = QApplication::focusWidget();
            const bool typing_in_text_field =
                fw && (qobject_cast<QLineEdit*>(fw) != nullptr ||
                       qobject_cast<QTextEdit*>(fw) != nullptr ||
                       qobject_cast<QPlainTextEdit*>(fw) != nullptr ||
                       qobject_cast<QAbstractSpinBox*>(fw) != nullptr ||
                       (qobject_cast<QComboBox*>(fw) != nullptr &&
                        qobject_cast<QComboBox*>(fw)->isEditable()));
            if (!typing_in_text_field && set_passthrough_enabled(true)) {
                if (result) *result = 0;
                return true;
            }
        }
    } else if (msg->message == WM_KEYUP || msg->message == WM_SYSKEYUP) {
        if (await_exit_toggle_release_ && resolve_win32_vk(msg) == toggle_hotkey_vk_) {
            await_exit_toggle_release_ = false;
        }
    }
    return false;
}

} // namespace obs_lkvm
