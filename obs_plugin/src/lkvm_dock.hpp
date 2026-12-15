#pragma once

#include <QCheckBox>
#include <QComboBox>
#include <QDialog>
#include <QFormLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPointer>
#include <QPushButton>
#include <QSpinBox>
#include <QTextEdit>
#include <QTimer>
#include <QWidget>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>

namespace obs_lkvm {

class KvmControlWindow;
class PreviewKvmController;

// Non-blocking full-chain relay diagnostics & random-direction Bezier mouse test dialog.
class LkvmDiagnosticsDialog : public QDialog {
    Q_OBJECT
public:
    explicit LkvmDiagnosticsDialog(QWidget* parent = nullptr);
    ~LkvmDiagnosticsDialog() override;

    void prepare_for_exit();
    void start_diagnostics();
    [[nodiscard]] bool is_exiting() const noexcept { return exiting_.load(std::memory_order_acquire); }

public slots:
    void reject() override;

protected:
    void closeEvent(QCloseEvent* event) override;

private slots:
    void on_copy_report_clicked();

private:
    void run_bezier_mouse_test(bool relative_mode);
    void set_mouse_test_buttons_enabled(bool enabled);
    void sync_mouse_test_buttons();

    QLabel* summary_lbl_ = nullptr;
    QTextEdit* report_view_ = nullptr;
    QPushButton* test_rel_btn_ = nullptr;
    QPushButton* test_abs_btn_ = nullptr;
    QLabel* test_status_lbl_ = nullptr;
    QPushButton* rerun_btn_ = nullptr;
    QPushButton* copy_btn_ = nullptr;

    QString plain_report_;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    std::atomic<uint64_t> run_seq_{0};
    std::atomic<bool> mouse_testing_{false};
    std::atomic<bool> exiting_{false};
};

class LkvmDock : public QWidget {
    Q_OBJECT
public:
    explicit LkvmDock(QWidget* parent = nullptr);
    ~LkvmDock() override;

    void prepare_for_exit();

public slots:
    void refresh_sources();
    void on_obs_loaded_or_scene_changed();

private slots:
    void on_open_diagnostics();
    void on_toggle_filter();
    void on_toggle_shm();
    void on_shm_name_committed();
    void on_refresh_com_ports();
    void on_toggle_hid();
    void on_reconnect_hid();
    void on_ping_hid();
    void on_kvm_primary_action();
    void on_kvm_popup_toggled(bool checked);
    void on_kvm_hotkey_changed(int index);
    void on_kvm_mouse_mode_changed(int index);
    void on_toggle_gateway();
    void on_save_wol();
    void on_send_wol();
    void on_telemetry_tick();

private:
    void load_ui_from_config();
    void read_hid_form_into_config(struct LkvmConfig& cfg) const;
    void update_hid_field_visibility();
    void set_transient_hid_status(const QString& text, int hold_ms, bool clear_on_connect = false);
    void sync_toggle_buttons(const struct LkvmTelemetrySnapshot& t,
                             const struct PassthroughGateStatus& gate);

    // Top prominent full-chain health & diagnostics banner
    QPushButton* diag_btn_ = nullptr;
    QLabel* top_health_lbl_ = nullptr;

    // Card 1: Video source & SHM export
    QComboBox* source_combo_ = nullptr;
    QPushButton* attach_btn_ = nullptr;
    QLineEdit* shm_name_edit_ = nullptr;
    QPushButton* shm_toggle_btn_ = nullptr;
    QLabel* source_shm_status_lbl_ = nullptr;

    // Card 2: HID hardware backend
    QFormLayout* hid_form_ = nullptr;
    QWidget* driver_row_widget_ = nullptr;
    QComboBox* hid_mode_combo_ = nullptr;
    QWidget* udp_row_widget_ = nullptr;
    QLineEdit* udp_host_edit_ = nullptr;
    QSpinBox* udp_port_spin_ = nullptr;
    QWidget* serial_row_widget_ = nullptr;
    QComboBox* com_port_combo_ = nullptr;
    QPushButton* com_refresh_btn_ = nullptr;
    QComboBox* baud_combo_ = nullptr;
    QPushButton* hid_toggle_btn_ = nullptr;
    QPushButton* hid_reconnect_btn_ = nullptr;
    QPushButton* hid_ping_btn_ = nullptr;
    QLabel* hid_status_lbl_ = nullptr;

    // Card 3: Inline Preview / Standalone KVM Control & Safety
    QPushButton* kvm_toggle_btn_ = nullptr;
    QCheckBox* kvm_popup_chk_ = nullptr;
    QComboBox* kvm_hotkey_combo_ = nullptr;
    QComboBox* kvm_mouse_mode_combo_ = nullptr;
    QPushButton* clear_estop_btn_ = nullptr;
    QPushButton* release_all_btn_ = nullptr;
    QFrame* abs_warn_bar_ = nullptr;
    QLabel* abs_warn_lbl_ = nullptr;
    QPushButton* switch_rel_btn_ = nullptr;
    QLabel* kvm_safety_status_lbl_ = nullptr;

    // Card 4: 24901 Control Gateway & 3-tier arbiter
    QSpinBox* gw_port_spin_ = nullptr;
    QCheckBox* human_prio_chk_ = nullptr;
    QLineEdit* gw_token_edit_ = nullptr;
    QPushButton* gw_toggle_btn_ = nullptr;
    QLabel* gw_arbiter_status_lbl_ = nullptr;

    // Card 5: Collapsible WOL
    QPushButton* wol_toggle_btn_ = nullptr;
    QWidget* wol_body_ = nullptr;
    QLineEdit* wol_mac_edit_ = nullptr;
    QLineEdit* wol_bcast_edit_ = nullptr;
    QLineEdit* wol_ports_edit_ = nullptr;
    QPushButton* wol_save_btn_ = nullptr;
    QPushButton* wol_send_btn_ = nullptr;
    QLabel* wol_status_lbl_ = nullptr;

    PreviewKvmController* preview_kvm_ = nullptr;
    QPointer<KvmControlWindow> kvm_window_;
    QPointer<LkvmDiagnosticsDialog> diag_dialog_;
    QTimer* tele_timer_ = nullptr;
    std::chrono::steady_clock::time_point hid_status_hold_until_{};
    bool hid_status_clear_on_connect_ = false;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    std::atomic<bool> exiting_{false};
};

void install_lkvm_dock();
void teardown_lkvm_dock();

} // namespace obs_lkvm
