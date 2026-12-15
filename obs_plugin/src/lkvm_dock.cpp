#include "lkvm_dock.hpp"
#include "kvm_window.hpp"
#include "lkvm_bridge.hpp"
#include "seh_guard.hpp"

#include "lkvm/hid/bezier_test.hpp"
#include "lkvm/hid/i_hid_device.hpp"
#include "lkvm/net_win_util.hpp"
#include "lkvm/time_util.hpp"
#include "lkvm/wol/wol_sender.hpp"

#include <obs-frontend-api.h>
#include <obs-module.h>

#include <QApplication>
#include <QClipboard>
#include <QCloseEvent>
#include <QCoreApplication>
#include <QFormLayout>
#include <QFrame>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QMessageBox>
#include <QMetaObject>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QVBoxLayout>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace obs_lkvm {

namespace {

QPointer<LkvmDock> g_lkvm_dock;
bool g_frontend_cb_registered = false;

void on_lkvm_frontend_event(enum obs_frontend_event event, void* /*private_data*/) {
    safe_guard("on_lkvm_frontend_event", [&]() {
        if (event == OBS_FRONTEND_EVENT_EXIT) {
            // Stop UI hook dispatch & drain in-flight gateway/F7 callbacks BEFORE destroying LkvmDock!
            LkvmBridge::instance().request_ui_shutdown();
            if (g_lkvm_dock) {
                g_lkvm_dock->prepare_for_exit();
            }
            obs_frontend_remove_dock(kDockId);
            g_lkvm_dock = nullptr;
        } else if (event == OBS_FRONTEND_EVENT_FINISHED_LOADING ||
                   event == OBS_FRONTEND_EVENT_SCENE_COLLECTION_CHANGED) {
            if (g_lkvm_dock) {
                QMetaObject::invokeMethod(g_lkvm_dock.data(), "on_obs_loaded_or_scene_changed", Qt::QueuedConnection);
            }
        } else if (event == OBS_FRONTEND_EVENT_SCENE_CHANGED ||
                   event == OBS_FRONTEND_EVENT_SCENE_LIST_CHANGED) {
            if (g_lkvm_dock) {
                QMetaObject::invokeMethod(g_lkvm_dock.data(), "refresh_sources", Qt::QueuedConnection);
            }
        }
    });
}

bool is_video_source(obs_source_t* src) {
    if (!src) return false;
    if (obs_source_get_type(src) != OBS_SOURCE_TYPE_INPUT) return false;
    const uint32_t flags = obs_source_get_output_flags(src);
    return (flags & OBS_SOURCE_VIDEO) != 0;
}

void make_compact_combo(QComboBox* cb, int min_chars = 6) {
    cb->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    cb->setMinimumContentsLength(min_chars);
    cb->setMinimumWidth(0);
    cb->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
}

void make_compact_edit(QLineEdit* le) {
    le->setMinimumWidth(0);
    le->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
}

void make_compact_status_lbl(QLabel* lbl) {
    lbl->setWordWrap(true);
    lbl->setMinimumWidth(0);
    lbl->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Minimum);
}

void make_compact_btn(QPushButton* btn, int min_w = 0) {
    btn->setMinimumWidth(min_w);
    btn->setSizePolicy(QSizePolicy::Minimum, QSizePolicy::Fixed);
}

template <typename Fn>
void dispatch_to_ui(const std::shared_ptr<std::atomic<bool>>& alive, Fn&& fn) {
    if (!alive->load(std::memory_order_acquire)) return;
    LkvmBridge::instance().with_ui_dispatch_guard([&]() {
        if (auto* app = QCoreApplication::instance(); app && !QCoreApplication::closingDown()) {
            QMetaObject::invokeMethod(app, [alive, f = std::forward<Fn>(fn)]() mutable {
                if (alive->load(std::memory_order_acquire)) f();
            }, Qt::QueuedConnection);
        }
    });
}

template <typename T>
bool select_combo_by_data(QComboBox* cb, const T& target) {
    if (!cb) return false;
    for (int i = 0; i < cb->count(); ++i) {
        if (cb->itemData(i).value<T>() == target) {
            cb->setCurrentIndex(i);
            return true;
        }
    }
    return false;
}

void style_toggle_btn(QPushButton* btn,
                      bool active,
                      const QString& start_text,
                      const QString& stop_text) {
    if (!btn) return;
    const QString want_txt = active ? stop_text : start_text;
    if (btn->text() != want_txt) {
        btn->setText(want_txt);
    }
    const QString tag = active ? QStringLiteral("stop") : QStringLiteral("start");
    if (btn->property("lkvmBtnState").toString() != tag) {
        btn->setProperty("lkvmBtnState", tag);
        if (active) {
            btn->setStyleSheet(
                "QPushButton { background: #a82832; color: #ffffff; border: 1px solid #d9434f;"
                " font-weight: bold; border-radius: 3px; padding: 1px 7px; }"
                "QPushButton:hover { background: #c4323e; }"
                "QPushButton:disabled { background: #262b35; color: #6e7788; border-color: #353c4a; }");
        } else {
            btn->setStyleSheet(
                "QPushButton { background: #1c7a4c; color: #ffffff; border: 1px solid #2ba368;"
                " font-weight: bold; border-radius: 3px; padding: 1px 7px; }"
                "QPushButton:hover { background: #22945c; }"
                "QPushButton:disabled { background: #262b35; color: #6e7788; border-color: #353c4a; }");
        }
    }
}

void style_estop_btn(QPushButton* btn, bool active) {
    if (!btn) return;
    btn->setEnabled(active);
    const QString tag = active ? QStringLiteral("alert") : QStringLiteral("idle");
    if (btn->property("lkvmEstopState").toString() != tag) {
        btn->setProperty("lkvmEstopState", tag);
        if (active) {
            btn->setStyleSheet(
                "QPushButton { background: #c43a24; color: #ffffff; border: 1px solid #ff6b4a;"
                " font-weight: bold; border-radius: 3px; padding: 1px 6px; }"
                "QPushButton:hover { background: #de472f; }");
        } else {
            btn->setStyleSheet("");
        }
    }
}

struct LoopbackPortProbeResult {
    int port = 0;
    bool listening = false;
    double rtt_ms = -1.0;
    std::string role;
    std::string detail;
    bool is_lkvm_gateway = false;
    bool hid_connected = false;
    bool auth_required = false;
};

LoopbackPortProbeResult probe_loopback_json_port(int port, int timeout_ms = 260) {
    LoopbackPortProbeResult out{};
    out.port = port;
    if (port <= 0 || port > 65535) return out;
    lkvm::detail::ensure_wsa();

    SOCKET s = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (s == INVALID_SOCKET) return out;

    auto close_sock = [&]() {
        if (s != INVALID_SOCKET) {
            ::closesocket(s);
            s = INVALID_SOCKET;
        }
    };

    u_long nb = 1;
    ::ioctlsocket(s, FIONBIO, &nb);

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<u_short>(port));
    ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);

    const double t0 = lkvm::monotonic_now_sec();
    int rc = ::connect(s, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr));
    if (rc == SOCKET_ERROR) {
        const int werr = ::WSAGetLastError();
        if (werr != WSAEWOULDBLOCK && werr != WSAEINPROGRESS) {
            close_sock();
            return out;
        }
        fd_set wfds, efds;
        FD_ZERO(&wfds);
        FD_ZERO(&efds);
        FD_SET(s, &wfds);
        FD_SET(s, &efds);
        timeval tv{};
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        const int sel = ::select(0, nullptr, &wfds, &efds, &tv);
        if (sel <= 0 || !FD_ISSET(s, &wfds) || FD_ISSET(s, &efds)) {
            close_sock();
            return out;
        }
        int so_err = 0;
        int so_len = sizeof(so_err);
        if (::getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&so_err), &so_len) != 0 || so_err != 0) {
            close_sock();
            return out;
        }
    }

    out.listening = true;
    nb = 0;
    ::ioctlsocket(s, FIONBIO, &nb);
    const DWORD rw_to = static_cast<DWORD>(std::clamp(timeout_ms, 80, 1000));
    ::setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&rw_to), sizeof(rw_to));
    ::setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&rw_to), sizeof(rw_to));
    int one = 1;
    ::setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one));

    const char* req = "{\"op\":\"ping\"}\n";
    ::send(s, req, static_cast<int>(std::strlen(req)), 0);

    std::string rx;
    char buf[512];
    for (int iter = 0; iter < 4; ++iter) {
        const int n = ::recv(s, buf, sizeof(buf), 0);
        if (n <= 0) break;
        rx.append(buf, buf + n);
        if (rx.find('\n') != std::string::npos || rx.size() >= 1024) break;
    }
    out.rtt_ms = std::round((lkvm::monotonic_now_sec() - t0) * 10000.0) / 10.0;
    close_sock();

    if (rx.find("\"auth_required\":true") != std::string::npos ||
        rx.find("\"auth_required\": true") != std::string::npos ||
        rx.find("\"unauthorized\"") != std::string::npos) {
        out.auth_required = true;
        out.is_lkvm_gateway = true;
        out.role = "本机 OBS LKVM 网关 (已启 Token 鉴权)";
        out.detail = "TCP 在线，已按安全策略隐藏未鉴权设备详情";
        return out;
    }
    if (rx.find("\"arbiter_owner\"") != std::string::npos && rx.find("\"protocol_version\"") != std::string::npos) {
        out.is_lkvm_gateway = true;
        out.role = "本机 OBS LKVM 网关";
        const bool hid_ok = rx.find("\"hid_connected\":true") != std::string::npos ||
                            rx.find("\"hid_connected\": true") != std::string::npos;
        out.hid_connected = hid_ok;
        out.detail = hid_ok ? "ping=OK, hid_connected=true" : "ping=OK, hid_connected=false";
        return out;
    }
    if (rx.find("\"ok\":true") != std::string::npos || rx.find("\"ok\": true") != std::string::npos) {
        out.role = "本地兼容控制网关";
        out.detail = "ping=OK";
        return out;
    }
    out.role = "本地 TCP 服务 (非标准 JSON 协议)";
    out.detail = rx.empty() ? "连接成功但无应答" : "收到非网关格式数据";
    return out;
}

QString html_escape(const std::string& s) {
    return QString::fromUtf8(s.c_str()).toHtmlEscaped();
}

enum class DiagLevel { Pass, Warn, Fail };

struct DiagItem {
    std::string group;
    DiagLevel level = DiagLevel::Pass;
    std::string title;
    std::string detail;
    std::string advice;
};

struct DiagRunOutput {
    int pass_cnt = 0;
    int warn_cnt = 0;
    int fail_cnt = 0;
    QString html;
    QString plain;
};

struct TopNotice {
    DiagLevel level = DiagLevel::Warn;
    std::string heading;
    std::string body;
};

DiagRunOutput format_diag_report(const std::vector<DiagItem>& items,
                                 const std::string& meta_line,
                                 const std::vector<TopNotice>& top_notices = {}) {
    DiagRunOutput out{};
    QString html;
    html += "<div style='font-family: \"Segoe UI\", \"Microsoft YaHei\", sans-serif; font-size: 12px; line-height: 1.5;'>";
    html += "<div style='color:#9aa7bd; margin-bottom:8px;'>" + html_escape(meta_line) + "</div>";

    std::ostringstream plain;
    plain << "=== OBS LKVM v1.0.2 全链路体检报告 (已脱敏) ===\n";
    plain << meta_line << "\n";

    if (!top_notices.empty()) {
        plain << "\n【醒目提醒】\n";
        for (const auto& n : top_notices) {
            const bool is_fail = (n.level == DiagLevel::Fail);
            const char* bg = is_fail ? "#44171e" : "#42310f";
            const char* bd = is_fail ? "#c23b4c" : "#c79326";
            const char* fg = is_fail ? "#ffd6db" : "#ffebb8";
            html += QString("<div style='margin:6px 0 8px 0; padding:8px 10px; border-radius:5px; "
                            "background:%1; border:1px solid %2; color:%3;'>"
                            "<div style='font-weight:bold; font-size:12px; margin-bottom:3px;'>%4</div>"
                            "<div style='font-size:11.5px;'>%5</div></div>")
                        .arg(bg, bd, fg, html_escape(n.heading), html_escape(n.body));
            plain << "  * " << n.heading << "：" << n.body << "\n";
        }
    }
    plain << "\n";

    std::string cur_group;
    for (const auto& it : items) {
        if (it.level == DiagLevel::Pass) ++out.pass_cnt;
        else if (it.level == DiagLevel::Warn) ++out.warn_cnt;
        else ++out.fail_cnt;

        if (it.group != cur_group) {
            cur_group = it.group;
            html += "<div style='margin-top:8px; margin-bottom:4px; font-weight:bold; color:#7cc4ff; border-bottom:1px solid #2b3445; padding-bottom:2px;'>"
                    + html_escape(cur_group) + "</div>";
            plain << "[" << cur_group << "]\n";
        }

        const char* tag = "PASS";
        const char* badge_bg = "#174f32";
        const char* badge_fg = "#6ee7a8";
        if (it.level == DiagLevel::Warn) {
            tag = "WARN";
            badge_bg = "#594112";
            badge_fg = "#fcd34d";
        } else if (it.level == DiagLevel::Fail) {
            tag = "FAIL";
            badge_bg = "#5c1b22";
            badge_fg = "#fca5a5";
        }

        html += QString("<div style='margin:3px 0 5px 0;'>"
                        "<span style='display:inline-block; padding:0 5px; border-radius:3px; "
                        "background:%1; color:%2; font-weight:bold; font-size:11px;'>%3</span> "
                        "<b>%4</b>：%5")
                    .arg(badge_bg, badge_fg, tag, html_escape(it.title), html_escape(it.detail));
        if (!it.advice.empty()) {
            html += "<div style='margin-left:18px; color:#cbd5e1;'>↳ 建议：" + html_escape(it.advice) + "</div>";
        }
        html += "</div>";

        plain << "  [" << tag << "] " << it.title << ": " << it.detail << "\n";
        if (!it.advice.empty()) {
            plain << "         建议: " << it.advice << "\n";
        }
    }
    html += "</div>";
    plain << "\n汇总: PASS=" << out.pass_cnt << ", WARN=" << out.warn_cnt << ", FAIL=" << out.fail_cnt << "\n";

    out.html = html;
    out.plain = QString::fromUtf8(plain.str().c_str());
    return out;
}

} // namespace

// ============================================================================
// LkvmDiagnosticsDialog (Full-Chain Relay Check + Random Bezier Mouse Test)
// ============================================================================

LkvmDiagnosticsDialog::LkvmDiagnosticsDialog(QWidget* parent)
    : QDialog(parent, Qt::Window) {
    setWindowTitle(QString::fromUtf8("OBS LKVM v1.0.2 · 一键体检"));
    resize(640, 560);
    setMinimumSize(520, 440);
    setStyleSheet(
        "QDialog { background: #141820; color: #e5ecf6; font-size: 12px; }"
        "QGroupBox { font-weight: bold; border: 1px solid #2c3547; border-radius: 5px;"
        "  margin-top: 8px; padding: 10px 8px 8px 8px; color: #c7d4ea; }"
        "QGroupBox::title { subcontrol-origin: margin; subcontrol-position: top left; left: 8px; padding: 0 4px; }"
        "QTextEdit { background: #0f131a; color: #e5ecf6; border: 1px solid #283142; border-radius: 4px; padding: 6px; }"
        "QPushButton { background: #263042; color: #edf2fb; border: 1px solid #3c4a63;"
        "  border-radius: 4px; padding: 5px 10px; font-size: 12px; }"
        "QPushButton:hover { background: #334059; }"
        "QPushButton:disabled { background: #1b212e; color: #6b768a; border-color: #262e3d; }");

    auto* root = new QVBoxLayout(this);
    root->setContentsMargins(12, 10, 12, 10);
    root->setSpacing(8);

    summary_lbl_ = new QLabel(QString::fromUtf8("⏳ 正在执行全链路异步体检..."), this);
    summary_lbl_->setWordWrap(true);
    summary_lbl_->setStyleSheet(
        "background: #1b2330; border: 1px solid #2e3b52; border-radius: 5px;"
        "padding: 7px 10px; font-weight: bold; font-size: 12px; color: #d6e4ff;");
    root->addWidget(summary_lbl_);

    report_view_ = new QTextEdit(this);
    report_view_->setReadOnly(true);
    root->addWidget(report_view_, 1);

    auto* test_box = new QGroupBox(QString::fromUtf8("鼠标移动实测（全程无点击）"), this);
    auto* test_lay = new QVBoxLayout(test_box);
    test_lay->setContentsMargins(8, 6, 8, 6);
    test_lay->setSpacing(6);

    auto* test_btn_row = new QHBoxLayout();
    test_btn_row->setSpacing(8);

    test_rel_btn_ = new QPushButton(QString::fromUtf8("🎯 实测相对鼠标"), test_box);
    test_rel_btn_->setStyleSheet(
        "QPushButton { background: #17695a; border: 1px solid #269c86; font-weight: bold; padding: 6px 12px; }"
        "QPushButton:hover { background: #1d826f; }"
        "QPushButton:disabled { background: #1b212e; color: #6b768a; border-color: #262e3d; }");
    connect(test_rel_btn_, &QPushButton::clicked, this, [this]() { run_bezier_mouse_test(true); });

    test_abs_btn_ = new QPushButton(QString::fromUtf8("🖱 实测绝对鼠标"), test_box);
    test_abs_btn_->setStyleSheet(
        "QPushButton { background: #1f5596; border: 1px solid #3576c4; font-weight: bold; padding: 6px 12px; }"
        "QPushButton:hover { background: #2768b5; }"
        "QPushButton:disabled { background: #1b212e; color: #6b768a; border-color: #262e3d; }");
    connect(test_abs_btn_, &QPushButton::clicked, this, [this]() { run_bezier_mouse_test(false); });

    test_btn_row->addWidget(test_rel_btn_, 1);
    test_btn_row->addWidget(test_abs_btn_, 1);
    test_lay->addLayout(test_btn_row);

    test_status_lbl_ = new QLabel(
        QString::fromUtf8("说明：点击后将按随机方向平滑移动一次，不产生任何点击，结束后自动恢复原鼠标模式。"),
        test_box);
    test_status_lbl_->setWordWrap(true);
    test_status_lbl_->setStyleSheet("color: #aebbd0; font-size: 11px;");
    test_lay->addWidget(test_status_lbl_);
    root->addWidget(test_box);

    auto* foot = new QHBoxLayout();
    foot->setSpacing(8);
    rerun_btn_ = new QPushButton(QString::fromUtf8("🔄 重新体检"), this);
    copy_btn_ = new QPushButton(QString::fromUtf8("📋 复制脱敏报告"), this);
    auto* close_btn = new QPushButton(QString::fromUtf8("关闭"), this);
    connect(rerun_btn_, &QPushButton::clicked, this, [this]() { start_diagnostics(); });
    connect(copy_btn_, &QPushButton::clicked, this, &LkvmDiagnosticsDialog::on_copy_report_clicked);
    connect(close_btn, &QPushButton::clicked, this, &QDialog::close);
    foot->addWidget(rerun_btn_);
    foot->addWidget(copy_btn_);
    foot->addStretch(1);
    foot->addWidget(close_btn);
    root->addLayout(foot);

    sync_mouse_test_buttons();
}

LkvmDiagnosticsDialog::~LkvmDiagnosticsDialog() {
    prepare_for_exit();
}

void LkvmDiagnosticsDialog::prepare_for_exit() {
    if (exiting_.exchange(true, std::memory_order_acq_rel)) return;
    alive_->store(false, std::memory_order_release);
}

void LkvmDiagnosticsDialog::reject() {
    prepare_for_exit();
    QDialog::reject(); // sets Rejected + hides dialog cleanly (avoids QDialog::closeEvent re-entrancy)
    close();           // triggers WA_DeleteOnClose cleanly
}

void LkvmDiagnosticsDialog::closeEvent(QCloseEvent* event) {
    prepare_for_exit();
    setResult(QDialog::Rejected);
    QWidget::closeEvent(event);
}

void LkvmDiagnosticsDialog::set_mouse_test_buttons_enabled(bool enabled) {
    if (test_rel_btn_) test_rel_btn_->setEnabled(enabled);
    if (test_abs_btn_) test_abs_btn_->setEnabled(enabled);
}

void LkvmDiagnosticsDialog::sync_mouse_test_buttons() {
    if (mouse_testing_.load(std::memory_order_acquire)) {
        set_mouse_test_buttons_enabled(false);
        return;
    }
    const auto t = LkvmBridge::instance().telemetry();
    const auto& hs = t.arbiter.hid_status;
    const bool hid_ready = hs.connected && hs.kind != lkvm::hid::HidBackendKind::ObserveOnly;
    if (!hid_ready) {
        if (test_rel_btn_) {
            test_rel_btn_->setEnabled(false);
            test_rel_btn_->setToolTip(QString::fromUtf8("未连接 HID 键鼠硬件，请先在卡片 2 连接"));
        }
        if (test_abs_btn_) {
            test_abs_btn_->setEnabled(false);
            test_abs_btn_->setText(QString::fromUtf8("🖱 实测绝对鼠标"));
            test_abs_btn_->setToolTip(QString::fromUtf8("未连接 HID 键鼠硬件，请先在卡片 2 连接"));
        }
        return;
    }
    if (test_rel_btn_) {
        test_rel_btn_->setEnabled(hs.supports_rel_mouse);
        test_rel_btn_->setToolTip(QString::fromUtf8("发送一段随机方向相对位移曲线（全程无点击）"));
    }
    if (test_abs_btn_) {
        if (!hs.supports_abs_mouse) {
            test_abs_btn_->setEnabled(false);
            test_abs_btn_->setText(QString::fromUtf8("🖱 绝对鼠标(固件不支持)"));
            test_abs_btn_->setToolTip(
                QString::fromUtf8("当前硬件固件 (%1) 仅支持相对鼠标，不支持绝对坐标移动")
                    .arg(QString::fromUtf8(hs.firmware_version.empty() ? "纯相对鼠" : hs.firmware_version.c_str())));
        } else {
            test_abs_btn_->setEnabled(true);
            test_abs_btn_->setText(QString::fromUtf8("🖱 实测绝对鼠标"));
            test_abs_btn_->setToolTip(QString::fromUtf8("发送一段随机方向绝对坐标曲线（全程无点击）"));
        }
    }
}

void LkvmDiagnosticsDialog::on_copy_report_clicked() {
    if (plain_report_.isEmpty()) return;
    if (auto* cb = QApplication::clipboard()) {
        cb->setText(plain_report_);
    }
    if (test_status_lbl_) {
        test_status_lbl_->setText(QString::fromUtf8("✅ 已复制脱敏全链路体检报告到剪贴板（不含 Token 明文）。"));
    }
}

void LkvmDiagnosticsDialog::start_diagnostics() {
    if (exiting_.load(std::memory_order_acquire)) return;
    const uint64_t seq = ++run_seq_;
    rerun_btn_->setEnabled(false);
    summary_lbl_->setText(QString::fromUtf8("⏳ 正在执行全链路异步体检（SHM 帧流 / HID Ping / 本地网关回环）..."));

    auto alive = alive_;
    auto* self = this;

    const bool queued = LkvmBridge::instance().post_async_task([alive, self, seq]() {
        if (!alive->load(std::memory_order_acquire)) return;

        auto& bridge = LkvmBridge::instance();
        const auto cfg = bridge.config();
        const auto t1 = bridge.telemetry();
        const uint64_t seq1 = t1.shm.seq;

        // 1. Live HID ping (also covers the ~320ms window to verify SHM seq progression).
        const double probe_t0 = lkvm::monotonic_now_sec();
        lkvm::hid::HidPingResult ping_res{};
        if (auto arb = bridge.arbiter()) {
            ping_res = arb->ping(900);
        }
        const double elapsed_ms = (lkvm::monotonic_now_sec() - probe_t0) * 1000.0;
        if (elapsed_ms < 320.0 && alive->load(std::memory_order_acquire)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(static_cast<int>(320.0 - elapsed_ms)));
        }
        if (!alive->load(std::memory_order_acquire)) return;

        const auto t2 = bridge.telemetry();
        const uint64_t seq2 = t2.shm.seq;
        const int live_clients_before_probe = t2.gateway.tcp_clients;

        // 2. Probe ONLY the configured local OBS LKVM gateway port.
        LoopbackPortProbeResult own_probe{};
        if (cfg.gateway_port > 0 && cfg.gateway_port <= 65535) {
            own_probe = probe_loopback_json_port(cfg.gateway_port, 250);
        }

        std::vector<DiagItem> items;

        // --- Section 1: Video Source & SHM ---
        const std::string g1 = "1. 视频源挂载与共享内存 (SHM)";
        if (!t2.filter_attached) {
            items.push_back({
                g1, DiagLevel::Fail, "OBS 滤镜挂载",
                "未挂载到任何视频源",
                "请在卡片 1 选择采集卡或游戏源后点击「挂载」。"
            });
        } else if (t2.raw_width == 0 || t2.raw_height == 0) {
            items.push_back({
                g1, DiagLevel::Fail, "视频源出帧",
                "已挂载「" + t2.parent_source_name + "」，但当前分辨率 0x0（无画面输入）",
                "请确认视频源已开启、未最小化且在 OBS 预览中正常显示。"
            });
        } else {
            char fps_buf[96];
            std::snprintf(fps_buf, sizeof(fps_buf), " %ux%u · 实测 %.1f FPS (画布 %.1f FPS)",
                          t2.raw_width, t2.raw_height,
                          t2.actual_capture_fps, t2.obs_canvas_fps);
            const std::string detail = "「" + t2.parent_source_name + "」" + fps_buf;
            const bool low_fps = (t2.actual_capture_fps > 0.1 && t2.actual_capture_fps < 50.0);
            items.push_back({
                g1, low_fps ? DiagLevel::Warn : DiagLevel::Pass, "视频源出帧", detail,
                low_fps ? "采集帧率偏低，如需高频跟手建议将源与 OBS 视频帧率调至 60 FPS。" : ""
            });
        }

        if (!cfg.shm_enabled) {
            items.push_back({
                g1, DiagLevel::Warn, "共享内存导出",
                "已手动关闭（零 GPU 读回模式）",
                "若下游脚本需要读取画面，请在卡片 1 点击绿色「开启」启动 SHM。"
            });
        } else if (t2.shm.conflict_pid != 0) {
            items.push_back({
                g1, DiagLevel::Fail, "共享内存导出",
                "映射名 '" + cfg.shm_name + "' 正被外部进程 PID=" + std::to_string(t2.shm.conflict_pid) + " 占用写入",
                "请关闭重复写入该共享内存的程序，或更换 SHM 映射名。"
            });
        } else if (!t2.shm.open) {
            items.push_back({
                g1, DiagLevel::Fail, "共享内存导出",
                "打开失败：" + (t2.shm.last_error.empty() ? std::string("未知错误") : t2.shm.last_error),
                "检查 SHM 映射名后点击「开启」或在输入框按回车重试。"
            });
        } else if (seq2 > seq1) {
            char buf[192];
            std::snprintf(buf, sizeof(buf), "'%s' 正常流动 (帧序 #%llu -> #%llu, 读回 %.2fms / 转换 %.2fms)",
                          t2.shm.name.c_str(),
                          static_cast<unsigned long long>(seq1),
                          static_cast<unsigned long long>(seq2),
                          t2.readback_med_ms, t2.shm_convert_med_ms);
            items.push_back({g1, DiagLevel::Pass, "共享内存导出", buf, ""});
        } else {
            char buf[160];
            std::snprintf(buf, sizeof(buf), "'%s' 已创建，但 320ms 内帧序未增长 (#%llu)",
                          t2.shm.name.c_str(), static_cast<unsigned long long>(seq2));
            items.push_back({
                g1, DiagLevel::Warn, "共享内存导出", buf,
                "请确认滤镜已挂载到活跃视频源且源画面未被隐藏或停帧。"
            });
        }

        // --- Section 2: HID Hardware ---
        const std::string g2 = "2. HID 硬件";
        const auto& hs = t2.arbiter.hid_status;
        if (!cfg.hid_enabled || cfg.hid_backend == lkvm::hid::HidBackendKind::ObserveOnly) {
            items.push_back({
                g2, DiagLevel::Warn, "驱动模式",
                !cfg.hid_enabled
                    ? "HID 硬件已手动断开（串口/UDP 已释放），当前不会发送任何键鼠指令"
                    : "当前为 Observe（仅观察模式），不会发送任何键鼠指令",
                "请在卡片 2 选择 ESP32-Serial / ESP32-UDP / CH9329 后点击绿色「连接」。"
            });
        } else if (ping_res.ok) {
            char buf[224];
            std::snprintf(buf, sizeof(buf), "%s (%s) 在线 | Ping %.1f ms | USB=%s | TX=%llu",
                          hs.backend_name.c_str(), hs.endpoint.c_str(),
                          ping_res.rtt_ms, ping_res.usb_ready ? "已识别" : "未就绪",
                          static_cast<unsigned long long>(hs.tx_frames));
            items.push_back({
                g2, ping_res.usb_ready ? DiagLevel::Pass : DiagLevel::Warn, "硬件连通与 USB 状态", buf,
                ping_res.usb_ready ? "" : "串口已通但目标机 USB 端未就绪，请检查另一头 USB 线是否插牢且目标机已开机。"
            });
            const std::string fw_label =
                hs.firmware_version.empty() ? hs.backend_name : hs.firmware_version;
            if (!hs.supports_abs_mouse) {
                items.push_back({
                    g2, DiagLevel::Warn, "固件鼠标能力",
                    "固件 " + fw_label + " 仅支持相对鼠标 (Relative Only)，未包含绝对鼠标 HID 描述符",
                    "请在卡片 3 使用「相对(FPS)」模式；如需绝对坐标控制，请更换 CH9329 或刷入支持绝对鼠标的固件。"
                });
            } else {
                items.push_back({
                    g2, DiagLevel::Pass, "固件鼠标能力",
                    "固件 " + fw_label + " 支持绝对鼠标 + 相对鼠标",
                    ""
                });
            }
        } else {
            const std::string err = !ping_res.error.empty() ? ping_res.error
                                                            : (!hs.last_error.empty() ? hs.last_error : "设备未应答");
            items.push_back({
                g2, DiagLevel::Fail, "硬件连通",
                hs.backend_name + " (" + hs.endpoint + ") 探测失败：" + err,
                "检查 COM 口是否选对、是否被其他串口工具占用，或 ESP32 IP/波特率是否匹配。"
            });
        }

        // --- Section 3: Local Gateway & 3-Tier Arbiter ---
        const std::string g3 = "3. 本地控制网关与三级仲裁";
        if (!cfg.gateway_enabled) {
            items.push_back({
                g3, DiagLevel::Warn, "本地网关",
                "控制网关已关闭，外部脚本与上游插件无法接入",
                "请在卡片 4 点击绿色「启动」开启本地控制网关。"
            });
        } else if (!t2.gateway.running) {
            items.push_back({
                g3, DiagLevel::Fail, "本地网关",
                "监听 127.0.0.1:" + std::to_string(cfg.gateway_port) + " 失败：" + t2.gateway.last_error,
                "该端口可能已被其他程序占用，请关闭冲突程序或修改端口号后点击「启动」。"
            });
        } else if (own_probe.listening) {
            char buf[224];
            std::snprintf(buf, sizeof(buf), "127.0.0.1:%d 回环实测正常 (%.1f ms) | 外部连接数=%d | 累计请求=%llu | Token=%s",
                          cfg.gateway_port, own_probe.rtt_ms,
                          live_clients_before_probe,
                          static_cast<unsigned long long>(t2.gateway.total_requests),
                          cfg.gateway_token.empty() ? "关闭" : "已启用(已脱敏)");
            items.push_back({
                g3,
                (live_clients_before_probe == 0) ? DiagLevel::Warn : DiagLevel::Pass,
                "本地网关回环", buf,
                (live_clients_before_probe == 0)
                    ? "当前暂无外部脚本或客户端接入本机网关；若已开脚本端，请核对脚本端配置的 LKVM 端口是否为 :" +
                          std::to_string(cfg.gateway_port) + "。"
                    : ""
            });
        } else {
            items.push_back({
                g3, DiagLevel::Fail, "本地网关回环",
                "状态显示运行但本机 TCP 回环连接 127.0.0.1:" + std::to_string(cfg.gateway_port) + " 失败",
                "请检查防火墙/端口绑定，或尝试在卡片 4 点击「停止」再重新「启动」。"
            });
        }

        if (t2.arbiter.emergency_stopped) {
            items.push_back({
                g3, DiagLevel::Fail, "三级仲裁与安全门禁",
                "已触发 F7 全局急停！所有自动与脚本键鼠输出均被拦截",
                "请在卡片 3 点击「解除 F7 急停」恢复。"
            });
        } else if (t2.arbiter.human_passthrough) {
            items.push_back({
                g3, DiagLevel::Warn, "三级仲裁与安全门禁",
                "当前处于 P1 人工直通中，外部脚本(P3)与自动接管(P2)会被暂时压制",
                "操作完成后按退出热键退出直通即可恢复外部控制。"
            });
        } else {
            char buf[192];
            std::snprintf(buf, sizeof(buf), "归属=%s | 鼠标模式=%s | 人工优先=%s | P3拦截计数=%llu",
                          lkvm::hid::to_string(t2.arbiter.active_owner),
                          lkvm::hid::to_string(t2.arbiter.mouse_mode),
                          cfg.human_priority ? "开" : "关",
                          static_cast<unsigned long long>(t2.arbiter.rejected_gateway_count));
            items.push_back({g3, DiagLevel::Pass, "三级仲裁与安全门禁", buf, ""});
        }

        std::vector<TopNotice> top_notices;
        if (hs.connected && !hs.supports_abs_mouse && !cfg.default_relative_mouse) {
            const std::string fw_label =
                hs.firmware_version.empty() ? "当前固件" : hs.firmware_version;
            top_notices.push_back({
                DiagLevel::Warn,
                "🟡 当前硬件固件 (" + fw_label + ") 不支持绝对鼠标，但卡片 3 仍处于「绝对鼠标」模式",
                "该固件仅支持相对位移（未提供绝对鼠标），绝对模式下直通或实测鼠标均无反应。"
                "请回到卡片 3 切换为「相对(FPS)」模式。"
            });
        }

        // --- Section 4: Local Gateway Protocol & Security Check ---
        const std::string g4 = "4. 网关协议与安全状态";
        if (cfg.gateway_enabled && own_probe.listening) {
            char buf[224];
            std::snprintf(buf, sizeof(buf), "127.0.0.1:%d 在线 (%.1f ms) · %s (%s)",
                          cfg.gateway_port, own_probe.rtt_ms,
                          own_probe.role.c_str(), own_probe.detail.c_str());
            items.push_back({g4, own_probe.is_lkvm_gateway ? DiagLevel::Pass : DiagLevel::Warn,
                             "回环协议探测", buf,
                             own_probe.is_lkvm_gateway ? "" : "该端口应答格式不符合标准 OBS LKVM 网关，请核对端口占用。"});
        }
        items.push_back({
            g4, DiagLevel::Pass, "高危操作安全门禁",
            cfg.gateway_token.empty()
                ? "未配置 Token：常规键鼠与 P2 租约可用；force / set_policy / set_passthrough 等高危指令已默认锁定"
                : "已启用 Token 鉴权（已脱敏）：未鉴权 ping 已隐藏设备详情，高危指令仅对已鉴权会话开放",
            cfg.gateway_token.empty() ? "如需在脚本中调用 force 或远程切换直通，请在卡片 4 设置网关 Token。" : ""
        });

        const std::string meta =
            std::string("OBS LKVM v1.0.2 | 后端=") + lkvm::hid::to_string(cfg.hid_backend) +
            " | 本机网关=:" + std::to_string(cfg.gateway_port) +
            " | SHM=" + cfg.shm_name;
        const auto formatted = format_diag_report(items, meta, top_notices);

        dispatch_to_ui(alive, [self, seq, formatted]() {
            if (self->run_seq_.load(std::memory_order_acquire) != seq) return;
            self->rerun_btn_->setEnabled(true);
            self->sync_mouse_test_buttons();
            self->plain_report_ = formatted.plain;
            self->report_view_->setHtml(formatted.html);
            if (formatted.fail_cnt > 0) {
                self->summary_lbl_->setText(
                    QString::fromUtf8("🔴 体检完成：存在 %1 项阻断 / %2 项告警 / %3 项通过 — 请按下方建议排查")
                        .arg(formatted.fail_cnt).arg(formatted.warn_cnt).arg(formatted.pass_cnt));
                self->summary_lbl_->setStyleSheet(
                    "background: #3d1820; border: 1px solid #9e3240; border-radius: 5px;"
                    "padding: 7px 10px; font-weight: bold; font-size: 12px; color: #ffd4d8;");
            } else if (formatted.warn_cnt > 0) {
                self->summary_lbl_->setText(
                    QString::fromUtf8("🟡 体检完成：%1 项通过 / %2 项提示告警（核心链路可用）")
                        .arg(formatted.pass_cnt).arg(formatted.warn_cnt));
                self->summary_lbl_->setStyleSheet(
                    "background: #3b2e10; border: 1px solid #9a7420; border-radius: 5px;"
                    "padding: 7px 10px; font-weight: bold; font-size: 12px; color: #ffe7a8;");
            } else {
                self->summary_lbl_->setText(
                    QString::fromUtf8("🟢 全链路健康：%1 项检查全部通过！可点击下方按钮实测鼠标移动")
                        .arg(formatted.pass_cnt));
                self->summary_lbl_->setStyleSheet(
                    "background: #143b29; border: 1px solid #288f5c; border-radius: 5px;"
                    "padding: 7px 10px; font-weight: bold; font-size: 12px; color: #c7f9de;");
            }
        });
    });

    if (!queued) {
        rerun_btn_->setEnabled(true);
        summary_lbl_->setText(QString::fromUtf8("🔴 后台任务队列未就绪，请稍后重试。"));
    }
}

void LkvmDiagnosticsDialog::run_bezier_mouse_test(bool relative_mode) {
    if (exiting_.load(std::memory_order_acquire) ||
        mouse_testing_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }

    auto reject = [&](const QString& text, bool resync = false) {
        mouse_testing_.store(false, std::memory_order_release);
        test_status_lbl_->setText(text);
        if (resync) sync_mouse_test_buttons();
    };

    auto& bridge = LkvmBridge::instance();
    const auto t = bridge.telemetry();
    if (t.arbiter.emergency_stopped) return reject(QString::fromUtf8("🔴 当前处于 F7 急停锁止态，请先点击「解除 F7 急停」后再实测。"));
    if (t.arbiter.human_passthrough) return reject(QString::fromUtf8("🟡 当前处于 P1 人工直通中，请先退出直通再执行实测。"));
    if (t.arbiter.takeover_active)   return reject(QString::fromUtf8("🟡 当前处于 P2 自动接管中，为避免抢鼠已跳过实测。"));
    if (!t.arbiter.hid_status.connected || t.arbiter.hid_status.kind == lkvm::hid::HidBackendKind::ObserveOnly) {
        return reject(QString::fromUtf8("🔴 HID 硬件未连接或当前为 Observe 观察模式，无法执行鼠标实测。"), true);
    }
    if (!relative_mode && !t.arbiter.hid_status.supports_abs_mouse) {
        const QString fw = QString::fromUtf8(
            t.arbiter.hid_status.firmware_version.empty() ? "纯相对鼠" : t.arbiter.hid_status.firmware_version.c_str());
        return reject(QString::fromUtf8("⚠ 当前硬件固件 (%1) 仅支持相对鼠标，不支持绝对坐标实测，请点击「实测相对鼠标」。").arg(fw), true);
    }

    set_mouse_test_buttons_enabled(false);
    test_status_lbl_->setText(relative_mode ? QString::fromUtf8("⏳ 正在执行相对鼠标平滑移动实测（无点击）...")
                                            : QString::fromUtf8("⏳ 正在执行绝对鼠标平滑移动实测（无点击）..."));

    auto alive = alive_;
    auto* self = this;

    const bool queued = bridge.post_async_task([alive, self, relative_mode]() {
        bool ok = false;
        std::string msg;
        auto& br = LkvmBridge::instance();
        auto arb = br.arbiter();
        if (!arb) {
            msg = "仲裁器未初始化";
        } else {
            const auto prev_mode = arb->mouse_mode();
            const auto want_mode = relative_mode ? lkvm::hid::HidMouseMode::Relative : lkvm::hid::HidMouseMode::Absolute;
            const bool mode_switched = (prev_mode != want_mode);
            if (mode_switched) {
                (void)arb->set_mouse_mode(want_mode, lkvm::hid::ArbiterCaller::Human, false);
                std::this_thread::sleep_for(std::chrono::milliseconds(18));
            }

            auto play_steps = [&](const auto& seq, auto emit_step, int& sent_frames) -> bool {
                sent_frames = 0;
                for (const auto& pt : seq) {
                    if (!alive->load(std::memory_order_acquire) || arb->emergency_stopped()) {
                        msg = "实测已中止（窗口关闭或触发 F7 急停）";
                        return false;
                    }
                    const auto r = emit_step(pt);
                    if (!r.ok) {
                        msg = "下发失败：" + r.error;
                        return false;
                    }
                    if (r.code != "skip") ++sent_frames;
                    std::this_thread::sleep_for(std::chrono::milliseconds(16));
                }
                return true;
            };

            int sent_frames = 0;
            char buf[240];
            if (relative_mode) {
                const auto traj = lkvm::hid::generate_random_bezier_rel(/*steps=*/24, 95.0, 160.0);
                ok = play_steps(traj.steps, [&](const auto& d) -> lkvm::hid::ArbiterResult {
                    if (d.first == 0 && d.second == 0) return {true, "skip", ""};
                    return arb->send_mouse_rel(lkvm::hid::ArbiterCaller::Human, d.first, d.second, false);
                }, sent_frames);
                if (ok) {
                    std::snprintf(buf, sizeof(buf),
                                  "相对鼠标实测完成：随机方向 %.0f°，总位移 (%+d, %+d) px，%d 帧平滑下发，已恢复原模式 [%s]",
                                  traj.angle_deg, traj.total_dx, traj.total_dy, sent_frames, lkvm::hid::to_string(prev_mode));
                    msg = buf;
                }
            } else {
                const auto snap = br.telemetry();
                double sx = 0.5, sy = 0.5;
                if (snap.raw_width > 0 && snap.raw_height > 0 && snap.arbiter.last_cursor_px.has_value()) {
                    const auto [cx, cy] = *snap.arbiter.last_cursor_px;
                    sx = std::clamp(static_cast<double>(cx) / static_cast<double>(snap.raw_width), 0.25, 0.75);
                    sy = std::clamp(static_cast<double>(cy) / static_cast<double>(snap.raw_height), 0.25, 0.75);
                }
                const auto traj = lkvm::hid::generate_random_bezier_abs(sx, sy, /*steps=*/24, 0.08, 0.14);
                ok = play_steps(traj.points, [&](const auto& pt) {
                    return arb->send_mouse_abs(lkvm::hid::ArbiterCaller::Human, pt.first, pt.second, false);
                }, sent_frames);
                if (ok) {
                    std::snprintf(buf, sizeof(buf),
                                  "绝对鼠标实测完成：随机方向 %.0f°，归一化 (%.2f,%.2f)->(%.2f,%.2f)，%d 帧平滑下发，已恢复原模式 [%s]",
                                  traj.angle_deg, traj.start_nx, traj.start_ny, traj.end_nx, traj.end_ny,
                                  sent_frames, lkvm::hid::to_string(prev_mode));
                    msg = buf;
                }
            }

            if (mode_switched && !arb->emergency_stopped()) {
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                (void)arb->set_mouse_mode(prev_mode, lkvm::hid::ArbiterCaller::Human, false);
            }
        }

        dispatch_to_ui(alive, [self, ok, msg]() {
            self->mouse_testing_.store(false, std::memory_order_release);
            self->sync_mouse_test_buttons();
            self->test_status_lbl_->setText(
                (ok ? QString::fromUtf8("✅ ") : QString::fromUtf8("❌ ")) + QString::fromUtf8(msg.c_str()));
        });
    });

    if (!queued) reject(QString::fromUtf8("🔴 后台任务队列未就绪，请稍后重试。"), true);
}

LkvmDock::LkvmDock(QWidget* parent) : QWidget(parent) {
    setMinimumWidth(240);

    auto* outer = new QVBoxLayout(this);
    outer->setContentsMargins(0, 0, 0, 0);
    outer->setSpacing(0);

    auto* scroll = new QScrollArea(this);
    scroll->setWidgetResizable(true);
    scroll->setFrameShape(QFrame::NoFrame);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOff);

    auto* container = new QWidget(scroll);
    container->setObjectName("lkvmDockRoot");
    container->setMinimumWidth(0);
    container->setStyleSheet(
        "#lkvmDockRoot { font-size: 11px; }"
        "#lkvmDockRoot QFrame#lkvmCard {"
        "  background: rgba(255,255,255,0.03);"
        "  border: 1px solid rgba(255,255,255,0.13);"
        "  border-radius: 4px;"
        "}"
        "#lkvmDockRoot QLabel#lkvmCardTitle {"
        "  font-weight: bold; font-size: 11px; color: #b7c5de;"
        "  padding: 0px 0px 1px 0px; margin: 0px;"
        "}"
        "#lkvmDockRoot QPushButton {"
        "  min-height: 20px; max-height: 23px; margin: 0px; padding: 1px 6px; font-size: 11px;"
        "}"
        "#lkvmDockRoot QComboBox, #lkvmDockRoot QLineEdit, #lkvmDockRoot QSpinBox {"
        "  min-height: 20px; max-height: 23px; margin: 0px; padding: 1px 5px; font-size: 11px;"
        "}"
        "#lkvmDockRoot QCheckBox { font-size: 11px; spacing: 4px; margin: 0px; padding: 0px; }"
        "#lkvmDockRoot QLabel { font-size: 11px; margin: 0px; padding: 0px; }");

    auto* root = new QVBoxLayout(container);
    root->setContentsMargins(5, 4, 5, 5);
    root->setSpacing(5);

    auto make_card = [&](const QString& heading, QVBoxLayout*& out_lay) -> QFrame* {
        auto* card = new QFrame(container);
        card->setObjectName("lkvmCard");
        card->setFrameShape(QFrame::NoFrame);
        out_lay = new QVBoxLayout(card);
        out_lay->setContentsMargins(6, 4, 6, 5);
        out_lay->setSpacing(4);
        auto* h = new QLabel(heading, card);
        h->setObjectName("lkvmCardTitle");
        out_lay->addWidget(h);
        return card;
    };

    // Compact header row: version title + prominent full-chain diagnostics button side-by-side
    auto* hdr_row = new QHBoxLayout();
    hdr_row->setContentsMargins(1, 0, 1, 0);
    hdr_row->setSpacing(6);
    auto* title_lbl = new QLabel(QString::fromUtf8("<b>OBS LKVM</b> <span style='color:#9aa7bd;'>v1.0.2</span>"), container);
    title_lbl->setMinimumWidth(0);
    diag_btn_ = new QPushButton(QString::fromUtf8("🩺 一键体检"), container);
    diag_btn_->setStyleSheet(
        "QPushButton { min-height: 22px; max-height: 24px; background: #146c5c; color: #ffffff;"
        " font-weight: bold; border: 1px solid #239b84; border-radius: 3px; padding: 1px 10px; font-size: 11px; }"
        "QPushButton:hover { background: #198571; }");
    connect(diag_btn_, &QPushButton::clicked, this, &LkvmDock::on_open_diagnostics);
    hdr_row->addWidget(title_lbl, 1);
    hdr_row->addWidget(diag_btn_);
    root->addLayout(hdr_row);

    top_health_lbl_ = new QLabel(QString::fromUtf8("⚪ 读取中继状态..."), container);
    make_compact_status_lbl(top_health_lbl_);
    top_health_lbl_->setStyleSheet(
        "QLabel { background: rgba(255,255,255,0.05); border: 1px solid rgba(255,255,255,0.12);"
        " border-radius: 3px; padding: 3px 6px; font-size: 11px; }");
    root->addWidget(top_health_lbl_);

    // ------------------------------------------------------------------------
    // Card 1: Video Source & SHM Export (LocalKVM_Frame_v1)
    // ------------------------------------------------------------------------
    QVBoxLayout* src_lay = nullptr;
    auto* src_box = make_card(QString::fromUtf8("1. 视频源与 SHM 导出"), src_lay);

    auto* src_row = new QHBoxLayout();
    src_row->setSpacing(4);
    source_combo_ = new QComboBox(src_box);
    make_compact_combo(source_combo_, 5);
    auto* src_ref_btn = new QPushButton(QString::fromUtf8("刷新"), src_box);
    make_compact_btn(src_ref_btn);
    connect(src_ref_btn, &QPushButton::clicked, this, &LkvmDock::refresh_sources);
    attach_btn_ = new QPushButton(QString::fromUtf8("挂载"), src_box);
    make_compact_btn(attach_btn_, 44);
    connect(attach_btn_, &QPushButton::clicked, this, &LkvmDock::on_toggle_filter);
    src_row->addWidget(source_combo_, 1);
    src_row->addWidget(src_ref_btn);
    src_row->addWidget(attach_btn_);
    src_lay->addLayout(src_row);

    auto* shm_row = new QHBoxLayout();
    shm_row->setSpacing(4);
    auto* shm_lbl = new QLabel(QString::fromUtf8("SHM:"), src_box);
    shm_name_edit_ = new QLineEdit(src_box);
    make_compact_edit(shm_name_edit_);
    shm_name_edit_->setPlaceholderText("LocalKVM_Frame_v1");
    connect(shm_name_edit_, &QLineEdit::returnPressed, this, &LkvmDock::on_shm_name_committed);
    shm_toggle_btn_ = new QPushButton(QString::fromUtf8("开启"), src_box);
    make_compact_btn(shm_toggle_btn_, 44);
    connect(shm_toggle_btn_, &QPushButton::clicked, this, &LkvmDock::on_toggle_shm);
    shm_row->addWidget(shm_lbl);
    shm_row->addWidget(shm_name_edit_, 1);
    shm_row->addWidget(shm_toggle_btn_);
    src_lay->addLayout(shm_row);

    source_shm_status_lbl_ = new QLabel(QString::fromUtf8("⚪ 未挂载 · SHM 未启动"), src_box);
    make_compact_status_lbl(source_shm_status_lbl_);
    src_lay->addWidget(source_shm_status_lbl_);
    root->addWidget(src_box);

    // ------------------------------------------------------------------------
    // Card 2: HID Hardware Backend (ESP32-UDP / ESP32-Serial / CH9329 / Observe)
    // ------------------------------------------------------------------------
    QVBoxLayout* hid_vbox = nullptr;
    auto* hid_box = make_card(QString::fromUtf8("2. HID 硬件"), hid_vbox);

    hid_form_ = new QFormLayout();
    hid_form_->setContentsMargins(0, 0, 0, 0);
    hid_form_->setHorizontalSpacing(5);
    hid_form_->setVerticalSpacing(4);
    hid_form_->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    // Row 1: Driver + Baud rate (baud auto-hides for UDP/Observe) -> keeps COM port row 100% full-width!
    driver_row_widget_ = new QWidget(hid_box);
    auto* drv_row = new QHBoxLayout(driver_row_widget_);
    drv_row->setContentsMargins(0, 0, 0, 0);
    drv_row->setSpacing(4);
    hid_mode_combo_ = new QComboBox(driver_row_widget_);
    make_compact_combo(hid_mode_combo_, 6);
    hid_mode_combo_->addItem(QString::fromUtf8("ESP32-Serial"), QString("esp32_serial"));
    hid_mode_combo_->addItem(QString::fromUtf8("ESP32-UDP"), QString("esp32_udp"));
    hid_mode_combo_->addItem(QString::fromUtf8("CH9329 串口"), QString("ch9329"));
    hid_mode_combo_->addItem(QString::fromUtf8("Observe 观察"), QString("observe"));
    connect(hid_mode_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        const auto mode = lkvm::hid::hid_backend_from_string(
            hid_mode_combo_->currentData().toString().toStdString());
        const auto cfg = LkvmBridge::instance().config();
        if (mode == lkvm::hid::HidBackendKind::Ch9329Serial) {
            QSignalBlocker b_baud(baud_combo_);
            select_combo_by_data(baud_combo_, cfg.ch9329_baud);
        } else if (mode == lkvm::hid::HidBackendKind::Esp32Serial) {
            QSignalBlocker b_baud(baud_combo_);
            select_combo_by_data(baud_combo_, cfg.esp32_serial_baud);
        }
        update_hid_field_visibility();
        on_telemetry_tick();
    });
    baud_combo_ = new QComboBox(driver_row_widget_);
    baud_combo_->setFixedWidth(92);
    baud_combo_->addItem(QString::fromUtf8("921600"), 921600);
    baud_combo_->addItem(QString::fromUtf8("自动"), 0);
    baud_combo_->addItem(QString::fromUtf8("115200"), 115200);
    baud_combo_->addItem(QString::fromUtf8("9600"), 9600);
    baud_combo_->setToolTip(QString::fromUtf8("串口波特率（ESP32 默认 921600，CH9329 可选自动）"));
    drv_row->addWidget(hid_mode_combo_, 1);
    drv_row->addWidget(baud_combo_);
    hid_form_->addRow(QString::fromUtf8("驱动:"), driver_row_widget_);

    udp_row_widget_ = new QWidget(hid_box);
    auto* udp_row = new QHBoxLayout(udp_row_widget_);
    udp_row->setContentsMargins(0, 0, 0, 0);
    udp_row->setSpacing(4);
    udp_host_edit_ = new QLineEdit(udp_row_widget_);
    make_compact_edit(udp_host_edit_);
    udp_host_edit_->setPlaceholderText(QString::fromUtf8("IP 或 auto"));
    udp_port_spin_ = new QSpinBox(udp_row_widget_);
    udp_port_spin_->setRange(1, 65535);
    udp_port_spin_->setValue(24800);
    udp_port_spin_->setFixedWidth(58);
    udp_port_spin_->setButtonSymbols(QAbstractSpinBox::NoButtons);
    udp_row->addWidget(udp_host_edit_, 1);
    udp_row->addWidget(udp_port_spin_);
    hid_form_->addRow(QString::fromUtf8("UDP:"), udp_row_widget_);

    // Row 2 (Serial): Full-width COM port + Refresh (left-aligned cursor so COMx is always visible!)
    serial_row_widget_ = new QWidget(hid_box);
    auto* ser_row = new QHBoxLayout(serial_row_widget_);
    ser_row->setContentsMargins(0, 0, 0, 0);
    ser_row->setSpacing(4);
    com_port_combo_ = new QComboBox(serial_row_widget_);
    com_port_combo_->setEditable(true);
    make_compact_combo(com_port_combo_, 6);
    connect(com_port_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        if (auto* le = com_port_combo_->lineEdit()) {
            le->setCursorPosition(0);
        }
    });
    com_refresh_btn_ = new QPushButton(QString::fromUtf8("刷新"), serial_row_widget_);
    make_compact_btn(com_refresh_btn_);
    connect(com_refresh_btn_, &QPushButton::clicked, this, &LkvmDock::on_refresh_com_ports);
    ser_row->addWidget(com_port_combo_, 1);
    ser_row->addWidget(com_refresh_btn_);
    hid_form_->addRow(QString::fromUtf8("串口:"), serial_row_widget_);
    hid_vbox->addLayout(hid_form_);

    auto* hid_btns = new QHBoxLayout();
    hid_btns->setSpacing(4);
    hid_toggle_btn_ = new QPushButton(QString::fromUtf8("连接"), hid_box);
    hid_reconnect_btn_ = new QPushButton(QString::fromUtf8("重连"), hid_box);
    hid_ping_btn_ = new QPushButton(QString::fromUtf8("Ping"), hid_box);
    make_compact_btn(hid_toggle_btn_);
    make_compact_btn(hid_reconnect_btn_);
    make_compact_btn(hid_ping_btn_);
    connect(hid_toggle_btn_, &QPushButton::clicked, this, &LkvmDock::on_toggle_hid);
    connect(hid_reconnect_btn_, &QPushButton::clicked, this, &LkvmDock::on_reconnect_hid);
    connect(hid_ping_btn_, &QPushButton::clicked, this, &LkvmDock::on_ping_hid);
    hid_btns->addWidget(hid_toggle_btn_, 2);
    hid_btns->addWidget(hid_reconnect_btn_, 1);
    hid_btns->addWidget(hid_ping_btn_, 1);
    hid_vbox->addLayout(hid_btns);

    hid_status_lbl_ = new QLabel(QString::fromUtf8("⚪ HID 未连接"), hid_box);
    make_compact_status_lbl(hid_status_lbl_);
    hid_vbox->addWidget(hid_status_lbl_);
    root->addWidget(hid_box);

    // ------------------------------------------------------------------------
    // Card 3: Inline OBS Preview / Standalone KVM Control & Safety
    // ------------------------------------------------------------------------
    QVBoxLayout* kvm_lay = nullptr;
    auto* kvm_box = make_card(QString::fromUtf8("3. KVM 操控"), kvm_lay);

    auto* kvm_act_row = new QHBoxLayout();
    kvm_act_row->setSpacing(4);
    kvm_toggle_btn_ = new QPushButton(QString::fromUtf8("开启直通"), kvm_box);
    kvm_toggle_btn_->setToolTip(QString::fromUtf8("默认直接在 OBS 主预览区直通操控；勾选「独立窗」后改用独立全屏窗口"));
    make_compact_btn(kvm_toggle_btn_);
    connect(kvm_toggle_btn_, &QPushButton::clicked, this, &LkvmDock::on_kvm_primary_action);

    clear_estop_btn_ = new QPushButton(QString::fromUtf8("解F7急停"), kvm_box);
    clear_estop_btn_->setToolTip(QString::fromUtf8("解除 F7 全局急停锁定"));
    release_all_btn_ = new QPushButton(QString::fromUtf8("全键释放"), kvm_box);
    release_all_btn_->setToolTip(QString::fromUtf8("立即释放所有键盘/鼠标按键"));
    make_compact_btn(clear_estop_btn_);
    make_compact_btn(release_all_btn_);
    connect(clear_estop_btn_, &QPushButton::clicked, this, [this]() {
        if (auto arb = LkvmBridge::instance().arbiter()) arb->clear_emergency_stop();
        on_telemetry_tick();
    });
    connect(release_all_btn_, &QPushButton::clicked, this, []() {
        if (auto arb = LkvmBridge::instance().arbiter()) (void)arb->release_all(lkvm::hid::ArbiterCaller::Human, true);
    });
    kvm_act_row->addWidget(kvm_toggle_btn_, 2);
    kvm_act_row->addWidget(clear_estop_btn_, 1);
    kvm_act_row->addWidget(release_all_btn_, 1);
    kvm_lay->addLayout(kvm_act_row);

    auto* kvm_opt_row = new QHBoxLayout();
    kvm_opt_row->setSpacing(4);
    kvm_hotkey_combo_ = new QComboBox(kvm_box);
    make_compact_combo(kvm_hotkey_combo_, 4);
    kvm_hotkey_combo_->addItem(QString::fromUtf8("热键:右Ctrl"), static_cast<uint>(VK_RCONTROL));
    kvm_hotkey_combo_->addItem(QString::fromUtf8("热键:ScrLk"), static_cast<uint>(VK_SCROLL));
    kvm_hotkey_combo_->addItem(QString::fromUtf8("热键:Pause"), static_cast<uint>(VK_PAUSE));
    kvm_hotkey_combo_->addItem(QString::fromUtf8("热键:F8"), static_cast<uint>(VK_F8));
    kvm_hotkey_combo_->addItem(QString::fromUtf8("热键:F9"), static_cast<uint>(VK_F9));
    connect(kvm_hotkey_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &LkvmDock::on_kvm_hotkey_changed);

    kvm_mouse_mode_combo_ = new QComboBox(kvm_box);
    make_compact_combo(kvm_mouse_mode_combo_, 4);
    kvm_mouse_mode_combo_->addItem(QString::fromUtf8("绝对鼠标"), QString("absolute"));
    kvm_mouse_mode_combo_->addItem(QString::fromUtf8("相对(FPS)"), QString("relative"));
    kvm_mouse_mode_combo_->setToolTip(
        QString::fromUtf8("相对(FPS) 兼容所有 HID 固件；绝对鼠标需硬件/固件支持（连接后自动探测并在不支持时提醒）"));
    connect(kvm_mouse_mode_combo_, QOverload<int>::of(&QComboBox::currentIndexChanged),
            this, &LkvmDock::on_kvm_mouse_mode_changed);

    kvm_popup_chk_ = new QCheckBox(QString::fromUtf8("独立窗"), kvm_box);
    kvm_popup_chk_->setToolTip(QString::fromUtf8("勾选：新开独立/全屏 KVM 窗口；不勾选（默认）：直接在 OBS 主预览区直通操控"));
    connect(kvm_popup_chk_, &QCheckBox::toggled, this, &LkvmDock::on_kvm_popup_toggled);

    kvm_opt_row->addWidget(kvm_hotkey_combo_, 1);
    kvm_opt_row->addWidget(kvm_mouse_mode_combo_, 1);
    kvm_opt_row->addWidget(kvm_popup_chk_);
    kvm_lay->addLayout(kvm_opt_row);

    // Compact amber warning bar shown ONLY when Absolute Mouse is selected on a relative-only ESP32 firmware
    abs_warn_bar_ = new QFrame(kvm_box);
    abs_warn_bar_->setObjectName("lkvmAbsWarnBar");
    abs_warn_bar_->setStyleSheet(
        "QFrame#lkvmAbsWarnBar { background: #3d2c0e; border: 1px solid #b8841f; border-radius: 3px; }");
    auto* warn_lay = new QHBoxLayout(abs_warn_bar_);
    warn_lay->setContentsMargins(5, 2, 4, 2);
    warn_lay->setSpacing(4);
    abs_warn_lbl_ = new QLabel(QString::fromUtf8("⚠ ESP32 固件无绝对鼠，请切相对"), abs_warn_bar_);
    make_compact_status_lbl(abs_warn_lbl_);
    abs_warn_lbl_->setStyleSheet("QLabel { color: #ffe7a8; font-size: 10.5px; }");
    switch_rel_btn_ = new QPushButton(QString::fromUtf8("切相对"), abs_warn_bar_);
    make_compact_btn(switch_rel_btn_, 44);
    switch_rel_btn_->setStyleSheet(
        "QPushButton { min-height: 18px; max-height: 20px; background: #9a6914; color: #ffffff;"
        " border: 1px solid #d99b26; border-radius: 3px; padding: 0px 6px; font-weight: bold; font-size: 10.5px; }"
        "QPushButton:hover { background: #b87e18; }");
    connect(switch_rel_btn_, &QPushButton::clicked, this, [this]() {
        if (kvm_mouse_mode_combo_) {
            kvm_mouse_mode_combo_->setCurrentIndex(1);
        }
    });
    warn_lay->addWidget(abs_warn_lbl_, 1);
    warn_lay->addWidget(switch_rel_btn_);
    abs_warn_bar_->setVisible(false);
    kvm_lay->addWidget(abs_warn_bar_);

    kvm_safety_status_lbl_ = new QLabel(QString::fromUtf8("⚪ 未连接 HID 硬件 · 连接后方可直通"), kvm_box);
    make_compact_status_lbl(kvm_safety_status_lbl_);
    kvm_lay->addWidget(kvm_safety_status_lbl_);
    root->addWidget(kvm_box);

    // ------------------------------------------------------------------------
    // Card 4: Local Control Gateway & 3-Tier Arbiter LED
    // ------------------------------------------------------------------------
    QVBoxLayout* gw_lay = nullptr;
    auto* gw_box = make_card(QString::fromUtf8("4. 本地网关"), gw_lay);

    auto* gw_row1 = new QHBoxLayout();
    gw_row1->setSpacing(4);
    auto* port_lbl = new QLabel(QString::fromUtf8("端口:"), gw_box);
    gw_port_spin_ = new QSpinBox(gw_box);
    gw_port_spin_->setRange(1024, 65535);
    gw_port_spin_->setValue(24901);
    gw_port_spin_->setFixedWidth(54);
    gw_port_spin_->setButtonSymbols(QAbstractSpinBox::NoButtons);
    human_prio_chk_ = new QCheckBox(QString::fromUtf8("人工优先"), gw_box);
    connect(human_prio_chk_, &QCheckBox::toggled, this, [](bool checked) {
        auto cfg = LkvmBridge::instance().config();
        cfg.human_priority = checked;
        LkvmBridge::instance().update_and_apply_config(cfg, false, false, false);
        if (auto arb = LkvmBridge::instance().arbiter()) arb->set_human_priority(checked);
    });
    gw_toggle_btn_ = new QPushButton(QString::fromUtf8("启动"), gw_box);
    make_compact_btn(gw_toggle_btn_, 44);
    connect(gw_toggle_btn_, &QPushButton::clicked, this, &LkvmDock::on_toggle_gateway);
    gw_row1->addWidget(port_lbl);
    gw_row1->addWidget(gw_port_spin_);
    gw_row1->addWidget(human_prio_chk_);
    gw_row1->addStretch(1);
    gw_row1->addWidget(gw_toggle_btn_);
    gw_lay->addLayout(gw_row1);

    auto* gw_row2 = new QHBoxLayout();
    gw_row2->setSpacing(4);
    auto* tok_lbl = new QLabel(QString::fromUtf8("Token:"), gw_box);
    gw_token_edit_ = new QLineEdit(gw_box);
    make_compact_edit(gw_token_edit_);
    gw_token_edit_->setEchoMode(QLineEdit::PasswordEchoOnEdit);
    gw_token_edit_->setPlaceholderText(QString::fromUtf8("留空免鉴权 (兼容 Script Bridge)"));
    gw_row2->addWidget(tok_lbl);
    gw_row2->addWidget(gw_token_edit_, 1);
    gw_lay->addLayout(gw_row2);

    gw_arbiter_status_lbl_ = new QLabel(QString::fromUtf8("⚪ 网关停 · 🟢 IDLE"), gw_box);
    make_compact_status_lbl(gw_arbiter_status_lbl_);
    gw_lay->addWidget(gw_arbiter_status_lbl_);
    root->addWidget(gw_box);

    // ------------------------------------------------------------------------
    // Card 5: Collapsible WOL Card
    // ------------------------------------------------------------------------
    wol_toggle_btn_ = new QPushButton(QString::fromUtf8("▸ 5. WOL 魔术包唤醒"), container);
    wol_toggle_btn_->setCheckable(true);
    wol_toggle_btn_->setChecked(false);
    wol_toggle_btn_->setStyleSheet("QPushButton { text-align: left; font-weight: bold; padding: 1px 6px; }");
    root->addWidget(wol_toggle_btn_);

    wol_body_ = new QWidget(container);
    auto* wol_form = new QFormLayout(wol_body_);
    wol_form->setContentsMargins(4, 2, 4, 2);
    wol_form->setHorizontalSpacing(5);
    wol_form->setVerticalSpacing(3);
    wol_form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);

    wol_mac_edit_ = new QLineEdit(wol_body_);
    make_compact_edit(wol_mac_edit_);
    wol_mac_edit_->setPlaceholderText("AA:BB:CC:DD:EE:FF");
    auto* wol_net_row_w = new QWidget(wol_body_);
    auto* wol_net_row = new QHBoxLayout(wol_net_row_w);
    wol_net_row->setContentsMargins(0, 0, 0, 0);
    wol_net_row->setSpacing(3);
    wol_bcast_edit_ = new QLineEdit(wol_net_row_w);
    make_compact_edit(wol_bcast_edit_);
    wol_bcast_edit_->setPlaceholderText(QString::fromUtf8("广播 IP/auto"));
    wol_ports_edit_ = new QLineEdit(wol_net_row_w);
    make_compact_edit(wol_ports_edit_);
    wol_ports_edit_->setFixedWidth(48);
    wol_ports_edit_->setPlaceholderText("9,7");
    wol_net_row->addWidget(wol_bcast_edit_, 1);
    wol_net_row->addWidget(wol_ports_edit_);
    wol_form->addRow(QString::fromUtf8("MAC:"), wol_mac_edit_);
    wol_form->addRow(QString::fromUtf8("广播:"), wol_net_row_w);

    auto* wol_btns = new QHBoxLayout();
    wol_btns->setSpacing(3);
    wol_save_btn_ = new QPushButton(QString::fromUtf8("保存"), wol_body_);
    wol_send_btn_ = new QPushButton(QString::fromUtf8("⚡ 发送 WOL"), wol_body_);
    make_compact_btn(wol_save_btn_);
    make_compact_btn(wol_send_btn_);
    connect(wol_save_btn_, &QPushButton::clicked, this, &LkvmDock::on_save_wol);
    connect(wol_send_btn_, &QPushButton::clicked, this, &LkvmDock::on_send_wol);
    wol_btns->addWidget(wol_save_btn_);
    wol_btns->addWidget(wol_send_btn_, 1);
    wol_form->addRow(wol_btns);

    wol_status_lbl_ = new QLabel(QString::fromUtf8("WOL: 就绪"), wol_body_);
    make_compact_status_lbl(wol_status_lbl_);
    wol_form->addRow(wol_status_lbl_);
    wol_body_->setVisible(false);
    root->addWidget(wol_body_);

    connect(wol_toggle_btn_, &QPushButton::toggled, this, [this](bool open) {
        wol_body_->setVisible(open);
        wol_toggle_btn_->setText(open ? QString::fromUtf8("▾ 5. WOL 魔术包唤醒")
                                      : QString::fromUtf8("▸ 5. WOL 魔术包唤醒"));
    });

    root->addStretch(1);
    scroll->setWidget(container);
    outer->addWidget(scroll);

    preview_kvm_ = new PreviewKvmController(this);
    connect(preview_kvm_, &PreviewKvmController::passthrough_changed, this, [this](bool) {
        on_telemetry_tick();
    });

    auto alive = alive_;
    QPointer<LkvmDock> self_ptr(this);
    LkvmBridge::instance().set_kvm_ui_hooks(
        [alive, self_ptr](bool set_explicit, bool desired) -> bool {
            // NEVER dereference raw LkvmDock* on a background thread; post to QCoreApplication!
            if (!alive->load(std::memory_order_acquire)) return false;
            auto& br = LkvmBridge::instance();
            if (br.is_ui_sync_aborted()) return false;
            auto state = std::make_shared<LkvmBridge::UiSyncWaitState>();
            bool posted = false;
            br.with_ui_dispatch_guard([&]() {
                if (auto* app = QCoreApplication::instance(); app && !QCoreApplication::closingDown()) {
                    posted = QMetaObject::invokeMethod(
                        app,
                        [alive, self_ptr, set_explicit, desired, state]() {
                            bool res = false;
                            if (alive->load(std::memory_order_acquire) && self_ptr &&
                                !self_ptr->exiting_.load(std::memory_order_acquire)) {
                                if (self_ptr->kvm_window_ && self_ptr->kvm_window_->isVisible()) {
                                    res = set_explicit ? self_ptr->kvm_window_->set_passthrough_enabled(desired)
                                                       : self_ptr->kvm_window_->toggle_passthrough();
                                } else if (self_ptr->preview_kvm_) {
                                    res = set_explicit ? self_ptr->preview_kvm_->set_passthrough_enabled(desired)
                                                       : self_ptr->preview_kvm_->toggle_passthrough();
                                }
                                self_ptr->on_telemetry_tick();
                            }
                            {
                                std::lock_guard<std::mutex> lk(state->mu);
                                state->result = res;
                                state->done = true;
                            }
                            state->cv.notify_all();
                        },
                        Qt::QueuedConnection);
                }
            });
            if (!posted) return false;
            return br.wait_ui_sync(state, 500);
        },
        [alive, self_ptr](lkvm::hid::HidMouseMode mode) -> bool {
            if (!alive->load(std::memory_order_acquire)) return false;
            dispatch_to_ui(alive, [self_ptr, mode]() {
                if (!self_ptr || self_ptr->exiting_.load(std::memory_order_acquire)) return;
                if (self_ptr->kvm_mouse_mode_combo_) {
                    QSignalBlocker b(self_ptr->kvm_mouse_mode_combo_);
                    self_ptr->kvm_mouse_mode_combo_->setCurrentIndex(
                        mode == lkvm::hid::HidMouseMode::Relative ? 1 : 0);
                }
                if (self_ptr->preview_kvm_) self_ptr->preview_kvm_->sync_mouse_mode_local(mode);
                if (self_ptr->kvm_window_) self_ptr->kvm_window_->sync_mouse_mode_local(mode);
                self_ptr->on_telemetry_tick();
            });
            return true;
        },
        [alive, self_ptr]() {
            if (!alive->load(std::memory_order_acquire)) return;
            dispatch_to_ui(alive, [self_ptr]() {
                if (!self_ptr || self_ptr->exiting_.load(std::memory_order_acquire)) return;
                if (self_ptr->preview_kvm_ && self_ptr->preview_kvm_->passthrough_enabled()) {
                    self_ptr->preview_kvm_->set_passthrough_enabled(false);
                }
                if (self_ptr->kvm_window_ && self_ptr->kvm_window_->passthrough_enabled()) {
                    self_ptr->kvm_window_->set_passthrough_enabled(false);
                }
                self_ptr->on_telemetry_tick();
            });
        });

    on_refresh_com_ports();
    load_ui_from_config();
    refresh_sources();
    on_telemetry_tick();

    tele_timer_ = new QTimer(this);
    tele_timer_->setInterval(300);
    connect(tele_timer_, &QTimer::timeout, this, &LkvmDock::on_telemetry_tick);
    tele_timer_->start();
}

LkvmDock::~LkvmDock() {
    prepare_for_exit();
}

void LkvmDock::prepare_for_exit() {
    if (exiting_.exchange(true, std::memory_order_acq_rel)) return;
    alive_->store(false, std::memory_order_release);
    if (tele_timer_) tele_timer_->stop();
    LkvmBridge::instance().clear_kvm_ui_hooks();
    if (preview_kvm_) {
        preview_kvm_->prepare_for_exit();
    }
    if (kvm_window_) {
        kvm_window_->prepare_for_exit();
        kvm_window_->close();
        delete kvm_window_.data();
        kvm_window_ = nullptr;
    }
    if (diag_dialog_) {
        diag_dialog_->prepare_for_exit();
        diag_dialog_->close();
        delete diag_dialog_.data();
        diag_dialog_ = nullptr;
    }
}

void LkvmDock::load_ui_from_config() {
    const auto cfg = LkvmBridge::instance().config();

    shm_name_edit_->setText(QString::fromUtf8(cfg.shm_name.c_str()));

    {
        QSignalBlocker b_hid(hid_mode_combo_);
        select_combo_by_data(hid_mode_combo_, QString::fromUtf8(lkvm::hid::to_string(cfg.hid_backend)));
    }
    udp_host_edit_->setText(QString::fromUtf8(cfg.esp32_udp_host.c_str()));
    udp_port_spin_->setValue(cfg.esp32_udp_port);
    if (!cfg.serial_port.empty()) {
        const QString target_com = QString::fromUtf8(cfg.serial_port.c_str());
        bool matched = false;
        for (int i = 0; i < com_port_combo_->count(); ++i) {
            if (com_port_combo_->itemData(i).toString().compare(target_com, Qt::CaseInsensitive) == 0) {
                com_port_combo_->setCurrentIndex(i);
                matched = true;
                break;
            }
        }
        if (!matched) com_port_combo_->setCurrentText(target_com);
        if (auto* le = com_port_combo_->lineEdit()) le->setCursorPosition(0);
    }
    {
        QSignalBlocker b_baud(baud_combo_);
        const int want_baud = (cfg.hid_backend == lkvm::hid::HidBackendKind::Ch9329Serial)
                                  ? cfg.ch9329_baud
                                  : cfg.esp32_serial_baud;
        select_combo_by_data(baud_combo_, want_baud);
    }
    update_hid_field_visibility();

    {
        QSignalBlocker b_hk(kvm_hotkey_combo_), b_mm(kvm_mouse_mode_combo_), b_pop(kvm_popup_chk_);
        const uint32_t hk = cfg.passthrough_hotkey_vk ? cfg.passthrough_hotkey_vk : VK_RCONTROL;
        select_combo_by_data(kvm_hotkey_combo_, static_cast<uint>(hk));
        kvm_mouse_mode_combo_->setCurrentIndex(cfg.default_relative_mouse ? 1 : 0);
        kvm_popup_chk_->setChecked(cfg.kvm_popup_window);
        if (preview_kvm_) {
            preview_kvm_->set_hotkey_enabled(!cfg.kvm_popup_window);
            preview_kvm_->set_toggle_hotkey_vk(hk);
            preview_kvm_->set_mouse_mode(cfg.default_relative_mouse
                                             ? lkvm::hid::HidMouseMode::Relative
                                             : lkvm::hid::HidMouseMode::Absolute);
        }
    }

    gw_port_spin_->setValue(cfg.gateway_port);
    {
        QSignalBlocker b_hp(human_prio_chk_);
        human_prio_chk_->setChecked(cfg.human_priority);
    }
    gw_token_edit_->setText(QString::fromUtf8(cfg.gateway_token.c_str()));

    wol_mac_edit_->setText(QString::fromUtf8(cfg.wol_mac.c_str()));
    wol_bcast_edit_->setText(QString::fromUtf8(cfg.wol_broadcast.c_str()));
    wol_ports_edit_->setText(QString::fromUtf8(cfg.wol_ports.c_str()));
}

void LkvmDock::update_hid_field_visibility() {
    const auto mode = lkvm::hid::hid_backend_from_string(hid_mode_combo_->currentData().toString().toStdString());
    const bool is_udp = (mode == lkvm::hid::HidBackendKind::Esp32Udp);
    const bool is_ser = (mode == lkvm::hid::HidBackendKind::Esp32Serial ||
                         mode == lkvm::hid::HidBackendKind::Ch9329Serial);
    if (baud_combo_) {
        baud_combo_->setVisible(is_ser);
    }
    if (hid_form_) {
        hid_form_->setRowVisible(udp_row_widget_, is_udp);
        hid_form_->setRowVisible(serial_row_widget_, is_ser);
    }
}

void LkvmDock::refresh_sources() {
    if (exiting_.load(std::memory_order_acquire)) return;
    const QString prev = source_combo_->currentText();
    source_combo_->clear();
    std::vector<std::string> names;
    obs_enum_sources(
        [](void* param, obs_source_t* src) -> bool {
            auto* out = static_cast<std::vector<std::string>*>(param);
            if (is_video_source(src)) {
                const char* n = obs_source_get_name(src);
                if (n && *n) out->emplace_back(n);
            }
            return true;
        },
        &names);
    for (const auto& n : names) {
        source_combo_->addItem(QString::fromUtf8(n.c_str()));
    }
    const int idx = source_combo_->findText(prev);
    if (idx >= 0) source_combo_->setCurrentIndex(idx);
}

void LkvmDock::on_obs_loaded_or_scene_changed() {
    refresh_sources();
    if (kvm_window_) {
        kvm_window_->bind_active_source();
    }
}

void LkvmDock::on_toggle_filter() {
    auto& br = LkvmBridge::instance();
    if (obs_source_t* flt = br.get_active_filter_ref()) {
        obs_source_release(flt);
        br.detach_all_active_filters();
        if (kvm_window_) {
            kvm_window_->bind_active_source();
        }
        on_telemetry_tick();
        return;
    }

    const QString name = source_combo_->currentText().trimmed();
    if (name.isEmpty()) {
        if (source_shm_status_lbl_) {
            source_shm_status_lbl_->setText(
                QString::fromUtf8("⚠ 请先在 OBS 场景中添加采集卡/窗口捕获源，再点击刷新并挂载"));
        }
        return;
    }
    const std::string name_u8 = name.toUtf8().toStdString();
    obs_source_t* src = obs_get_source_by_name(name_u8.c_str());
    if (!src) return;

    obs_source_t* existing = obs_source_get_filter_by_name(src, kFilterDisplayName);
    if (!existing) {
        obs_source_t* flt = obs_source_create(kFilterSourceId, kFilterDisplayName, nullptr, nullptr);
        if (flt) {
            obs_source_filter_add(src, flt);
            // Move filter to the TOP of the chain so downstream overlay filters never pollute SHM!
            obs_source_filter_set_order(src, flt, OBS_ORDER_MOVE_TOP);
            br.update_filter_parent(flt, src);
            obs_source_release(flt);
            blog(LOG_INFO, "[obs-lkvm] Attached '%s' filter (top order) to source '%s'.",
                 kFilterSourceId, name_u8.c_str());
        }
    } else {
        obs_source_set_enabled(existing, true);
        br.update_filter_parent(existing, src);
        obs_source_release(existing);
    }
    obs_source_release(src);

    if (kvm_window_) {
        kvm_window_->bind_active_source();
    }
    on_telemetry_tick();
}

void LkvmDock::on_toggle_shm() {
    auto cfg = LkvmBridge::instance().config();
    const bool currently_on = cfg.shm_enabled || LkvmBridge::instance().shm_writer().status().open;
    cfg.shm_enabled = !currently_on;
    cfg.shm_name = shm_name_edit_->text().trimmed().toUtf8().toStdString();
    if (cfg.shm_name.empty()) cfg.shm_name = lkvm::shm::kDefaultShmName;
    auto alive = alive_;
    QPointer<LkvmDock> self_ptr(this);
    LkvmBridge::instance().update_and_apply_config_async(
        cfg, false, /*apply_shm=*/true, false, [alive, self_ptr]() {
            dispatch_to_ui(alive, [self_ptr]() {
                if (self_ptr) self_ptr->on_telemetry_tick();
            });
        });
}

void LkvmDock::on_shm_name_committed() {
    auto cfg = LkvmBridge::instance().config();
    cfg.shm_name = shm_name_edit_->text().trimmed().toUtf8().toStdString();
    if (cfg.shm_name.empty()) cfg.shm_name = lkvm::shm::kDefaultShmName;
    auto alive = alive_;
    QPointer<LkvmDock> self_ptr(this);
    LkvmBridge::instance().update_and_apply_config_async(
        cfg, false, /*apply_shm=*/cfg.shm_enabled, false, [alive, self_ptr]() {
            dispatch_to_ui(alive, [self_ptr]() {
                if (self_ptr) self_ptr->on_telemetry_tick();
            });
        });
}

void LkvmDock::on_refresh_com_ports() {
    const QString prev = com_port_combo_->currentText();
    com_port_combo_->clear();
    const auto ports = lkvm::hid::enumerate_com_ports_detailed();
    for (const auto& p : ports) {
        QString label = QString::fromUtf8(p.port.c_str());
        if (p.esp32_preferred) {
            label += QString::fromUtf8(" [ESP32 %1]").arg(p.vid, 4, 16, QChar('0')).toUpper();
        } else if (!p.description.empty()) {
            label += QString(" (%1)").arg(QString::fromUtf8(p.description.c_str()));
        }
        com_port_combo_->addItem(label, QString::fromUtf8(p.port.c_str()));
    }
    if (!prev.isEmpty()) {
        com_port_combo_->setCurrentText(prev);
    }
    if (auto* le = com_port_combo_->lineEdit()) {
        le->setCursorPosition(0);
    }
}

void LkvmDock::read_hid_form_into_config(LkvmConfig& cfg) const {
    cfg.hid_backend = lkvm::hid::hid_backend_from_string(hid_mode_combo_->currentData().toString().toStdString());
    cfg.hid_enabled = (cfg.hid_backend != lkvm::hid::HidBackendKind::ObserveOnly);
    cfg.esp32_udp_host = udp_host_edit_->text().trimmed().toUtf8().toStdString();
    cfg.esp32_udp_port = udp_port_spin_->value();

    const QString text_token = com_port_combo_->currentText().trimmed().section(' ', 0, 0);
    QString com_raw = com_port_combo_->currentData().toString();
    if (com_raw.isEmpty() || text_token.compare(com_raw, Qt::CaseInsensitive) != 0) {
        com_raw = text_token;
    }
    cfg.serial_port = com_raw.toUtf8().toStdString();

    const int sel_baud = baud_combo_->currentData().toInt();
    if (cfg.hid_backend == lkvm::hid::HidBackendKind::Ch9329Serial) {
        cfg.ch9329_baud = sel_baud;
    } else if (cfg.hid_backend == lkvm::hid::HidBackendKind::Esp32Serial) {
        cfg.esp32_serial_baud = (sel_baud > 0) ? sel_baud : 921600;
    }
}

void LkvmDock::set_transient_hid_status(const QString& text, int hold_ms, bool clear_on_connect) {
    if (hid_status_lbl_) {
        hid_status_lbl_->setText(text);
        hid_status_lbl_->setToolTip(QString());
    }
    hid_status_hold_until_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(hold_ms);
    hid_status_clear_on_connect_ = clear_on_connect;
}

void LkvmDock::on_toggle_hid() {
    auto cfg = LkvmBridge::instance().config();
    const bool currently_active =
        cfg.hid_enabled && cfg.hid_backend != lkvm::hid::HidBackendKind::ObserveOnly;
    auto alive = alive_;
    LkvmDock* self = this;

    if (currently_active) {
        if (preview_kvm_ && preview_kvm_->passthrough_enabled()) preview_kvm_->set_passthrough_enabled(false);
        if (kvm_window_ && kvm_window_->isVisible()) {
            kvm_window_->set_passthrough_enabled(false);
            kvm_window_->close();
        }
        cfg.hid_enabled = false;
        LkvmBridge::instance().update_and_apply_config_async(
            cfg, /*apply_hid=*/true, false, false, [alive, self]() {
                dispatch_to_ui(alive, [self]() {
                    self->hid_status_hold_until_ = {};
                    self->hid_status_clear_on_connect_ = false;
                    self->on_telemetry_tick();
                });
            });
        on_telemetry_tick();
        set_transient_hid_status(QString::fromUtf8("⚪ 正在断开 HID（释放端口）..."), 1500, false);
        return;
    }

    read_hid_form_into_config(cfg);
    if (cfg.hid_backend == lkvm::hid::HidBackendKind::Esp32Serial && baud_combo_ &&
        baud_combo_->currentData().toInt() != cfg.esp32_serial_baud) {
        QSignalBlocker b_baud(baud_combo_);
        select_combo_by_data(baud_combo_, cfg.esp32_serial_baud);
    }
    LkvmBridge::instance().update_and_apply_config_async(
        cfg, /*apply_hid=*/true, false, false, [alive, self]() {
            dispatch_to_ui(alive, [self]() { self->on_telemetry_tick(); });
        });
    on_telemetry_tick();
    set_transient_hid_status(
        cfg.hid_enabled
            ? QString::fromUtf8("⏳ 正在连接 %1 ...").arg(QString::fromUtf8(lkvm::hid::to_string(cfg.hid_backend)))
            : QString::fromUtf8("⚪ Observe 仅观察模式"),
        1500,
        cfg.hid_enabled);
}

void LkvmDock::on_reconnect_hid() {
    if (preview_kvm_ && preview_kvm_->passthrough_enabled()) preview_kvm_->set_passthrough_enabled(false);
    if (kvm_window_ && kvm_window_->passthrough_enabled()) kvm_window_->set_passthrough_enabled(false);

    auto cfg = LkvmBridge::instance().config();
    read_hid_form_into_config(cfg);
    if (cfg.hid_backend == lkvm::hid::HidBackendKind::Esp32Serial && baud_combo_ &&
        baud_combo_->currentData().toInt() != cfg.esp32_serial_baud) {
        QSignalBlocker b_baud(baud_combo_);
        select_combo_by_data(baud_combo_, cfg.esp32_serial_baud);
    }
    set_transient_hid_status(QString::fromUtf8("⏳ 正在重连 HID..."), 1500, cfg.hid_enabled);
    auto alive = alive_;
    LkvmDock* self = this;
    // apply_hid=true already stops the previous device and starts a fresh IHidDevice with the
    // updated settings; do NOT call dev->reconnect() afterward or it triggers a redundant double-probe!
    LkvmBridge::instance().update_and_apply_config_async(
        cfg, /*apply_hid=*/true, false, false, [alive, self]() {
            dispatch_to_ui(alive, [self]() { self->on_telemetry_tick(); });
        });
}

void LkvmDock::on_ping_hid() {
    hid_ping_btn_->setEnabled(false);
    set_transient_hid_status(QString::fromUtf8("⏳ 正在 Ping 硬件..."), 1200, false);
    auto alive = alive_;
    LkvmDock* self = this;
    const bool queued = LkvmBridge::instance().post_async_task([alive, self]() {
        const auto res = LkvmBridge::instance().arbiter()->ping(700);
        dispatch_to_ui(alive, [self, res]() {
            self->hid_ping_btn_->setEnabled(true);
            if (res.ok) {
                self->set_transient_hid_status(
                    QString::fromUtf8("✅ Ping %1ms | USB=%2 | %3")
                        .arg(QString::number(res.rtt_ms, 'f', 1))
                        .arg(res.usb_ready ? "OK" : "OFF")
                        .arg(QString::fromUtf8(res.detail.c_str())),
                    3000,
                    false);
            } else {
                self->set_transient_hid_status(
                    QString::fromUtf8("❌ Ping 失败: %1").arg(QString::fromUtf8(res.error.c_str())),
                    3000,
                    false);
            }
        });
    });
    if (!queued && hid_ping_btn_) hid_ping_btn_->setEnabled(true);
}

void LkvmDock::on_open_diagnostics() {
    if (exiting_.load(std::memory_order_acquire)) return;
    if (diag_dialog_ && (!diag_dialog_->isVisible() || diag_dialog_->is_exiting())) {
        // Previous WA_DeleteOnClose dialog already began teardown; detach before recreating.
        diag_dialog_ = nullptr;
    }
    if (!diag_dialog_) {
        diag_dialog_ = new LkvmDiagnosticsDialog(nullptr);
        diag_dialog_->setAttribute(Qt::WA_DeleteOnClose, true);
    }
    diag_dialog_->show();
    diag_dialog_->raise();
    diag_dialog_->activateWindow();
    diag_dialog_->start_diagnostics();
}

void LkvmDock::on_kvm_primary_action() {
    if (exiting_.load(std::memory_order_acquire)) return;
    const bool use_popup = kvm_popup_chk_ && kvm_popup_chk_->isChecked();
    const auto gate = check_passthrough_gate();

    if (use_popup) {
        if (preview_kvm_ && preview_kvm_->passthrough_enabled()) {
            preview_kvm_->set_passthrough_enabled(false);
        }
        if (kvm_window_ && kvm_window_->isVisible()) {
            kvm_window_->close();
        } else {
            if (!gate.allowed) {
                kvm_safety_status_lbl_->setText(gate.block_reason);
                on_telemetry_tick();
                return;
            }
            if (kvm_window_ && !kvm_window_->isVisible()) {
                // Previous WA_DeleteOnClose window already tore down its obs_display; detach before recreating.
                kvm_window_ = nullptr;
            }
            if (!kvm_window_) {
                kvm_window_ = new KvmControlWindow(nullptr);
                kvm_window_->setAttribute(Qt::WA_DeleteOnClose, true);
                connect(kvm_window_, &KvmControlWindow::passthrough_changed, this, [this](bool) {
                    on_telemetry_tick();
                });
                connect(kvm_window_, &KvmControlWindow::mouse_mode_changed, this, [this](lkvm::hid::HidMouseMode m) {
                    if (kvm_mouse_mode_combo_) {
                        QSignalBlocker b(kvm_mouse_mode_combo_);
                        kvm_mouse_mode_combo_->setCurrentIndex(
                            m == lkvm::hid::HidMouseMode::Relative ? 1 : 0);
                    }
                    if (preview_kvm_) preview_kvm_->sync_mouse_mode_local(m);
                    on_telemetry_tick();
                });
                connect(kvm_window_, &KvmControlWindow::hotkey_changed, this, [this](uint32_t vk) {
                    if (kvm_hotkey_combo_) {
                        QSignalBlocker b(kvm_hotkey_combo_);
                        select_combo_by_data(kvm_hotkey_combo_, static_cast<uint>(vk));
                    }
                    if (preview_kvm_) preview_kvm_->set_toggle_hotkey_vk(vk);
                    on_telemetry_tick();
                });
                connect(kvm_window_, &QObject::destroyed, this, [this]() {
                    if (!exiting_.load(std::memory_order_acquire)) on_telemetry_tick();
                });
            }
            kvm_window_->bind_active_source();
            kvm_window_->show();
            kvm_window_->raise();
            kvm_window_->activateWindow();
        }
        on_telemetry_tick();
        return;
    }

    // Default inline mode: directly toggle KVM passthrough on OBS's main preview canvas!
    if (kvm_window_ && kvm_window_->isVisible()) {
        kvm_window_->close();
    }
    if (preview_kvm_) {
        if (preview_kvm_->passthrough_enabled()) {
            preview_kvm_->set_passthrough_enabled(false);
        } else if (!gate.allowed) {
            kvm_safety_status_lbl_->setText(gate.block_reason);
        } else if (!preview_kvm_->set_passthrough_enabled(true)) {
            const QString reason = preview_kvm_->last_block_reason();
            if (!reason.isEmpty()) {
                kvm_safety_status_lbl_->setText(reason);
            }
        }
    }
    on_telemetry_tick();
}

void LkvmDock::on_kvm_popup_toggled(bool checked) {
    auto cfg = LkvmBridge::instance().config();
    cfg.kvm_popup_window = checked;
    LkvmBridge::instance().update_and_apply_config(cfg, false, false, false);

    if (preview_kvm_) {
        preview_kvm_->set_hotkey_enabled(!checked);
    }
    if (!checked && kvm_window_ && kvm_window_->isVisible()) {
        kvm_window_->close();
    }
    on_telemetry_tick();
}

void LkvmDock::on_kvm_hotkey_changed(int index) {
    if (index < 0) return;
    const uint32_t vk = kvm_hotkey_combo_->itemData(index).toUInt();
    auto cfg = LkvmBridge::instance().config();
    cfg.passthrough_hotkey_vk = vk;
    LkvmBridge::instance().update_and_apply_config(cfg, false, false, false);
    if (preview_kvm_) {
        preview_kvm_->set_toggle_hotkey_vk(vk);
    }
    if (kvm_window_) {
        kvm_window_->sync_toggle_hotkey_vk_local(vk);
    }
}

void LkvmDock::on_kvm_mouse_mode_changed(int index) {
    if (index < 0) return;
    const bool rel = (kvm_mouse_mode_combo_->itemData(index).toString() == "relative");
    const auto mode = rel ? lkvm::hid::HidMouseMode::Relative : lkvm::hid::HidMouseMode::Absolute;
    auto cfg = LkvmBridge::instance().config();
    cfg.default_relative_mouse = rel;
    LkvmBridge::instance().update_and_apply_config(cfg, false, false, false);
    if (auto arb = LkvmBridge::instance().arbiter()) {
        (void)arb->set_mouse_mode(mode, lkvm::hid::ArbiterCaller::Human, true);
    }
    if (preview_kvm_) {
        preview_kvm_->sync_mouse_mode_local(mode);
    }
    if (kvm_window_) {
        kvm_window_->sync_mouse_mode_local(mode);
    }
    on_telemetry_tick();
}

void LkvmDock::on_toggle_gateway() {
    auto cfg = LkvmBridge::instance().config();
    const bool running = LkvmBridge::instance().gateway().status().running;
    cfg.gateway_enabled = !running;
    cfg.gateway_port = gw_port_spin_->value();
    cfg.human_priority = human_prio_chk_->isChecked();
    cfg.gateway_token = gw_token_edit_->text().trimmed().toUtf8().toStdString();
    auto alive = alive_;
    QPointer<LkvmDock> self_ptr(this);
    LkvmBridge::instance().update_and_apply_config_async(
        cfg, false, false, /*apply_gateway=*/true, [alive, self_ptr]() {
            dispatch_to_ui(alive, [self_ptr]() {
                if (self_ptr) self_ptr->on_telemetry_tick();
            });
        });
}

void LkvmDock::on_save_wol() {
    auto cfg = LkvmBridge::instance().config();
    cfg.wol_mac = wol_mac_edit_->text().trimmed().toUtf8().toStdString();
    cfg.wol_broadcast = wol_bcast_edit_->text().trimmed().toUtf8().toStdString();
    cfg.wol_ports = wol_ports_edit_->text().trimmed().toUtf8().toStdString();
    LkvmBridge::instance().update_and_apply_config(cfg, false, false, false);
    wol_status_lbl_->setText(QString::fromUtf8("✅ WOL 配置已保存"));
}

void LkvmDock::on_send_wol() {
    on_save_wol();
    lkvm::wol::WolConfig wcfg{};
    wcfg.mac = wol_mac_edit_->text().trimmed().toUtf8().toStdString();
    wcfg.broadcast = wol_bcast_edit_->text().trimmed().toUtf8().toStdString();
    wcfg.ports = lkvm::wol::parse_wol_ports(wol_ports_edit_->text().trimmed().toUtf8().toStdString());
    if (wol_send_btn_) wol_send_btn_->setEnabled(false);
    wol_status_lbl_->setText(QString::fromUtf8("⏳ 正在发送 WOL..."));

    auto alive = alive_;
    LkvmDock* self = this;
    const bool queued = LkvmBridge::instance().post_async_task([alive, self, wcfg]() {
        const auto res = lkvm::wol::send_wol_packet(wcfg);
        dispatch_to_ui(alive, [self, res]() {
            if (self->wol_send_btn_) self->wol_send_btn_->setEnabled(true);
            if (res.ok) {
                self->wol_status_lbl_->setText(
                    QString::fromUtf8("✅ 已发 %1 (%2 个目标)")
                        .arg(QString::fromUtf8(res.normalized_mac.c_str()))
                        .arg(static_cast<int>(res.targets_sent.size())));
            } else {
                self->wol_status_lbl_->setText(
                    QString::fromUtf8("❌ %1").arg(QString::fromUtf8(res.error.c_str())));
            }
        });
    });
    if (!queued && wol_send_btn_) wol_send_btn_->setEnabled(true);
}

void LkvmDock::sync_toggle_buttons(const LkvmTelemetrySnapshot& t,
                                   const PassthroughGateStatus& gate) {
    const auto cfg = LkvmBridge::instance().config();

    // Card 1: Filter mount (green 挂载 / red 停止) & SHM export (green 开启 / red 停止)
    bool has_filter = t.filter_attached;
    if (!has_filter) {
        if (obs_source_t* flt = LkvmBridge::instance().get_active_filter_ref()) {
            has_filter = true;
            obs_source_release(flt);
        }
    }
    style_toggle_btn(attach_btn_, has_filter, QString::fromUtf8("挂载"), QString::fromUtf8("停止"));
    const bool shm_active = cfg.shm_enabled || t.shm.open;
    style_toggle_btn(shm_toggle_btn_, shm_active, QString::fromUtf8("开启"), QString::fromUtf8("停止"));

    // Card 2: HID backend (green 连接 / red 断开)
    const bool hid_active =
        cfg.hid_enabled && cfg.hid_backend != lkvm::hid::HidBackendKind::ObserveOnly;
    style_toggle_btn(hid_toggle_btn_, hid_active, QString::fromUtf8("连接"), QString::fromUtf8("断开"));

    // Card 3: KVM inline preview passthrough OR standalone popup window (green / red)
    // Hard-gated: requires connected physical HID hardware and no F7 emergency stop!
    const bool use_popup = kvm_popup_chk_ && kvm_popup_chk_->isChecked();
    if (use_popup) {
        const bool win_open = kvm_window_ && kvm_window_->isVisible();
        style_toggle_btn(kvm_toggle_btn_, win_open, QString::fromUtf8("打开窗口"), QString::fromUtf8("关闭窗口"));
        kvm_toggle_btn_->setEnabled(win_open || gate.allowed);
        kvm_toggle_btn_->setToolTip(
            (!win_open && !gate.allowed)
                ? gate.block_reason
                : QString::fromUtf8("打开/关闭独立全屏 KVM 操控窗口"));
    } else {
        const bool preview_on = preview_kvm_ && preview_kvm_->passthrough_enabled();
        style_toggle_btn(kvm_toggle_btn_, preview_on, QString::fromUtf8("开启直通"), QString::fromUtf8("停止直通"));
        kvm_toggle_btn_->setEnabled(preview_on || gate.allowed);
        kvm_toggle_btn_->setToolTip(
            (!preview_on && !gate.allowed)
                ? gate.block_reason
                : QString::fromUtf8("默认直接在 OBS 主预览区直通操控；勾选「独立窗」后改用独立全屏窗口"));
    }
    style_estop_btn(clear_estop_btn_, t.arbiter.emergency_stopped);

    // Card 4: Local Control Gateway (green 启动 / red 停止)
    style_toggle_btn(gw_toggle_btn_, t.gateway.running, QString::fromUtf8("启动"), QString::fromUtf8("停止"));
}

void LkvmDock::on_telemetry_tick() {
    if (exiting_.load(std::memory_order_acquire)) return;
    if (preview_kvm_) {
        preview_kvm_->poll_hotkey_release();
    }
    const auto t = LkvmBridge::instance().telemetry();
    const auto gate = check_passthrough_gate(t.arbiter);
    sync_toggle_buttons(t, gate);

    // Card 1: Source & SHM status (compact single line)
    QString src_part;
    if (t.filter_attached) {
        src_part = QString::fromUtf8("✅ %1 %2x%3@%4")
                       .arg(QString::fromUtf8(t.parent_source_name.c_str()))
                       .arg(t.raw_width).arg(t.raw_height)
                       .arg(QString::number(t.actual_capture_fps, 'f', 0));
    } else {
        src_part = QString::fromUtf8("⚪ 未挂载");
    }

    QString shm_part;
    if (t.shm.open) {
        shm_part = QString::fromUtf8("🟢 SHM #%1 (%2/%3ms)")
                       .arg(t.shm.seq)
                       .arg(QString::number(t.readback_med_ms, 'f', 1))
                       .arg(QString::number(t.shm_convert_med_ms, 'f', 1));
    } else if (t.shm.conflict_pid != 0) {
        shm_part = QString::fromUtf8("⚠ SHM冲突(PID=%1)").arg(t.shm.conflict_pid);
    } else if (!t.shm.last_error.empty()) {
        shm_part = QString::fromUtf8("🔴 SHM:%1").arg(QString::fromUtf8(t.shm.last_error.c_str()));
    } else {
        shm_part = QString::fromUtf8("⚪ SHM关");
    }
    source_shm_status_lbl_->setText(src_part + QString::fromUtf8(" · ") + shm_part);

    // Card 2: HID status (single crisp line without repeating backend dropdown name)
    const auto& hs = t.arbiter.hid_status;
    if (hid_status_clear_on_connect_ && hs.connected) {
        hid_status_hold_until_ = {};
        hid_status_clear_on_connect_ = false;
    }
    if (std::chrono::steady_clock::now() >= hid_status_hold_until_) {
        if (hs.connected) {
            const QString ep = hs.endpoint.empty()
                                   ? QString::fromUtf8(hs.backend_name.c_str())
                                   : QString::fromUtf8(hs.endpoint.c_str());
            const QString tail = !hs.supports_abs_mouse
                                     ? QString::fromUtf8("仅相对")
                                     : QString::fromUtf8("TX %1").arg(hs.tx_frames);
            hid_status_lbl_->setText(
                QString::fromUtf8("🟢 %1 · %2ms · USB%3 · %4")
                    .arg(ep)
                    .arg(hs.last_rtt_ms >= 0.0 ? QString::number(hs.last_rtt_ms, 'f', 1) : "-")
                    .arg(hs.usb_ready ? QString::fromUtf8("正常") : QString::fromUtf8("未连"))
                    .arg(tail));
            hid_status_lbl_->setToolTip(
                QString::fromUtf8("固件: %1 | 相对鼠: %2 | 绝对鼠: %3 | TX: %4")
                    .arg(QString::fromUtf8(hs.firmware_version.empty() ? "-" : hs.firmware_version.c_str()))
                    .arg(hs.supports_rel_mouse ? QString::fromUtf8("支持") : QString::fromUtf8("不支持"))
                    .arg(hs.supports_abs_mouse ? QString::fromUtf8("支持") : QString::fromUtf8("不支持"))
                    .arg(hs.tx_frames));
        } else if (!hs.last_error.empty()) {
            hid_status_lbl_->setText(
                QString::fromUtf8("🔴 %1: %2")
                    .arg(QString::fromUtf8(hs.backend_name.c_str()))
                    .arg(QString::fromUtf8(hs.last_error.c_str())));
            hid_status_lbl_->setToolTip(QString());
        } else {
            hid_status_lbl_->setText(
                QString::fromUtf8("⚪ %1 (%2)")
                    .arg(QString::fromUtf8(hs.backend_name.c_str()))
                    .arg(QString::fromUtf8(hs.endpoint.c_str())));
            hid_status_lbl_->setToolTip(QString());
        }
    }

    // Card 3: KVM inline preview / popup window, ESP32 abs-mouse capability notice & F7 safety
    const bool selected_rel = (t.arbiter.mouse_mode == lkvm::hid::HidMouseMode::Relative);
    if (!t.arbiter.takeover_active) {
        if (kvm_mouse_mode_combo_) {
            const int want_idx = selected_rel ? 1 : 0;
            if (kvm_mouse_mode_combo_->currentIndex() != want_idx) {
                QSignalBlocker b(kvm_mouse_mode_combo_);
                kvm_mouse_mode_combo_->setCurrentIndex(want_idx);
            }
        }
        if (preview_kvm_) {
            preview_kvm_->sync_mouse_mode_local(t.arbiter.mouse_mode);
        }
    }
    const QString abs_item_txt =
        (gate.hid_connected && !hs.supports_abs_mouse)
            ? QString::fromUtf8("绝对(不支持)")
            : QString::fromUtf8("绝对鼠标");
    if (kvm_mouse_mode_combo_ && kvm_mouse_mode_combo_->itemText(0) != abs_item_txt) {
        QSignalBlocker b(kvm_mouse_mode_combo_);
        kvm_mouse_mode_combo_->setItemText(0, abs_item_txt);
    }

    if (abs_warn_bar_ && abs_warn_lbl_) {
        if (!selected_rel && gate.hid_connected && !hs.supports_abs_mouse) {
            const QString fw = QString::fromUtf8(
                hs.firmware_version.empty() ? "当前固件" : hs.firmware_version.c_str());
            abs_warn_lbl_->setText(QString::fromUtf8("⚠ 固件(%1)无绝对鼠，请切相对").arg(fw));
            abs_warn_bar_->setVisible(true);
        } else {
            abs_warn_bar_->setVisible(false);
        }
    }

    const QString mode_zh = selected_rel ? QString::fromUtf8("相对") : QString::fromUtf8("绝对");
    const bool use_popup = kvm_popup_chk_ && kvm_popup_chk_->isChecked();
    if (t.arbiter.emergency_stopped) {
        kvm_safety_status_lbl_->setText(QString::fromUtf8("🔴 F7 急停锁止！请点「解F7急停」恢复"));
    } else if (!gate.hid_connected) {
        kvm_safety_status_lbl_->setText(QString::fromUtf8("⚪ 未连接 HID 硬件 · 连接后方可直通"));
    } else if (preview_kvm_ && preview_kvm_->passthrough_enabled()) {
        if (!selected_rel && !hs.supports_abs_mouse) {
            kvm_safety_status_lbl_->setText(QString::fromUtf8("🟡 预览直通中 · ⚠ 固件无绝对鼠"));
        } else if (!hs.usb_ready) {
            kvm_safety_status_lbl_->setText(QString::fromUtf8("🟡 预览直通中 · ⚠ 目标USB未连"));
        } else {
            kvm_safety_status_lbl_->setText(QString::fromUtf8("🔵 OBS 预览直通中 · 热键/F7 退出"));
        }
    } else if (t.arbiter.human_passthrough) {
        kvm_safety_status_lbl_->setText(QString::fromUtf8("🔵 独立窗直通中 · 热键/F7 退出"));
    } else if (!hs.usb_ready) {
        kvm_safety_status_lbl_->setText(QString::fromUtf8("🟡 HID已连但目标USB未就绪 · %1").arg(mode_zh));
    } else if (use_popup) {
        kvm_safety_status_lbl_->setText(QString::fromUtf8("🟢 独立窗待命 · 鼠标: %1").arg(mode_zh));
    } else {
        kvm_safety_status_lbl_->setText(QString::fromUtf8("🟢 预览区直通待命 · 鼠标: %1").arg(mode_zh));
    }

    // Card 4: Gateway & 3-tier arbiter LED (clean single line, no orphan wrap)
    QString gw_part;
    if (t.gateway.running) {
        QString p2_txt = t.gateway.p2_lease_active
                             ? QString::fromUtf8(" P2:%1ms").arg(t.gateway.p2_ttl_ms)
                             : QString();
        gw_part = QString::fromUtf8("🟢 :%1(客%2/请%3%4)")
                      .arg(t.gateway.port)
                      .arg(t.gateway.tcp_clients)
                      .arg(t.gateway.total_requests)
                      .arg(p2_txt);
    } else if (!t.gateway.last_error.empty()) {
        gw_part = QString::fromUtf8("🔴 网关:%1").arg(QString::fromUtf8(t.gateway.last_error.c_str()));
    } else {
        gw_part = QString::fromUtf8("⚪ 网关停");
    }

    QString owner_led;
    switch (t.arbiter.active_owner) {
        case lkvm::hid::ArbiterOwner::EmergencyStopped:
            owner_led = QString::fromUtf8("🔴 F7急停");
            break;
        case lkvm::hid::ArbiterOwner::HumanPassthrough:
            owner_led = QString::fromUtf8("🔵 P1人工");
            break;
        case lkvm::hid::ArbiterOwner::TakeoverAuto:
            owner_led = QString::fromUtf8("🟠 P2接管");
            break;
        case lkvm::hid::ArbiterOwner::ExternalGateway:
            owner_led = QString::fromUtf8("🟣 P3脚本");
            break;
        case lkvm::hid::ArbiterOwner::Idle:
        default:
            owner_led = QString::fromUtf8("🟢 IDLE");
            break;
    }
    gw_arbiter_status_lbl_->setText(
        QString::fromUtf8("%1 · %2 · 拦%3")
            .arg(gw_part)
            .arg(owner_led)
            .arg(t.arbiter.rejected_gateway_count));

    // Top prominent full-chain health summary strip (fits 1 clean line at ~260px)
    if (top_health_lbl_) {
        const bool shm_ok = t.shm.open && t.filter_attached && t.raw_width > 0;
        const bool hid_ok = hs.connected && hs.kind != lkvm::hid::HidBackendKind::ObserveOnly;
        const bool gw_ok = t.gateway.running;
        QString badge = QString::fromUtf8("🟢");
        if (t.arbiter.emergency_stopped || !hid_ok || !gw_ok) {
            badge = QString::fromUtf8("🔴");
        } else if (!shm_ok || !hs.usb_ready) {
            badge = QString::fromUtf8("🟡");
        }
        top_health_lbl_->setText(
            QString::fromUtf8("%1 SHM%2 · HID%3 · :%4 · %5")
                .arg(badge)
                .arg(shm_ok ? QString::fromUtf8("正常") : QString::fromUtf8("未就绪"))
                .arg(hid_ok ? (hs.usb_ready ? QString::fromUtf8("在线") : QString::fromUtf8("无USB"))
                            : QString::fromUtf8("离线"))
                .arg(gw_ok ? QString::number(t.gateway.port) : QString::fromUtf8("停"))
                .arg(t.arbiter.emergency_stopped
                         ? QString::fromUtf8("急停")
                         : QString::fromUtf8(lkvm::hid::to_string(t.arbiter.active_owner))));
    }
}

void install_lkvm_dock() {
    if (!g_frontend_cb_registered) {
        obs_frontend_add_event_callback(&on_lkvm_frontend_event, nullptr);
        g_frontend_cb_registered = true;
    }
    if (g_lkvm_dock) return;

    auto* dock_widget = new LkvmDock(nullptr);
    if (obs_frontend_add_dock_by_id(kDockId, kDockTitle, dock_widget)) {
        g_lkvm_dock = dock_widget;
        blog(LOG_INFO, "[obs-lkvm] Installed Qt6 Dock '%s' ('%s').", kDockId, kDockTitle);
    } else {
        delete dock_widget;
        blog(LOG_ERROR, "[obs-lkvm] obs_frontend_add_dock_by_id('%s') failed.", kDockId);
    }
}

void teardown_lkvm_dock() {
    LkvmBridge::instance().request_ui_shutdown();
    if (g_lkvm_dock) {
        g_lkvm_dock->prepare_for_exit();
        obs_frontend_remove_dock(kDockId);
        g_lkvm_dock = nullptr;
    }
    if (g_frontend_cb_registered) {
        obs_frontend_remove_event_callback(&on_lkvm_frontend_event, nullptr);
        g_frontend_cb_registered = false;
    }
}

} // namespace obs_lkvm
