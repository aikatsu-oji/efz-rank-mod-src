cmake_minimum_required(VERSION 3.20)
project(EFZInGameNetplayMod VERSION 0.6.4.3 LANGUAGES C CXX)

include(CTest)

option(EFZ_STATIC_RUNTIME "Link MSVC runtime statically for single-DLL deployment" ON)
option(EFZ_OLD_WINSDK "Work around headers of older Windows SDKs (10.0.19041): winhttp/wininet clash, GDI+ min/max" OFF)
option(EFZ_XP_COMPAT "Enable Windows XP-oriented compile settings (requires compatible toolset)" OFF)
option(EFZ_EMBEDDED_TLS "Enable embedded TLS HTTPS backend using bundled mbedTLS" ON)
# OFF for end-user builds: trace call sites compile to nothing.
option(EFZ_LIFECYCLE_TRACE "Compile verbose lifecycle investigation logging (debug builds only)" OFF)
option(EFZ_NATIVE_TICK_PASSTHROUGH
    "Do not detour Revival's active-battle per-frame tick (diagnostic A/B)"
    OFF)

if(EFZ_XP_COMPAT AND NOT EFZ_EMBEDDED_TLS)
    message(FATAL_ERROR
        "EFZ_XP_COMPAT requires EFZ_EMBEDDED_TLS: XP's SChannel backends cannot reliably connect to the modern Concerto HTTPS endpoint.")
endif()

find_package(Python3 COMPONENTS Interpreter QUIET)

if(MSVC AND EFZ_STATIC_RUNTIME)
    # Apply static CRT globally so third-party static libraries (mbedTLS) use the same runtime model.
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>" CACHE STRING "" FORCE)
endif()

if(EFZ_EMBEDDED_TLS)
    if(NOT EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/third_party/mbedtls/CMakeLists.txt")
        message(FATAL_ERROR "EFZ_EMBEDDED_TLS is ON but third_party/mbedtls is missing.")
    endif()

    # Required for CMake >= 4 when consuming mbedTLS 2.x's older minimum version declaration.
    set(CMAKE_POLICY_VERSION_MINIMUM 3.5)

    set(ENABLE_PROGRAMS OFF CACHE BOOL "" FORCE)
    set(ENABLE_TESTING OFF CACHE BOOL "" FORCE)
    set(MBEDTLS_FATAL_WARNINGS OFF CACHE BOOL "" FORCE)
    set(USE_SHARED_MBEDTLS_LIBRARY OFF CACHE BOOL "" FORCE)
    set(USE_STATIC_MBEDTLS_LIBRARY ON CACHE BOOL "" FORCE)

    add_subdirectory(third_party/mbedtls EXCLUDE_FROM_ALL)
endif()

if(MSVC)
    # Translation tables hold UTF-8 literals.
    set_source_files_properties(src/netplay/core/i18n_ja.cpp
        PROPERTIES COMPILE_OPTIONS "/utf-8")
    # efz-rank-ingame: ランク用のコードは、日本語のコメントを含む。
    set_source_files_properties(
        src/ranked/json_lite.cpp
        src/ranked/rank_api.cpp
        src/ranked/rank_config.cpp
        src/ranked/mod_updater.cpp
        src/ranked/ws_client.cpp
        src/ranked/ranked_session.cpp
        src/ranked/udp_bridge.cpp
        src/trial/combo_trial.cpp
        src/trial/trial_runtime.cpp
        src/trial/trial_launch.cpp
        src/netplay/hooks/origin_return.cpp
    src/netplay/hooks/return_mute.cpp
        src/trial/command_list.cpp
        src/netplay/hooks/ranked_menu.cpp
        src/netplay/hooks/title_flow.cpp
        src/netplay/hooks/title_assets.cpp
        src/netplay/hooks/player_rooms_menu.cpp
        src/netplay/core/name_prompt.cpp
        src/netplay/hooks/ranked_match.cpp
        src/netplay/hooks/debug_overlay.cpp
        src/netplay/core/video_player.cpp
        src/netplay/core/chara_art.cpp
        src/netplay/core/title_plate.cpp
        PROPERTIES COMPILE_OPTIONS "/utf-8")
endif()

add_library(efz_netplay_mod SHARED
    src/crash_handler.cpp
    src/dllmain.cpp
    src/logger.cpp
    src/netplay_mod.rc
    src/netplay/assets/assets.cpp
    src/netplay/bridge/async_hosting.cpp
    src/netplay/bridge/external_launcher_guard.cpp
    src/netplay/bridge/frontend_return.cpp
    src/netplay/bridge/gameplay_exit_recovery.cpp
    src/netplay/bridge/session_bridge.cpp
    src/netplay/bridge/session_lifecycle.cpp
    src/netplay/bridge/revival_takeover.cpp
    src/netplay/bridge/netplay_state_export.cpp
    src/netplay/bridge/console_capture.cpp
    src/netplay/bridge/native_log_history.cpp
    src/netplay/bridge/helper_delay_disconnect.cpp
    src/netplay/bridge/revival_memory.cpp
    src/netplay/bridge/revival_session_validation.cpp
    src/netplay/bridge/revival_j_diagnostics.cpp
    src/netplay/bridge/revival_launcher_probe.cpp
    src/netplay/bridge/ipc_shared.cpp
    src/netplay/bridge/dll_injection.cpp
    src/netplay/bridge/process_inject.cpp
    src/netplay/bridge/iat_stubs.cpp
    src/netplay/core/inline_edit.cpp
    src/netplay/core/name_prompt.cpp
    src/netplay/interop/overlay_protocol.cpp
    src/netplay/interop/palette_store.cpp
    src/netplay/interop/palette_source.cpp
    src/netplay/interop/palette_remap.cpp
    src/netplay/interop/palette_apply.cpp
    src/netplay/interop/palette_socket.cpp
    src/netplay/interop/palette_charselect.cpp
    src/netplay/interop/overlay_channel.cpp
    src/netplay/interop/overlay_ipc.cpp
    src/netplay/interop/overlay_helper_hooks.cpp
    src/netplay/core/i18n.cpp
    src/netplay/core/i18n_ja.cpp
    src/netplay/core/input_utils.cpp
    src/netplay/core/lobby_client.cpp
    src/ranked/json_lite.cpp
    src/ranked/rank_api.cpp
    src/ranked/rank_config.cpp
        src/ranked/mod_updater.cpp
    src/ranked/ws_client.cpp
    src/ranked/ranked_session.cpp
    src/ranked/udp_bridge.cpp
    src/trial/combo_trial.cpp
    src/trial/trial_runtime.cpp
    src/trial/trial_launch.cpp
    src/netplay/hooks/origin_return.cpp
    src/netplay/hooks/return_mute.cpp
    src/trial/command_list.cpp
    src/netplay/core/menu_model.cpp
    src/netplay/core/key_ini.cpp
    src/netplay/core/mod_settings.cpp
    src/netplay/core/network_capability.cpp
    src/netplay/core/network_endpoint.cpp
    src/netplay/core/options_keybinds.cpp
    src/netplay/core/panel_hotkey.cpp
    src/netplay/core/patch_utils.cpp
    src/netplay/core/tls_http_client.cpp
    src/netplay/core/text_utils.cpp
    src/netplay/core/update_check.cpp
    src/netplay/core/build_label.cpp
    src/netplay/core/video_player.cpp
    src/netplay/core/chara_art.cpp
    src/netplay/core/title_plate.cpp
    src/netplay/core/connection_check.cpp
    src/netplay/core/validation.cpp
    src/netplay/core/version_compare.cpp
    src/netplay/hooks/menu_hooks.cpp
    src/netplay/hooks/battle_log_menu.cpp
    src/netplay/hooks/options_ini.cpp
    src/netplay/hooks/options_menu.cpp
    src/netplay/hooks/player_rooms_menu.cpp
    src/netplay/hooks/ranked_menu.cpp
    src/netplay/hooks/ranked_match.cpp
    src/netplay/hooks/title_assets.cpp
    src/netplay/hooks/title_core.cpp
    src/netplay/hooks/title_draw_layers.cpp
    src/netplay/hooks/title_flow.cpp
    src/netplay/hooks/title_overlay_text.cpp
    src/netplay/hooks/title_patch_helpers.cpp
    src/netplay/hooks/title_patch_install.cpp
    src/netplay/render/draw_surface.cpp
    src/netplay/render/menu_overlay.cpp
    src/netplay/render/software_font.cpp
    src/netplay/render/sprite_font_map.cpp
    src/netplay/hooks/debug_overlay.cpp
    third_party/imgui/imgui.cpp
    third_party/imgui/imgui_draw.cpp
    third_party/imgui/imgui_tables.cpp
    third_party/imgui/imgui_widgets.cpp
    third_party/imgui/backends/imgui_impl_dx9.cpp
    third_party/imgui/backends/imgui_impl_win32.cpp
)

target_include_directories(efz_netplay_mod PRIVATE include)
target_include_directories(efz_netplay_mod PRIVATE
    third_party/imgui
    third_party/imgui/backends)
target_compile_features(efz_netplay_mod PRIVATE cxx_std_17)
target_compile_definitions(efz_netplay_mod PRIVATE NOMINMAX)
# Test builds only: a label shown next to the version and in the log; it also turns the automatic update off, so a test
# build is never replaced by a public release. Leave it empty for a release build (the default). It is a cache entry of
# the build folder, not something stored in the sources:  cmake -DEFZ_BUILD_LABEL=between-games <build folder>
option(EFZ_COMBO_TRIAL "Compile the combo trial in (in release builds since 0.1.16; the command list is always in)" ON)
option(EFZ_LOBBY_DEMO "Test only: show a made-up lobby list from lobby_demo.txt (never for a release)" OFF)
if(EFZ_LOBBY_DEMO)
    target_compile_definitions(efz_netplay_mod PRIVATE EFZ_LOBBY_DEMO=1)
    set_source_files_properties(src/netplay/core/lobby_client.cpp PROPERTIES COMPILE_OPTIONS "/utf-8")   # made-up names with Japanese
    set_source_files_properties(src/netplay/hooks/title_draw_layers.cpp PROPERTIES COMPILE_OPTIONS "/utf-8")
endif()
if(EFZ_COMBO_TRIAL)
    target_compile_definitions(efz_netplay_mod PRIVATE EFZ_COMBO_TRIAL=1)
    message(STATUS "Combo trial: ON")
    # The trial lists and demos go into the DLL as one pack (resource 3300), made from assets/trials on every build.
    set(EFZ_TRIAL_PACK_DIR "${CMAKE_CURRENT_BINARY_DIR}/gen")
    set(EFZ_TRIAL_PACK "${EFZ_TRIAL_PACK_DIR}/trials.pack")
    file(MAKE_DIRECTORY "${EFZ_TRIAL_PACK_DIR}")
    file(GLOB EFZ_TRIAL_FILES CONFIGURE_DEPENDS
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/trials/*.json"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/trials/demos/*.demo"
        "${CMAKE_CURRENT_SOURCE_DIR}/assets/trials/pack_revision.txt")
    add_custom_command(OUTPUT "${EFZ_TRIAL_PACK}"
        COMMAND "${CMAKE_COMMAND}" "-DSRC=${CMAKE_CURRENT_SOURCE_DIR}/assets/trials" "-DOUT=${EFZ_TRIAL_PACK}"
                -P "${CMAKE_CURRENT_SOURCE_DIR}/tools/make_trial_pack.cmake"
        DEPENDS ${EFZ_TRIAL_FILES} "${CMAKE_CURRENT_SOURCE_DIR}/tools/make_trial_pack.cmake"
        VERBATIM)
    add_custom_target(efz_trial_pack DEPENDS "${EFZ_TRIAL_PACK}")
    add_dependencies(efz_netplay_mod efz_trial_pack)
    target_include_directories(efz_netplay_mod PRIVATE "${EFZ_TRIAL_PACK_DIR}")
    set_source_files_properties(src/netplay_mod.rc PROPERTIES OBJECT_DEPENDS "${EFZ_TRIAL_PACK}")
endif()
set(EFZ_BUILD_LABEL "" CACHE STRING "Test-build label (empty for a release build)")
if(NOT EFZ_BUILD_LABEL MATCHES "^[A-Za-z0-9._-]*$")
    message(FATAL_ERROR "EFZ_BUILD_LABEL may only contain letters, digits, '.', '_' and '-'")
endif()
set_source_files_properties(src/netplay/core/build_label.cpp PROPERTIES
    COMPILE_DEFINITIONS "EFZ_BUILD_LABEL=\"${EFZ_BUILD_LABEL}\"")
if(EFZ_BUILD_LABEL)
    message(STATUS "TEST BUILD label: ${EFZ_BUILD_LABEL} (automatic update off)")
endif()
if(EFZ_OLD_WINSDK)
    target_compile_definitions(efz_netplay_mod PRIVATE EFZ_OLD_WINSDK)
endif()
if(EFZ_LIFECYCLE_TRACE)
    target_compile_definitions(efz_netplay_mod PRIVATE EFZ_LIFECYCLE_TRACE=1)
endif()
if(EFZ_NATIVE_TICK_PASSTHROUGH)
    target_compile_definitions(
        efz_netplay_mod PRIVATE EFZ_NATIVE_TICK_PASSTHROUGH=1)
endif()

if(EFZ_EMBEDDED_TLS)
    target_compile_definitions(efz_netplay_mod PRIVATE EFZ_EMBEDDED_TLS=1)
    target_link_libraries(efz_netplay_mod PRIVATE mbedtls mbedx509 mbedcrypto)
endif()

set(EFZ_MINHOOK_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/minhook")
if(NOT EXISTS "${EFZ_MINHOOK_SOURCE_DIR}/CMakeLists.txt")
    set(EFZ_MINHOOK_SOURCE_DIR "${CMAKE_CURRENT_SOURCE_DIR}/../InGameControlsRebind/third_party/minhook")
endif()

if(WIN32)
    if(NOT EXISTS "${EFZ_MINHOOK_SOURCE_DIR}/CMakeLists.txt")
        message(FATAL_ERROR "Battle Log D3D9 overlay requires MinHook source at third_party/minhook or ../InGameControlsRebind/third_party/minhook")
    endif()
    if(NOT TARGET minhook)
        add_subdirectory("${EFZ_MINHOOK_SOURCE_DIR}" "${CMAKE_BINARY_DIR}/third_party/minhook" EXCLUDE_FROM_ALL)
    endif()
    target_link_libraries(efz_netplay_mod PRIVATE winmm ole32)
    target_link_libraries(efz_netplay_mod PRIVATE ws2_32)
    target_link_libraries(efz_netplay_mod PRIVATE gdiplus)
    target_link_libraries(efz_netplay_mod PRIVATE d3d9)
    target_link_libraries(efz_netplay_mod PRIVATE advapi32)
    target_link_libraries(efz_netplay_mod PRIVATE minhook)
endif()

if(MSVC)
    # Emit a linker .map (keeping symbol RVAs) so crash return addresses dumped
    # by Revival's crash handler can be symbolized to function + offset.
    target_link_options(efz_netplay_mod PRIVATE /MAP /MAPINFO:EXPORTS)
    if(EFZ_XP_COMPAT)
        # The v141_xp toolset's SDK headers do not compile under /permissive-;
        # use relaxed conformance mode so they are accepted.
        target_compile_options(efz_netplay_mod PRIVATE /W4 /EHsc)
        target_compile_definitions(efz_netplay_mod PRIVATE
            WINVER=0x0501 _WIN32_WINNT=0x0501 EFZ_XP_COMPAT=1)
        target_compile_options(efz_netplay_mod PRIVATE /Zc:threadSafeInit-)
        if(NOT CMAKE_GENERATOR_TOOLSET MATCHES "v141_xp")
            message(WARNING "EFZ_XP_COMPAT is enabled but generator toolset is not v141_xp; the binary may still import Vista+ APIs.")
        endif()
    else()
        target_compile_options(efz_netplay_mod PRIVATE /W4 /permissive- /EHsc)
    endif()

    if(EFZ_STATIC_RUNTIME)
        set_property(TARGET efz_netplay_mod PROPERTY
            MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    endif()
endif()

set_target_properties(efz_netplay_mod PROPERTIES
    OUTPUT_NAME "efz_rank_mod"
    RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin"
)

set(EFZ_REVIVAL_102J_VERIFY_SCRIPT
    "${CMAKE_CURRENT_SOURCE_DIR}/cmake/verify_revival_102j.py")
if(Python3_Interpreter_FOUND)
    if(EXISTS "${EFZ_REVIVAL_102J_VERIFY_SCRIPT}")
        add_custom_target(verify_revival_102j
            COMMAND "${Python3_EXECUTABLE}" "${EFZ_REVIVAL_102J_VERIFY_SCRIPT}"
            WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}"
            COMMENT "Verifying EfzRevival 1.02j profile and hook contracts against raw binaries")
    else()
        message(WARNING
            "EfzRevival 1.02j verifier source is absent: "
            "${EFZ_REVIVAL_102J_VERIFY_SCRIPT}. The verify_revival_102j target "
            "will not be available in this checkout.")
    endif()
endif()

if(BUILD_TESTING AND Python3_Interpreter_FOUND)
    add_test(
        NAME simulation_parity_contract
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/verify_simulation_parity.py"
            "${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(
        NAME revival_launcher_adoption_contract
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/verify_revival_launcher_adoption.py"
            "${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(
        NAME revival_compile_profile_contract
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/verify_revival_compile_profiles.py"
            "${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(
        NAME tournament_queue_admission_contract
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/verify_tournament_queue_admission.py"
            "${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(
        NAME managed_charselect_quit_contract
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/verify_managed_charselect_quit_contract.py"
            "${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(
        NAME rehost_status_reset_contract
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/verify_rehost_status_reset.py"
            "${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(
        NAME connection_check_service
        COMMAND "${Python3_EXECUTABLE}" -B test_connection_check_service.py
        WORKING_DIRECTORY "${CMAKE_CURRENT_SOURCE_DIR}/server/connection_check")
    add_test(
        NAME lobby_background_contract
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/verify_lobby_background_contract.py"
            "${CMAKE_CURRENT_SOURCE_DIR}")
    add_test(
        NAME spectate_prompt_ack_latch_contract
        COMMAND "${Python3_EXECUTABLE}"
            "${CMAKE_CURRENT_SOURCE_DIR}/tests/verify_spectate_prompt_ack_latch.py"
            "${CMAKE_CURRENT_SOURCE_DIR}")
endif()

if(BUILD_TESTING)
    add_executable(overlay_reset_gate_tests tests/overlay_reset_gate_tests.cpp)
    target_include_directories(overlay_reset_gate_tests PRIVATE include)
    target_compile_features(overlay_reset_gate_tests PRIVATE cxx_std_17)
    add_test(NAME overlay_reset_gate_tests COMMAND overlay_reset_gate_tests)
    add_executable(overlay_context_scope_tests
        tests/overlay_context_scope_tests.cpp
        third_party/imgui/imgui.cpp third_party/imgui/imgui_draw.cpp
        third_party/imgui/imgui_tables.cpp third_party/imgui/imgui_widgets.cpp)
    target_include_directories(overlay_context_scope_tests PRIVATE include third_party/imgui)
    target_compile_features(overlay_context_scope_tests PRIVATE cxx_std_17)
    add_test(NAME overlay_context_scope_tests COMMAND overlay_context_scope_tests)

    add_executable(revival_launch_policy_tests
        tests/revival_launch_policy_tests.cpp)
    target_include_directories(revival_launch_policy_tests PRIVATE include)
    target_compile_features(revival_launch_policy_tests PRIVATE cxx_std_17)

    if(MSVC)
        if(EFZ_XP_COMPAT)
            target_compile_options(revival_launch_policy_tests PRIVATE
                /W4 /EHsc)
            target_compile_definitions(revival_launch_policy_tests PRIVATE
                WINVER=0x0501 _WIN32_WINNT=0x0501 EFZ_XP_COMPAT=1)
            target_compile_options(revival_launch_policy_tests PRIVATE
                /Zc:threadSafeInit-)
        else()
            target_compile_options(revival_launch_policy_tests PRIVATE
                /W4 /permissive- /EHsc)
        endif()

        if(EFZ_STATIC_RUNTIME)
            set_property(TARGET revival_launch_policy_tests PROPERTY
                MSVC_RUNTIME_LIBRARY
                "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        endif()
    endif()

    add_test(
        NAME revival_launch_policy_tests
        COMMAND revival_launch_policy_tests)
endif()

if(BUILD_TESTING)
    add_executable(interop_tests
        tests/interop_tests.cpp
        src/netplay/interop/overlay_protocol.cpp
        src/netplay/interop/palette_store.cpp
        src/netplay/interop/palette_source.cpp
        src/netplay/interop/palette_remap.cpp
        src/netplay/interop/palette_apply.cpp
        src/netplay/interop/overlay_channel.cpp
        src/netplay/interop/overlay_ipc.cpp
        src/netplay/core/version_compare.cpp)
    target_include_directories(interop_tests PRIVATE include)
    target_compile_features(interop_tests PRIVATE cxx_std_17)
    # The test writes temp .pal fixtures with the CRT (fopen); production code
    # uses the Win32 API. Suppress the CRT-deprecation warning for the test only.
    target_compile_definitions(interop_tests PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)

    if(MSVC)
        if(EFZ_XP_COMPAT)
            target_compile_options(interop_tests PRIVATE /W4 /EHsc)
            target_compile_definitions(interop_tests PRIVATE
                WINVER=0x0501 _WIN32_WINNT=0x0501 EFZ_XP_COMPAT=1)
            target_compile_options(interop_tests PRIVATE
                /Zc:threadSafeInit-)
        else()
            target_compile_options(interop_tests PRIVATE
                /W4 /permissive- /EHsc)
        endif()

        if(EFZ_STATIC_RUNTIME)
            set_property(TARGET interop_tests PROPERTY
                MSVC_RUNTIME_LIBRARY
                "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        endif()
    endif()

    add_test(NAME interop_tests COMMAND interop_tests)

    add_executable(i18n_tests tests/i18n_tests.cpp
        src/netplay/core/i18n.cpp
        src/netplay/core/i18n_ja.cpp)
    target_include_directories(i18n_tests PRIVATE include)
    target_compile_features(i18n_tests PRIVATE cxx_std_17)
    target_compile_definitions(i18n_tests PRIVATE NOMINMAX)
    if(MSVC)
        target_compile_options(i18n_tests PRIVATE /W4 /EHsc /utf-8)
        if(EFZ_XP_COMPAT)
            target_compile_definitions(i18n_tests PRIVATE
                WINVER=0x0501 _WIN32_WINNT=0x0501 EFZ_XP_COMPAT=1)
            target_compile_options(i18n_tests PRIVATE /Zc:threadSafeInit-)
        endif()
        if(EFZ_STATIC_RUNTIME)
            set_property(TARGET i18n_tests PROPERTY
                MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        endif()
    endif()
    add_test(NAME i18n_tests COMMAND i18n_tests)

    if(WIN32)
        add_executable(revival_session_validation_tests
            tests/revival_session_validation_tests.cpp
            src/netplay/bridge/revival_session_validation.cpp)
        target_include_directories(revival_session_validation_tests PRIVATE include)
        target_compile_features(revival_session_validation_tests PRIVATE cxx_std_17)
        target_compile_definitions(revival_session_validation_tests PRIVATE NOMINMAX)
        add_test(NAME revival_session_validation_tests COMMAND revival_session_validation_tests)

        add_executable(palette_transport_tests
            tests/palette_transport_tests.cpp
            src/netplay/interop/overlay_protocol.cpp)
        target_include_directories(palette_transport_tests PRIVATE include)
        target_compile_features(palette_transport_tests PRIVATE cxx_std_17)
        target_compile_definitions(palette_transport_tests PRIVATE NOMINMAX)
        target_link_libraries(palette_transport_tests PRIVATE ws2_32)
        add_test(NAME palette_transport_tests COMMAND palette_transport_tests)

        add_executable(palette_charselect_tests
            tests/palette_charselect_tests.cpp
            src/netplay/interop/overlay_protocol.cpp
            src/netplay/interop/palette_store.cpp
            src/netplay/interop/palette_source.cpp
            src/netplay/interop/overlay_channel.cpp
            src/netplay/interop/overlay_ipc.cpp)
        target_include_directories(palette_charselect_tests PRIVATE include)
        target_compile_features(palette_charselect_tests PRIVATE cxx_std_17)
        target_compile_definitions(palette_charselect_tests PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
        target_link_libraries(palette_charselect_tests PRIVATE minhook)
        if(MSVC)
            # The fixture maps EFZ's fixed screen-index address at 0x790148.
            target_link_options(palette_charselect_tests PRIVATE /DYNAMICBASE:NO /BASE:0x00400000)
        endif()
        add_test(NAME palette_charselect_tests COMMAND palette_charselect_tests)
    endif()
endif()

if(BUILD_TESTING AND WIN32)
    add_executable(lobby_session_tests
        tests/lobby_session_tests.cpp
        src/netplay/core/network_endpoint.cpp
        src/netplay/core/network_capability.cpp)
    target_include_directories(lobby_session_tests PRIVATE include)
    target_compile_features(lobby_session_tests PRIVATE cxx_std_17)
    target_compile_definitions(lobby_session_tests PRIVATE NOMINMAX)
    target_link_libraries(lobby_session_tests PRIVATE ws2_32)
    if(EFZ_OLD_WINSDK)   # the test includes lobby_client.cpp itself
        target_compile_definitions(lobby_session_tests PRIVATE EFZ_OLD_WINSDK)
    endif()
    if(MSVC)
        target_compile_options(lobby_session_tests PRIVATE /EHsc /utf-8)
        if(EFZ_XP_COMPAT)
            target_compile_definitions(lobby_session_tests PRIVATE
                WINVER=0x0501 _WIN32_WINNT=0x0501 EFZ_XP_COMPAT=1)
            target_compile_options(lobby_session_tests PRIVATE /Zc:threadSafeInit-)
        endif()
    endif()
    add_test(NAME lobby_session_tests COMMAND lobby_session_tests)
    set_tests_properties(lobby_session_tests PROPERTIES TIMEOUT 30)

    add_library(native_log_fixture SHARED tests/native_log_fixture.cpp)
    add_executable(native_log_history_tests tests/native_log_history_tests.cpp)
    target_include_directories(native_log_history_tests PRIVATE include)
    target_compile_features(native_log_history_tests PRIVATE cxx_std_17)
    target_compile_definitions(native_log_history_tests PRIVATE NOMINMAX)
    add_dependencies(native_log_history_tests native_log_fixture)
    add_test(NAME native_log_history_tests COMMAND native_log_history_tests $<TARGET_FILE:native_log_fixture>)
    set_tests_properties(native_log_history_tests PROPERTIES TIMEOUT 20)

    add_executable(process_injection_tests
        tests/process_injection_tests.cpp)
    target_include_directories(process_injection_tests PRIVATE include)
    target_compile_features(process_injection_tests PRIVATE cxx_std_17)
    target_compile_definitions(process_injection_tests PRIVATE NOMINMAX)
    add_test(NAME process_injection_tests COMMAND process_injection_tests)
    set_tests_properties(process_injection_tests PROPERTIES RUN_SERIAL TRUE TIMEOUT 45)

    add_executable(helper_delay_disconnect_tests
        tests/helper_delay_disconnect_tests.cpp
        src/netplay/bridge/helper_delay_disconnect.cpp)
    target_include_directories(helper_delay_disconnect_tests PRIVATE include)
    target_compile_features(helper_delay_disconnect_tests PRIVATE cxx_std_17)
    target_compile_definitions(helper_delay_disconnect_tests PRIVATE NOMINMAX)
    add_test(NAME helper_delay_disconnect_tests COMMAND helper_delay_disconnect_tests)

    add_executable(options_ini_tests tests/options_ini_tests.cpp
        src/netplay/hooks/options_ini.cpp src/netplay/core/mod_settings.cpp)
    target_include_directories(options_ini_tests PRIVATE include)
    target_compile_features(options_ini_tests PRIVATE cxx_std_17)
    target_compile_definitions(options_ini_tests PRIVATE NOMINMAX)
    if(MSVC)
        target_compile_options(options_ini_tests PRIVATE /EHsc /utf-8)
    endif()
    add_test(NAME options_ini_tests COMMAND options_ini_tests)

    add_executable(console_delay_prompt_tests tests/console_delay_prompt_tests.cpp)
    target_include_directories(console_delay_prompt_tests PRIVATE include)
    target_compile_features(console_delay_prompt_tests PRIVATE cxx_std_17)
    target_compile_definitions(console_delay_prompt_tests PRIVATE NOMINMAX)
    if(MSVC)
        target_compile_options(console_delay_prompt_tests PRIVATE /Gy /EHsc /utf-8)
        target_link_options(console_delay_prompt_tests PRIVATE /OPT:REF)
    endif()
    add_test(NAME console_delay_prompt_tests COMMAND console_delay_prompt_tests)
    set_tests_properties(console_delay_prompt_tests PROPERTIES TIMEOUT 15)

    add_executable(session_start_worker_tests tests/session_start_worker_tests.cpp)
    target_include_directories(session_start_worker_tests PRIVATE include)
    target_compile_features(session_start_worker_tests PRIVATE cxx_std_17)
    target_compile_definitions(session_start_worker_tests PRIVATE NOMINMAX)
    if(MSVC)
        target_compile_options(session_start_worker_tests PRIVATE /Gy /EHsc /utf-8)
        target_link_options(session_start_worker_tests PRIVATE /OPT:REF)
        if(EFZ_XP_COMPAT)
            target_compile_definitions(session_start_worker_tests PRIVATE
                WINVER=0x0501 _WIN32_WINNT=0x0501 EFZ_XP_COMPAT=1)
            target_compile_options(session_start_worker_tests PRIVATE /Zc:threadSafeInit-)
        endif()
    endif()
    add_test(NAME session_start_worker_tests COMMAND session_start_worker_tests)
    set_tests_properties(session_start_worker_tests PROPERTIES TIMEOUT 20)

    add_executable(delay_selection_tests tests/delay_selection_tests.cpp)
    target_include_directories(delay_selection_tests PRIVATE include)
    target_compile_features(delay_selection_tests PRIVATE cxx_std_17)
    add_test(NAME delay_selection_tests COMMAND delay_selection_tests)

    add_executable(training_handoff_tests tests/training_handoff_tests.cpp)
    target_include_directories(training_handoff_tests PRIVATE include)
    target_compile_features(training_handoff_tests PRIVATE cxx_std_17)
    if(MSVC AND EFZ_XP_COMPAT)
        target_compile_definitions(training_handoff_tests PRIVATE
            WINVER=0x0501 _WIN32_WINNT=0x0501 EFZ_XP_COMPAT=1)
        target_compile_options(training_handoff_tests PRIVATE /Zc:threadSafeInit-)
    endif()
    add_test(NAME training_handoff_tests COMMAND training_handoff_tests)

    add_executable(netplay_state_snapshot_tests tests/netplay_state_snapshot_tests.cpp)
    target_include_directories(netplay_state_snapshot_tests PRIVATE include)
    target_compile_features(netplay_state_snapshot_tests PRIVATE cxx_std_17)
    if(MSVC AND EFZ_XP_COMPAT)
        target_compile_definitions(netplay_state_snapshot_tests PRIVATE
            WINVER=0x0501 _WIN32_WINNT=0x0501 EFZ_XP_COMPAT=1)
        target_compile_options(netplay_state_snapshot_tests PRIVATE /Zc:threadSafeInit-)
    endif()
    add_test(NAME netplay_state_snapshot_tests COMMAND netplay_state_snapshot_tests)

    # efz-rank-ingame: ランク機能の試験（オフライン）と、本番を読むだけの検証
    set(EFZ_RANKED_TEST_SOURCES
        src/ranked/json_lite.cpp
        src/ranked/rank_api.cpp
        src/ranked/rank_config.cpp
        src/ranked/mod_updater.cpp
        src/ranked/ws_client.cpp
        src/ranked/ranked_session.cpp
        src/ranked/udp_bridge.cpp
        tests/log_stub.cpp
        src/netplay/core/i18n_ja.cpp
        src/netplay/core/tls_http_client.cpp)
    foreach(_ranked_exe ranked_tests ranked_probe)
        if(_ranked_exe STREQUAL "ranked_tests")
            add_executable(${_ranked_exe} EXCLUDE_FROM_ALL tests/ranked_tests.cpp ${EFZ_RANKED_TEST_SOURCES})
        else()
            add_executable(${_ranked_exe} EXCLUDE_FROM_ALL tools/ranked_probe.cpp ${EFZ_RANKED_TEST_SOURCES})
        endif()
        target_include_directories(${_ranked_exe} PRIVATE include)
        target_compile_features(${_ranked_exe} PRIVATE cxx_std_17)
        target_compile_definitions(${_ranked_exe} PRIVATE NOMINMAX)
        if(MSVC)
            target_compile_options(${_ranked_exe} PRIVATE /utf-8 /EHsc)   # 日本語のコメントを、正しく読む
        endif()
        if(EFZ_EMBEDDED_TLS)
            target_compile_definitions(${_ranked_exe} PRIVATE EFZ_EMBEDDED_TLS=1)
            target_link_libraries(${_ranked_exe} PRIVATE mbedtls mbedx509 mbedcrypto)
        endif()
        target_link_libraries(${_ranked_exe} PRIVATE ws2_32)
    endforeach()
    add_test(NAME ranked_tests COMMAND ranked_tests)

    # 描画フックと窓のメッセージ処理が、別の MOD と輪にならないこと（ゲームなし）
    if(TARGET minhook)
        add_executable(overlay_chain_tests EXCLUDE_FROM_ALL tests/overlay_chain_tests.cpp)
        target_include_directories(overlay_chain_tests PRIVATE include)
        target_compile_features(overlay_chain_tests PRIVATE cxx_std_17)
        target_compile_definitions(overlay_chain_tests PRIVATE NOMINMAX)
        target_link_libraries(overlay_chain_tests PRIVATE minhook)
        if(MSVC)
            target_compile_options(overlay_chain_tests PRIVATE /utf-8 /EHsc)
        endif()
        add_test(NAME overlay_chain_tests COMMAND overlay_chain_tests)
    endif()

    # コンボトライアルの判定・記録・JSON の試験（ゲームなし）
    add_executable(trial_tests EXCLUDE_FROM_ALL tests/trial_tests.cpp src/trial/combo_trial.cpp src/ranked/json_lite.cpp)
    target_include_directories(trial_tests PRIVATE include)
    target_compile_features(trial_tests PRIVATE cxx_std_17)
    target_compile_definitions(trial_tests PRIVATE NOMINMAX)
    if(MSVC)
        target_compile_options(trial_tests PRIVATE /utf-8 /EHsc)
    endif()
    add_test(NAME trial_tests COMMAND trial_tests)

    # 動画の再生（Media Foundation）の確認用。tests/data/video_probe.mp4（映像＋音）を再生して、時計・一時停止・移動を調べる
    add_executable(video_probe EXCLUDE_FROM_ALL tests/video_probe.cpp src/netplay/core/video_player.cpp tests/log_stub.cpp)
    target_include_directories(video_probe PRIVATE include)
    target_compile_features(video_probe PRIVATE cxx_std_17)
    target_compile_definitions(video_probe PRIVATE NOMINMAX)
    if(MSVC)
        target_compile_options(video_probe PRIVATE /utf-8 /EHsc)
    endif()
    target_link_libraries(video_probe PRIVATE winmm ole32 d3d9)

    add_executable(network_endpoint_tests EXCLUDE_FROM_ALL
        tests/network_endpoint_tests.cpp
        src/netplay/core/network_capability.cpp
        src/netplay/core/network_endpoint.cpp)
    target_include_directories(network_endpoint_tests PRIVATE include)
    target_compile_features(network_endpoint_tests PRIVATE cxx_std_17)
    target_compile_definitions(network_endpoint_tests PRIVATE NOMINMAX)
    target_link_libraries(network_endpoint_tests PRIVATE ws2_32)

    if(MSVC)
        if(EFZ_XP_COMPAT)
            target_compile_options(network_endpoint_tests PRIVATE /W4 /EHsc)
            target_compile_definitions(network_endpoint_tests PRIVATE
                WINVER=0x0501 _WIN32_WINNT=0x0501 EFZ_XP_COMPAT=1)
            target_compile_options(network_endpoint_tests PRIVATE
                /Zc:threadSafeInit-)
        else()
            target_compile_options(network_endpoint_tests PRIVATE
                /W4 /permissive- /EHsc)
        endif()

        if(EFZ_STATIC_RUNTIME)
            set_property(TARGET network_endpoint_tests PROPERTY
                MSVC_RUNTIME_LIBRARY
                "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        endif()
    endif()

    add_test(NAME network_endpoint_tests COMMAND network_endpoint_tests)

    add_executable(console_handoff_contract_tests EXCLUDE_FROM_ALL
        tests/console_handoff_contract_tests.cpp)
    target_include_directories(console_handoff_contract_tests PRIVATE include)
    target_compile_features(console_handoff_contract_tests PRIVATE cxx_std_17)
    target_compile_definitions(console_handoff_contract_tests PRIVATE NOMINMAX)

    if(MSVC)
        if(EFZ_XP_COMPAT)
            target_compile_options(console_handoff_contract_tests PRIVATE
                /W4 /EHsc)
            target_compile_definitions(console_handoff_contract_tests PRIVATE
                WINVER=0x0501 _WIN32_WINNT=0x0501 EFZ_XP_COMPAT=1)
            target_compile_options(console_handoff_contract_tests PRIVATE
                /Zc:threadSafeInit-)
        else()
            target_compile_options(console_handoff_contract_tests PRIVATE
                /W4 /permissive- /EHsc)
        endif()

        if(EFZ_STATIC_RUNTIME)
            set_property(TARGET console_handoff_contract_tests PROPERTY
                MSVC_RUNTIME_LIBRARY
                "MultiThreaded$<$<CONFIG:Debug>:Debug>")
        endif()
    endif()

    add_test(
        NAME console_handoff_contract_tests
        COMMAND console_handoff_contract_tests)
endif()

if(BUILD_TESTING)
    add_executable(frontend_lifecycle_tests tests/frontend_lifecycle_tests.cpp)
    target_include_directories(frontend_lifecycle_tests PRIVATE include)
    target_compile_features(frontend_lifecycle_tests PRIVATE cxx_std_17)
    target_compile_options(frontend_lifecycle_tests PRIVATE /UNDEBUG)
    add_test(NAME frontend_lifecycle_tests COMMAND frontend_lifecycle_tests)
    add_executable(bridge_lifecycle_state_tests tests/bridge_lifecycle_state_tests.cpp)
    target_include_directories(bridge_lifecycle_state_tests PRIVATE include)
    target_compile_features(bridge_lifecycle_state_tests PRIVATE cxx_std_17)
    target_compile_options(bridge_lifecycle_state_tests PRIVATE /UNDEBUG)
    add_test(NAME bridge_lifecycle_state_tests COMMAND bridge_lifecycle_state_tests)
endif()
