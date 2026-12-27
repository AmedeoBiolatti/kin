# Assertions are part of the test contract. Keep them enabled even when the
# surrounding build uses a Release configuration (whose standard flags define
# NDEBUG), and preserve setup expressions written inside legacy assertions.
add_compile_options(
    "$<$<CXX_COMPILER_ID:GNU,Clang,AppleClang>:-UNDEBUG>"
    "$<$<CXX_COMPILER_ID:MSVC>:/UNDEBUG>"
)

# KIN_TEST_PROFILE=config (set by the CI builds that check one option set, such
# as a shipping or size-optimized configuration) skips the tests listed here.
# Each is a unit of pure logic, or a check of a tool or CMake script that
# configures its own projects: its result is the same in every configuration,
# and the default build and the full CI builds run it. A test whose outcome
# depends on an option (renderer, image or font support, platform layer,
# shipping features, packaging, a component, or a KIN_ENABLE_* macro in its
# source) must not be listed.
if(NOT KIN_TEST_PROFILE MATCHES "^(all|config)$")
    message(FATAL_ERROR "KIN_TEST_PROFILE must be all or config, not '${KIN_TEST_PROFILE}'")
endif()
set(KIN_CONFIG_INDEPENDENT_TESTS
    kin-anim-core kin-anim-format kin-anim-player kin-anim-state-machine
    kin-bidi kin-dialogue kin-hex kin-instrumentation kin-jobs kin-serial-jobs
    kin-math3d kin-navmesh3d kin-owned-scene-session kin-particles kin-path-server
    kin-pathfinding kin-prefab kin-prefab-structure kin-resource-graph kin-save
    kin-shapes kin-sprite-animation kin-tilemap kin-tweens
    kin-ecs kin-ecs-animation kin-ecs-component kin-ecs-editor kin-ecs-entity kin-ecs-events
    kin-ecs-inspection kin-ecs-lifecycle kin-ecs-spawn kin-ecs-system kin-ecs-time
    # Python tests of the tools.
    kin-asset-cooking kin-asset-report kin-bundled-fonts kin-components kin-eval-python
    kin-release-acceptance-tools kin-release-publishing kin-rendering-ci-python
    kin-build-config kin-shader-build)

function(kin_test_registered test_name result)
    if(KIN_TEST_PROFILE STREQUAL "config" AND test_name IN_LIST KIN_CONFIG_INDEPENDENT_TESTS)
        set(${result} FALSE PARENT_SCOPE)
    else()
        set(${result} TRUE PARENT_SCOPE)
    endif()
endfunction()

# A test that runs a script instead of a test executable.
function(kin_add_script_test test_name)
    kin_test_registered(${test_name} registered)
    if(registered)
        add_test(NAME ${test_name} COMMAND ${ARGN})
    endif()
endfunction()

find_package(Python3 QUIET COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND)
    kin_add_script_test(kin-build-config
        "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/build_config_tests.py"
            --cmake "${CMAKE_COMMAND}" --generator "${CMAKE_GENERATOR}")
    if(TARGET kin_ui2_widgets AND CMAKE_EXPORT_COMPILE_COMMANDS AND CMAKE_GENERATOR MATCHES "^Ninja")
        kin_add_script_test(kin-widget-pch-build
            "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/widget_pch_build_tests.py"
                --commands "${CMAKE_BINARY_DIR}/compile_commands.json")
    endif()
    if(KIN_GLSLC)
        kin_add_script_test(kin-shader-build
            "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/shader_build_tests.py"
                --cmake "${CMAKE_COMMAND}" --glslc "${KIN_GLSLC}" --generator "${CMAKE_GENERATOR}")
    endif()
    foreach(test kin-build-config kin-shader-build)
        if(TEST ${test})
            set_tests_properties(${test} PROPERTIES TIMEOUT 120)
        endif()
    endforeach()
    add_test(NAME kin-development-python COMMAND "${Python3_EXECUTABLE}" -m unittest discover -s "${CMAKE_CURRENT_SOURCE_DIR}/development" -v)
    set_tests_properties(kin-development-python PROPERTIES TIMEOUT 60)
    add_test(NAME kin-automation-python
        COMMAND "${Python3_EXECUTABLE}" -m unittest discover -s "${CMAKE_CURRENT_SOURCE_DIR}/automation" -v)
    set_tests_properties(kin-automation-python PROPERTIES TIMEOUT 60)
    kin_add_script_test(kin-rendering-ci-python
        "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/rendering_ci_tests.py")
    kin_add_script_test(kin-eval-python
        "${Python3_EXECUTABLE}" -m unittest discover -s "${CMAKE_CURRENT_SOURCE_DIR}/eval" -v)
    if(TEST kin-eval-python)
        set_tests_properties(kin-eval-python PROPERTIES TIMEOUT 120)
    endif()
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_GENERATOR STREQUAL "Ninja")
        get_property(component_manifest GLOBAL PROPERTY KIN_COMPONENT_MANIFEST)
        add_test(NAME kin-component-targets
            COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/check_component_targets.py"
                --build "${CMAKE_BINARY_DIR}" --manifest "${component_manifest}"
                --output "${CMAKE_BINARY_DIR}/component-reports/targets-$<CONFIG>.json")
    endif()
    kin_add_script_test(kin-components
        "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/component_config_tests.py")
    kin_add_script_test(kin-release-acceptance-tools
        "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/release_acceptance_tests.py")
    kin_add_script_test(kin-release-publishing
        "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/release_publishing_tests.py")
    kin_add_script_test(kin-bundled-fonts
        "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/check_bundled_fonts.py")
    kin_add_script_test(kin-asset-cooking
        "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/asset_cooking_tests.py")
    kin_add_script_test(kin-asset-report
        "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/asset_report_tests.py")
    add_executable(kin_import_2d_native_tests import_2d_native_tests.cpp)
    target_link_libraries(kin_import_2d_native_tests PRIVATE kin::engine)
    add_test(NAME kin-import-2d
        COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/import_2d_tests.py"
            --validator "$<TARGET_FILE:kin_import_2d_native_tests>")
endif()

function(kin_add_test target test_name)
    kin_test_registered(${test_name} registered)
    if(NOT registered)
        return()
    endif()
    cmake_parse_arguments(TEST "" "LINK_TARGET" "SOURCES;LIBRARIES;DEFINITIONS;COMPILE_OPTIONS" ${ARGN})
    add_executable(${target} ${TEST_SOURCES})
    set_property(TARGET ${target} PROPERTY KIN_LINK_WITHOUT_LTO TRUE) # see cmake/kin_release.cmake
    if(NOT TEST_LINK_TARGET)
        set(TEST_LINK_TARGET kin::engine)
    endif()
    target_link_libraries(${target} PRIVATE ${TEST_LINK_TARGET} ${TEST_LIBRARIES})
    if(TEST_DEFINITIONS)
        target_compile_definitions(${target} PRIVATE ${TEST_DEFINITIONS})
    endif()
    if(TEST_COMPILE_OPTIONS)
        target_compile_options(${target} PRIVATE ${TEST_COMPILE_OPTIONS})
    endif()
    add_test(NAME ${test_name} COMMAND ${target})
endfunction()

# Component-owned tests use the same registry as configuration and packaging.
function(kin_add_component_test component target test_name)
    get_property(declared GLOBAL PROPERTY KIN_COMPONENT_${component}_TESTS)
    if(NOT test_name IN_LIST declared)
        message(FATAL_ERROR "Test ${test_name} is not declared by component ${component}")
    endif()
    if(KIN_ENABLE_${component})
        kin_add_test(${target} ${test_name} ${ARGN})
        set_tests_properties(${test_name} PROPERTIES LABELS "component:${component}")
    endif()
endfunction()

# Each translation unit includes just one public header. Keep the checks
# independent of PCH/unity builds so missing includes cannot be hidden.
add_library(kin_scene_headers_check OBJECT scene_header_check.cpp script_engine_header_check.cpp)
target_include_directories(kin_scene_headers_check PRIVATE "${PROJECT_SOURCE_DIR}/engine/include")
target_link_libraries(kin_scene_headers_check PRIVATE kin::components)
target_compile_features(kin_scene_headers_check PRIVATE cxx_std_23)
set_target_properties(kin_scene_headers_check PROPERTIES DISABLE_PRECOMPILE_HEADERS ON UNITY_BUILD OFF)

# Compile each renderer data header on its own. PCH/unity builds must not
# hide missing direct includes.
add_library(kin_renderer_headers_check OBJECT
    ecs_render_header_check.cpp
    renderer_command_header_check.cpp
    renderer_queue_header_check.cpp
    renderer_sprite_instance_header_check.cpp
    renderer_sprite_catalog_header_check.cpp
    renderer_lighting_header_check.cpp
    particle_system_header_check.cpp
    tilemap_header_check.cpp
    normal_lighting2d_header_check.cpp
    renderer_flip_header_check.cpp
    renderer_backend_header_check.cpp
    renderer_interface_header_check.cpp
    renderer_backend_types_header_check.cpp
)
target_include_directories(kin_renderer_headers_check PRIVATE "${PROJECT_SOURCE_DIR}/engine/include")
target_link_libraries(kin_renderer_headers_check PRIVATE kin::components flecs::flecs_static)
target_compile_features(kin_renderer_headers_check PRIVATE cxx_std_23)
set_target_properties(kin_renderer_headers_check PROPERTIES DISABLE_PRECOMPILE_HEADERS ON UNITY_BUILD OFF)

# Public platform/UI headers must compile without transitive Window definitions.
# Compile them independently of PCH and unity builds.
add_library(kin_platform_headers_check OBJECT
    window_types_header_check.cpp
    windowed_app_header_check.cpp
    window_header_check.cpp
    input_header_check.cpp
    app_header_check.cpp
    ui2_context_header_check.cpp
)
target_include_directories(kin_platform_headers_check PRIVATE "${PROJECT_SOURCE_DIR}/engine/include")
target_link_libraries(kin_platform_headers_check PRIVATE kin::components flecs::flecs_static)
target_compile_features(kin_platform_headers_check PRIVATE cxx_std_23)
set_target_properties(kin_platform_headers_check PROPERTIES DISABLE_PRECOMPILE_HEADERS ON UNITY_BUILD OFF)

kin_add_test(kin_component_tests kin-component-config SOURCES component_tests.cpp)
# Platform services (kin/platform/services.hpp). The Steam backend opens a
# stand-in for Steam's library, built here with the same file name.
if(NOT EMSCRIPTEN AND KIN_ENABLE_SCRIPTING)
    add_library(kin_fake_steam_api SHARED fake_steam_api.cpp)
    target_include_directories(kin_fake_steam_api PRIVATE "${PROJECT_SOURCE_DIR}/engine/src/platform")
    target_link_libraries(kin_fake_steam_api PRIVATE kin::components)
    target_compile_features(kin_fake_steam_api PRIVATE cxx_std_23)
    target_include_directories(kin_fake_steam_api PRIVATE "${PROJECT_SOURCE_DIR}/engine/include")
    if(WIN32)
        set(_kin_fake_steam_name steam_api64)
    else()
        set(_kin_fake_steam_name steam_api)
    endif()
    set_target_properties(kin_fake_steam_api PROPERTIES OUTPUT_NAME ${_kin_fake_steam_name}
        LIBRARY_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake_steam"
        RUNTIME_OUTPUT_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/fake_steam"
        CXX_VISIBILITY_PRESET hidden)
    kin_add_test(kin_platform_services_tests kin-platform-services SOURCES platform_services_tests.cpp
        DEFINITIONS "KIN_FAKE_STEAM_DIR=\"$<TARGET_FILE_DIR:kin_fake_steam_api>\""
                    "KIN_FAKE_STEAM_FILE=\"$<TARGET_FILE_NAME:kin_fake_steam_api>\"")
    add_dependencies(kin_platform_services_tests kin_fake_steam_api)
    target_include_directories(kin_platform_services_tests PRIVATE "${PROJECT_SOURCE_DIR}/engine/src/platform")
endif()
# The Steam declarations against the Steamworks SDK's own headers, where a
# build is given one (it is not redistributable, so CI has none).
set(KIN_STEAMWORKS_SDK_DIR "" CACHE PATH "Steamworks SDK folder (holding public/steam), for steam_abi_check")
if(KIN_STEAMWORKS_SDK_DIR)
    if(NOT EXISTS "${KIN_STEAMWORKS_SDK_DIR}/public/steam/steam_api_flat.h")
        message(FATAL_ERROR "KIN_STEAMWORKS_SDK_DIR has no public/steam/steam_api_flat.h: ${KIN_STEAMWORKS_SDK_DIR}")
    endif()
    add_library(kin_steam_abi_check OBJECT steam_abi_check.cpp)
    target_include_directories(kin_steam_abi_check PRIVATE "${PROJECT_SOURCE_DIR}/engine/src/platform"
        "${PROJECT_SOURCE_DIR}/engine/include" "${KIN_STEAMWORKS_SDK_DIR}/public")
    target_link_libraries(kin_steam_abi_check PRIVATE kin::components)
    target_compile_features(kin_steam_abi_check PRIVATE cxx_std_23)
    # Valve's own library, loaded the way games load it.
    if(TARGET kin_platform_services_tests)
        if(WIN32)
            set(_kin_real_steam "${KIN_STEAMWORKS_SDK_DIR}/redistributable_bin/win64")
        elseif(APPLE)
            set(_kin_real_steam "${KIN_STEAMWORKS_SDK_DIR}/redistributable_bin/osx")
        else()
            set(_kin_real_steam "${KIN_STEAMWORKS_SDK_DIR}/redistributable_bin/linux64")
        endif()
        target_compile_definitions(kin_platform_services_tests PRIVATE "KIN_REAL_STEAM_DIR=\"${_kin_real_steam}\"")
        add_test(NAME kin-platform-services-real-steam COMMAND kin_platform_services_tests --real-steam)
    endif()
endif()

kin_add_test(kin_core_tests kin-core SOURCES core_tests.cpp)
kin_add_test(kin_math3d_tests kin-math3d SOURCES math3d_tests.cpp)
kin_add_test(kin_render3d_api_tests kin-render3d-api SOURCES render3d_api_tests.cpp)
kin_add_test(kin_shape_tests kin-shapes SOURCES shape_tests.cpp)
kin_add_test(kin_jobs_tests kin-jobs SOURCES jobs_tests.cpp)
kin_add_test(kin_serial_jobs_tests kin-serial-jobs SOURCES serial_jobs_tests.cpp LINK_TARGET kin_foundation)
kin_add_test(kin_instrumentation_tests kin-instrumentation
    SOURCES instrumentation_tests.cpp
    LIBRARIES kin::core_allocation_instrumentation
    DEFINITIONS KIN_ENABLE_INSTRUMENTATION
    COMPILE_OPTIONS
        "$<$<CXX_COMPILER_ID:GNU,Clang>:-O0>"
        "$<$<CXX_COMPILER_ID:MSVC>:/Od>"
)
kin_add_test(kin_anim_core_tests kin-anim-core SOURCES anim_core_tests.cpp)
kin_add_test(kin_input_workflow_tests kin-input-workflow SOURCES input_workflow_tests.cpp
    DEFINITIONS KIN_TEST_SDL_GAMEPAD=$<BOOL:${KIN_ENABLE_SDL_GAMEPAD}>)
kin_add_test(kin_scene_workflow2d_tests kin-scene-workflow2d SOURCES scene_workflow2d_tests.cpp)
kin_add_test(kin_navigation2d_tests kin-navigation2d SOURCES navigation2d_tests.cpp)
kin_add_test(kin_prefab_pool2d_tests kin-prefab-pool2d SOURCES prefab_pool2d_tests.cpp)
kin_add_test(kin_accessibility_tests kin-accessibility SOURCES accessibility_tests.cpp)
kin_add_test(kin_animation_lighting2d_tests kin-animation-lighting2d SOURCES animation_lighting2d_tests.cpp)
kin_add_test(kin_advanced_workflow2d_tests kin-advanced-workflow2d SOURCES advanced_workflow2d_tests.cpp)
kin_add_test(kin_normal_lighting2d_gpu_tests kin-normal-lighting2d-gpu SOURCES normal_lighting2d_gpu_tests.cpp)
set_tests_properties(kin-normal-lighting2d-gpu PROPERTIES SKIP_RETURN_CODE 77 LABELS gpu)
kin_add_test(kin_asset_lifetime_tests kin-asset-lifetime SOURCES asset_lifetime_tests.cpp)
kin_add_test(kin_memory_content_tests kin-memory-content SOURCES memory_content_tests.cpp)
kin_add_test(kin_anim_player_tests kin-anim-player SOURCES anim_player_tests.cpp)
kin_add_test(kin_anim_event_tests kin-anim-events SOURCES anim_event_tests.cpp anim_event_consumer_tests.cpp)
kin_add_test(kin_anim_state_machine_tests kin-anim-state-machine SOURCES anim_state_machine_tests.cpp)
kin_add_test(kin_anim_format_tests kin-anim-format SOURCES anim_format_tests.cpp)
kin_add_test(kin_ecs_tests kin-ecs SOURCES ecs_tests.cpp)
kin_add_test(kin_ecs_entity_tests kin-ecs-entity SOURCES ecs_entity_tests.cpp)
kin_add_test(kin_ecs_events_tests kin-ecs-events SOURCES ecs_events_tests.cpp)
kin_add_test(kin_ecs_component_tests kin-ecs-component SOURCES ecs_component_tests.cpp)
kin_add_test(kin_ecs_inspection_tests kin-ecs-inspection SOURCES ecs_inspection_tests.cpp)
kin_add_test(kin_ecs_editor_tests kin-ecs-editor SOURCES ecs_editor_tests.cpp)
kin_add_test(kin_ecs_system_tests kin-ecs-system SOURCES ecs_system_tests.cpp)
kin_add_test(kin_ecs_render_tests kin-ecs-render SOURCES ecs_render_tests.cpp)
kin_add_test(kin_ecs_animation_tests kin-ecs-animation SOURCES ecs_animation_tests.cpp)
kin_add_test(kin_sprite_animation_tests kin-sprite-animation SOURCES sprite_animation_tests.cpp)
kin_add_test(kin_particle_tests kin-particles SOURCES particle_tests.cpp)
kin_add_test(kin_pathfinding_tests kin-pathfinding SOURCES pathfinding_tests.cpp)
kin_add_test(kin_navmesh3d_tests kin-navmesh3d SOURCES navmesh3d_tests.cpp)
kin_add_test(kin_hex_tests kin-hex SOURCES hex_tests.cpp)
kin_add_test(kin_hex_demo_tests kin-hex-demo SOURCES hex_demo_tests.cpp
    DEFINITIONS KIN_HEX_DEMO_BAKED_FONT=$<BOOL:${KIN_HEX_DEMO_BAKED_FONT}>)
kin_add_test(kin_path_server_tests kin-path-server SOURCES path_server_tests.cpp)
kin_add_component_test(PHYSICS kin_physics_tests kin-physics
    SOURCES physics_tests.cpp LINK_TARGET kin::physics_render)
kin_add_component_test(PHYSICS kin_physics_component_tests kin-physics-component
    SOURCES physics_component_tests.cpp LINK_TARGET kin::physics)
kin_add_component_test(PHYSICS kin_physics_shapes_tests kin-physics-shapes
    SOURCES physics_shapes_tests.cpp LINK_TARGET kin::physics)
kin_add_component_test(PHYSICS kin_ecs_physics_tests kin-ecs-physics
    SOURCES ecs_physics_tests.cpp LINK_TARGET kin::physics_ecs)
kin_add_component_test(PHYSICS kin_ecs_physics_shapes_tests kin-ecs-physics-shapes
    SOURCES ecs_physics_shapes_tests.cpp LINK_TARGET kin::physics_ecs)
kin_add_component_test(PHYSICS kin_physics_character_tests kin-physics-character
    SOURCES physics_character_tests.cpp LINK_TARGET kin::physics_ecs)
kin_add_test(kin_ecs_time_tests kin-ecs-time SOURCES ecs_time_tests.cpp)
kin_add_test(kin_tween_tests kin-tweens SOURCES tween_tests.cpp)
kin_add_test(kin_ecs_spawn_tests kin-ecs-spawn SOURCES ecs_spawn_tests.cpp)
kin_add_test(kin_prefab_tests kin-prefab SOURCES prefab_tests.cpp prefab_data_tests.cpp)
kin_add_test(kin_prefab_structure_tests kin-prefab-structure SOURCES prefab_structure_tests.cpp)
kin_add_test(kin_ecs_lifecycle_tests kin-ecs-lifecycle SOURCES ecs_lifecycle_tests.cpp)
kin_add_test(kin_ui2_tests kin-ui2 SOURCES ui2_tests.cpp)
kin_add_test(kin_ui2_text_edit_tests kin-ui2-text-edit SOURCES ui2_text_edit_tests.cpp)
kin_add_test(kin_ui2_touch_controls_tests kin-ui2-touch-controls SOURCES ui2_touch_controls_tests.cpp)
kin_add_test(kin_ui2_text_tests kin-ui2-text SOURCES ui2_text_tests.cpp)
kin_add_test(kin_ui2_theme_file_tests kin-ui2-theme-file SOURCES ui2_theme_file_tests.cpp)
kin_add_test(kin_dialogue_tests kin-dialogue SOURCES dialogue_tests.cpp)
kin_add_test(kin_scene_flow_tests kin-scene-flow SOURCES scene_flow_tests.cpp)
kin_add_test(kin_saving_tests kin-saving SOURCES saving_tests.cpp)
kin_add_test(kin_l10n_tests kin-l10n SOURCES l10n_tests.cpp)
kin_add_test(kin_bidi_tests kin-bidi SOURCES bidi_tests.cpp)
if(KIN_ENABLE_IMAGE_IO)
    kin_add_test(kin_assets_tests kin-assets SOURCES assets_tests.cpp anim_asset_loader_tests.cpp)
else()
    kin_add_test(kin_assets_tests kin-assets SOURCES assets_no_image_tests.cpp anim_asset_loader_tests.cpp)
endif()
kin_add_test(kin_shipping_features_tests kin-shipping-features SOURCES shipping_features_tests.cpp)
kin_add_test(kin_sdl_capabilities_tests kin-sdl-capabilities SOURCES sdl_capabilities_tests.cpp
    DEFINITIONS KIN_TEST_SDL_GAMEPAD=$<BOOL:${KIN_ENABLE_SDL_GAMEPAD}>
        "KIN_TEST_SDL_HAS_X11=$<IN_LIST:x11,${KIN_SDL_VIDEO_DRIVERS}>"
        "KIN_TEST_SDL_HAS_WAYLAND=$<IN_LIST:wayland,${KIN_SDL_VIDEO_DRIVERS}>")
kin_add_test(kin_content_tests kin-content SOURCES content_tests.cpp)
kin_add_test(kin_file_watcher_tests kin-file-watcher SOURCES file_watcher_tests.cpp)
kin_add_component_test(NET kin_net_tests kin-net SOURCES net_tests.cpp LINK_TARGET kin::net)
kin_add_component_test(SCRIPTING kin_lua_script_tests kin-lua-script SOURCES lua_script_tests.cpp LINK_TARGET kin::scripting)
kin_add_component_test(AUDIO kin_audio_tests kin-audio SOURCES audio_tests.cpp LINK_TARGET kin::audio_ecs
    DEFINITIONS KIN_AUDIO_FIXTURES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/audio")
if(KIN_ENABLE_SCRIPTING AND KIN_ENABLE_AUDIO)
    target_link_libraries(kin_audio_tests PRIVATE kin::scripting_scenes)
endif()
kin_add_component_test(AUDIO kin_audio_component_tests kin-audio-component SOURCES audio_component_tests.cpp LINK_TARGET kin::audio)
kin_add_test(kin_platform_tests kin-platform SOURCES platform_tests.cpp)
kin_add_test(kin_window_points_tests kin-window-points SOURCES window_points_tests.cpp)
if(TEST kin-window-points)
    set_tests_properties(kin-window-points PROPERTIES ENVIRONMENT "KIN_WINDOW_POINT_SCALE=2;SDL_VIDEO_DRIVER=dummy")
endif()
kin_add_test(kin_platform_io_tests kin-platform-io SOURCES platform_io_tests.cpp)
if(CMAKE_SYSTEM_NAME MATCHES "^(Windows|Linux)$")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_GENERATOR STREQUAL "Ninja" AND
       CMAKE_CXX_COMPILER_ID STREQUAL "GNU" AND KIN_PGO_MODE STREQUAL "off")
        find_package(Python3 QUIET COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            add_test(NAME kin-compiler-pgo
                COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/compiler_pgo_tests.py"
                    --build "${CMAKE_CURRENT_BINARY_DIR}/compiler-pgo"
                    --cc "${CMAKE_C_COMPILER}" --cxx "${CMAKE_CXX_COMPILER}")
        endif()
    endif()
    add_test(NAME kin-release-policy
        COMMAND "${CMAKE_COMMAND}"
            "-DSOURCE_DIR=${CMAKE_CURRENT_SOURCE_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}"
            "-DCONFIG=$<CONFIG>" "-DGENERATOR=${CMAKE_GENERATOR}"
            "-DCC=${CMAKE_C_COMPILER}" "-DCXX=${CMAKE_CXX_COMPILER}"
            "-DLTO=${KIN_ENABLE_LTO}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/release_policy_tests.cmake"
        CONFIGURATIONS Release RelWithDebInfo MinSizeRel)
    add_library(kin_desktop_package_library SHARED desktop_package_library.cpp)
    add_executable(kin_desktop_package_fixture desktop_package_fixture.cpp)
    target_link_libraries(kin_desktop_package_fixture PRIVATE kin::engine kin_desktop_package_library)
    # Exercise the low-level loose-assets exporter; real Signal Siege acceptance
    # covers the canonical kin_game/.kinpak path.
    kin_configure_asset_pipeline(kin_desktop_package_fixture package_fixture
        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/desktop_package/assets"
        "${CMAKE_CURRENT_SOURCE_DIR}/fixtures/desktop_package/assets.manifest.json")
    set_property(TARGET kin_desktop_package_fixture PROPERTY KIN_GAME_QUALITY
        "${CMAKE_CURRENT_SOURCE_DIR}/../examples/signal_siege/quality.json")
    kin_package_game(kin_desktop_package_fixture RUNTIME_TARGETS kin_desktop_package_library)
    get_target_property(_package_script kin_desktop_package_fixture KIN_PACKAGE_SCRIPT)
    get_target_property(_package_name kin_desktop_package_fixture KIN_PACKAGE_NAME)
    add_test(NAME kin-desktop-package
        COMMAND "${CMAKE_COMMAND}"
            "-DPYTHON=${Python3_EXECUTABLE}"
            "-DPACKAGE_SCRIPT=${_package_script}"
            "-DPACKAGE_NAME=${_package_name}"
            "-DBUILD_DIR=${CMAKE_BINARY_DIR}"
            "-DTEST_DIR=${CMAKE_CURRENT_BINARY_DIR}"
            "-DCONFIG=$<CONFIG>"
            "-DEXECUTABLE=$<TARGET_FILE_NAME:kin_desktop_package_fixture>"
            "-DBUILD_EXECUTABLE=$<TARGET_FILE:kin_desktop_package_fixture>"
            "-DDEBUG_SYMBOLS=${KIN_PACKAGE_DEBUG_SYMBOLS}"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/desktop_package_tests.cmake"
        CONFIGURATIONS Release RelWithDebInfo MinSizeRel)
endif()
kin_add_test(kin_dmath_tests kin-dmath SOURCES dmath_tests.cpp LINK_TARGET kin_foundation)
kin_add_test(kin_save_tests kin-save SOURCES save_tests.cpp)
kin_add_test(kin_texture_file_tests kin-texture-file SOURCES texture_file_tests.cpp)
if(TARGET kin_texture_encode AND KIN_ENABLE_IMAGE_IO)
    kin_add_test(kin_texture_encode_tests kin-texture-encode SOURCES texture_encode_tests.cpp)
    target_link_libraries(kin_texture_encode_tests PRIVATE kin_texture_encode)
    target_compile_definitions(kin_texture_encode_tests PRIVATE "KIN_PACK_TOOL=\"$<TARGET_FILE:kin_pack>\"")
    add_dependencies(kin_texture_encode_tests kin_pack)
endif()
kin_add_test(kin_renderer_tests kin-renderer SOURCES renderer_tests.cpp)
# The engine's compiled shaders, beside kin_engine (not CMAKE_BINARY_DIR: kin may be built inside another project).
get_target_property(_kin_engine_binary_dir kin_engine BINARY_DIR)
if(KIN_HAS_GPU_RENDERER)
    add_dependencies(kin_renderer_tests kin_gpu_shader_data)
    target_include_directories(kin_renderer_tests PRIVATE "${_kin_engine_binary_dir}/kin_embed/kin_gpu_shader_data")
endif()
if(KIN_HAS_GPU_RENDERER AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_definitions(kin_renderer_tests PRIVATE KIN_TEST_GPU_FAILURES)
    target_link_options(kin_renderer_tests PRIVATE "-Wl,--wrap=SDL_SubmitGPUCommandBuffer"
        "-Wl,--wrap=SDL_CancelGPUCommandBuffer" "-Wl,--wrap=SDL_CreateGPUShader")
    if(KIN_EXPERIMENTAL_3D)
        target_link_options(kin_renderer_tests PRIVATE "-Wl,--wrap=SDL_CreateGPUComputePipeline")
    endif()
endif()
if(KIN_HAS_COMPACT_RENDERER)
    kin_add_test(kin_compact_renderer_tests kin-compact-renderer SOURCES compact_renderer_tests.cpp)
endif()
# Test-only material shaders for the GPU renderer tests. Without glslc (found by the
# engine) they are not compiled and the tests that need them skip.
set(_kin_test_shader_dir "${CMAKE_CURRENT_BINARY_DIR}/shaders")
target_compile_definitions(kin_renderer_tests PRIVATE KIN_TEST_SHADER_DIR="${_kin_test_shader_dir}")
target_compile_definitions(kin_renderer_tests PRIVATE
    KIN_GPU_SHADER_DIR_FOR_TESTS="${_kin_engine_binary_dir}/shaders")
if(KIN_GLSLC AND KIN_HAS_GPU_RENDERER)
    file(MAKE_DIRECTORY "${_kin_test_shader_dir}")
    set(_kin_test_spv)
    foreach(_name four_sources data_formats custom_vertex storage_read bench_read_texture bench_read_buffer bench_heavy)
        add_custom_command(
            OUTPUT "${_kin_test_shader_dir}/${_name}.frag.spv"
            COMMAND "${KIN_GLSLC}" -fshader-stage=fragment
                    -o "${_kin_test_shader_dir}/${_name}.frag.spv"
                    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${_name}.frag.glsl"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${_name}.frag.glsl"
            COMMENT "glslc: ${_name}.frag.glsl -> ${_name}.frag.spv"
            VERBATIM)
        list(APPEND _kin_test_spv "${_kin_test_shader_dir}/${_name}.frag.spv")
    endforeach()
    foreach(_name compute_gradient bench_light_field)
        add_custom_command(
            OUTPUT "${_kin_test_shader_dir}/${_name}.comp.spv"
            COMMAND "${KIN_GLSLC}" -fshader-stage=compute
                    -o "${_kin_test_shader_dir}/${_name}.comp.spv"
                    "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${_name}.comp.glsl"
            DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/${_name}.comp.glsl"
            COMMENT "glslc: ${_name}.comp.glsl -> ${_name}.comp.spv"
            VERBATIM)
        list(APPEND _kin_test_spv "${_kin_test_shader_dir}/${_name}.comp.spv")
    endforeach()
    add_custom_target(kin_test_shaders DEPENDS ${_kin_test_spv})
    add_dependencies(kin_renderer_tests kin_test_shaders)
endif()
kin_add_test(kin_rendering_tests kin-rendering SOURCES rendering_tests.cpp)
kin_add_test(kin_resource_graph_tests kin-resource-graph SOURCES resource_graph_tests.cpp)
if(KIN_HAS_GPU_RENDERER)
    kin_add_test(kin_gpu_memory_tests kin-gpu-memory SOURCES gpu_memory_tests.cpp)
    set_tests_properties(kin-gpu-memory PROPERTIES SKIP_RETURN_CODE 77)
endif()
if(KIN_EXPERIMENTAL_3D)
    kin_add_test(kin_scene_frame3d_tests kin-scene-frame3d SOURCES scene_frame3d_tests.cpp
        DEFINITIONS KIN_TEST_MODELS="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/models")
    kin_add_test(kin_render3d_cpu_tests kin-render3d-cpu SOURCES render3d_cpu_tests.cpp)
    kin_add_test(kin_render3d_tracking_tests kin-render3d-tracking SOURCES render3d_tracking_tests.cpp)
endif()
if(KIN_EXPERIMENTAL_3D AND KIN_ENABLE_SCENE3D_RUNTIME)
    kin_add_test(kin_model_profile3d_tests kin-model-profile3d SOURCES model_profile3d_tests.cpp
        DEFINITIONS KIN_TEST_MODELS="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/models")
    add_test(NAME kin-model-profile3d-gpu COMMAND kin_model_profile3d_tests gpu)
    set_tests_properties(kin-model-profile3d-gpu PROPERTIES SKIP_RETURN_CODE 77)
    kin_add_test(kin_script_scene3d_tests kin-script-scene3d SOURCES script_scene3d_tests.cpp script_scene3d_advanced_tests.cpp
        DEFINITIONS KIN_TEST_MODELS="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/models")
    add_test(NAME kin-script-scene3d-gpu COMMAND kin_script_scene3d_tests gpu)
    set_tests_properties(kin-script-scene3d-gpu PROPERTIES SKIP_RETURN_CODE 77)
    kin_add_test(kin_errors3d_tests kin-errors3d SOURCES errors3d_tests.cpp
        DEFINITIONS KIN_TEST_MODELS="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/models")
    kin_add_test(kin_diagnostics3d_tests kin-diagnostics3d SOURCES diagnostics3d_tests.cpp)
    kin_add_test(kin_interaction3d_tests kin-interaction3d SOURCES interaction3d_tests.cpp
        LIBRARIES kin::core_allocation_instrumentation)
    set_tests_properties(kin-interaction3d PROPERTIES SKIP_RETURN_CODE 77)
    kin_add_test(kin_character_action3d_tests kin-character-actions3d SOURCES character_action3d_tests.cpp
        LIBRARIES kin::core_allocation_instrumentation)
    kin_add_test(kin_animation_event3d_tests kin-animation-events3d SOURCES animation_event3d_tests.cpp
        LIBRARIES kin::core_allocation_instrumentation)
    kin_add_test(kin_joint_attachment3d_tests kin-joint-attachment3d SOURCES joint_attachment3d_tests.cpp
        LIBRARIES kin::core_allocation_instrumentation)
    set_tests_properties(kin-joint-attachment3d PROPERTIES SKIP_RETURN_CODE 77)
    kin_add_test(kin_camera_rig3d_tests kin-camera-rig3d SOURCES camera_rig3d_tests.cpp
        LIBRARIES kin::core_allocation_instrumentation
        DEFINITIONS KIN_TEST_MODELS="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/models")
    set_tests_properties(kin-camera-rig3d PROPERTIES SKIP_RETURN_CODE 77)
    kin_add_test(kin_physics3d_query_tests kin-physics3d-queries SOURCES physics3d_query_tests.cpp
        LIBRARIES kin::core_allocation_instrumentation)
    kin_add_test(kin_scene_queries3d_tests kin-scene-queries3d SOURCES scene_queries3d_tests.cpp
        LIBRARIES kin::core_allocation_instrumentation)
    set_tests_properties(kin-scene-queries3d PROPERTIES SKIP_RETURN_CODE 77)
    kin_add_test(kin_camp_input_tests kin-camp-input SOURCES camp_input_tests.cpp)
    kin_add_test(kin_camp_gameplay3d_tests kin-camp-gameplay3d SOURCES camp_gameplay3d_tests.cpp
        DEFINITIONS KIN_TEST_SUMMIT="${PROJECT_SOURCE_DIR}/examples/camp_walk/content")
    set_tests_properties(kin-camp-gameplay3d PROPERTIES SKIP_RETURN_CODE 77)
    add_test(NAME kin-camp-push COMMAND kin_camp_gameplay3d_tests push)
    set_tests_properties(kin-camp-push PROPERTIES SKIP_RETURN_CODE 77)
    # Isolate GPU/Jolt setup/retirement between cases on RAM-constrained hosts.
    foreach(_case RANGE 0 7)
        add_test(NAME kin-camp-action-${_case} COMMAND kin_camp_gameplay3d_tests action ${_case})
        set_tests_properties(kin-camp-action-${_case} PROPERTIES SKIP_RETURN_CODE 77)
    endforeach()
    kin_add_test(kin_scene_pipeline3d_tests kin-scene-pipeline3d SOURCES scene_pipeline3d_tests.cpp)
    set_tests_properties(kin-scene-pipeline3d PROPERTIES SKIP_RETURN_CODE 77)
    kin_add_test(kin_prefab_pool3d_tests kin-prefab-pool3d SOURCES prefab_pool3d_tests.cpp
        DEFINITIONS KIN_TEST_MODELS="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/models"
                    KIN_TEST_SUMMIT="${PROJECT_SOURCE_DIR}/examples/camp_walk/content")
    set_tests_properties(kin-prefab-pool3d PROPERTIES SKIP_RETURN_CODE 77)
    kin_add_test(kin_runtime_scene3d_tests kin-runtime-scene3d SOURCES runtime_scene3d_tests.cpp
        DEFINITIONS KIN_TEST_MODELS="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/models"
                    KIN_TEST_SUMMIT="${PROJECT_SOURCE_DIR}/examples/camp_walk/content")
    set_tests_properties(kin-runtime-scene3d PROPERTIES SKIP_RETURN_CODE 77)
    kin_add_test(kin_particle_assets3d_tests kin-particle-assets3d SOURCES particle_assets3d_tests.cpp
        DEFINITIONS KIN_TEST_MODELS="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/models"
                    KIN_TEST_SUMMIT="${PROJECT_SOURCE_DIR}/examples/camp_walk/content")
    kin_add_test(kin_particle_shadow_tests kin-particle-shadows3d SOURCES particle_shadow_cast3d_tests.cpp)
    set_tests_properties(kin-particle-shadows3d PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 1800)
    add_test(NAME kin-particle-assets3d-cpu COMMAND kin_particle_assets3d_tests cpu)
    set_tests_properties(kin-particle-assets3d PROPERTIES SKIP_RETURN_CODE 77)
    kin_add_test(kin_physics3d_asset_tests kin-physics3d-assets SOURCES physics3d_asset_tests.cpp
        DEFINITIONS KIN_TEST_SUMMIT="${PROJECT_SOURCE_DIR}/examples/camp_walk/content")
    # Material graphs (material_graph3d.hpp): the compiler, on the CPU (with glslc: every node type compiled).
    kin_add_test(kin_material_graph3d_tests kin-material-graph3d SOURCES material_graph3d_tests.cpp)
    kin_cook_material_graph(_cooked_graph SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/shaders/tinted.kingraph")
    if(_cooked_graph)
        add_custom_target(kin_material_graph_cooked DEPENDS ${_cooked_graph})
        add_dependencies(kin_material_graph3d_tests kin_material_graph_cooked)
        target_compile_definitions(kin_material_graph3d_tests PRIVATE KIN_TEST_COOKED_GRAPH="${_cooked_graph}")
    endif()
    # A content folder's graphs, every one cooked beside it (kin_cook_material_graphs: what kin_game ships).
    file(COPY "${CMAKE_CURRENT_SOURCE_DIR}/shaders/tinted.kingraph" DESTINATION "${CMAKE_CURRENT_BINARY_DIR}/graph_content/sub")
    kin_cook_material_graphs(_cooked_folder CONTENT "${CMAKE_CURRENT_BINARY_DIR}/graph_content")
    if(_cooked_folder)
        add_custom_target(kin_material_graph_cooked_folder DEPENDS ${_cooked_folder})
        add_dependencies(kin_material_graph3d_tests kin_material_graph_cooked_folder)
        target_compile_definitions(kin_material_graph3d_tests PRIVATE
            KIN_TEST_COOKED_CONTENT="${CMAKE_CURRENT_BINARY_DIR}/graph_content")
    endif()
    # Other engines' materials as kin's (material_import3d.hpp), on the CPU.
    kin_add_test(kin_material_import3d_tests kin-material-import3d SOURCES material_import3d_tests.cpp
        DEFINITIONS KIN_TEST_IMAGES="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/images"
                    KIN_TEST_UNREAL="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/unreal"
                    KIN_TEST_UNITY="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/unity"
                    KIN_TEST_GODOT_VISUAL="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/godot_visual")
    target_include_directories(kin_material_import3d_tests PRIVATE ${PROJECT_SOURCE_DIR}/engine/src/render3d)
    kin_add_test(kin_material_assets3d_tests kin-material-assets3d SOURCES material_assets3d_tests.cpp
        DEFINITIONS KIN_TEST_MODELS="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/models"
                    KIN_TEST_SUMMIT="${PROJECT_SOURCE_DIR}/examples/camp_walk/content")
    if(KIN_GLSLC)
        kin_compile_glsl(_kin_material_shader OUTPUT_DIR "${_kin_test_shader_dir}" SOURCES shaders/custom_flat.frag.glsl)
        add_custom_target(kin_material_test_shader DEPENDS ${_kin_material_shader})
        add_dependencies(kin_material_assets3d_tests kin_material_test_shader)
        target_compile_definitions(kin_material_assets3d_tests PRIVATE KIN_TEST_MATERIAL_SHADER="${_kin_test_shader_dir}/custom_flat.frag.spv")
    endif()
    set_tests_properties(kin-material-assets3d PROPERTIES SKIP_RETURN_CODE 77)
    kin_add_test(kin_scene_session3d_tests kin-scene-session3d SOURCES scene_session3d_tests.cpp
        DEFINITIONS KIN_TEST_MODELS="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/models"
                    KIN_TEST_SUMMIT="${PROJECT_SOURCE_DIR}/examples/camp_walk/content")
    set_tests_properties(kin-scene-session3d PROPERTIES SKIP_RETURN_CODE 77)
    kin_add_test(kin_scene3d_asset_tests kin-scene3d-assets SOURCES scene3d_asset_tests.cpp
        DEFINITIONS KIN_TEST_MODELS="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/models"
                    KIN_TEST_SUMMIT="${PROJECT_SOURCE_DIR}/examples/camp_walk/content")
    set_tests_properties(kin-scene3d-assets PROPERTIES SKIP_RETURN_CODE 77)
    kin_add_test(kin_model_assets3d_tests kin-model-assets3d SOURCES model_assets3d_tests.cpp
        DEFINITIONS KIN_TEST_MODELS="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/models")
    set_tests_properties(kin-model-assets3d PROPERTIES SKIP_RETURN_CODE 77)
    kin_add_test(kin_mesh_cluster_tests kin-mesh-clusters SOURCES mesh_cluster_tests.cpp)
    kin_add_test(kin_skeleton_tests kin-skeleton SOURCES skeleton_tests.cpp)
    kin_add_test(kin_physics3d_tests kin-physics3d SOURCES physics3d_tests.cpp)
    add_test(NAME kin-physics3d-first-hull COMMAND kin_physics3d_tests first-hull)
    add_test(NAME kin-physics3d-first-mesh COMMAND kin_physics3d_tests first-mesh)
    kin_add_test(kin_physics3d_ecs_tests kin-physics3d-ecs SOURCES physics3d_ecs_tests.cpp)
    kin_add_test(kin_physics3d_character_tests kin-physics3d-character SOURCES physics3d_character_tests.cpp
        DEFINITIONS KIN_TEST_REFERENCE_SCENES="${PROJECT_SOURCE_DIR}/tests/reference/scenes")
    kin_add_test(kin_physics3d_traversal_tests kin-physics3d-traversal SOURCES physics3d_traversal_tests.cpp
        DEFINITIONS KIN_TEST_REFERENCE_SCENES="${PROJECT_SOURCE_DIR}/tests/reference/scenes")
    kin_add_test(kin_physics3d_ragdoll_tests kin-physics3d-ragdoll SOURCES physics3d_ragdoll_tests.cpp)
    kin_add_test(kin_physics3d_rope_tests kin-physics3d-rope SOURCES physics3d_rope_tests.cpp)
    # Some 270 tests, most of them GPU: ten minutes on lavapipe on a CI runner. They
    # are shards of one executable (render3d_tests.cpp, --shard=INDEX/COUNT), so that
    # CI can run them in parallel jobs: the software GPU already uses every core of
    # one runner, so shards in one job gain little. ci.yml has a job for each shard
    # (its "Test" step fails if a shard is missing, and the count is checked there).
    # A TIMEOUT property takes precedence over ctest --timeout, and a shard is a
    # fraction of the suite.
    set(KIN_RENDER3D_TEST_SHARDS 3)
    math(EXPR _last_shard "${KIN_RENDER3D_TEST_SHARDS} - 1")
    add_executable(kin_render3d_tests render3d_tests.cpp)
    set_property(TARGET kin_render3d_tests PROPERTY KIN_LINK_WITHOUT_LTO TRUE)
    target_link_libraries(kin_render3d_tests PRIVATE kin::engine)
    target_compile_definitions(kin_render3d_tests PRIVATE
        KIN_TEST_MODELS="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/models"
        KIN_TEST_MATERIAL_SHADERS="${CMAKE_CURRENT_SOURCE_DIR}/shaders")
    # A surface shader's variants made at build time (kin_compile_surface_shader), drawn against the same surface
    # compiled at run time (test_gpu_surface_shader).
    kin_compile_surface_shader(_surface_test_spv OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/surface_tests"
        SOURCE "${CMAKE_CURRENT_SOURCE_DIR}/shaders/surface_tint.surface.glsl")
    if(_surface_test_spv)
        kin_embed_files(kin_render3d_tests NAME surface_test_shaders FILES ${_surface_test_spv})
        target_compile_definitions(kin_render3d_tests PRIVATE KIN_TEST_SURFACE_SPIRV)
    endif()
    foreach(_shard RANGE 0 ${_last_shard})
        add_test(NAME kin-render3d-shard-${_shard}
            COMMAND kin_render3d_tests --shard=${_shard}/${KIN_RENDER3D_TEST_SHARDS})
        set_tests_properties(kin-render3d-shard-${_shard} PROPERTIES TIMEOUT 1800)
    endforeach()
endif()
if(KIN_EXPERIMENTAL_3D AND KIN_HAS_GPU_RENDERER)
    get_target_property(_kin_test_groups kin_engine KIN_GPU_3D_GROUPS)
    kin_add_test(kin_render3d_gi_tests kin-render3d-gi-resolve SOURCES render3d_gi_tests.cpp)
    kin_compile_glsl(_gi_test_spv OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/gi_tests/shaders"
        SOURCES "${PROJECT_SOURCE_DIR}/engine/shaders/gi_resolve.comp.glsl"
                "${PROJECT_SOURCE_DIR}/engine/shaders/gi_surface.comp.glsl"
                "${PROJECT_SOURCE_DIR}/engine/shaders/gtao.comp.glsl"
                "${PROJECT_SOURCE_DIR}/engine/shaders/gtao_chain.comp.glsl"
                "${PROJECT_SOURCE_DIR}/engine/shaders/gi_probe_trace.comp.glsl"
                "${PROJECT_SOURCE_DIR}/engine/shaders/gi_probe_update.comp.glsl"
                "${PROJECT_SOURCE_DIR}/engine/shaders/gi_probe_update_adaptive.comp.glsl"
                "${PROJECT_SOURCE_DIR}/engine/shaders/gi_probe_place.comp.glsl")
    kin_embed_files(kin_render3d_gi_tests NAME gi_test_shaders FILES ${_gi_test_spv})
    set_tests_properties(kin-render3d-gi-resolve PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME kin-render3d-gi-update COMMAND kin_render3d_gi_tests update)
    set_tests_properties(kin-render3d-gi-update PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME kin-render3d-gi-placement COMMAND kin_render3d_gi_tests placement)
    set_tests_properties(kin-render3d-gi-placement PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME kin-render3d-gi-surface-hits COMMAND kin_render3d_gi_tests surface-hits)
    set_tests_properties(kin-render3d-gi-surface-hits PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME kin-render3d-gi-surface-reconstruction COMMAND kin_render3d_gi_tests surface-reconstruction)
    set_tests_properties(kin-render3d-gi-surface-reconstruction PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    add_test(NAME kin-render3d-gi-surface-history COMMAND kin_render3d_gi_tests surface-history)
    set_tests_properties(kin-render3d-gi-surface-history PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    if("gi" IN_LIST _kin_test_groups AND CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_definitions(kin_render3d_gi_tests PRIVATE KIN_TEST_GI_HISTORY_WRAP)
        foreach(_gi_call CreateGPUComputePipeline BeginGPUComputePass BindGPUComputePipeline
                         PushGPUComputeUniformData EndGPUComputePass BeginGPURenderPass)
            target_link_options(kin_render3d_gi_tests PRIVATE "-Wl,--wrap=SDL_${_gi_call}")
        endforeach()
        add_test(NAME kin-render3d-gi-history COMMAND kin_render3d_gi_tests history)
        set_tests_properties(kin-render3d-gi-history PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    endif()
    kin_add_test(kin_render3d_direct_cache_tests kin-render3d-direct-cache SOURCES render3d_direct_cache_tests.cpp)
    # Mirrors and portals: Camera3D::clip_plane, mirror_view/portal_view and the planar surfaces.
    kin_add_test(kin_render3d_planar_tests kin-render3d-planar SOURCES render3d_planar_tests.cpp)
    target_compile_definitions(kin_render3d_planar_tests PRIVATE
        KIN_ENGINE_SHADERS="${PROJECT_SOURCE_DIR}/engine/shaders")
    # Software Vulkan also renders the moving portal lights, fog and GI sequences in this suite.
    set_tests_properties(kin-render3d-planar PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
    # Reflection probes: weights and box projection, and a capture read by a mirror floor.
    kin_add_test(kin_render3d_reflection_probe_tests kin-render3d-reflection-probes
                 SOURCES render3d_reflection_probe_tests.cpp)
    set_tests_properties(kin-render3d-reflection-probes PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    # Area lights' hierarchy and emitters (GlobalIllumination3D::area_lights), on the CPU.
    if("gi" IN_LIST _kin_test_groups)
        kin_add_test(kin_render3d_area_lights_tests kin-render3d-area-lights SOURCES render3d_area_lights_tests.cpp)
        target_include_directories(kin_render3d_area_lights_tests PRIVATE ${PROJECT_SOURCE_DIR}/engine/src/renderer/gpu)
    endif()
    # Baked lighting's baker, lightmap UVs, probes and files (kin/render3d/baked_lighting3d.hpp), on the CPU.
    kin_add_test(kin_render3d_baked_lighting_tests kin-render3d-baked-lighting SOURCES render3d_baked_lighting_tests.cpp
        DEFINITIONS KIN_TEST_LIGHTMAP_UV_GENERATION=$<BOOL:${KIN_ENABLE_LIGHTMAP_UV_GENERATION}>)
    target_include_directories(kin_render3d_baked_lighting_tests PRIVATE ${PROJECT_SOURCE_DIR}/engine/src/render3d)
    kin_add_test(kin_render3d_baked_lighting_gpu_tests kin-render3d-baked-lighting-gpu
                 SOURCES render3d_baked_lighting_gpu_tests.cpp)
    set_tests_properties(kin-render3d-baked-lighting-gpu PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    kin_add_test(kin_render3d_draw_commands_tests kin-render3d-draw-commands SOURCES render3d_draw_commands_tests.cpp)
    target_include_directories(kin_render3d_draw_commands_tests PRIVATE ${PROJECT_SOURCE_DIR}/engine/src/renderer/gpu)
    set_tests_properties(kin-render3d-draw-commands PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    set_tests_properties(kin-render3d-direct-cache PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    kin_add_test(kin_render3d_attachment_graph_tests kin-render3d-attachment-graph SOURCES render3d_attachment_graph_tests.cpp)
    kin_compile_glsl(_attachment_graph_spv OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/attachment_graph/shaders"
        SOURCES shaders/shadow_probe.frag.glsl)
    kin_embed_files(kin_render3d_attachment_graph_tests NAME attachment_graph_shaders FILES ${_attachment_graph_spv})
    add_test(NAME kin-render3d-attachment-graph-foreign COMMAND kin_render3d_attachment_graph_tests --foreign-device)
    set_tests_properties(kin-render3d-attachment-graph kin-render3d-attachment-graph-foreign PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    kin_add_test(kin_render3d_surface_stages_tests kin-render3d-surface-stages SOURCES render3d_surface_stages_tests.cpp)
    kin_compile_glsl(_surface_stage_spv OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/surface_stages/shaders"
        SOURCES shaders/surface_stages/depth.frag.glsl)
    kin_embed_files(kin_render3d_surface_stages_tests NAME surface_stage_shaders FILES ${_surface_stage_spv})
    add_test(NAME kin-render3d-surface-stages-foreign COMMAND kin_render3d_surface_stages_tests --foreign-device)
    set_tests_properties(kin-render3d-surface-stages kin-render3d-surface-stages-foreign PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    kin_add_test(kin_render3d_surface_details_tests kin-render3d-surface-details
        SOURCES render3d_surface_details_tests.cpp)
    set_tests_properties(kin-render3d-surface-details PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    kin_add_test(kin_render3d_postprocess_tests kin-render3d-postprocess SOURCES render3d_postprocess_tests.cpp)
    kin_compile_glsl(_postprocess_spv OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/postprocess/shaders"
        SOURCES shaders/postprocess/fill.comp.glsl shaders/postprocess/input.frag.glsl shaders/postprocess/probe.frag.glsl)
    kin_embed_files(kin_render3d_postprocess_tests NAME postprocess_shaders FILES ${_postprocess_spv})
    add_test(NAME kin-render3d-postprocess-foreign COMMAND kin_render3d_postprocess_tests --foreign-device)
    set_tests_properties(kin-render3d-postprocess kin-render3d-postprocess-foreign PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    kin_add_test(kin_render3d_material_inputs_tests kin-render3d-material-inputs SOURCES render3d_material_inputs_tests.cpp)
    file(GLOB _material_input_sources CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/shaders/material_inputs/*.glsl")
    kin_compile_glsl(_material_input_spv OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/material_inputs/shaders" SOURCES ${_material_input_sources})
    kin_embed_files(kin_render3d_material_inputs_tests NAME material_input_shaders FILES ${_material_input_spv})
    add_test(NAME kin-render3d-material-inputs-foreign COMMAND kin_render3d_material_inputs_tests --foreign-device)
    add_test(NAME kin-render3d-material-inputs-lifetime COMMAND kin_render3d_material_inputs_tests --lifetime)
    set_tests_properties(kin-render3d-material-inputs kin-render3d-material-inputs-foreign kin-render3d-material-inputs-lifetime PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    kin_add_test(kin_render3d_local_graph_tests kin-render3d-local-graph SOURCES render3d_local_graph_tests.cpp)
    kin_compile_glsl(_local_graph_spv OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/local_graph/shaders"
        SOURCES shaders/custom_direct_light.frag.glsl shaders/shadow_probe.frag.glsl shaders/shadow_cache_probe.frag.glsl)
    kin_embed_files(kin_render3d_local_graph_tests NAME local_graph_shaders FILES ${_local_graph_spv})
    set_tests_properties(kin-render3d-local-graph PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    kin_add_test(kin_render3d_geometry_tests kin-render3d-geometry SOURCES render3d_geometry_tests.cpp)
    kin_compile_glsl(_geometry_spv OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/geometry/shaders"
        SOURCES shaders/geometry_probe.frag.glsl shaders/shadow_probe.frag.glsl)
    kin_embed_files(kin_render3d_geometry_tests NAME geometry_probe FILES ${_geometry_spv})
    add_test(NAME kin-render3d-geometry-foreign COMMAND kin_render3d_geometry_tests --foreign-device)
    add_test(NAME kin-render3d-preparation-lifetime COMMAND kin_render3d_geometry_tests --lifetime)
    set_tests_properties(kin-render3d-geometry kin-render3d-geometry-foreign kin-render3d-preparation-lifetime
        PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    kin_add_test(kin_render3d_bounds_tests kin-render3d-bounds SOURCES render3d_bounds_tests.cpp)
    set_tests_properties(kin-render3d-bounds PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
    kin_add_test(kin_render3d_fidelity_tests kin-render3d-fidelity SOURCES render3d_fidelity_tests.cpp
        DEFINITIONS KIN_TEST_MODELS="${CMAKE_CURRENT_SOURCE_DIR}/fixtures/models")
    set_tests_properties(kin-render3d-fidelity PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 180)
endif()
# These existing executables exercise mesh drawing, native frames and registered ECS components
# without loading authored assets. Check what the static linker actually kept.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_NM)
    foreach(client draw_commands material_inputs geometry tracking cpu)
        if(TARGET kin_render3d_${client}_tests)
            string(REPLACE "_" "-" client_name "${client}")
            add_test(NAME kin-render3d-${client_name}-link
                COMMAND "${CMAKE_COMMAND}" "-DNM=${CMAKE_NM}" "-DCLIENT=${client}"
                    "-DEXE=$<TARGET_FILE:kin_render3d_${client}_tests>"
                    "-DGROUPS=${_kin_test_groups}" "-DGENERATE_UV=${KIN_ENABLE_LIGHTMAP_UV_GENERATION}"
                    -P "${CMAKE_CURRENT_SOURCE_DIR}/render3d_link_tests.cmake")
        endif()
    endforeach()
endif()
if(KIN_EXPERIMENTAL_3D AND NOT KIN_ENABLE_SCENE3D_RUNTIME)
    kin_add_test(kin_mesh_cluster_tests kin-mesh-clusters SOURCES mesh_cluster_tests.cpp)
    if(KIN_ENABLE_PHYSICS3D)
        kin_add_test(kin_skeleton_tests kin-skeleton SOURCES skeleton_tests.cpp)
    endif()
endif()
kin_add_test(kin_isometric_demo_tests kin-isometric-demo SOURCES isometric_demo_tests.cpp)
kin_add_test(kin_tilemap_tests kin-tilemap SOURCES tilemap_tests.cpp)

if(KIN_BUILD_BENCHMARKS)
    add_executable(kin_bench
        tilemap_bench.cpp
        input_latency_bench.cpp
    )

    target_link_libraries(kin_bench PRIVATE
        kin::engine
        kin::core_allocation_instrumentation
    )

    target_compile_definitions(kin_bench PRIVATE
        KIN_ENABLE_INSTRUMENTATION
    )

    # SDL_GPU texture uploads: many data textures created and updated a frame.
    add_executable(kin_upload_bench upload_bench.cpp)
    target_link_libraries(kin_upload_bench PRIVATE kin::engine)
    # ui2 text on the CPU: labels measured and drawn, ASCII and beyond.
    add_executable(kin_text_bench text_bench.cpp)
    target_link_libraries(kin_text_bench PRIVATE kin::engine)
    # The 3D reference scenes (docs/3d_plan.md, G0): pictures and times.
    if(KIN_EXPERIMENTAL_3D)
        if(KIN_ENABLE_PHYSICS3D)
            add_executable(kin_scene_work_bench scene_work_bench.cpp)
            target_link_libraries(kin_scene_work_bench PRIVATE kin::engine)
            add_executable(kin_reference ${PROJECT_SOURCE_DIR}/tools/reference/kin_reference.cpp)
            target_link_libraries(kin_reference PRIVATE kin::engine)
            target_include_directories(kin_reference PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
            # kin/physics3d step times: piles and stacks of boxes, 1 to 8 workers (docs/physics_3d.md).
            add_executable(kin_physics3d_bench physics3d_bench.cpp)
            target_link_libraries(kin_physics3d_bench PRIVATE kin::engine)
        endif()
        # kin/render3d CPU costs that need no window: instance batch edits, particle wind (docs/rendering_3d.md).
        add_executable(kin_render3d_bench render3d_bench.cpp)
        target_link_libraries(kin_render3d_bench PRIVATE kin::engine)
        target_compile_definitions(kin_render3d_bench PRIVATE KIN_BENCH_LIGHT_GRID)
        # GPU and CPU costs of decals, auto exposure and morph targets (needs a GPU; not a test).
        add_executable(kin_render3d_surface_bench render3d_surface_bench.cpp)
        target_link_libraries(kin_render3d_surface_bench PRIVATE kin::engine)
    endif()
    # SDL_GPU quads: draw_texture, fill_rect and draw_sprites, many a frame.
    add_executable(kin_draw_bench draw_bench.cpp)
    target_link_libraries(kin_draw_bench PRIVATE kin::engine)
    target_compile_definitions(kin_draw_bench PRIVATE KIN_TEST_SHADER_DIR="${CMAKE_CURRENT_BINARY_DIR}/shaders"
        KIN_ENGINE_SHADER_SOURCE_DIR="${PROJECT_SOURCE_DIR}/engine/shaders")
    if(TARGET kin_test_shaders)
        add_dependencies(kin_draw_bench kin_test_shaders)
    endif()

    if(TARGET kin_example_workloads)
        target_link_libraries(kin_bench PRIVATE kin_example_workloads)
        target_compile_definitions(kin_bench PRIVATE KIN_BENCH_HAS_EXAMPLES)
    endif()

    kin_enable_release_optimizations(kin_bench)
endif()

kin_add_test(kin_runtime_tests kin-runtime SOURCES runtime_tests.cpp)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_definitions(kin_runtime_tests PRIVATE KIN_TEST_COVERED_WINDOW)
    target_link_options(kin_runtime_tests PRIVATE "-Wl,--wrap=SDL_GetWindowFlags")
endif()
kin_add_test(kin_owned_scene_session_tests kin-owned-scene-session SOURCES owned_scene_session_tests.cpp)

kin_add_component_test(RENDER_PROBE kin_render_probe_tests kin-render-probe SOURCES render_probe_tests.cpp)
kin_add_component_test(DETERMINISM_CHECK kin_determinism_tests kin-determinism SOURCES determinism_tests.cpp)

kin_add_component_test(SCENE_SERVER kin_server_tests kin-server SOURCES server_tests.cpp)

kin_add_test(kin_scene_tests kin-scene SOURCES scene_tests.cpp)

kin_add_test(kin_scene_asset_tests kin-scene-asset SOURCES scene_asset_tests.cpp)

kin_add_component_test(SCRIPTING kin_entity_scripts_tests kin-entity-scripts SOURCES entity_scripts_tests.cpp LINK_TARGET kin::scripting_scenes)
kin_add_component_test(SCRIPTING kin_lua_workflows2d_tests kin-lua-workflows2d SOURCES lua_workflows2d_tests.cpp LINK_TARGET kin::scripting_scenes)
kin_add_component_test(SCRIPTING kin_lua_runtime_tests kin-lua-runtime SOURCES lua_runtime_tests.cpp LINK_TARGET kin::scripting_scenes)
if(KIN_ENABLE_SCRIPTING AND Python3_Interpreter_FOUND AND TARGET kin_lua)
    add_test(NAME kin-lua-tooling COMMAND "${Python3_EXECUTABLE}" "${CMAKE_CURRENT_SOURCE_DIR}/lua_tooling_tests.py" "$<TARGET_FILE:kin_lua>"
        "$<IF:$<BOOL:${KIN_ENABLE_PHYSICS}>,--physics,--no-physics>")
    set_tests_properties(kin-lua-tooling PROPERTIES TIMEOUT 90 LABELS "component:SCRIPTING")
endif()
if(KIN_ENABLE_SCRIPTING)
    kin_add_component_test(DEVELOPMENT kin_development_tests kin-development SOURCES development_tests.cpp
        LINK_TARGET kin::scripting_scenes)
endif()
if(TARGET kin_entity_scripts_tests AND KIN_ENABLE_PHYSICS)
    target_link_libraries(kin_entity_scripts_tests PRIVATE kin::physics_ecs) # a character's script
endif()
kin_add_component_test(PYTHON kin_python_scripts_tests kin-python-scripts SOURCES python_tests.cpp
    LINK_TARGET kin::python_scripts)
if(TARGET kin_python_scripts_tests AND KIN_ENABLE_PHYSICS)
    target_link_libraries(kin_python_scripts_tests PRIVATE kin::physics_ecs) # contacts
endif()
# What kin's components add to flecs's everyday writes (set, modified,
# spawn+destroy). Built on request (ninja kin_ecs_bench), not by CI.
add_executable(kin_ecs_bench EXCLUDE_FROM_ALL ecs_bench.cpp)
target_link_libraries(kin_ecs_bench PRIVATE kin::engine)
# A step of 2D physics around Box2D in a small top-down game's world (update_physics_world).
add_executable(kin_physics2d_bench EXCLUDE_FROM_ALL physics2d_bench.cpp)
target_link_libraries(kin_physics2d_bench PRIVATE kin::engine)
# Lua scripts on many entities (a horde's foes and seeds), per EntityScripts::update.
# Built on request (ninja kin_entity_scripts_bench), not by CI.
if(TARGET kin::scripting_scenes AND KIN_ENABLE_PHYSICS)
    add_executable(kin_entity_scripts_bench EXCLUDE_FROM_ALL entity_scripts_bench.cpp)
    target_link_libraries(kin_entity_scripts_bench PRIVATE kin::scripting_scenes kin::physics_ecs)
endif()
# Python systems against plain C++, per update (docs/python_scripting.md).
# Built on request (ninja kin_python_bench), not by CI.
if(KIN_ENABLE_PYTHON)
    add_executable(kin_python_bench EXCLUDE_FROM_ALL python_bench.cpp)
    target_link_libraries(kin_python_bench PRIVATE kin::python_scripts)
endif()
kin_add_component_test(SCRIPTING kin_scripting_tests kin-scripting
    SOURCES scripting_tests.cpp LINK_TARGET kin::scripting_scenes
    DEFINITIONS KIN_TEST_LUA_RELEASE_NUMERICS=$<NOT:$<CONFIG:Debug>>)


add_executable(kin_renderer_startup renderer_startup.cpp)
if(TARGET kin_renderer2d)
    target_link_libraries(kin_renderer_startup PRIVATE kin::renderer2d)
else()
    target_link_libraries(kin_renderer_startup PRIVATE kin::engine)
endif()
add_test(NAME kin-renderer-policy
    COMMAND "${CMAKE_COMMAND}" "-DEXECUTABLE=$<TARGET_FILE:kin_renderer_startup>"
        "-DRENDERER=${KIN_RENDERER}" -P "${CMAKE_CURRENT_SOURCE_DIR}/renderer_policy_tests.cmake")
