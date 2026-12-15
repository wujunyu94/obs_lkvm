# Clean open-source OBS 33.0.3 64-bit native plugin DLL (obs-lkvm.dll)
# Links ONLY lkvm_core, OBS SDK, Qt6 (provided by OBS), and standard Windows system DLLs.
set(QT6_MOC_EXE "${QT6_DIR}/bin/moc.exe")

set(MOC_DOCK_CPP "${CMAKE_CURRENT_BINARY_DIR}/moc_lkvm_dock.cpp")
set(MOC_KVM_CPP "${CMAKE_CURRENT_BINARY_DIR}/moc_kvm_window.cpp")

add_custom_command(
    OUTPUT "${MOC_DOCK_CPP}"
    COMMAND "${QT6_MOC_EXE}"
        "-I${QT6_DIR}/include"
        "-I${QT6_DIR}/include/QtCore"
        "-I${QT6_DIR}/include/QtGui"
        "-I${QT6_DIR}/include/QtWidgets"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/lkvm_dock.hpp"
        -o "${MOC_DOCK_CPP}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/lkvm_dock.hpp"
    COMMENT "Running Qt6 moc on lkvm_dock.hpp"
)

add_custom_command(
    OUTPUT "${MOC_KVM_CPP}"
    COMMAND "${QT6_MOC_EXE}"
        "-I${QT6_DIR}/include"
        "-I${QT6_DIR}/include/QtCore"
        "-I${QT6_DIR}/include/QtGui"
        "-I${QT6_DIR}/include/QtWidgets"
        "${CMAKE_CURRENT_SOURCE_DIR}/src/kvm_window.hpp"
        -o "${MOC_KVM_CPP}"
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/kvm_window.hpp"
    COMMENT "Running Qt6 moc on kvm_window.hpp"
)

add_library(obs_lkvm MODULE
    src/plugin_main.cpp
    src/lkvm_bridge.cpp
    src/lkvm_filter.cpp
    src/lkvm_dock.cpp
    src/kvm_window.cpp
    "${MOC_DOCK_CPP}"
    "${MOC_KVM_CPP}"
    obs-lkvm.def
)

target_include_directories(obs_lkvm
    PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src"
)
target_include_directories(obs_lkvm SYSTEM
    PRIVATE
        "${OBS_LKVM_THIRD_PARTY_DIR}"
        "${OBS_SDK_DIR}/include"
        "${QT6_DIR}/include"
        "${QT6_DIR}/include/QtCore"
        "${QT6_DIR}/include/QtGui"
        "${QT6_DIR}/include/QtWidgets"
)

target_link_libraries(obs_lkvm
    PRIVATE
        lkvm_core
        "${OBS_SDK_DIR}/lib/obs.lib"
        "${OBS_SDK_DIR}/lib/obs-frontend-api.lib"
        "${QT6_DIR}/lib/Qt6Core.lib"
        "${QT6_DIR}/lib/Qt6Gui.lib"
        "${QT6_DIR}/lib/Qt6Widgets.lib"
        shell32.lib
)

set_target_properties(obs_lkvm PROPERTIES
    PREFIX ""
    OUTPUT_NAME "obs-lkvm"
    SUFFIX ".dll"
)

if(MSVC)
    # Enable /EHa ONLY on obs_plugin (NOT lkvm_core) so seh_guard.hpp's __try/__except properly unwinds
    # C++ RAII guards (ObsGraphicsGuard, GsTexRenderGuard, GsStageMapGuard, GsBlendStateGuard, locks)
    # on SEH faults; obs_plugin uses typed catch(const std::exception&) so AVs are never swallowed silently.
    string(REPLACE "/EHsc" "" CMAKE_CXX_FLAGS "${CMAKE_CXX_FLAGS}")
    target_compile_options(obs_lkvm PRIVATE /EHa)
    target_compile_definitions(obs_lkvm PRIVATE $<$<CONFIG:Release>:QT_NO_DEBUG>)
    target_link_options(obs_lkvm PRIVATE
        /GUARD:CF
        /CETCOMPAT
        /DYNAMICBASE
        /HIGHENTROPYVA
        /NXCOMPAT
        /RELEASE
        /Brepro
        /OPT:REF
        /OPT:ICF
        $<$<CONFIG:Release>:/DEBUG:NONE>
        $<$<CONFIG:RelWithDebInfo>:/PDBALTPATH:%_PDB%>
    )
endif()
