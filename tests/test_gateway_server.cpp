#include "lkvm/gateway/control_gateway.hpp"
#include "lkvm/hid/hid_arbiter.hpp"
#include "lkvm/shm/frame_shm_writer.hpp"

#include <atomic>
#include <cstdint>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace {

class RecordingHidDevice final : public lkvm::hid::IHidDevice {
public:
    mutable std::mutex mu;
    std::atomic<uint64_t> tx_count{0};
    std::atomic<uint64_t> abs_count{0};
    std::atomic<uint64_t> release_count{0};
    lkvm::hid::HidMouseMode mode = lkvm::hid::HidMouseMode::Absolute;

    lkvm::hid::HidBackendKind kind() const noexcept override { return lkvm::hid::HidBackendKind::Esp32Udp; }
    bool start() override { return true; }
    void stop() override {}
    void reconnect() override {}
    bool connected() const noexcept override { return true; }
    lkvm::hid::HidStatusSnapshot status() const override {
        std::lock_guard<std::mutex> lk(mu);
        lkvm::hid::HidStatusSnapshot s{};
        s.kind = kind();
        s.connected = true;
        s.usb_ready = true;
        s.mouse_mode = mode;
        s.backend_name = "esp32_udp";
        s.endpoint = "127.0.0.1:24800";
        s.last_rtt_ms = 0.8;
        s.tx_frames = tx_count.load();
        return s;
    }
    bool send_key(uint8_t, bool) override { ++tx_count; return true; }
    bool send_mouse_button(uint8_t, bool) override { ++tx_count; return true; }
    bool send_mouse_abs(int16_t, int16_t) override { ++tx_count; ++abs_count; return true; }
    bool send_mouse_rel(int16_t, int16_t) override { ++tx_count; return true; }
    bool send_mouse_wheel(int8_t, int8_t) override { ++tx_count; return true; }
    bool release_all() override { ++tx_count; ++release_count; return true; }
    bool set_mouse_mode(lkvm::hid::HidMouseMode m) override {
        std::lock_guard<std::mutex> lk(mu);
        mode = m;
        ++tx_count;
        return true;
    }
    lkvm::hid::HidPingResult ping(int) override {
        return {.ok = true, .rtt_ms = 0.8, .usb_ready = true, .detail = "mock-esp32"};
    }
};

} // namespace

int main(int argc, char** argv) {
    std::string shm_name = lkvm::shm::kDefaultShmName;
    int gw_port = lkvm::gateway::kDefaultGatewayPort;
    bool check_conflict_only = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--shm" && i + 1 < argc) shm_name = argv[++i];
        else if (arg == "--port" && i + 1 < argc) gw_port = std::stoi(argv[++i]);
        else if (arg == "--check-shm-conflict") check_conflict_only = true;
    }

    if (check_conflict_only) {
        lkvm::shm::FrameShmWriter probe;
        std::string err;
        if (probe.open(shm_name, &err)) {
            probe.close();
            std::cout << "NO_CONFLICT\n";
            return 0;
        }
        std::cout << "CONFLICT_DETECTED pid=" << probe.status().conflict_pid << " err=" << err << "\n";
        return 2;
    }

    auto dev = std::make_shared<RecordingHidDevice>();
    auto arbiter = std::make_shared<lkvm::hid::HidArbiter>();
    arbiter->set_device(dev);

    lkvm::shm::FrameShmWriter shm;
    std::string shm_err;
    if (!shm.open(shm_name, &shm_err)) {
        std::cerr << "SHM_OPEN_FAILED: " << shm_err << "\n";
        return 1;
    }

    constexpr uint32_t W = 320;
    constexpr uint32_t H = 180;
    constexpr uint32_t STRIDE = W * 4 + 32; // Non-trivial stride to test BGRA->BGR24 row padding
    std::vector<uint8_t> bgra(static_cast<size_t>(STRIDE) * H, 0xCC);
    auto fill_and_publish = [&](uint32_t salt) {
        for (uint32_t y = 0; y < H; ++y) {
            uint8_t* row = bgra.data() + static_cast<size_t>(y) * STRIDE;
            for (uint32_t x = 0; x < W; ++x) {
                row[x * 4 + 0] = static_cast<uint8_t>((x * 3 + salt) & 0xFFu); // B
                row[x * 4 + 1] = static_cast<uint8_t>((y * 5 + 17) & 0xFFu);   // G
                row[x * 4 + 2] = static_cast<uint8_t>(((x + y) * 7) & 0xFFu);  // R
                row[x * 4 + 3] = 0xFFu;                                        // A
            }
        }
        shm.publish_bgra(bgra.data(), W, H, STRIDE);
    };
    fill_and_publish(1);

    lkvm::gateway::LocalControlGateway gw(arbiter);
    gw.set_status_provider([&]() {
        const auto as = arbiter->snapshot();
        const auto ss = shm.status();
        lkvm::gateway::GatewayExternalStatus st{};
        st.passthrough = as.human_passthrough;
        st.mouse_mode = lkvm::hid::to_string(as.mouse_mode);
        st.frame_width = static_cast<int>(W);
        st.frame_height = static_cast<int>(H);
        st.shm_name = ss.name;
        st.shm_open = ss.open;
        st.shm_seq = ss.seq;
        st.takeover_active = as.takeover_active;
        st.emergency_stopped = as.emergency_stopped;
        st.arbiter_owner = lkvm::hid::to_string(as.active_owner);
        return st;
    });

    lkvm::gateway::GatewayConfig gcfg{};
    gcfg.host = "127.0.0.1";
    gcfg.port = gw_port;
    gcfg.human_priority = true;
    std::string gw_err;
    if (!gw.start(gcfg, &gw_err)) {
        std::cerr << "GATEWAY_START_FAILED: " << gw_err << "\n";
        shm.close();
        return 1;
    }

    std::cout << "READY shm=" << shm_name << " port=" << gw_port << " seq=" << shm.status().seq << std::endl;

    std::string cmd;
    while (std::getline(std::cin, cmd)) {
        if (cmd == "frame2") {
            fill_and_publish(2);
            std::cout << "OK seq=" << shm.status().seq << std::endl;
        } else if (cmd == "human on") {
            arbiter->set_human_passthrough(true);
            std::cout << "OK human=on" << std::endl;
        } else if (cmd == "human off") {
            arbiter->set_human_passthrough(false);
            std::cout << "OK human=off" << std::endl;
        } else if (cmd == "estop on") {
            arbiter->trigger_emergency_stop("F7");
            std::cout << "OK estop=on" << std::endl;
        } else if (cmd == "estop off") {
            arbiter->clear_emergency_stop();
            std::cout << "OK estop=off" << std::endl;
        } else if (cmd == "mode rel") {
            (void)arbiter->set_mouse_mode(lkvm::hid::HidMouseMode::Relative, lkvm::hid::ArbiterCaller::Human, true);
            std::cout << "OK mode=relative" << std::endl;
        } else if (cmd == "mode abs") {
            (void)arbiter->set_mouse_mode(lkvm::hid::HidMouseMode::Absolute, lkvm::hid::ArbiterCaller::Human, true);
            std::cout << "OK mode=absolute" << std::endl;
        } else if (cmd == "stats") {
            const auto as = arbiter->snapshot();
            std::cout << "STATS mode=" << lkvm::hid::to_string(as.mouse_mode)
                      << " owner=" << lkvm::hid::to_string(as.active_owner)
                      << " takeover=" << (as.takeover_active ? 1 : 0)
                      << " abs=" << dev->abs_count.load()
                      << " rel_all=" << dev->release_count.load()
                      << " rej=" << as.rejected_gateway_count << std::endl;
        } else if (cmd == "quit") {
            break;
        }
    }

    gw.stop();
    shm.close();
    std::cout << "CLEAN_EXIT" << std::endl;
    return 0;
}
