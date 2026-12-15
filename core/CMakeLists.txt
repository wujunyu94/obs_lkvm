# Pure C++20 static core library for OBS LKVM
# ZERO OBS, Qt, OpenCV, DirectML, or ONNX Runtime dependencies.
add_library(lkvm_core STATIC
    src/lkvm/hid/keymap.cpp
    src/lkvm/hid/i_hid_device.cpp
    src/lkvm/hid/esp32_hid_device.cpp
    src/lkvm/hid/ch9329_hid_device.cpp
    src/lkvm/hid/hid_arbiter.cpp
    src/lkvm/shm/frame_shm_writer.cpp
    src/lkvm/gateway/control_gateway.cpp
    src/lkvm/wol/wol_sender.cpp
)

target_include_directories(lkvm_core
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
    PRIVATE
        "${OBS_LKVM_THIRD_PARTY_DIR}"
)

target_link_libraries(lkvm_core
    PUBLIC
        ws2_32.lib
        iphlpapi.lib
        setupapi.lib
        user32.lib
        advapi32.lib
)

set_target_properties(lkvm_core PROPERTIES
    OUTPUT_NAME "lkvm_core"
)
