cmake_minimum_required(VERSION 3.20)
project(spinel-shell VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(PkgConfig REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(yaml-cpp REQUIRED)
pkg_check_modules(ZLIB REQUIRED IMPORTED_TARGET zlib)
pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4)
pkg_check_modules(GIO_UNIX REQUIRED IMPORTED_TARGET gio-unix-2.0)
pkg_check_modules(WEBKIT6 REQUIRED IMPORTED_TARGET webkitgtk-6.0)
pkg_check_modules(LAYER_SHELL REQUIRED IMPORTED_TARGET gtk4-layer-shell-0)
pkg_check_modules(VTE4 REQUIRED IMPORTED_TARGET vte-2.91-gtk4)
pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
pkg_check_modules(XKBCOMMON REQUIRED IMPORTED_TARGET xkbcommon)
pkg_check_modules(PANGOCAIRO REQUIRED IMPORTED_TARGET pangocairo)
pkg_check_modules(FONTCONFIG REQUIRED IMPORTED_TARGET fontconfig)

find_program(WAYLAND_SCANNER wayland-scanner REQUIRED)

pkg_get_variable(WLR_PROTOCOLS_DATADIR wlr-protocols pkgdatadir)
if(NOT WLR_PROTOCOLS_DATADIR)
    set(WLR_PROTOCOLS_DATADIR "/usr/share/wlr-protocols")
endif()

set(TOPLEVEL_XML "${WLR_PROTOCOLS_DATADIR}/unstable/wlr-foreign-toplevel-management-unstable-v1.xml")
set(TOPLEVEL_HDR "${CMAKE_CURRENT_BINARY_DIR}/wlr-foreign-toplevel-management-unstable-v1-client-protocol.h")
set(TOPLEVEL_SRC "${CMAKE_CURRENT_BINARY_DIR}/wlr-foreign-toplevel-management-unstable-v1-protocol.c")
set(SCREENCOPY_XML "${WLR_PROTOCOLS_DATADIR}/unstable/wlr-screencopy-unstable-v1.xml")
set(SCREENCOPY_HDR "${CMAKE_CURRENT_BINARY_DIR}/wlr-screencopy-unstable-v1-client-protocol.h")
set(SCREENCOPY_SRC "${CMAKE_CURRENT_BINARY_DIR}/wlr-screencopy-unstable-v1-protocol.c")
set(VPOINTER_XML "${WLR_PROTOCOLS_DATADIR}/unstable/wlr-virtual-pointer-unstable-v1.xml")
set(VPOINTER_HDR "${CMAKE_CURRENT_BINARY_DIR}/wlr-virtual-pointer-unstable-v1-client-protocol.h")
set(VPOINTER_SRC "${CMAKE_CURRENT_BINARY_DIR}/wlr-virtual-pointer-unstable-v1-protocol.c")
set(VKEYBOARD_XML "${CMAKE_CURRENT_SOURCE_DIR}/protocols/virtual-keyboard-unstable-v1.xml")
set(VKEYBOARD_HDR "${CMAKE_CURRENT_BINARY_DIR}/virtual-keyboard-unstable-v1-client-protocol.h")
set(VKEYBOARD_SRC "${CMAKE_CURRENT_BINARY_DIR}/virtual-keyboard-unstable-v1-protocol.c")

pkg_get_variable(WAYLAND_PROTOCOLS_DATADIR wayland-protocols pkgdatadir)
if(WAYLAND_PROTOCOLS_DATADIR AND EXISTS "${WAYLAND_PROTOCOLS_DATADIR}/staging/ext-workspace/ext-workspace-v1.xml")
    set(EXT_WORKSPACE_XML "${WAYLAND_PROTOCOLS_DATADIR}/staging/ext-workspace/ext-workspace-v1.xml")
else()
    set(EXT_WORKSPACE_XML "${CMAKE_CURRENT_SOURCE_DIR}/protocols/ext-workspace-v1.xml")
endif()
set(EXT_WORKSPACE_HDR "${CMAKE_CURRENT_BINARY_DIR}/ext-workspace-v1-client-protocol.h")
set(EXT_WORKSPACE_SRC "${CMAKE_CURRENT_BINARY_DIR}/ext-workspace-v1-protocol.c")

add_custom_command(
    OUTPUT "${TOPLEVEL_HDR}"
    COMMAND "${WAYLAND_SCANNER}" client-header "${TOPLEVEL_XML}" "${TOPLEVEL_HDR}"
    DEPENDS "${TOPLEVEL_XML}"
    COMMENT "Generating wlr-foreign-toplevel-management client header"
)

add_custom_command(
    OUTPUT "${TOPLEVEL_SRC}"
    COMMAND "${WAYLAND_SCANNER}" private-code "${TOPLEVEL_XML}" "${TOPLEVEL_SRC}"
    DEPENDS "${TOPLEVEL_XML}"
    COMMENT "Generating wlr-foreign-toplevel-management protocol code"
)

add_custom_command(
    OUTPUT "${EXT_WORKSPACE_HDR}"
    COMMAND "${WAYLAND_SCANNER}" client-header "${EXT_WORKSPACE_XML}" "${EXT_WORKSPACE_HDR}"
    DEPENDS "${EXT_WORKSPACE_XML}"
    COMMENT "Generating ext-workspace-v1 client header"
)

add_custom_command(
    OUTPUT "${EXT_WORKSPACE_SRC}"
    COMMAND "${WAYLAND_SCANNER}" private-code "${EXT_WORKSPACE_XML}" "${EXT_WORKSPACE_SRC}"
    DEPENDS "${EXT_WORKSPACE_XML}"
    COMMENT "Generating ext-workspace-v1 protocol code"
)

add_custom_command(
    OUTPUT "${SCREENCOPY_HDR}" "${SCREENCOPY_SRC}"
    COMMAND "${WAYLAND_SCANNER}" client-header "${SCREENCOPY_XML}" "${SCREENCOPY_HDR}"
    COMMAND "${WAYLAND_SCANNER}" private-code "${SCREENCOPY_XML}" "${SCREENCOPY_SRC}"
    DEPENDS "${SCREENCOPY_XML}"
    COMMENT "Generating Wayland wlr-screencopy protocol client bindings"
)

add_custom_command(
    OUTPUT "${VPOINTER_HDR}" "${VPOINTER_SRC}"
    COMMAND "${WAYLAND_SCANNER}" client-header "${VPOINTER_XML}" "${VPOINTER_HDR}"
    COMMAND "${WAYLAND_SCANNER}" private-code "${VPOINTER_XML}" "${VPOINTER_SRC}"
    DEPENDS "${VPOINTER_XML}"
    COMMENT "Generating Wayland wlr-virtual-pointer protocol client bindings"
)

add_custom_command(
    OUTPUT "${VKEYBOARD_HDR}" "${VKEYBOARD_SRC}"
    COMMAND "${WAYLAND_SCANNER}" client-header "${VKEYBOARD_XML}" "${VKEYBOARD_HDR}"
    COMMAND "${WAYLAND_SCANNER}" private-code "${VKEYBOARD_XML}" "${VKEYBOARD_SRC}"
    DEPENDS "${VKEYBOARD_XML}"
    COMMENT "Generating Wayland zwp-virtual-keyboard protocol client bindings"
)

add_custom_target(spinel_wayland_protos
    DEPENDS "${TOPLEVEL_HDR}" "${TOPLEVEL_SRC}"
            "${EXT_WORKSPACE_HDR}" "${EXT_WORKSPACE_SRC}"
            "${SCREENCOPY_HDR}" "${SCREENCOPY_SRC}"
            "${VPOINTER_HDR}" "${VPOINTER_SRC}"
            "${VKEYBOARD_HDR}" "${VKEYBOARD_SRC}"
)

set_source_files_properties(src/window_tracker.cpp PROPERTIES
    OBJECT_DEPENDS "${TOPLEVEL_HDR};${EXT_WORKSPACE_HDR}"
)
set_source_files_properties(src/shell/sandbox_pip.cpp src/spinel_sandbox_hostd.cpp PROPERTIES
    OBJECT_DEPENDS "${SCREENCOPY_HDR};${VPOINTER_HDR};${VKEYBOARD_HDR}"
)

set(SPINEL_SYS_SOURCES
    src/sys/network.cpp
    src/sys/display_input.cpp
    src/sys/audio_power.cpp
    src/sys/devices.cpp
    src/sys/doctor_logs.cpp
    src/sys/clipboard_notifications.cpp
    src/sys/snapshots_sandbox.cpp
    src/sys/relay_ipc.cpp
)

add_executable(spinel-shell
    src/main.cpp
    src/ipc_router.cpp
    src/common.cpp
    src/sandbox_manager.cpp
    src/relay_client.cpp
    src/sandbox_stream_codec.cpp
    src/steam_library.cpp
    ${SPINEL_SYS_SOURCES}
    src/desktop_apps.cpp
    src/wine_launcher.cpp
    src/temp_memory.cpp
    src/theme_manager.cpp
    src/shell/shell_core.cpp
    src/shell/top_bar.cpp
    src/shell/agent_island.cpp
    src/shell/sni_tray.cpp
    src/shell/desktop_monitors.cpp
    src/shell/dock.cpp
    src/shell/launcher.cpp
    src/shell/shell_css.cpp
    src/shell/overlays.cpp
    src/shell/sandbox_pip.cpp
    src/spinel_dialog.cpp
    src/window_tracker.cpp
    src/ai/json_util.cpp
    src/ai/agent_perms.cpp
    src/ai/agent_tracker.cpp
    src/ai/task_inbox.cpp
    src/ai/os_atomics.cpp
    src/ai/agent_bus_client.cpp
    src/ai/agent_bus.cpp
    "${TOPLEVEL_HDR}"
    "${TOPLEVEL_SRC}"
    "${EXT_WORKSPACE_HDR}"
    "${EXT_WORKSPACE_SRC}"
    "${SCREENCOPY_HDR}"
    "${SCREENCOPY_SRC}"
    "${VPOINTER_HDR}"
    "${VPOINTER_SRC}"
    "${VKEYBOARD_HDR}"
    "${VKEYBOARD_SRC}"
)

add_dependencies(spinel-shell spinel_wayland_protos)

target_compile_definitions(spinel-shell PRIVATE
    SPINEL_HAS_WEBKIT=0
)

target_include_directories(spinel-shell PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_BINARY_DIR}"
)

target_link_libraries(spinel-shell PRIVATE
    spinel-ime-control-client
    yaml-cpp::yaml-cpp
    PkgConfig::GTK4
    PkgConfig::GIO_UNIX
    PkgConfig::LAYER_SHELL
    PkgConfig::WAYLAND_CLIENT
    PkgConfig::XKBCOMMON
    OpenSSL::SSL
    OpenSSL::Crypto
    PkgConfig::ZLIB
)

target_compile_options(spinel-shell PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>
)

add_executable(spinel-webui
    src/main.cpp
    src/ipc_router.cpp
    src/common.cpp
    src/sandbox_manager.cpp
    src/relay_client.cpp
    src/sandbox_stream_codec.cpp
    src/steam_library.cpp
    ${SPINEL_SYS_SOURCES}
    src/installer.cpp
    src/desktop_apps.cpp
    src/wine_launcher.cpp
    src/temp_memory.cpp
    src/app_store.cpp
    src/theme_manager.cpp
    src/spinel_dialog.cpp
    src/ai/json_util.cpp
    src/ai/agent_perms.cpp
    src/ai/agent_tracker.cpp
    src/ai/task_inbox.cpp
    src/ai/os_atomics.cpp
    src/ai/agent_bus_client.cpp
)

target_compile_definitions(spinel-webui PRIVATE
    SPINEL_HAS_WEBKIT=1
)

target_include_directories(spinel-webui PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_link_libraries(spinel-webui PRIVATE
    spinel-ime-control-client
    yaml-cpp::yaml-cpp
    PkgConfig::GTK4
    PkgConfig::GIO_UNIX
    PkgConfig::WEBKIT6
    OpenSSL::SSL
    OpenSSL::Crypto
    PkgConfig::ZLIB
)

target_compile_options(spinel-webui PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>
)

add_executable(spinel-terminal
    src/spinel_terminal.cpp
    src/common.cpp
)

target_link_libraries(spinel-terminal PRIVATE
    PkgConfig::GTK4
    PkgConfig::VTE4
)

target_compile_options(spinel-terminal PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>
)

add_executable(spinel-files
    src/spinel_files.cpp
    src/files_ops.cpp
    src/file_associations.cpp
    src/files_theme.cpp
    src/spinel_dialog.cpp
    src/windows_apps_window.cpp
    src/linux_pkg_window.cpp
    src/common.cpp
    src/sandbox_manager.cpp
    src/wine_launcher.cpp
    src/temp_memory.cpp
)

target_compile_definitions(spinel-files PRIVATE
    SPINEL_HAS_WEBKIT=0
)

target_include_directories(spinel-files PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_link_libraries(spinel-files PRIVATE
    PkgConfig::GTK4
)

target_compile_options(spinel-files PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>
)

add_executable(spinel-sandbox
    src/spinel_sandbox_main.cpp
    src/spinel_sandbox_hostd.cpp
    src/sandbox_manager.cpp
    src/relay_client.cpp
    src/sandbox_stream_codec.cpp
    src/ai/agent_bus_client.cpp
    src/common.cpp
    "${SCREENCOPY_HDR}"
    "${SCREENCOPY_SRC}"
    "${VPOINTER_HDR}"
    "${VPOINTER_SRC}"
    "${VKEYBOARD_HDR}"
    "${VKEYBOARD_SRC}"
)

add_dependencies(spinel-sandbox spinel_wayland_protos)

target_include_directories(spinel-sandbox PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_BINARY_DIR}"
)

target_link_libraries(spinel-sandbox PRIVATE
    PkgConfig::WAYLAND_CLIENT
    PkgConfig::XKBCOMMON
    OpenSSL::SSL
    OpenSSL::Crypto
    PkgConfig::ZLIB
)

target_compile_options(spinel-sandbox PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>
)

add_executable(spinel-agent-ctl
    src/ai/spinel_agent_ctl.cpp
    src/ai/json_util.cpp
    src/ai/agent_perms.cpp
    src/ai/agent_tracker.cpp
    src/ai/task_inbox.cpp
    src/ai/agent_bus_client.cpp
    src/common.cpp
)

target_include_directories(spinel-agent-ctl PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_compile_options(spinel-agent-ctl PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>
)

add_executable(spinel-os-mcp
    src/ai/spinel_os_mcp.cpp
    src/ai/mcp_server.cpp
    src/ai/json_util.cpp
    src/ai/agent_perms.cpp
    src/ai/agent_tracker.cpp
    src/ai/task_inbox.cpp
    src/ai/agent_bus_client.cpp
    src/common.cpp
)

target_include_directories(spinel-os-mcp PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_compile_options(spinel-os-mcp PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>
)

add_library(spinel-ime-core STATIC
    src/ime/preferences.cpp
    src/ime/dictionary.cpp
    src/ime/dictionary_binary.cpp
    src/ime/storage.cpp
    src/ime/user_dictionary.cpp
    src/ime/decoder.cpp
    src/ime/session.cpp
)
target_include_directories(spinel-ime-core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_options(spinel-ime-core PRIVATE -Wall -Wextra)

# Development targets. Production service installation follows the Wayland milestone.
add_executable(spinel-ime-query src/ime/query_main.cpp)
target_link_libraries(spinel-ime-query PRIVATE spinel-ime-core)
target_compile_options(spinel-ime-query PRIVATE -Wall -Wextra)

add_executable(spinel-ime-benchmark tests/ime_benchmark.cpp)
target_link_libraries(spinel-ime-benchmark PRIVATE spinel-ime-core)
target_compile_options(spinel-ime-benchmark PRIVATE -Wall -Wextra)

set(IME_XML "${CMAKE_CURRENT_SOURCE_DIR}/protocols/input-method-unstable-v2.xml")
set(IME_HDR "${CMAKE_CURRENT_BINARY_DIR}/input-method-unstable-v2-client-protocol.h")
set(IME_SRC "${CMAKE_CURRENT_BINARY_DIR}/input-method-unstable-v2-protocol.c")
set(TEXT_INPUT_XML "${WAYLAND_PROTOCOLS_DATADIR}/unstable/text-input/text-input-unstable-v3.xml")
set(TEXT_INPUT_HDR "${CMAKE_CURRENT_BINARY_DIR}/text-input-unstable-v3-client-protocol.h")
set(TEXT_INPUT_SRC "${CMAKE_CURRENT_BINARY_DIR}/text-input-unstable-v3-protocol.c")
add_custom_command(OUTPUT "${IME_HDR}" "${IME_SRC}"
    COMMAND "${WAYLAND_SCANNER}" client-header "${IME_XML}" "${IME_HDR}"
    COMMAND "${WAYLAND_SCANNER}" private-code "${IME_XML}" "${IME_SRC}"
    DEPENDS "${IME_XML}")
add_custom_command(OUTPUT "${TEXT_INPUT_HDR}" "${TEXT_INPUT_SRC}"
    COMMAND "${WAYLAND_SCANNER}" client-header "${TEXT_INPUT_XML}" "${TEXT_INPUT_HDR}"
    COMMAND "${WAYLAND_SCANNER}" private-code "${TEXT_INPUT_XML}" "${TEXT_INPUT_SRC}"
    DEPENDS "${TEXT_INPUT_XML}")

add_library(spinel-ime-renderer STATIC src/ime/candidate_renderer.cpp)
target_include_directories(spinel-ime-renderer PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(spinel-ime-renderer PUBLIC PkgConfig::PANGOCAIRO PkgConfig::FONTCONFIG)
target_compile_options(spinel-ime-renderer PRIVATE -Wall -Wextra)

add_library(spinel-ime-control-client STATIC src/ime/control_client.cpp)
target_include_directories(spinel-ime-control-client PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(spinel-ime-control-client PUBLIC PkgConfig::GIO_UNIX)
target_compile_options(spinel-ime-control-client PRIVATE -Wall -Wextra)

add_executable(spinel-ime src/ime/main.cpp src/ime/wayland_frontend.cpp src/ime/candidate_window.cpp src/ime/control_server.cpp
    "${IME_HDR}" "${IME_SRC}" "${VKEYBOARD_HDR}" "${VKEYBOARD_SRC}" "${TEXT_INPUT_HDR}")
target_include_directories(spinel-ime PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(spinel-ime PRIVATE spinel-ime-core spinel-ime-renderer PkgConfig::WAYLAND_CLIENT PkgConfig::XKBCOMMON PkgConfig::GIO_UNIX)
target_compile_options(spinel-ime PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra>)

add_library(spinel-ime-xim-protocol STATIC src/ime/xim_protocol.cpp)
target_link_libraries(spinel-ime-xim-protocol PUBLIC spinel-ime-core)
target_compile_options(spinel-ime-xim-protocol PRIVATE -Wall -Wextra)
add_executable(spinel-ime-xim-codec-tests tests/test_ime_xim_codec.cpp)
target_link_libraries(spinel-ime-xim-codec-tests PRIVATE spinel-ime-xim-protocol)
target_compile_options(spinel-ime-xim-codec-tests PRIVATE -Wall -Wextra)
option(SPINEL_IME_BUILD_XIM "Build the native XIM frontend (XCB and xkbcommon-x11)" OFF)
if(SPINEL_IME_BUILD_XIM)
    pkg_check_modules(IME_XCB REQUIRED IMPORTED_TARGET xcb xkbcommon-x11 cairo-xcb)
    target_sources(spinel-ime PRIVATE src/ime/xim_frontend.cpp)
    target_link_libraries(spinel-ime PRIVATE spinel-ime-xim-protocol PkgConfig::IME_XCB)
    target_compile_definitions(spinel-ime PRIVATE SPINEL_HAS_XIM=1)
    pkg_check_modules(IME_XLIB REQUIRED IMPORTED_TARGET x11)
    add_executable(spinel-ime-xim-probe tests/ime_xim_probe.cpp)
    target_link_libraries(spinel-ime-xim-probe PRIVATE PkgConfig::IME_XLIB PkgConfig::GIO_UNIX)
    target_compile_options(spinel-ime-xim-probe PRIVATE -Wall -Wextra -Wno-cast-function-type)
    add_executable(spinel-ime-xim-tests tests/test_ime_xim.cpp "${VKEYBOARD_HDR}" "${VKEYBOARD_SRC}" "${VPOINTER_HDR}" "${VPOINTER_SRC}")
    target_include_directories(spinel-ime-xim-tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(spinel-ime-xim-tests PRIVATE spinel-ime-control-client PkgConfig::WAYLAND_CLIENT PkgConfig::XKBCOMMON PkgConfig::IME_XLIB)
    target_compile_options(spinel-ime-xim-tests PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra>)
else()
    target_compile_definitions(spinel-ime PRIVATE SPINEL_HAS_XIM=0)
endif()

set(XDG_SHELL_XML "${WAYLAND_PROTOCOLS_DATADIR}/stable/xdg-shell/xdg-shell.xml")
set(XDG_SHELL_HDR "${CMAKE_CURRENT_BINARY_DIR}/xdg-shell-client-protocol.h")
set(XDG_SHELL_SRC "${CMAKE_CURRENT_BINARY_DIR}/xdg-shell-protocol.c")
add_custom_command(OUTPUT "${XDG_SHELL_HDR}" "${XDG_SHELL_SRC}"
    COMMAND "${WAYLAND_SCANNER}" client-header "${XDG_SHELL_XML}" "${XDG_SHELL_HDR}"
    COMMAND "${WAYLAND_SCANNER}" private-code "${XDG_SHELL_XML}" "${XDG_SHELL_SRC}"
    DEPENDS "${XDG_SHELL_XML}")
add_executable(spinel-ime-wayland-tests tests/test_ime_wayland.cpp
    "${XDG_SHELL_HDR}" "${XDG_SHELL_SRC}" "${TEXT_INPUT_HDR}" "${TEXT_INPUT_SRC}" "${VKEYBOARD_HDR}" "${VKEYBOARD_SRC}"
    "${VPOINTER_HDR}" "${VPOINTER_SRC}")
target_include_directories(spinel-ime-wayland-tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(spinel-ime-wayland-tests PRIVATE spinel-ime-core PkgConfig::WAYLAND_CLIENT PkgConfig::XKBCOMMON PkgConfig::PANGOCAIRO)
target_compile_options(spinel-ime-wayland-tests PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra>)

add_executable(spinel-ime-gtk-probe tests/ime_gtk_probe.cpp)
target_link_libraries(spinel-ime-gtk-probe PRIVATE PkgConfig::GTK4 PkgConfig::GIO_UNIX)
target_compile_options(spinel-ime-gtk-probe PRIVATE -Wall -Wextra)
add_executable(spinel-ime-gtk-tests tests/test_ime_gtk.cpp "${VKEYBOARD_HDR}" "${VKEYBOARD_SRC}" "${VPOINTER_HDR}" "${VPOINTER_SRC}")
target_include_directories(spinel-ime-gtk-tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(spinel-ime-gtk-tests PRIVATE spinel-ime-core PkgConfig::WAYLAND_CLIENT PkgConfig::XKBCOMMON)
target_compile_options(spinel-ime-gtk-tests PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra>)

add_executable(spinel-ime-control-tests tests/test_ime_control.cpp "${VKEYBOARD_HDR}" "${VKEYBOARD_SRC}" "${VPOINTER_HDR}" "${VPOINTER_SRC}")
target_include_directories(spinel-ime-control-tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(spinel-ime-control-tests PRIVATE spinel-ime-control-client PkgConfig::WAYLAND_CLIENT PkgConfig::XKBCOMMON)
target_compile_options(spinel-ime-control-tests PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra>)

add_executable(spinel-ime-electron-tests tests/test_ime_electron.cpp "${VKEYBOARD_HDR}" "${VKEYBOARD_SRC}" "${VPOINTER_HDR}" "${VPOINTER_SRC}")
target_include_directories(spinel-ime-electron-tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_link_libraries(spinel-ime-electron-tests PRIVATE spinel-ime-core spinel-ime-control-client PkgConfig::WAYLAND_CLIENT PkgConfig::XKBCOMMON)
target_compile_options(spinel-ime-electron-tests PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra>)

add_executable(spinel-ime-terminal-tests tests/test_ime_terminal.cpp "${VKEYBOARD_HDR}" "${VKEYBOARD_SRC}" "${VPOINTER_HDR}" "${VPOINTER_SRC}")
target_include_directories(spinel-ime-terminal-tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
target_compile_definitions(spinel-ime-terminal-tests PRIVATE SPINEL_IME_TERMINAL_CHILD="${CMAKE_CURRENT_SOURCE_DIR}/tests/ime_terminal_probe.py")
target_link_libraries(spinel-ime-terminal-tests PRIVATE spinel-ime-core spinel-ime-control-client PkgConfig::WAYLAND_CLIENT PkgConfig::XKBCOMMON)
target_compile_options(spinel-ime-terminal-tests PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra>)

option(SPINEL_IME_TEST_QT6 "Build the optional Qt6 native Wayland editor probe" OFF)
if(SPINEL_IME_TEST_QT6)
    find_package(Qt6 REQUIRED COMPONENTS Widgets Network GuiPrivate)
    add_library(spinel-ime-qt6 MODULE src/ime/qt6_input_context.cpp src/ime/qt6_input_context.json "${TEXT_INPUT_HDR}" "${TEXT_INPUT_SRC}")
    set_target_properties(spinel-ime-qt6 PROPERTIES AUTOMOC ON LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/ime-qt6/platforminputcontexts")
    target_include_directories(spinel-ime-qt6 PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")
    target_link_libraries(spinel-ime-qt6 PRIVATE Qt6::GuiPrivate PkgConfig::WAYLAND_CLIENT)
    target_compile_options(spinel-ime-qt6 PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra>)
    add_executable(spinel-ime-qt-probe tests/ime_qt_probe.cpp)
    target_compile_definitions(spinel-ime-qt-probe PRIVATE SPINEL_IME_QT_PLUGIN_PATH="${CMAKE_CURRENT_BINARY_DIR}/ime-qt6")
    add_dependencies(spinel-ime-qt-probe spinel-ime-qt6)
    target_link_libraries(spinel-ime-qt-probe PRIVATE Qt6::Widgets Qt6::Network)
    target_compile_options(spinel-ime-qt-probe PRIVATE -Wall -Wextra)
    add_executable(spinel-ime-qt-context-tests tests/test_ime_qt_context.cpp)
    target_include_directories(spinel-ime-qt-context-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(spinel-ime-qt-context-tests PRIVATE Qt6::Core)
    target_compile_options(spinel-ime-qt-context-tests PRIVATE -Wall -Wextra)
endif()

option(SPINEL_IME_TEST_GTK3 "Build the optional GTK3 native Wayland editor probe" OFF)
if(SPINEL_IME_TEST_GTK3)
    pkg_check_modules(GTK3 REQUIRED IMPORTED_TARGET gtk+-3.0)
    add_executable(spinel-ime-gtk3-probe tests/ime_gtk_probe.cpp)
    target_link_libraries(spinel-ime-gtk3-probe PRIVATE PkgConfig::GTK3)
    target_compile_options(spinel-ime-gtk3-probe PRIVATE -Wall -Wextra)
endif()
set(SPINEL_IME_ELECTRON_PROBE "" CACHE FILEPATH "Launcher produced by tests/prepare_ime_electron.py")
set(SPINEL_IME_TEST_DICTIONARY "" CACHE FILEPATH "Optional full compiled dictionary for input integration regression")

add_executable(spinel-ime-tests tests/test_ime.cpp)
target_link_libraries(spinel-ime-tests PRIVATE spinel-ime-core)
target_compile_options(spinel-ime-tests PRIVATE -Wall -Wextra)

add_executable(spinel-ime-render-tests tests/test_ime_render.cpp)
target_link_libraries(spinel-ime-render-tests PRIVATE spinel-ime-renderer)
target_compile_options(spinel-ime-render-tests PRIVATE -Wall -Wextra)

enable_testing()
add_test(NAME spinel_unit_tests_ime COMMAND spinel-ime-tests)
add_test(NAME spinel_ime_render COMMAND spinel-ime-render-tests)
add_test(NAME spinel_ime_xim_codec COMMAND spinel-ime-xim-codec-tests)
if(SPINEL_IME_TEST_QT6)
    add_test(NAME spinel_ime_qt_context COMMAND spinel-ime-qt-context-tests)
endif()
find_program(LABWC_EXECUTABLE labwc)
find_package(Python3 QUIET COMPONENTS Interpreter)
if(LABWC_EXECUTABLE AND Python3_Interpreter_FOUND)
    if(SPINEL_IME_BUILD_XIM)
        add_test(NAME spinel_ime_xim COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_ime_wayland.py"
            --labwc "${LABWC_EXECUTABLE}" --service "$<TARGET_FILE:spinel-ime>"
            --client "$<TARGET_FILE:spinel-ime-xim-tests>" --probe "$<TARGET_FILE:spinel-ime-xim-probe>"
            --compiler "$<TARGET_FILE:spinel-ime-query>" --fixture "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/ime_xim_fixture.tsv")
        set_tests_properties(spinel_ime_xim PROPERTIES TIMEOUT 40)
    endif()
    add_test(NAME spinel_ime_wayland COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_ime_wayland.py"
        --labwc "${LABWC_EXECUTABLE}" --service "$<TARGET_FILE:spinel-ime>"
        --client "$<TARGET_FILE:spinel-ime-wayland-tests>" --compiler "$<TARGET_FILE:spinel-ime-query>"
        --fixture "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/ime_wayland_fixture.tsv")
    set_tests_properties(spinel_ime_wayland PROPERTIES TIMEOUT 40)
    add_test(NAME spinel_ime_gtk COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_ime_wayland.py"
        --labwc "${LABWC_EXECUTABLE}" --service "$<TARGET_FILE:spinel-ime>"
        --client "$<TARGET_FILE:spinel-ime-gtk-tests>" --probe "$<TARGET_FILE:spinel-ime-gtk-probe>"
        --compiler "$<TARGET_FILE:spinel-ime-query>"
        --fixture "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/ime_wayland_fixture.tsv")
    set_tests_properties(spinel_ime_gtk PROPERTIES TIMEOUT 40)
    add_test(NAME spinel_ime_control COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_ime_wayland.py"
        --labwc "${LABWC_EXECUTABLE}" --service "$<TARGET_FILE:spinel-ime>"
        --client "$<TARGET_FILE:spinel-ime-control-tests>" --probe "$<TARGET_FILE:spinel-ime-gtk-probe>"
        --system-probe "$<TARGET_FILE:spinel-tests>"
        --compiler "$<TARGET_FILE:spinel-ime-query>" --fixture "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/ime_wayland_fixture.tsv")
    set_tests_properties(spinel_ime_control PROPERTIES TIMEOUT 40)
    add_test(NAME spinel_ime_terminal COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_ime_wayland.py"
        --labwc "${LABWC_EXECUTABLE}" --service "$<TARGET_FILE:spinel-ime>"
        --client "$<TARGET_FILE:spinel-ime-terminal-tests>" --probe "$<TARGET_FILE:spinel-terminal>"
        --compiler "$<TARGET_FILE:spinel-ime-query>" --fixture "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/ime_wayland_fixture.tsv")
    set_tests_properties(spinel_ime_terminal PROPERTIES TIMEOUT 40)
    if(SPINEL_IME_TEST_QT6)
        add_test(NAME spinel_ime_qt6 COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_ime_wayland.py"
            --labwc "${LABWC_EXECUTABLE}" --service "$<TARGET_FILE:spinel-ime>"
            --client "$<TARGET_FILE:spinel-ime-gtk-tests>" --probe "$<TARGET_FILE:spinel-ime-qt-probe>"
            --compiler "$<TARGET_FILE:spinel-ime-query>" --fixture "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/ime_wayland_fixture.tsv")
        set_tests_properties(spinel_ime_qt6 PROPERTIES TIMEOUT 40)
    endif()
    if(SPINEL_IME_TEST_GTK3)
        add_test(NAME spinel_ime_gtk3 COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_ime_wayland.py"
            --labwc "${LABWC_EXECUTABLE}" --service "$<TARGET_FILE:spinel-ime>"
            --client "$<TARGET_FILE:spinel-ime-gtk-tests>" --probe "$<TARGET_FILE:spinel-ime-gtk3-probe>"
            --compiler "$<TARGET_FILE:spinel-ime-query>" --fixture "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/ime_wayland_fixture.tsv")
        set_tests_properties(spinel_ime_gtk3 PROPERTIES TIMEOUT 40)
    endif()
    if(SPINEL_IME_ELECTRON_PROBE)
        add_test(NAME spinel_ime_electron COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_ime_wayland.py"
            --labwc "${LABWC_EXECUTABLE}" --service "$<TARGET_FILE:spinel-ime>"
            --client "$<TARGET_FILE:spinel-ime-electron-tests>" --probe "${SPINEL_IME_ELECTRON_PROBE}"
            --compiler "$<TARGET_FILE:spinel-ime-query>" --fixture "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/ime_wayland_fixture.tsv")
        set_tests_properties(spinel_ime_electron PROPERTIES TIMEOUT 40)
        if(SPINEL_IME_TEST_DICTIONARY)
            if(NOT EXISTS "${SPINEL_IME_TEST_DICTIONARY}")
                message(FATAL_ERROR "SPINEL_IME_TEST_DICTIONARY does not exist")
            endif()
            add_test(NAME spinel_ime_electron_dictionary COMMAND "${Python3_EXECUTABLE}"
                "${CMAKE_CURRENT_SOURCE_DIR}/tests/run_ime_wayland.py"
                --labwc "${LABWC_EXECUTABLE}" --service "$<TARGET_FILE:spinel-ime>"
                --client "$<TARGET_FILE:spinel-ime-electron-tests>" --probe "${SPINEL_IME_ELECTRON_PROBE}"
                --compiler "$<TARGET_FILE:spinel-ime-query>" --fixture "${CMAKE_CURRENT_SOURCE_DIR}/tests/data/ime_wayland_fixture.tsv"
                --dictionary "${SPINEL_IME_TEST_DICTIONARY}")
            set_tests_properties(spinel_ime_electron_dictionary PROPERTIES TIMEOUT 40)
        endif()
    endif()
endif()
configure_file(../archiso/airootfs/usr/local/bin/spinel-wine spinel-wine COPYONLY)
configure_file(../archiso/airootfs/usr/local/bin/spinel-pkg spinel-pkg COPYONLY)

add_executable(spinel-tests
    tests/spinel_tests.cpp
    tests/test_core.cpp
    tests/test_sys.cpp
    tests/test_sandbox_ai.cpp
    src/files_ops.cpp
    src/file_associations.cpp
    src/ipc_router.cpp
    src/common.cpp
    src/sandbox_manager.cpp
    src/relay_client.cpp
    src/sandbox_stream_codec.cpp
    src/wine_launcher.cpp
    src/temp_memory.cpp
    src/theme_manager.cpp
    src/desktop_apps.cpp
    src/steam_library.cpp
    src/spinel_dialog.cpp
    src/shell/sni_tray.cpp
    ${SPINEL_SYS_SOURCES}
    src/ai/json_util.cpp
    src/ai/agent_perms.cpp
    src/ai/agent_tracker.cpp
    src/ai/task_inbox.cpp
    src/ai/os_atomics.cpp
    src/ai/agent_bus_client.cpp
    src/ai/agent_bus.cpp
    src/ai/mcp_server.cpp
)

target_compile_definitions(spinel-tests PRIVATE
    SPINEL_HAS_WEBKIT=0
    SPINEL_TEST_WINE_HELPER_DIR="${CMAKE_CURRENT_BINARY_DIR}"
)

target_include_directories(spinel-tests PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${CMAKE_CURRENT_SOURCE_DIR}/tests"
)

target_link_libraries(spinel-tests PRIVATE
    spinel-ime-control-client
    yaml-cpp::yaml-cpp
    PkgConfig::GTK4
    PkgConfig::GIO_UNIX
    OpenSSL::SSL
    OpenSSL::Crypto
    PkgConfig::ZLIB
)

target_compile_options(spinel-tests PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>
)

add_test(NAME spinel_unit_tests_core COMMAND spinel-tests --suite core)
add_test(NAME spinel_unit_tests_sys COMMAND spinel-tests --suite sys)
add_test(NAME spinel_unit_tests_ai COMMAND spinel-tests --suite ai)

install(TARGETS spinel-shell spinel-webui spinel-terminal spinel-files spinel-sandbox spinel-agent-ctl spinel-os-mcp DESTINATION bin)
install(PROGRAMS ../archiso/airootfs/usr/local/bin/spinel-wine ../archiso/airootfs/usr/local/bin/spinel-pkg DESTINATION bin)
install(DIRECTORY ui/ DESTINATION share/spinel-shell/ui)
install(FILES
    ../archiso/airootfs/usr/share/applications/org.spinelos.WindowsApps.desktop
    ../archiso/airootfs/usr/share/applications/org.spinelos.WineOpen.desktop
    ../archiso/airootfs/usr/share/applications/org.spinelos.PkgInstall.desktop
    DESTINATION share/applications)
install(FILES ../archiso/airootfs/usr/share/icons/hicolor/scalable/apps/org.spinelos.WindowsApps.svg
    DESTINATION share/icons/hicolor/scalable/apps)
