# Desktop integration targets. Component builds can disable this suite.
add_executable(spinel-file-transfer-tests tests/file_transfer_tests.cpp)
target_link_libraries(spinel-file-transfer-tests PRIVATE PkgConfig::GTK4)
target_include_directories(spinel-file-transfer-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
add_test(NAME spinel_file_transfer COMMAND spinel-file-transfer-tests)
set_tests_properties(spinel_file_transfer PROPERTIES TIMEOUT 30)

add_executable(spinel-path-statistics-tests tests/path_statistics_tests.cpp)
target_link_libraries(spinel-path-statistics-tests PRIVATE PkgConfig::GTK4)
target_include_directories(spinel-path-statistics-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
add_test(NAME spinel_path_statistics COMMAND spinel-path-statistics-tests)
set_tests_properties(spinel_path_statistics PROPERTIES TIMEOUT 30)

add_executable(spinel-screenshot-tests tests/screenshot_tests.cpp src/screenshot/document.cpp src/screenshot/ocr.cpp src/spinel_dialog.cpp)
target_link_libraries(spinel-screenshot-tests PRIVATE spinel-ai-http PkgConfig::GTK4 PkgConfig::PANGOCAIRO)
target_include_directories(spinel-screenshot-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
add_test(NAME spinel_screenshot_document COMMAND spinel-screenshot-tests)

add_executable(spinel-default-apps-probe tests/default_apps_probe.cpp src/default_apps.cpp)
target_include_directories(spinel-default-apps-probe PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_link_libraries(spinel-default-apps-probe PRIVATE PkgConfig::GIO_UNIX)

find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND)
    add_test(NAME spinel_dual_boot COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_dual_boot.py")
    set_tests_properties(spinel_dual_boot PROPERTIES TIMEOUT 15)
    add_test(NAME spinel_windows_setup COMMAND "${Python3_EXECUTABLE}" -B
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_windows_setup.py")
    set_tests_properties(spinel_windows_setup PROPERTIES TIMEOUT 15)
    add_test(NAME spinel_package_export COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_package_export.py"
        --helper "${CMAKE_CURRENT_SOURCE_DIR}/../archiso/airootfs/usr/local/bin/spinel-pkg")
    set_tests_properties(spinel_package_export PROPERTIES TIMEOUT 30)
    add_test(NAME spinel_package_runtime COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_package_runtime.py"
        --helper "${CMAKE_CURRENT_SOURCE_DIR}/../archiso/airootfs/usr/local/bin/spinel-pkg")
    set_tests_properties(spinel_package_runtime PROPERTIES TIMEOUT 30)
    add_test(NAME spinel_package_uninstall COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_package_uninstall.py" --helper
        "${CMAKE_CURRENT_SOURCE_DIR}/../archiso/airootfs/usr/local/bin/spinel-pkg")
    set_tests_properties(spinel_package_uninstall PROPERTIES TIMEOUT 15)
    add_test(NAME spinel_login_policy COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_login_policy.py" --repo "${CMAKE_CURRENT_SOURCE_DIR}/..")
    set_tests_properties(spinel_login_policy PROPERTIES TIMEOUT 15 LABELS slow)
    add_test(NAME spinel_keyring_pam COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_keyring_pam.py" --repo "${CMAKE_CURRENT_SOURCE_DIR}/..")
    set_tests_properties(spinel_keyring_pam PROPERTIES TIMEOUT 45 SKIP_RETURN_CODE 77 LABELS slow)
    add_test(NAME spinel_component_configuration
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_component_build.py"
            --cmake "${CMAKE_COMMAND}" --source "${CMAKE_CURRENT_SOURCE_DIR}")
    set_tests_properties(spinel_component_configuration PROPERTIES TIMEOUT 30 LABELS slow)
    add_test(NAME spinel_ota_release
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_ota_release.py"
                --repo "${CMAKE_CURRENT_SOURCE_DIR}/..")
    set_tests_properties(spinel_ota_release PROPERTIES TIMEOUT 60 LABELS slow)
    add_test(NAME spinel_screenshot_flow COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_screenshot_flow.py"
        --script "${CMAKE_CURRENT_SOURCE_DIR}/../archiso/airootfs/usr/local/bin/spinel-screenshot")
    set_tests_properties(spinel_screenshot_flow PROPERTIES LABELS slow)
    pkg_check_modules(SHOT_INPUT REQUIRED IMPORTED_TARGET wayland-client xkbcommon)
    file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/shot-protocols")
    set(shot_protocols)
    foreach(protocol virtual-keyboard-unstable-v1 wlr-virtual-pointer-unstable-v1)
        set(header "${CMAKE_CURRENT_BINARY_DIR}/shot-protocols/${protocol}-client-protocol.h")
        set(source "${CMAKE_CURRENT_BINARY_DIR}/shot-protocols/${protocol}-protocol.c")
        set(xml "${CMAKE_CURRENT_SOURCE_DIR}/../input-method/protocols/${protocol}.xml")
        add_custom_command(OUTPUT "${header}" "${source}"
            COMMAND "${WAYLAND_SCANNER}" client-header "${xml}" "${header}"
            COMMAND "${WAYLAND_SCANNER}" private-code "${xml}" "${source}"
            DEPENDS "${xml}" VERBATIM)
        list(APPEND shot_protocols "${header}" "${source}")
    endforeach()
    add_executable(spinel-screenshot-selection-tests tests/screenshot_selection_tests.cpp
        src/screenshot/document.cpp ${shot_protocols})
    target_include_directories(spinel-screenshot-selection-tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/shot-protocols"
        "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/../input-method/tests")
    target_link_libraries(spinel-screenshot-selection-tests PRIVATE PkgConfig::GTK4 PkgConfig::PANGOCAIRO PkgConfig::SHOT_INPUT)
    add_test(NAME spinel_screenshot_selection COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_screenshot_selection.py"
        --driver "$<TARGET_FILE:spinel-screenshot-selection-tests>" --editor "$<TARGET_FILE:spinel-screenshot-editor>"
        --labwc "${LABWC_EXECUTABLE}")
    set_tests_properties(spinel_screenshot_selection PROPERTIES TIMEOUT 45 LABELS slow)
    if(SPINEL_BUILD_FILES AND LABWC_EXECUTABLE)
        add_executable(spinel-files-clipboard-tests tests/files_clipboard_tests.cpp src/files_clipboard.cpp ${shot_protocols})
        target_include_directories(spinel-files-clipboard-tests PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/shot-protocols"
            "${CMAKE_CURRENT_SOURCE_DIR}/src" "${CMAKE_CURRENT_SOURCE_DIR}/../input-method/tests")
        target_link_libraries(spinel-files-clipboard-tests PRIVATE PkgConfig::GTK4 PkgConfig::SHOT_INPUT)
        add_test(NAME spinel_files_clipboard COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_files_clipboard.py"
            --driver "$<TARGET_FILE:spinel-files-clipboard-tests>" --files "$<TARGET_FILE:spinel-files>"
            --labwc "${LABWC_EXECUTABLE}")
        set_tests_properties(spinel_files_clipboard PROPERTIES TIMEOUT 40 LABELS slow)
    endif()
    add_test(NAME spinel_default_apps COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_default_apps.py"
        --probe "$<TARGET_FILE:spinel-default-apps-probe>" --repo "${CMAKE_CURRENT_SOURCE_DIR}/..")
    set_tests_properties(spinel_default_apps PROPERTIES TIMEOUT 40 LABELS slow)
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
    set_tests_properties(spinel_proxy_route_integration PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 30 LABELS slow)
endif()

configure_file(../archiso/airootfs/usr/local/bin/spinel-wine spinel-wine COPYONLY)
configure_file(../archiso/airootfs/usr/local/bin/spinel-proton spinel-proton COPYONLY)
configure_file(../archiso/airootfs/usr/local/bin/spinel-windows spinel-windows COPYONLY)
if(Python3_Interpreter_FOUND)
    add_test(NAME spinel_windows_runtime COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_windows_runtime.py")
    set_tests_properties(spinel_windows_runtime PROPERTIES LABELS slow)
endif()
configure_file(../archiso/airootfs/usr/local/bin/spinel-pkg spinel-pkg COPYONLY)

add_executable(spinel-tests
    tests/spinel_tests.cpp
    tests/test_core.cpp
    tests/test_store.cpp
    tests/test_app_management.cpp
    src/app_store.cpp
    tests/test_steam_compat.cpp
    tests/test_background_services.cpp
    tests/test_sys.cpp
    tests/test_sandbox_ai.cpp
    tests/test_icon_resolver.cpp
    src/file_associations.cpp
    src/files_appimage.cpp
    src/files_network.cpp
    src/greeter_ipc.cpp
    src/ipc_router.cpp
    src/sandbox_manager.cpp
    src/relay_client.cpp
    src/sandbox_stream_codec.cpp
    src/wine_launcher.cpp
    src/temp_memory.cpp
    src/theme_manager.cpp
    src/phone_drop.cpp
    src/desktop_apps.cpp
    src/steam_library.cpp
    src/spinel_dialog.cpp
    src/shell/sni_tray.cpp
    src/shell/launcher_tools.cpp
    ${SPINEL_SYS_SOURCES}
    src/ai/os_atomics.cpp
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
    spinel-store-task
    spinel-ai-http
    PkgConfig::GTK4
    PkgConfig::GIO_UNIX
    OpenSSL::SSL
    OpenSSL::Crypto
    CURL::libcurl
    PkgConfig::ZLIB
    PkgConfig::TURBOJPEG
)

target_compile_options(spinel-tests PRIVATE
    $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2>
)

add_executable(spinel-tray-tests tests/tray_recovery_tests.cpp src/shell/sni_tray.cpp)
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
    set_tests_properties(spinel_xembed_tray PROPERTIES TIMEOUT 35 ENVIRONMENT "G_DEBUG=fatal-warnings" LABELS slow)
endif()

if(Python3_Interpreter_FOUND AND LABWC_EXECUTABLE)
    add_executable(spinel-native-task-tests tests/native_tasks_tests.cpp
        src/files_transfer_window.cpp src/files_theme.cpp
        src/windows_runtime_window.cpp src/wine_launcher.cpp src/spinel_dialog.cpp)
    target_include_directories(spinel-native-task-tests PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
    target_compile_definitions(spinel-native-task-tests PRIVATE SPINEL_HAS_WEBKIT=0)
    target_link_libraries(spinel-native-task-tests PRIVATE PkgConfig::GTK4 PkgConfig::GIO_UNIX)
    target_compile_options(spinel-native-task-tests PRIVATE -Wall -Wextra)
    add_test(NAME spinel_native_task_lifetimes COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_native_tasks.py"
        --binary "$<TARGET_FILE:spinel-native-task-tests>" --labwc "${LABWC_EXECUTABLE}")
    set_tests_properties(spinel_native_task_lifetimes PROPERTIES TIMEOUT 40 RESOURCE_LOCK spinel_ime_input LABELS slow)
    add_test(NAME spinel_shell_cold_start COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_shell_startup.py"
        --binary "$<TARGET_FILE:spinel-shell>" --labwc "${LABWC_EXECUTABLE}")
    add_test(NAME spinel_shell_css_update COMMAND "${Python3_EXECUTABLE}"
        "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_shell_startup.py"
        --binary "$<TARGET_FILE:spinel-shell>" --labwc "${LABWC_EXECUTABLE}" --previous-css)
    set_tests_properties(spinel_shell_cold_start spinel_shell_css_update
        PROPERTIES TIMEOUT 35 RESOURCE_LOCK spinel_ime_input LABELS slow)
    add_test(NAME spinel_system_ime_install
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/tests/test_system_ime.py"
            --repo "${CMAKE_CURRENT_SOURCE_DIR}/.." --build "${CMAKE_CURRENT_BINARY_DIR}" --labwc "${LABWC_EXECUTABLE}")
    set_tests_properties(spinel_system_ime_install PROPERTIES TIMEOUT 30 RESOURCE_LOCK spinel_ime_input LABELS slow)
endif()

add_test(NAME spinel_unit_tests_core COMMAND spinel-tests --suite core)
add_test(NAME spinel_unit_tests_sys COMMAND spinel-tests --suite sys)
add_test(NAME spinel_unit_tests_ai COMMAND spinel-tests --suite ai)

add_executable(spinel-process-task-tests tests/process_task_tests.cpp)
target_link_libraries(spinel-process-task-tests PRIVATE spinel-process-task)
add_test(NAME spinel_process_tasks COMMAND spinel-process-task-tests)
set_tests_properties(spinel_process_tasks PROPERTIES TIMEOUT 15)
add_executable(spinel-directory-model-tests tests/directory_model_tests.cpp)
target_link_libraries(spinel-directory-model-tests PRIVATE spinel-files-core)
add_test(NAME spinel_directory_model COMMAND spinel-directory-model-tests)

add_executable(spinel-store-task-tests tests/store_task_tests.cpp)
target_link_libraries(spinel-store-task-tests PRIVATE spinel-store-task)
add_test(NAME spinel_store_tasks COMMAND spinel-store-task-tests)
set_tests_properties(spinel_store_tasks PROPERTIES TIMEOUT 15 ENVIRONMENT "G_DEBUG=fatal-warnings")
