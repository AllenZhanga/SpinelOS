cmake_minimum_required(VERSION 3.20)
project(spinel-shell VERSION 0.1.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(CTest)
foreach(component SHELL WEBUI FILES TERMINAL SCREENSHOT SANDBOX AGENT_TOOLS PROXY_ROUTE IME APP_LAUNCH)
    option(SPINEL_BUILD_${component} "Build the ${component} component" ON)
endforeach()
if(BUILD_TESTING)
    foreach(component SHELL WEBUI FILES TERMINAL SCREENSHOT SANDBOX AGENT_TOOLS PROXY_ROUTE IME APP_LAUNCH)
        if(NOT SPINEL_BUILD_${component})
            message(FATAL_ERROR "The desktop integration suite requires all components; use BUILD_TESTING=OFF for component builds")
        endif()
    endforeach()
endif()
find_package(PkgConfig REQUIRED)
pkg_check_modules(GIO_UNIX REQUIRED IMPORTED_TARGET gio-unix-2.0)
if(SPINEL_BUILD_SHELL OR SPINEL_BUILD_WEBUI OR SPINEL_BUILD_FILES OR SPINEL_BUILD_TERMINAL OR SPINEL_BUILD_SCREENSHOT OR BUILD_TESTING)
    pkg_check_modules(GTK4 REQUIRED IMPORTED_TARGET gtk4)
endif()
if(SPINEL_BUILD_WEBUI)
    pkg_check_modules(WEBKIT6 REQUIRED IMPORTED_TARGET webkitgtk-6.0)
endif()
if(SPINEL_BUILD_SHELL OR SPINEL_BUILD_SCREENSHOT)
    pkg_check_modules(LAYER_SHELL REQUIRED IMPORTED_TARGET gtk4-layer-shell-0)
endif()
if(SPINEL_BUILD_SHELL)
    pkg_check_modules(XEMBED REQUIRED IMPORTED_TARGET xcb xcb-composite xcb-damage xcb-xfixes xcb-xtest)
endif()
if(SPINEL_BUILD_TERMINAL)
    pkg_check_modules(VTE4 REQUIRED IMPORTED_TARGET vte-2.91-gtk4)
endif()
if(SPINEL_BUILD_SHELL OR SPINEL_BUILD_WEBUI OR SPINEL_BUILD_SANDBOX OR BUILD_TESTING)
    find_package(OpenSSL REQUIRED)
    pkg_check_modules(ZLIB REQUIRED IMPORTED_TARGET zlib)
    pkg_check_modules(TURBOJPEG REQUIRED IMPORTED_TARGET libturbojpeg)
endif()
if(SPINEL_BUILD_SHELL OR SPINEL_BUILD_WEBUI OR SPINEL_BUILD_SCREENSHOT OR SPINEL_BUILD_TERMINAL OR SPINEL_BUILD_AGENT_TOOLS OR BUILD_TESTING)
    find_package(CURL REQUIRED)
endif()
if(SPINEL_BUILD_SHELL OR SPINEL_BUILD_SANDBOX)
    pkg_check_modules(WAYLAND_CLIENT REQUIRED IMPORTED_TARGET wayland-client)
    pkg_check_modules(XKBCOMMON REQUIRED IMPORTED_TARGET xkbcommon)
endif()
if(SPINEL_BUILD_SCREENSHOT OR BUILD_TESTING)
    pkg_check_modules(PANGOCAIRO REQUIRED IMPORTED_TARGET pangocairo)
endif()
add_library(spinel-common STATIC EXCLUDE_FROM_ALL src/common.cpp)
target_include_directories(spinel-common PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
add_library(spinel-process-task STATIC EXCLUDE_FROM_ALL src/process_task.cpp)
target_include_directories(spinel-process-task PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(spinel-process-task PUBLIC PkgConfig::GIO_UNIX)
add_library(spinel-app-management STATIC EXCLUDE_FROM_ALL src/app_management.cpp)
target_include_directories(spinel-app-management PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_options(spinel-app-management PRIVATE -Wall -Wextra)
add_library(spinel-store-task STATIC EXCLUDE_FROM_ALL src/store_task.cpp)
target_link_libraries(spinel-store-task PUBLIC spinel-process-task)
add_library(spinel-windows-runtime STATIC EXCLUDE_FROM_ALL src/windows_runtime.cpp)
target_link_libraries(spinel-windows-runtime PUBLIC spinel-process-task spinel-common)
add_library(spinel-files-core STATIC EXCLUDE_FROM_ALL src/files_ops.cpp src/file_transfer.cpp src/path_statistics.cpp src/files_directory_model.cpp)
target_include_directories(spinel-files-core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(spinel-files-core PUBLIC PkgConfig::GIO_UNIX spinel-common)
foreach(target spinel-common spinel-process-task spinel-store-task spinel-windows-runtime spinel-files-core)
    target_compile_options(${target} PRIVATE -Wall -Wextra)
endforeach()
if(TARGET PkgConfig::GTK4)
    add_library(spinel-icon-resolver STATIC EXCLUDE_FROM_ALL src/icon_resolver.cpp)
    target_include_directories(spinel-icon-resolver PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_link_libraries(spinel-icon-resolver PUBLIC spinel-common PkgConfig::GTK4 PkgConfig::GIO_UNIX)
    target_compile_options(spinel-icon-resolver PRIVATE -Wall -Wextra -O2)
endif()

add_library(spinel-ai-core STATIC EXCLUDE_FROM_ALL
    src/ai/json_util.cpp
    src/ai/agent_perms.cpp
    src/ai/agent_tracker.cpp
    src/ai/task_inbox.cpp
    src/ai/surface_spec.cpp
    src/ai/agent_bus_client.cpp
)
target_include_directories(spinel-ai-core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(spinel-ai-core PUBLIC spinel-common)
target_compile_options(spinel-ai-core PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>)

if(SPINEL_BUILD_SHELL OR SPINEL_BUILD_WEBUI OR SPINEL_BUILD_SCREENSHOT OR SPINEL_BUILD_TERMINAL OR SPINEL_BUILD_AGENT_TOOLS OR BUILD_TESTING)
add_library(spinel-ai-http STATIC EXCLUDE_FROM_ALL
    src/ai/llm_http.cpp
)
target_link_libraries(spinel-ai-http PUBLIC spinel-ai-core CURL::libcurl)
target_compile_options(spinel-ai-http PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>)
endif()

if(SPINEL_BUILD_SHELL OR SPINEL_BUILD_SANDBOX)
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

endif()

set(SPINEL_SYS_SOURCES
    src/default_apps.cpp
    src/background_services.cpp
    src/net_traffic.cpp
    src/sys/background_settings.cpp
    src/sys/default_apps_settings.cpp
    src/sys/network.cpp
    src/sys/display_input.cpp
    src/sys/ime_dict_manager.cpp
    src/sys/audio_power.cpp
    src/sys/devices.cpp
    src/sys/doctor_logs.cpp
    src/sys/doctor_report.cpp
    src/sys/clipboard_notifications.cpp
    src/sys/night_light.cpp
    src/sys/mpris.cpp
    src/sys/locale_time.cpp
    src/sys/snapshots_sandbox.cpp
    src/sys/relay_ipc.cpp
)

if(SPINEL_BUILD_SHELL)
add_executable(spinel-shell
    src/main.cpp
    src/ipc_router.cpp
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
    src/shell/dual_boot.cpp
    src/shell/agent_island.cpp
    src/shell/sni_tray.cpp
    src/shell/xembed_tray.cpp
    src/shell/desktop_monitors.cpp
    src/shell/clipboard_overlay.cpp
    src/shell/quick_ai.cpp
    src/shell/dock.cpp
    src/shell/launcher.cpp
    src/shell/launcher_tools.cpp
    src/shell/shell_css.cpp
    src/shell/overlays.cpp
    src/shell/sandbox_pip.cpp
    src/spinel_dialog.cpp
    src/window_tracker.cpp
    src/ai/os_atomics.cpp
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
    spinel-ai-http
    PkgConfig::GTK4
    PkgConfig::GIO_UNIX
    PkgConfig::LAYER_SHELL
    PkgConfig::XEMBED
    PkgConfig::WAYLAND_CLIENT
    PkgConfig::XKBCOMMON
    OpenSSL::SSL
    OpenSSL::Crypto
    PkgConfig::ZLIB
    PkgConfig::TURBOJPEG
)

target_compile_options(spinel-shell PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>
)

add_executable(spinel-greeter
    src/spinel_greeter.cpp
    src/greeter_ipc.cpp
)

target_include_directories(spinel-greeter PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_link_libraries(spinel-greeter PRIVATE
    spinel-common
    spinel-ai-core
    spinel-process-task
    PkgConfig::GTK4
    PkgConfig::GIO_UNIX
    PkgConfig::LAYER_SHELL
)

target_compile_options(spinel-greeter PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>
)

endif()

if(SPINEL_BUILD_WEBUI)
add_executable(spinel-webui
    src/main.cpp
    src/ipc_router.cpp
    src/sandbox_manager.cpp
    src/relay_client.cpp
    src/sandbox_stream_codec.cpp
    src/steam_library.cpp
    ${SPINEL_SYS_SOURCES}
    src/installer.cpp
    src/phone_drop.cpp
    src/desktop_apps.cpp
    src/wine_launcher.cpp
    src/temp_memory.cpp
    src/app_store.cpp
    src/theme_manager.cpp
    src/spinel_dialog.cpp
    src/ai/os_atomics.cpp
)

target_compile_definitions(spinel-webui PRIVATE
    SPINEL_HAS_WEBKIT=1
)

target_include_directories(spinel-webui PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_link_libraries(spinel-webui PRIVATE
    spinel-ime-control-client
    spinel-ai-http
    PkgConfig::GTK4
    PkgConfig::GIO_UNIX
    PkgConfig::WEBKIT6
    OpenSSL::SSL
    OpenSSL::Crypto
    CURL::libcurl
    PkgConfig::ZLIB
    PkgConfig::TURBOJPEG
)

target_compile_options(spinel-webui PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>
)

endif()

if(SPINEL_BUILD_PROXY_ROUTE)
add_executable(spinel-proxy-route src/spinel_proxy_route.cpp)
target_link_libraries(spinel-proxy-route PRIVATE PkgConfig::GIO_UNIX)
target_compile_options(spinel-proxy-route PRIVATE -Wall -Wextra)
configure_file(systemd/spinel-proxy-route.service.in spinel-proxy-route.service @ONLY)

endif()

if(SPINEL_BUILD_SCREENSHOT)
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
    src/spinel_screenshot_editor.cpp src/screenshot/document.cpp src/screenshot/selection.cpp src/screenshot/ocr.cpp src/screenshot/pin.cpp src/spinel_dialog.cpp
    "${SHOT_RESOURCE_SOURCE}")
target_link_libraries(spinel-screenshot-editor PRIVATE spinel-ai-http PkgConfig::GTK4 PkgConfig::PANGOCAIRO PkgConfig::LAYER_SHELL)
target_compile_options(spinel-screenshot-editor PRIVATE -Wall -Wextra)
endif()

if(SPINEL_BUILD_TERMINAL)
add_executable(spinel-terminal
    src/spinel_terminal.cpp
    src/spinel_dialog.cpp
)

target_link_libraries(spinel-terminal PRIVATE
    spinel-ai-http
    PkgConfig::GTK4
    PkgConfig::VTE4
)

target_compile_options(spinel-terminal PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>
)

endif()

if(SPINEL_BUILD_FILES)
add_executable(spinel-files
    src/spinel_files.cpp
    src/file_associations.cpp
    src/files_app_registry.cpp
    src/files_appimage.cpp
    src/files_appimage_dialog.cpp
    src/files_clipboard.cpp
    src/files_network.cpp
    src/files_network_dialog.cpp
    src/files_open_with.cpp
    src/files_quick_look.cpp
    src/files_theme.cpp
    src/files_transfer_window.cpp
    src/files_properties_window.cpp
    src/files_windows_actions.cpp
    src/spinel_dialog.cpp
    src/windows_apps_window.cpp
    src/windows_runtime_window.cpp
    src/linux_pkg_window.cpp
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

endif()

if(SPINEL_BUILD_SANDBOX)
add_executable(spinel-sandbox
    src/spinel_sandbox_main.cpp
    src/spinel_sandbox_hostd.cpp
    src/sandbox_manager.cpp
    src/relay_client.cpp
    src/sandbox_stream_codec.cpp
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
    spinel-ai-core
    PkgConfig::WAYLAND_CLIENT
    PkgConfig::XKBCOMMON
    OpenSSL::SSL
    OpenSSL::Crypto
    PkgConfig::ZLIB
    PkgConfig::TURBOJPEG
)

target_compile_options(spinel-sandbox PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>
)

endif()

if(SPINEL_BUILD_AGENT_TOOLS)
add_executable(spinel-agent-ctl
    src/ai/spinel_agent_ctl.cpp
)

target_include_directories(spinel-agent-ctl PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_link_libraries(spinel-agent-ctl PRIVATE spinel-ai-http)

target_compile_options(spinel-agent-ctl PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>
)

add_executable(spinel-os-mcp
    src/ai/spinel_os_mcp.cpp
    src/ai/mcp_server.cpp
)

target_include_directories(spinel-os-mcp PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
)

target_link_libraries(spinel-os-mcp PRIVATE spinel-ai-core)

target_compile_options(spinel-os-mcp PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>
)

endif()

# Build the independent input-method project; the shell only links its small
# control client and does not load the conversion engine.
set(SPINEL_IME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}")
set(SPINEL_IME_DESKTOP_TEST_INTEGRATION ON)
set(SPINEL_IME_BUILD_TESTS ${BUILD_TESTING})
set(SPINEL_IME_TEST_GTK4 ${BUILD_TESTING} CACHE BOOL "Build GTK4 input integration tests")
set(SPINEL_IME_INSTALL ON)
set(SPINEL_IME_DEFAULT_DICTIONARY ON)
set(SPINEL_IME_BUILD_XIM ON)
if((SPINEL_BUILD_SHELL OR SPINEL_BUILD_WEBUI) AND NOT SPINEL_BUILD_IME)
    message(FATAL_ERROR "Shell/WebUI require the IME control component; enable SPINEL_BUILD_IME")
endif()
if(SPINEL_BUILD_IME)
    add_subdirectory(../input-method "${CMAKE_CURRENT_BINARY_DIR}/input-method")
endif()
if(SPINEL_BUILD_APP_LAUNCH)
    add_subdirectory(../app-launch "${CMAKE_CURRENT_BINARY_DIR}/app-launch")
endif()

if(TARGET spinel-webui)
    target_link_libraries(spinel-webui PRIVATE spinel-store-task)
endif()

if(BUILD_TESTING)
    include(cmake/Tests.cmake)
endif()

foreach(target spinel-shell spinel-webui spinel-files spinel-tests)
    if(TARGET ${target})
        target_link_libraries(${target} PRIVATE spinel-app-management)
    endif()
endforeach()

foreach(target spinel-shell spinel-webui spinel-files spinel-tests spinel-native-task-tests)
    if(TARGET ${target})
        target_link_libraries(${target} PRIVATE spinel-windows-runtime)
    endif()
endforeach()
foreach(target spinel-shell spinel-webui spinel-files spinel-tests spinel-tray-tests spinel-native-task-tests)
    if(TARGET ${target} AND TARGET spinel-icon-resolver)
        target_link_libraries(${target} PRIVATE spinel-icon-resolver)
    endif()
endforeach()
foreach(target spinel-files spinel-tests spinel-native-task-tests spinel-file-transfer-tests spinel-path-statistics-tests)
    if(TARGET ${target})
        target_link_libraries(${target} PRIVATE spinel-files-core)
    endif()
endforeach()
foreach(target spinel-shell spinel-webui spinel-files spinel-terminal spinel-screenshot-editor spinel-sandbox spinel-agent-ctl spinel-os-mcp spinel-tests spinel-tray-tests spinel-file-transfer-tests spinel-native-task-tests)
    if(TARGET ${target})
        target_link_libraries(${target} PRIVATE spinel-common)
    endif()
endforeach()

foreach(target spinel-shell spinel-greeter spinel-webui spinel-terminal spinel-files spinel-screenshot-editor spinel-sandbox spinel-agent-ctl spinel-os-mcp)
    if(TARGET ${target})
        install(TARGETS ${target} DESTINATION bin)
    endif()
endforeach()
install(PROGRAMS ../archiso/airootfs/usr/local/bin/spinel-login-setup ../archiso/airootfs/usr/local/bin/spinel-windows ../archiso/airootfs/usr/local/bin/spinel-wine ../archiso/airootfs/usr/local/bin/spinel-proton ../archiso/airootfs/usr/local/bin/spinel-pkg DESTINATION bin)
if(SPINEL_BUILD_WEBUI)
    install(DIRECTORY ui/ DESTINATION share/spinel-shell/ui)
    install(DIRECTORY skills/ DESTINATION share/spinel-shell/skills)
endif()
install(FILES ../archiso/airootfs/usr/share/mime/packages/spinel-windows.xml DESTINATION share/mime/packages)
install(FILES
    ../archiso/airootfs/usr/share/applications/org.spinelos.WindowsApps.desktop
    ../archiso/airootfs/usr/share/applications/org.spinelos.WineOpen.desktop
    ../archiso/airootfs/usr/share/applications/org.spinelos.PkgInstall.desktop
    DESTINATION share/applications)
install(FILES ../archiso/airootfs/usr/share/icons/hicolor/scalable/apps/org.spinelos.WindowsApps.svg
    DESTINATION share/icons/hicolor/scalable/apps)

if(SPINEL_BUILD_PROXY_ROUTE)
install(TARGETS spinel-proxy-route DESTINATION bin COMPONENT proxy-network)
install(FILES "${CMAKE_CURRENT_BINARY_DIR}/spinel-proxy-route.service" DESTINATION lib/systemd/system COMPONENT proxy-network)
install(CODE [[
    if("$ENV{DESTDIR}" STREQUAL "" AND CMAKE_INSTALL_PREFIX STREQUAL "/usr/local" AND EXISTS "/run/systemd/system")
        execute_process(COMMAND systemctl daemon-reload COMMAND_ERROR_IS_FATAL ANY)
        execute_process(COMMAND systemctl enable spinel-proxy-route.service COMMAND_ERROR_IS_FATAL ANY)
        execute_process(COMMAND systemctl restart spinel-proxy-route.service COMMAND_ERROR_IS_FATAL ANY)
    endif()
]] COMPONENT proxy-network)

endif()
