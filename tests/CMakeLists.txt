add_executable(test_lkvm_core
    test_lkvm_core.cpp
)
target_include_directories(test_lkvm_core SYSTEM PRIVATE "${OBS_LKVM_THIRD_PARTY_DIR}")
target_link_libraries(test_lkvm_core PRIVATE lkvm_core)

add_executable(test_gateway_server
    test_gateway_server.cpp
)
target_include_directories(test_gateway_server SYSTEM PRIVATE "${OBS_LKVM_THIRD_PARTY_DIR}")
target_link_libraries(test_gateway_server PRIVATE lkvm_core)
