#include "lkvm_bridge.hpp"
#include "lkvm_dock.hpp"
#include "lkvm_filter.hpp"
#include "plugin_util.hpp"
#include "seh_guard.hpp"

#include <obs-module.h>

#include <string>

OBS_DECLARE_MODULE()
OBS_MODULE_AUTHOR("OBS LKVM Contributors")

extern "C" {

bool obs_module_load(void) {
    bool loaded = false;
    bool bridge_inited = false;
    obs_lkvm::safe_guard("obs_module_load", [&]() {
        blog(LOG_INFO,
             "[obs-lkvm] Loading OBS LKVM plugin v1.0.2 (OBS API %u.%u.%u)...",
             (LIBOBS_API_VER >> 24) & 0xFF, (LIBOBS_API_VER >> 16) & 0xFF, LIBOBS_API_VER & 0xFFFF);

        const std::string plugin_dir = obs_lkvm::get_plugin_directory_utf8();
        bridge_inited = true;
        obs_lkvm::LkvmBridge::instance().initialize(plugin_dir);

        register_obs_lkvm_filter();
        obs_lkvm::install_lkvm_dock();
        blog(LOG_INFO, "[obs-lkvm] Registered filter '%s' + Dock '%s' + obs_display KVM window.",
             obs_lkvm::kFilterSourceId, obs_lkvm::kDockId);
        loaded = true;
    });
    if (!loaded && bridge_inited) {
        obs_lkvm::safe_guard("obs_module_load_rollback", []() {
            obs_lkvm::teardown_lkvm_dock();
            obs_lkvm::LkvmBridge::instance().shutdown();
        });
    }
    return loaded;
}

void obs_module_unload(void) {
    obs_lkvm::safe_guard("obs_module_unload", [&]() {
        obs_lkvm::teardown_lkvm_dock();
        obs_lkvm::LkvmBridge::instance().shutdown();
        blog(LOG_INFO, "[obs-lkvm] Plugin unloaded cleanly.");
    });
}

const char* obs_module_name(void) {
    return "OBS LKVM";
}

const char* obs_module_description(void) {
    return "Open-source OBS Local KVM plugin: ESP32/CH9329 hardware HID, 3-tier priority arbiter, LocalKVM_Frame_v1 shared memory exporter, 127.0.0.1:24901 control gateway, obs_display KVM window, and Wake-on-LAN.";
}

} // extern "C"
