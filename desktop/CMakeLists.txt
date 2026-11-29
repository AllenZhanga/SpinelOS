cmake_minimum_required(VERSION 3.20)
project(spinel-shell VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(PkgConfig REQUIRED)
find_package(OpenSSL REQUIRED)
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
pkg_check_modules(XEMBED REQUIRED IMPORTED_TARGET xcb xcb-composite xcb-damage xcb-xfixes xcb-xtest)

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
    src/default_apps.cpp
    src/background_services.cpp
    src/sys/background_settings.cpp
    src/sys/default_apps_settings.cpp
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
    src/windows_runtime.cpp
    src/temp_memory.cpp
    src/theme_manager.cpp
    src/shell/shell_core.cpp
    src/shell/top_bar.cpp
    src/shell/agent_island.cpp
    src/shell/sni_tray.cpp
    src/shell/xembed_tray.cpp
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
    PkgConfig::GTK4
    PkgConfig::GIO_UNIX
    PkgConfig::LAYER_SHELL
    PkgConfig::XEMBED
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
    src/windows_runtime.cpp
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

add_executable(spinel-proxy-route src/spinel_proxy_route.cpp)
target_link_libraries(spinel-proxy-route PRIVATE PkgConfig::GIO_UNIX)
target_compile_options(spinel-proxy-route PRIVATE -Wall -Wextra)
configure_file(systemd/spinel-proxy-route.service.in spinel-proxy-route.service @ONLY)

add_executable(spinel-file-transfer-tests tests/file_transfer_tests.cpp src/file_transfer.cpp src/files_ops.cpp src/common.cpp)
target_link_libraries(spinel-file-transfer-tests PRIVATE PkgConfig::GTK4)
target_include_directories(spinel-file-transfer-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
add_test(NAME spinel_file_transfer COMMAND spinel-file-transfer-tests)
set_tests_properties(spinel_file_transfer PROPERTIES TIMEOUT 30)

add_executable(spinel-path-statistics-tests tests/path_statistics_tests.cpp src/path_statistics.cpp)
target_link_libraries(spinel-path-statistics-tests PRIVATE PkgConfig::GTK4)
target_include_directories(spinel-path-statistics-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
add_test(NAME spinel_path_statistics COMMAND spinel-path-statistics-tests)
set_tests_properties(spinel_path_statistics PROPERTIES TIMEOUT 30)

find_program(GLIB_COMPILE_RESOURCES glib-compile-resources REQUIRED)
set(SHOT_RESOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/resources")
set(SHOT_RESOURCE_SOURCE "${CMAKE_CURRENT_BINARY_DIR}/screenshot-resources.c")
file(GLOB SHOT_RESOURCE_ICONS CONFIGURE_DEPENDS "${SHOT_RESOURCE_DIR}/screenshot/*-symbolic.svg")
add_custom_command(OUTPUT "${SHOT_RESOURCE_SOURCE}"
    COMMAND "${GLIB_COMPILE_RESOURCES}" "${SHOT_RESOURCE_DIR}/screenshot.gresource.xml"
        "--sourcedir=${SHOT_RESOURCE_DIR}" --generate-source "--target=${SHOT_RESOURCE_SOURCE}"
    DEPENDS "${SHOT_RESOURCE_DIR}/screenshot.gresource.xml" "${SHOT_RESOURCE_DIR}/screenshot/LICENSE" ${SHOT_RESOURCE_ICONS}
    VERBATIM)
add_executable(spinel-screenshot-editor
    src/spinel_screenshot_editor.cpp src/screenshot/document.cpp src/common.cpp src/spinel_dialog.cpp
    "${SHOT_RESOURCE_SOURCE}")
target_link_libraries(spinel-screenshot-editor PRIVATE PkgConfig::GTK4 PkgConfig::PANGOCAIRO)
target_compile_options(spinel-screenshot-editor PRIVATE -Wall -Wextra)
add_executable(spinel-screenshot-tests tests/screenshot_tests.cpp src/screenshot/document.cpp)
target_link_libraries(spinel-screenshot-tests PRIVATE PkgConfig::PANGOCAIRO)
target_include_directories(spinel-screenshot-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
add_test(NAME spinel_screenshot_document COMMAND spinel-screenshot-tests)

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
    src/file_transfer.cpp
    src/file_associations.cpp
    src/files_theme.cpp
    src/files_transfer_window.cpp
    src/path_statistics.cpp
    src/files_properties_window.cpp
    src/files_windows_actions.cpp
    src/spinel_dialog.cpp
    src/windows_apps_window.cpp
    src/windows_runtime_window.cpp
    src/linux_pkg_window.cpp
    src/common.cpp
    src/sandbox_manager.cpp
    src/wine_launcher.cpp
    src/windows_runtime.cpp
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

# Build the independent input-method project; the shell only links its small
# control client and does not load the conversion engine.
enable_testing()
set(SPINEL_IME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
set(SPINEL_IME_DESKTOP_TEST_INTEGRATION ON)
set(SPINEL_IME_TEST_GTK4 ON CACHE BOOL "Build GTK4 input integration tests")
set(SPINEL_IME_INSTALL ON)
set(SPINEL_IME_DEFAULT_DICTIONARY ON)
add_subdirectory(../input-method "${CMAKE_CURRENT_BINARY_DIR}/input-method")
add_subdirectory(../app-launch "${CMAKE_CURRENT_BINARY_DIR}/app-launch")

add_executable(spinel-default-apps-probe tests/default_apps_probe.cpp src/default_apps.cpp)
target_include_directories(spinel-default-apps-probe PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(spinel-default-apps-probe PRIVATE PkgConfig::GIO_UNIX)

find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME spinel_ota_release
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ota_release.py"
                --repo "${CMAKE_CURRENT_SOURCE_DIR}/..")
    set_tests_properties(spinel_ota_release PROPERTIES TIMEOUT 60)
    add_test(NAME spinel_screenshot_flow COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_screenshot_flow.py"
        --script "${CMAKE_CURRENT_SOURCE_DIR}/../archiso/airootfs/usr/local/bin/spinel-screenshot")
    add_test(NAME spinel_default_apps COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_default_apps.py"
        --probe "$<TARGET_FILE:spinel-default-apps-probe>" --repo "${CMAKE_CURRENT_SOURCE_DIR}/..")
    set_tests_properties(spinel_default_apps PROPERTIES TIMEOUT 40)
    add_test(NAME spinel_iso_builder_context COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_iso_builder_context.py"
        --repo "${CMAKE_CURRENT_SOURCE_DIR}/..")
    add_test(NAME spinel_installer_account COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_installer_account.py"
        --installer "${CMAKE_CURRENT_SOURCE_DIR}/../archiso/airootfs/usr/local/bin/spinel-install")
    add_test(NAME spinel_source_version
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_source_version.py"
                --script "${CMAKE_CURRENT_SOURCE_DIR}/../scripts/source-version.sh")
endif()
find_program(SPINEL_UNSHARE unshare)
if(Python3_Interpreter_FOUND AND SPINEL_UNSHARE)
    add_test(NAME spinel_proxy_route_integration
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_proxy_route.py"
                --binary $<TARGET_FILE:spinel-proxy-route> --unshare "${SPINEL_UNSHARE}")
    set_tests_properties(spinel_proxy_route_integration PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30)
endif()

configure_file(../archiso/airootfs/usr/local/bin/spinel-wine spinel-wine COPYONLY)
configure_file(../archiso/airootfs/usr/local/bin/spinel-proton spinel-proton COPYONLY)
configure_file(../archiso/airootfs/usr/local/bin/spinel-windows spinel-windows COPYONLY)
if(Python3_Interpreter_FOUND)
    add_test(NAME spinel_windows_runtime COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_windows_runtime.py")
endif()
configure_file(../archiso/airootfs/usr/local/bin/spinel-pkg spinel-pkg COPYONLY)

add_executable(spinel-tests
    tests/spinel_tests.cpp
    tests/test_core.cpp
    tests/test_steam_compat.cpp
    tests/test_background_services.cpp
    tests/test_sys.cpp
    tests/test_sandbox_ai.cpp
    src/files_ops.cpp
    src/file_transfer.cpp
    src/file_associations.cpp
    src/ipc_router.cpp
    src/common.cpp
    src/sandbox_manager.cpp
    src/relay_client.cpp
    src/sandbox_stream_codec.cpp
    src/wine_launcher.cpp
    src/windows_runtime.cpp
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
    PkgConfig::GTK4
    PkgConfig::GIO_UNIX
    OpenSSL::SSL
    OpenSSL::Crypto
    PkgConfig::ZLIB
)

target_compile_options(spinel-tests PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>
)

add_executable(spinel-tray-tests tests/tray_recovery_tests.cpp src/shell/sni_tray.cpp src/common.cpp)
target_include_directories(spinel-tray-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_definitions(spinel-tray-tests PRIVATE SPINEL_HAS_WEBKIT=0)
target_link_libraries(spinel-tray-tests PRIVATE PkgConfig::GTK4)
target_compile_options(spinel-tray-tests PRIVATE -Wall -Wextra)
add_test(NAME spinel_tray_recovery COMMAND spinel-tray-tests)
set_tests_properties(spinel_tray_recovery PROPERTIES TIMEOUT 20 ENVIRONMENT "G_DEBUG=fatal-warnings")

add_executable(spinel-xembed-tests tests/xembed_tray_tests.cpp src/shell/xembed_tray.cpp)
target_include_directories(spinel-xembed-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(spinel-xembed-tests PRIVATE PkgConfig::GTK4 PkgConfig::GIO_UNIX PkgConfig::XEMBED)
target_compile_options(spinel-xembed-tests PRIVATE -Wall -Wextra)
find_program(XVFB_EXECUTABLE Xvfb)
if(Python3_Interpreter_FOUND AND XVFB_EXECUTABLE)
    add_test(NAME spinel_xembed_tray COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_xembed_tray.py" --server "${XVFB_EXECUTABLE}" --binary "$<TARGET_FILE:spinel-xembed-tests>")
    set_tests_properties(spinel_xembed_tray PROPERTIES TIMEOUT 35 ENVIRONMENT "G_DEBUG=fatal-warnings")
endif()

if(Python3_Interpreter_FOUND AND LABWC_EXECUTABLE)
    add_executable(spinel-native-task-tests tests/native_tasks_tests.cpp
        src/files_transfer_window.cpp src/file_transfer.cpp src/files_ops.cpp src/files_theme.cpp
        src/windows_runtime.cpp src/windows_runtime_window.cpp src/wine_launcher.cpp src/spinel_dialog.cpp src/common.cpp)
    target_include_directories(spinel-native-task-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_definitions(spinel-native-task-tests PRIVATE SPINEL_HAS_WEBKIT=0)
    target_link_libraries(spinel-native-task-tests PRIVATE PkgConfig::GTK4 PkgConfig::GIO_UNIX)
    target_compile_options(spinel-native-task-tests PRIVATE -Wall -Wextra)
    add_test(NAME spinel_native_task_lifetimes COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_native_tasks.py"
        --binary "$<TARGET_FILE:spinel-native-task-tests>" --labwc "${LABWC_EXECUTABLE}")
    set_tests_properties(spinel_native_task_lifetimes PROPERTIES TIMEOUT 40 RESOURCE_LOCK spinel_ime_input)
    add_test(NAME spinel_shell_cold_start COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_shell_startup.py"
        --binary "$<TARGET_FILE:spinel-shell>" --labwc "${LABWC_EXECUTABLE}")
    add_test(NAME spinel_shell_css_update COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_shell_startup.py"
        --binary "$<TARGET_FILE:spinel-shell>" --labwc "${LABWC_EXECUTABLE}" --previous-css)
    set_tests_properties(spinel_shell_cold_start spinel_shell_css_update
        PROPERTIES TIMEOUT 35 RESOURCE_LOCK spinel_ime_input)
    add_test(NAME spinel_system_ime_install
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_system_ime.py"
            --repo "${CMAKE_CURRENT_SOURCE_DIR}/.." --build "${CMAKE_CURRENT_BINARY_DIR}" --labwc "${LABWC_EXECUTABLE}")
    set_tests_properties(spinel_system_ime_install PROPERTIES TIMEOUT 30 RESOURCE_LOCK spinel_ime_input)
endif()

add_test(NAME spinel_unit_tests_core COMMAND spinel-tests --suite core)
add_test(NAME spinel_unit_tests_sys COMMAND spinel-tests --suite sys)
add_test(NAME spinel_unit_tests_ai COMMAND spinel-tests --suite ai)

install(TARGETS spinel-shell spinel-webui spinel-terminal spinel-files spinel-screenshot-editor spinel-sandbox spinel-agent-ctl spinel-os-mcp DESTINATION bin)
install(PROGRAMS ../archiso/airootfs/usr/local/bin/spinel-windows ../archiso/airootfs/usr/local/bin/spinel-wine ../archiso/airootfs/usr/local/bin/spinel-proton ../archiso/airootfs/usr/local/bin/spinel-pkg DESTINATION bin)
install(DIRECTORY ui/ DESTINATION share/spinel-shell/ui)
install(FILES ../archiso/airootfs/usr/share/mime/packages/spinel-windows.xml DESTINATION share/mime/packages)
install(FILES
    ../archiso/airootfs/usr/share/applications/org.spinelos.WindowsApps.desktop
    ../archiso/airootfs/usr/share/applications/org.spinelos.WineOpen.desktop
    ../archiso/airootfs/usr/share/applications/org.spinelos.PkgInstall.desktop
    DESTINATION share/applications)
install(FILES ../archiso/airootfs/usr/share/icons/hicolor/scalable/apps/org.spinelos.WindowsApps.svg
    DESTINATION share/icons/hicolor/scalable/apps)

install(TARGETS spinel-proxy-route DESTINATION bin COMPONENT proxy-network)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/spinel-proxy-route.service" DESTINATION lib/systemd/system COMPONENT proxy-network)
install(CODE [[
    if("$ENV{DESTDIR}" STREQUAL "" AND CMAKE_INSTALL_PREFIX STREQUAL "/usr/local" AND EXISTS "/run/systemd/system")
        execute_process(COMMAND systemctl daemon-reload COMMAND_ERROR_IS_FATAL ANY)
        execute_process(COMMAND systemctl enable spinel-proxy-route.service COMMAND_ERROR_IS_FATAL ANY)
        execute_process(COMMAND systemctl restart spinel-proxy-route.service COMMAND_ERROR_IS_FATAL ANY)
    endif()
]] COMPONENT proxy-network)
