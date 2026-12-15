#pragma once

#include "lkvm/hid/hid_arbiter.hpp"
#include "lkvm/hid/i_hid_device.hpp"

#include <obs-module.h>

#include <QAbstractNativeEventFilter>
#include <QComboBox>
#include <QFrame>
#include <QHBoxLayout>
#include <QLabel>
#include <QPointer>
#include <QPushButton>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

namespace obs_lkvm {

struct PassthroughGateStatus {
    bool allowed = false;
    bool hid_connected = false;
    bool usb_ready = false;
    bool supports_abs_mouse = false;
    bool emergency_stopped = false;
    std::string firmware_version;
    QString block_reason;
};

[[nodiscard]] PassthroughGateStatus check_passthrough_gate(const lkvm::hid::ArbiterSnapshot& snap);
[[nodiscard]] PassthroughGateStatus check_passthrough_gate();

// Native child canvas hosting an OBS obs_display_t rendering the attached parent source via
// obs_source_video_render (place OBS LKVM at the top of the filter chain for clean raw video),
// centered with exact aspect-ratio letterboxing and HiDPI-aware pixel coordinate inversion.
class ObsDisplayCanvas : public QWidget {
    Q_OBJECT
public:
    explicit ObsDisplayCanvas(QWidget* parent = nullptr);
    ~ObsDisplayCanvas() override;

    void set_source(obs_source_t* parent_source);
    void teardown_display();
    bool map_to_source_px(const QPointF& logical_pos, double& out_x, double& out_y, int& out_w, int& out_h) const;
    void set_passthrough_border(bool active);
    [[nodiscard]] bool has_display() const noexcept { return display_ != nullptr; }

    QPaintEngine* paintEngine() const override { return nullptr; }

signals:
    void canvas_mouse_move(QPointF logical_pos);
    void canvas_mouse_button(Qt::MouseButton btn, bool pressed, QPointF logical_pos);
    void canvas_wheel(int delta_x, int delta_y);

protected:
    void showEvent(QShowEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    void paintEvent(QPaintEvent* event) override;
    void mouseMoveEvent(QMouseEvent* event) override;
    void mousePressEvent(QMouseEvent* event) override;
    void mouseDoubleClickEvent(QMouseEvent* event) override;
    void mouseReleaseEvent(QMouseEvent* event) override;
    void wheelEvent(QWheelEvent* event) override;

private:
    void ensure_display();
    void resize_display();
    static void on_obs_draw(void* param, uint32_t cx, uint32_t cy);

    struct ViewportMetrics {
        int vp_x = 0;
        int vp_y = 0;
        int vp_w = 1;
        int vp_h = 1;
        int src_w = 1920;
        int src_h = 1080;
        int disp_w = 1;
        int disp_h = 1;
        bool valid = false;
    };

    obs_display_t* display_ = nullptr;
    bool teardown_done_ = false;
    bool passthrough_border_ = false;

    mutable std::mutex src_mu_;
    obs_weak_source_t* weak_source_ = nullptr;
    bool showing_incremented_ = false;

    mutable std::mutex vp_mu_;
    ViewportMetrics vp_{};
};

// Independent resizable/fullscreen KVM interactive control window powered by obs_display.
class KvmControlWindow : public QWidget {
    Q_OBJECT
public:
    explicit KvmControlWindow(QWidget* parent = nullptr);
    ~KvmControlWindow() override;

    void bind_active_source();
    void prepare_for_exit();

    bool set_passthrough_enabled(bool enabled);
    bool toggle_passthrough();
    void set_mouse_mode(lkvm::hid::HidMouseMode mode);
    void sync_mouse_mode_local(lkvm::hid::HidMouseMode mode);
    void set_toggle_hotkey_vk(uint32_t vk);
    void sync_toggle_hotkey_vk_local(uint32_t vk);

    [[nodiscard]] bool passthrough_enabled() const noexcept { return passthrough_; }

signals:
    void passthrough_changed(bool active);
    void mouse_mode_changed(lkvm::hid::HidMouseMode mode);
    void hotkey_changed(uint32_t vk);

protected:
    bool event(QEvent* event) override;
    void closeEvent(QCloseEvent* event) override;
    void keyPressEvent(QKeyEvent* event) override;
    void keyReleaseEvent(QKeyEvent* event) override;
    void moveEvent(QMoveEvent* event) override;
    void resizeEvent(QResizeEvent* event) override;
    bool nativeEvent(const QByteArray& eventType, void* message, qintptr* result) override;

private slots:
    void on_wol_clicked();
    void on_fullscreen_toggled();
    void on_toolbar_pin_toggled();
    void on_telemetry_tick();
    void on_canvas_mouse_move(QPointF pos);
    void on_canvas_mouse_button(Qt::MouseButton btn, bool pressed, QPointF pos);
    void on_canvas_wheel(int dx, int dy);

private:
    void disarm_passthrough_immediately(const char* reason, bool from_toggle_hotkey = false);
    void update_relative_capture(bool want_active);
    void update_toolbar_visuals();
    void update_toolbar_visuals(const PassthroughGateStatus& gate);
    void send_quick_combo(const std::vector<std::string>& web_codes);

    QFrame* toolbar_ = nullptr;
    QFrame* canvas_frame_ = nullptr;
    QPushButton* passthrough_btn_ = nullptr;
    QPushButton* mouse_mode_btn_ = nullptr;
    QComboBox* hotkey_combo_ = nullptr;
    QPushButton* cad_btn_ = nullptr;
    QPushButton* win_btn_ = nullptr;
    QPushButton* alttab_btn_ = nullptr;
    QPushButton* release_btn_ = nullptr;
    QPushButton* wol_btn_ = nullptr;
    QPushButton* fullscreen_btn_ = nullptr;
    QPushButton* pin_toolbar_btn_ = nullptr;
    QLabel* status_lbl_ = nullptr;

    ObsDisplayCanvas* canvas_ = nullptr;
    QTimer* tele_timer_ = nullptr;

    bool exiting_ = false;
    bool passthrough_ = false;
    bool window_focused_ = false;
    bool relative_mode_ = false;
    bool raw_input_registered_ = false;
    bool cursor_clipped_ = false;
    bool toolbar_pinned_in_fs_ = false;
    bool await_exit_toggle_release_ = false;
    uint32_t toggle_hotkey_vk_ = 0xA3; // VK_RCONTROL
    double wheel_rem_x_ = 0.0;
    double wheel_rem_y_ = 0.0;
};

// Translucent click-through green frame + badge hugging OBS's main preview widget during inline passthrough.
class PreviewBorderOverlay : public QWidget {
    Q_OBJECT
public:
    explicit PreviewBorderOverlay(QWidget* parent = nullptr);

    void set_badge_text(const QString& text);
    void set_warning_mode(bool warning);
    void sync_to_widget(QWidget* target);

protected:
    void paintEvent(QPaintEvent* event) override;

private:
    QString badge_text_;
    bool warning_mode_ = false;
};

// Inline KVM controller operating directly on OBS Studio's main preview canvas (OBSBasicPreview)
// without opening a separate popup window. Shares the single WH_KEYBOARD_LL hook with KvmControlWindow.
class PreviewKvmController : public QObject, public QAbstractNativeEventFilter {
    Q_OBJECT
public:
    explicit PreviewKvmController(QObject* parent = nullptr);
    ~PreviewKvmController() override;

    void prepare_for_exit();
    void poll_hotkey_release();
    void set_hotkey_enabled(bool enabled);
    bool set_passthrough_enabled(bool enabled);
    bool toggle_passthrough();
    void set_mouse_mode(lkvm::hid::HidMouseMode mode);
    void sync_mouse_mode_local(lkvm::hid::HidMouseMode mode);
    void set_toggle_hotkey_vk(uint32_t vk);

    [[nodiscard]] bool passthrough_enabled() const noexcept { return passthrough_; }
    [[nodiscard]] bool has_preview_widget() const noexcept { return preview_ != nullptr; }
    [[nodiscard]] QString last_block_reason() const { return last_block_reason_; }

signals:
    void passthrough_changed(bool active);

protected:
    bool eventFilter(QObject* watched, QEvent* event) override;
    bool nativeEventFilter(const QByteArray& eventType, void* message, qintptr* result) override;

private:
    bool ensure_bound_to_obs();
    void unbind_from_obs();
    void disarm_passthrough_immediately(const char* reason, bool from_toggle_hotkey = false);
    bool install_kb_hook();
    void uninstall_kb_hook();
    void update_relative_capture(bool want_active);
    void apply_clip_cursor();
    void sync_overlay();
    bool map_preview_pos_to_target_px(const QPointF& logical_pos,
                                      double& out_x, double& out_y,
                                      int& out_w, int& out_h) const;

    QPointer<QWidget> main_win_;
    QPointer<QWidget> preview_;
    QPointer<PreviewBorderOverlay> overlay_;
    QWidget* raw_input_sink_ = nullptr;

    bool exiting_ = false;
    bool native_filter_installed_ = false;
    bool hotkey_enabled_ = true;
    bool passthrough_ = false;
    bool relative_mode_ = false;
    bool raw_input_registered_ = false;
    bool cursor_clipped_ = false;
    bool prev_mouse_tracking_ = false;
    bool await_exit_toggle_release_ = false;
    uint32_t toggle_hotkey_vk_ = 0xA3; // VK_RCONTROL
    double wheel_rem_x_ = 0.0;
    double wheel_rem_y_ = 0.0;
    QString last_block_reason_;
};

} // namespace obs_lkvm
