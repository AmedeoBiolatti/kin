# Static libraries need their own objects and generated prerequisites, not the
# archives used at final link time. Let CMake prune those build dependencies.
if(NOT DEFINED CMAKE_OPTIMIZE_DEPENDENCIES)
    set(CMAKE_OPTIMIZE_DEPENDENCIES ON)
endif()

# Shared support has no dependency on optional components. In particular, the
# default asset-loader registration in kin_engine may depend on audio, while
# audio's logging/localization only depend on this lower layer.
add_library(kin_foundation STATIC
    src/assets/file_watcher.cpp
    src/assets/content.cpp
    src/assets/asset_types.cpp
    src/core/dmath.cpp
    src/core/json.cpp
    src/core/hash.cpp
    src/core/jobs.cpp
    src/core/json_value.cpp
    src/core/large_stack.cpp
    src/core/profile.cpp
    src/core/script_debugger.cpp
    src/core/utf8.cpp
    src/l10n/gettext.cpp
    src/l10n/language_file.cpp
    src/l10n/localization.cpp
    src/l10n/message_format.cpp
    src/platform/log.cpp
    src/platform/services_active.cpp
)
target_compile_features(kin_foundation PUBLIC cxx_std_23)
target_include_directories(kin_foundation PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
target_link_libraries(kin_foundation PUBLIC kin::components SDL3::SDL3-static)
target_compile_definitions(kin_foundation PUBLIC KIN_ENABLE_THREADS=$<BOOL:${KIN_ENABLE_THREADS}>)
if(KIN_ENABLE_THREADS)
    find_package(Threads REQUIRED)
    target_link_libraries(kin_foundation PUBLIC Threads::Threads)
endif()
if(ANDROID)
    # Content packs are read from the APK's assets (AAssetManager).
    target_link_libraries(kin_foundation PUBLIC android)
endif()
kin_enable_release_optimizations(kin_foundation)
# Code whose results peers or replays must agree on to the bit is compiled without fused multiply-adds: a fused one
# rounds once where two operations round twice, so a target with FMA (aarch64, x86 with -mfma or /arch:AVX2) would give
# other bits. GCC, Clang and AppleClang take -ffp-contract=off; clang-cl takes it only behind /clang:; MSVC's
# /fp:precise does not contract (Visual Studio 2022 and later). KIN_STRICT_FP also undoes a game's fast-math.
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND CMAKE_CXX_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
    set(KIN_NO_FP_CONTRACT "/clang:-ffp-contract=off")
    set(KIN_STRICT_FP "/clang:-ffp-contract=off;/fp:precise")
elseif(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    set(KIN_NO_FP_CONTRACT "-ffp-contract=off")
    set(KIN_STRICT_FP "-ffp-contract=off;-fno-fast-math")
elseif(MSVC)
    set(KIN_NO_FP_CONTRACT "")
    set(KIN_STRICT_FP "/fp:precise")
endif()
# kin::dmath gives the same bits everywhere only if no compiler fuses its multiplies and adds, whatever the game's
# own flags.
set_source_files_properties(src/core/dmath.cpp PROPERTIES COMPILE_OPTIONS "${KIN_STRICT_FP}")

# Keep reflection/template instantiations out of scene parsing and distribute
# them across smaller files without changing the public registration sequence.
set(_kin_scene_component_sources
    src/scene/scene_components.cpp
    src/scene/scene_components_render.cpp
    src/scene/scene_components_particles.cpp
    src/scene/scene_components_gameplay.cpp
    src/scene/scene_components_lighting.cpp
    src/scene/scene_components_view.cpp
)
if(KIN_ENABLE_PHYSICS)
    list(APPEND _kin_scene_component_sources src/scene/scene_components_physics2d.cpp)
endif()

# Give expensive scripting compilations an early position among equally ready
# Ninja jobs after static-library dependency pruning.
if(KIN_ENABLE_SCRIPTING)
    add_library(kin_scripting STATIC)
    add_library(kin_scripting_scenes STATIC)
endif()

set(_kin_widget_sources
    src/ui2/widgets_core.cpp
    src/ui2/widgets_inputs.cpp
    src/ui2/widgets_menus.cpp
    src/ui2/widgets_collections.cpp
    src/ui2/widgets_editor.cpp
    src/ui2/widgets_text_edit.cpp)
if(KIN_ENABLE_PCH AND KIN_ENABLE_WIDGET_PCH)
    # Make the shared preamble ready early among equally ready Ninja jobs.
    add_library(kin_ui2_widgets OBJECT ${_kin_widget_sources})
endif()

# Only the backend, its factory and the embedded shader lookup depend on the
# 3D backend layout or on which shader inventory the archive provides.
set(_kin_renderer2d_sources src/renderer/renderer2d.cpp)
# The factory and drawing API share an object, as do the ECS frame and
# manual entry points. Let a client that dead-strips its final link discard
# the individual methods it doesn't call.
if(NOT KIN_ENABLE_SIZE_OPTIMIZATIONS)
    set_property(SOURCE src/renderer/renderer2d.cpp src/ecs/render3d.cpp src/ecs/render3d_animation.cpp
        APPEND PROPERTY COMPILE_OPTIONS
        "$<$<AND:$<CONFIG:Release,RelWithDebInfo,MinSizeRel>,$<CXX_COMPILER_ID:GNU,Clang>>:-ffunction-sections;-fdata-sections>"
        "$<$<AND:$<CONFIG:Release,RelWithDebInfo,MinSizeRel>,$<CXX_COMPILER_ID:MSVC>>:/Gy;/Gw>")
endif()
set(_kin_renderer2d_common
    src/assets/compressed_image.cpp
    src/assets/image.cpp
    src/assets/texture_file.cpp
    src/assets/texture_image.cpp
    src/platform/app.cpp
    src/platform/input.cpp
    src/platform/gamepad.cpp
    src/platform/process.cpp
    src/platform/window.cpp
    src/renderer/cached_target.cpp
    src/renderer/render_graph.cpp
    src/renderer/resource_graph.cpp
    src/renderer/graph_resources.cpp
    src/renderer/render_profile.cpp
    src/renderer/material.cpp
    src/renderer/render_queue.cpp
    src/renderer/render_view.cpp
    src/renderer/lighting.cpp
    src/renderer/normal_lighting2d.cpp
    src/renderer/normal_lighting2d_gpu.cpp
    src/renderer/post_blur.cpp
    src/renderer/path.cpp
    src/renderer/shape.cpp
    src/renderer/svg.cpp
    src/renderer/renderer2d_shapes.cpp
    src/renderer/clip.cpp
    src/renderer/color.cpp
    src/renderer/color_grading.cpp
    src/renderer/static_texture_layer.cpp
    src/renderer/sprite_catalog.cpp
    src/renderer/sprite_sheet.cpp
    src/renderer/rounded_rect_loop.cpp
    src/renderer/shader_params.cpp
)
if(KIN_HAS_SDL_RENDERER)
    list(APPEND _kin_renderer2d_common src/renderer/sdl_renderer2d_backend.cpp)
endif()
if(KIN_ENABLE_RENDER_PROBE)
    list(APPEND _kin_renderer2d_common src/renderer/draw_trace.cpp)
endif()
if(KIN_HAS_COMPACT_RENDERER)
    list(APPEND _kin_renderer2d_common src/renderer/compact_renderer2d_backend.cpp
        src/renderer/sdl_framebuffer_host.cpp)
endif()
if(KIN_HAS_GPU_RENDERER)
    include(kin_gpu_shaders)
    list(APPEND _kin_renderer2d_sources
        src/renderer/gpu/gpu_renderer2d_backend.cpp
        src/renderer/gpu/gpu_shader.cpp)
    list(APPEND _kin_renderer2d_common
        src/renderer/shader_compiler.cpp
        src/renderer/shader_reflect.cpp
        src/renderer/gpu/gpu_buffer.cpp
        src/renderer/gpu/gpu_device.cpp
        src/renderer/gpu/gpu_memory.cpp
        src/renderer/gpu/gpu_frame_timer.cpp
        src/renderer/gpu/gpu_geometry_batch.cpp
        src/renderer/gpu/gpu_pipeline_cache.cpp
        src/renderer/gpu/gpu_shader_features.cpp
        src/renderer/gpu/gpu_texture.cpp
    )
else()
    list(APPEND _kin_renderer2d_common src/renderer/shader_disabled.cpp)
endif()

if(KIN_HAS_WEBGL2_RENDERER OR KIN_EXPERIMENTAL_VULKAN_ACCESS)
    # WebGL has one renderer. The native Vulkan bridge changes the device
    # layout in kin_engine only, so its objects cannot be shared.
    list(APPEND _kin_renderer2d_sources ${_kin_renderer2d_common})
else()
    add_library(kin_renderer2d_common OBJECT ${_kin_renderer2d_common})
    list(APPEND _kin_renderer2d_sources $<TARGET_OBJECTS:kin_renderer2d_common>)
    kin_precompile_target(kin_renderer2d_common)
endif()

add_library(kin_engine STATIC
    ${_kin_renderer2d_sources}
    src/anim/animation.cpp
    src/anim/anim_format.cpp
    src/anim/binding.cpp
    src/anim/event_dispatch.cpp
    src/anim/events.cpp
    src/anim/player.cpp
    src/anim/preview.cpp
    src/anim/registry.cpp
    src/anim/state_machine.cpp
    src/anim/track.cpp
    src/anim/skeleton2d.cpp
    src/anim/skeleton_blend2d.cpp
    src/anim/value.cpp
    src/assets/asset_manager.cpp
    src/assets/asset_memory.cpp
    src/assets/asset_server.cpp
    src/assets/bake_cache.cpp
    src/core/bidi.cpp
    src/core/hex.cpp
    src/core/instrumentation.cpp
    src/dialogue/dialogue.cpp
    src/dialogue/dialogue_graph.cpp
    src/ecs/assets2d.cpp
    src/ecs/asset_memory2d.cpp
    src/ecs/component.cpp
    src/ecs/component_schema.cpp
    src/ecs/editor.cpp
    src/ecs/entity.cpp
    src/ecs/event.cpp
    src/ecs/ecs_scene.cpp
    src/ecs/particles.cpp
    src/ecs/render.cpp
    src/ecs/animator.cpp
    src/ecs/camera.cpp
    src/ecs/lighting.cpp
    src/ecs/shader_effect.cpp
    src/ecs/ui_screens.cpp
    src/ecs/dialogue.cpp
    src/ecs/saving.cpp
    src/ecs/scene_flow.cpp
    src/ecs/sprite_animator.cpp
    src/ecs/skeleton2d.cpp
    src/ecs/normal_sprite2d.cpp
    src/ecs/text.cpp
    src/ecs/system.cpp
    src/ecs/time.cpp
    src/ecs/tween.cpp
    src/ecs/ui2.cpp
    src/ecs/ui2_sync.cpp
    src/platform/input_router.cpp
    src/platform/error_dialog.cpp
    src/platform/file_dialogs.cpp
    src/platform/resource_paths.cpp
    src/platform/services.cpp
    src/platform/services_catalog.cpp
    src/platform/services_steam.cpp
    src/platform/user_data.cpp
    src/particles/animation_particles.cpp
    src/particles/particle_catalog.cpp
    src/particles/particle_field.cpp
    src/particles/particle_system.cpp
    src/pathfinding/hex_pathfinding.cpp
    src/pathfinding/navmesh3d.cpp
    src/pathfinding/path_server.cpp
    src/pathfinding/navigation2d.cpp
    src/pathfinding/pathfinding.cpp
    src/prefab/prefab_asset.cpp
    src/prefab/prefab_pool2d.cpp
    src/prefab/prefab_structure.cpp
    src/renderer/animation_import.cpp
    src/renderer/sprite_catalog_assets.cpp
    src/runtime/game_info.cpp
    src/runtime/debug_overlay.cpp
    src/runtime/eval_telemetry.cpp
    src/runtime/scene_app.cpp
    src/runtime/windowed_app.cpp
    src/scene/scene_asset.cpp
    ${_kin_scene_component_sources}
    src/scene/scene_asset_runtime.cpp
    src/scene/live_scene2d.cpp
    src/scene/scene_preload2d.cpp
    src/scene/scene_manager.cpp
    src/scene/transitions.cpp
    src/save/save_store.cpp
    src/tilemap/tilemap.cpp
    src/ui2/geometry.cpp
    src/ui2/layout.cpp
    src/ui2/menu_scene.cpp
    src/ui2/state.cpp
    src/ui2/semantics.cpp
    src/ui2/accessibility.cpp
    src/ui2/context.cpp
    src/ui2/compose.cpp
    src/ui2/composed.cpp
    src/ui2/value_field.cpp
    src/ui2/drag_value.cpp
    src/ui2/scale.cpp
    src/ui2/charts.cpp
    src/ui2/skin_loader.cpp
    src/ui2/style_internal.cpp
    src/ui2/text_baked.cpp
    src/ui2/text.cpp
    src/ui2/text_script.cpp
    src/ui2/theme.cpp
    src/ui2/theme_file.cpp
    src/ui2/screen.cpp
    src/ui2/touch_controls.cpp
    src/ui2/widget_internal.cpp
    src/ui2/widgets_core.cpp
    src/ui2/widgets_inputs.cpp
    src/ui2/widgets_menus.cpp
    src/ui2/widgets_collections.cpp
    src/ui2/widgets_editor.cpp
    src/ui2/widgets_text_edit.cpp
)
# Keep the existing raw archive target. The public umbrella composes components
# without static-library cycles: audio depends only on shared foundation code.
add_library(kin_engine_components INTERFACE)
add_library(kin::engine ALIAS kin_engine_components)
target_link_libraries(kin_engine_components INTERFACE kin_engine)
target_link_libraries(kin_engine PUBLIC kin_foundation)
include(kin_accessibility)

if(KIN_HAS_WEBGL2_RENDERER)
    set(_kin_webgl_shaders
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/webgl2/sdf2d.vert.glsl"
        "${CMAKE_CURRENT_SOURCE_DIR}/shaders/webgl2/sdf2d.frag.glsl")
    target_sources(kin_engine PRIVATE
        src/renderer/webgl2_renderer2d_backend.cpp
        src/renderer/webgl2_device.cpp
        src/runtime/browser_app.cpp)
    target_compile_options(kin_foundation PUBLIC -fexceptions)
    target_link_options(kin_engine INTERFACE -fexceptions -sMIN_WEBGL_VERSION=2 -sMAX_WEBGL_VERSION=2
        -sALLOW_MEMORY_GROWTH=1 -sENVIRONMENT=web -sEXIT_RUNTIME=0)
endif()
set(_kin_renderer_definitions
    KIN_HAS_GPU_RENDERER=$<BOOL:${KIN_HAS_GPU_RENDERER}>
    KIN_HAS_WEBGL2_RENDERER=$<BOOL:${KIN_HAS_WEBGL2_RENDERER}>
    KIN_HAS_COMPACT_RENDERER=$<BOOL:${KIN_HAS_COMPACT_RENDERER}>
    KIN_HAS_SDL_RENDERER=$<BOOL:${KIN_HAS_SDL_RENDERER}>)

target_compile_definitions(kin_engine PUBLIC ${_kin_renderer_definitions}
    KIN_ENABLE_PHYSICS3D=$<BOOL:${KIN_ENABLE_PHYSICS3D}>
    KIN_ENABLE_SCENE3D_RUNTIME=$<BOOL:${KIN_ENABLE_SCENE3D_RUNTIME}>)

if(NOT KIN_HAS_WEBGL2_RENDERER)
    add_library(kin_renderer2d STATIC EXCLUDE_FROM_ALL ${_kin_renderer2d_sources})
    add_library(kin::renderer2d ALIAS kin_renderer2d)
    foreach(_target IN ITEMS kin_renderer2d kin_renderer2d_common)
        if(NOT TARGET ${_target})
            continue()
        endif()
        target_link_libraries(${_target} PUBLIC kin_foundation PRIVATE earcut_hpp::earcut_hpp)
        if(KIN_ENABLE_IMAGE_IO)
            target_link_libraries(${_target} PUBLIC SDL3_image::SDL3_image)
        endif()
        target_compile_definitions(${_target} PUBLIC ${_kin_renderer_definitions}
            KIN_ENABLE_PHYSICS3D=0 KIN_ENABLE_SCENE3D_RUNTIME=0
            "$<$<BOOL:${KIN_SHIPPING}>:KIN_SHIPPING>"
            "$<$<OR:$<BOOL:${KIN_ENABLE_PROFILING}>,$<AND:$<CONFIG:Release>,$<BOOL:${KIN_ENABLE_RELEASE_PROFILING}>>>:KIN_ENABLE_PROFILING>")
        kin_enable_release_optimizations(${_target})
    endforeach()
    # Mixing the two implementations in one executable would make the backend
    # depend on archive order, particularly in a 3D build.
    foreach(_target IN ITEMS kin_engine kin_renderer2d)
        set_property(TARGET ${_target} PROPERTY INTERFACE_KIN_RENDERER_LIBRARY ${_target})
        set_property(TARGET ${_target} APPEND PROPERTY COMPATIBLE_INTERFACE_STRING KIN_RENDERER_LIBRARY)
    endforeach()
endif()

if(KIN_ENABLE_AUDIO)
    add_library(kin_audio STATIC
        src/audio/audio_analysis.cpp
        src/audio/audio_catalog.cpp
        src/audio/audio_clip.cpp
        src/audio/audio_decoder.cpp
        src/audio/audio_effects.cpp
        src/audio/audio_engine.cpp
        src/audio/audio_settings.cpp
        src/audio/sdl_audio_backend.cpp
        src/audio/spatial_audio.cpp
)
    add_library(kin::audio ALIAS kin_audio)
    target_link_libraries(kin_audio PUBLIC kin_foundation)
    target_link_libraries(kin_engine PUBLIC kin_audio)
    kin_enable_release_optimizations(kin_audio)
    add_library(kin_audio_ecs STATIC src/ecs/audio.cpp)
    add_library(kin::audio_ecs ALIAS kin_audio_ecs)
    target_link_libraries(kin_audio_ecs PUBLIC kin_audio kin_engine)
    kin_enable_release_optimizations(kin_audio_ecs)
    target_link_libraries(kin_engine_components INTERFACE kin_audio_ecs)
endif()
if(KIN_ENABLE_PHYSICS)
    if(KIN_PHYSICS_BOX2D_V3)
        add_library(kin_physics STATIC src/physics/physics_box2d3.cpp)
        target_compile_definitions(kin_physics PUBLIC KIN_PHYSICS_BOX2D_V3=1)
        # Box2D's own worker threads, where kin has threads at all.
        target_compile_definitions(kin_physics PRIVATE KIN_ENABLE_THREADS=$<BOOL:${KIN_ENABLE_THREADS}>)
    else()
        add_library(kin_physics STATIC src/physics/physics.cpp)
    endif()
    add_library(kin::physics ALIAS kin_physics)
    target_compile_features(kin_physics PUBLIC cxx_std_23)
    target_include_directories(kin_physics PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")
    target_link_libraries(kin_physics PUBLIC kin::components box2d)
    target_link_libraries(kin_physics PRIVATE earcut_hpp::earcut_hpp) # concave polygons, in triangles
    kin_enable_release_optimizations(kin_physics)

    add_library(kin_physics_render STATIC src/physics/debug_render.cpp)
    add_library(kin::physics_render ALIAS kin_physics_render)
    target_link_libraries(kin_physics_render PUBLIC kin_physics kin_engine)
    kin_enable_release_optimizations(kin_physics_render)

    add_library(kin_physics_ecs STATIC src/ecs/physics.cpp)
    add_library(kin::physics_ecs ALIAS kin_physics_ecs)
    target_link_libraries(kin_physics_ecs PUBLIC kin_physics kin_engine)
    kin_enable_release_optimizations(kin_physics_ecs)
    target_link_libraries(kin_engine_components INTERFACE kin_physics_render kin_physics_ecs)
endif()
if(KIN_ENABLE_SCRIPTING)
    target_sources(kin_scripting PRIVATE
        src/scripting/lua_api_surface.cpp
        src/scripting/lua_l10n.cpp
        src/scripting/lua_paths.cpp
        src/scripting/lua_script.cpp
        src/scripting/lua_services.cpp
        src/scripting/lua_runtime.cpp
        src/scripting/lua_tasks.cpp)
    add_library(kin::scripting ALIAS kin_scripting)
    target_link_libraries(kin_scripting PUBLIC kin_foundation Lua::Lua sol2::sol2)
    kin_enable_release_optimizations(kin_scripting)

    target_sources(kin_scripting_scenes PRIVATE
        src/scripting/script_engine.cpp
        src/scripting/script_scene_api.cpp
        src/scripting/script_scene_bindings.cpp
        src/scripting/script_reload.cpp
        src/scripting/lua_state_copy.cpp
        src/scripting/lua_values.cpp
        src/scripting/lua_workflows2d.cpp
        src/scripting/workflows2d.cpp
        src/scripting/script_scene.cpp
        src/scripting/script_runtime.cpp
        src/scripting/entity_scripts.cpp
        src/scripting/entity_script_bindings.cpp
        src/scripting/entity_service_bindings.cpp)
    if(KIN_ENABLE_AUDIO)
        target_sources(kin_scripting_scenes PRIVATE src/scripting/lua_audio.cpp)
    endif()
    add_library(kin::scripting_scenes ALIAS kin_scripting_scenes)
    target_link_libraries(kin_scripting_scenes PUBLIC kin_scripting kin_engine)
    if(KIN_ENABLE_PHYSICS)
        target_link_libraries(kin_scripting_scenes PUBLIC kin_physics) # entity scripts' `physics`
    endif()
    kin_enable_release_optimizations(kin_scripting_scenes)
    kin_configure_scripting_build(kin_scripting_scenes)
    target_link_libraries(kin_engine_components INTERFACE kin_scripting_scenes)
endif()
if(KIN_ENABLE_PYTHON)
    # Experimental Python scripting (kin/scripting/python.hpp). PocketPy is
    # compiled as C11 through kin's sandbox (src/scripting/pocketpy_sandbox.c),
    # without kin's warnings; only python_*.cpp see its header. A game links
    # kin::python_scripts itself: kin::engine does not include it.
    add_library(kin_pocketpy STATIC src/scripting/pocketpy_sandbox.c)
    set_target_properties(kin_pocketpy PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
    target_include_directories(kin_pocketpy SYSTEM PUBLIC "${pocketpy_header_SOURCE_DIR}" PRIVATE "${pocketpy_SOURCE_DIR}")
    # No os, io or debugger (files, sockets); a watchdog, which the sandbox turns into an instruction budget.
    target_compile_definitions(kin_pocketpy PUBLIC PK_ENABLE_OS=0 PK_ENABLE_WATCHDOG=1)
    # -ffp-contract=off: its software math gives the same bits where a multiply-add could fuse (determinism).
    target_compile_options(kin_pocketpy PRIVATE "$<$<C_COMPILER_ID:GNU,Clang,AppleClang>:-w;-ffp-contract=off>" "$<$<C_COMPILER_ID:MSVC>:/w>")
    kin_enable_release_optimizations(kin_pocketpy)

    add_library(kin_python_scripts STATIC
        src/scripting/python_api.cpp
        src/scripting/python_host.cpp
        src/scripting/python_services.cpp
        src/scripting/python_values.cpp)
    add_library(kin::python_scripts ALIAS kin_python_scripts)
    target_link_libraries(kin_python_scripts PUBLIC kin_engine PRIVATE kin_pocketpy)
    # The part of the module kin written in Python (tasks, awaitables).
    kin_embed_files(kin_python_scripts NAME kin_python_embedded NAMESPACE kin::python_detail
        FILES "${CMAKE_CURRENT_SOURCE_DIR}/src/scripting/python_kin.py"
              "${CMAKE_CURRENT_SOURCE_DIR}/src/scripting/python_kin.pyi")
    if(KIN_ENABLE_PHYSICS)
        target_link_libraries(kin_python_scripts PUBLIC kin_physics) # bodies moved with their entities
    endif()
    kin_enable_release_optimizations(kin_python_scripts)
endif()
if(KIN_ENABLE_NET)
    # Networking (docs/networking.md) needs only the foundation: a game links kin::net beside kin::engine.
    add_library(kin_net STATIC
        src/net/input_sync.cpp
        src/net/link.cpp
        src/net/loopback.cpp)
    if(NOT EMSCRIPTEN)
        target_sources(kin_net PRIVATE src/net/udp.cpp)
    endif()
    add_library(kin::net ALIAS kin_net)
    target_link_libraries(kin_net PUBLIC kin_foundation)
    if(WIN32)
        target_link_libraries(kin_net PRIVATE ws2_32)
    endif()
    kin_enable_release_optimizations(kin_net)
endif()
if(KIN_ENABLE_SCENE_SERVER)
    target_sources(kin_engine PRIVATE
        src/runtime/scene_server.cpp
        src/runtime/automation.cpp
    )
endif()
if(KIN_ENABLE_DEVELOPMENT)
    target_sources(kin_engine PRIVATE src/runtime/development.cpp)
endif()

# These usage requirements also reach game sources and their final link.
if(KIN_ENABLE_SIZE_OPTIMIZATIONS)
    foreach(_target IN ITEMS kin_engine kin_renderer2d kin_renderer2d_common)
        if(NOT TARGET ${_target})
            continue()
        endif()
        target_compile_options(${_target} PUBLIC
            "$<$<AND:$<NOT:$<CONFIG:Debug>>,$<CXX_COMPILER_ID:GNU,Clang>>:-ffunction-sections;-fdata-sections>"
            "$<$<AND:$<NOT:$<CONFIG:Debug>>,$<CXX_COMPILER_ID:MSVC>>:/Gy;/Gw>")
        if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
            target_link_options(${_target} INTERFACE "$<$<NOT:$<CONFIG:Debug>>:LINKER:--gc-sections>")
        elseif(MSVC)
            target_link_options(${_target} INTERFACE "$<$<NOT:$<CONFIG:Debug>>:/OPT:REF;/OPT:ICF>")
        endif()
    endforeach()
endif()

kin_enable_release_optimizations(kin_engine)

target_compile_features(kin_engine PUBLIC cxx_std_23)
if(MSVC)
    set_source_files_properties(src/scripting/script_engine.cpp PROPERTIES COMPILE_OPTIONS "/bigobj")
    set_source_files_properties(src/ecs/ui2.cpp PROPERTIES COMPILE_OPTIONS "/bigobj")
    # Every built-in component's registration, and the physics systems' queries.
    set_source_files_properties(src/scene/scene_asset.cpp ${_kin_scene_component_sources}
        src/ecs/physics.cpp PROPERTIES COMPILE_OPTIONS "/bigobj")
endif()
target_compile_definitions(kin_engine PUBLIC
    "$<$<OR:$<BOOL:${KIN_ENABLE_PROFILING}>,$<AND:$<CONFIG:Release>,$<BOOL:${KIN_ENABLE_RELEASE_PROFILING}>>>:KIN_ENABLE_PROFILING>"
)
target_include_directories(kin_engine PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)
if(KIN_ENABLE_RENDER_PROBE)
    target_sources(kin_engine PRIVATE src/runtime/render_probe.cpp)
endif()
if(KIN_ENABLE_AGENT_SERVER)
    target_compile_definitions(kin_engine PUBLIC KIN_ENABLE_AGENT_SERVER)
endif()
if(KIN_EXPERIMENTAL_3D)
    # glTF 2.0 models (kin/render3d/model3d.hpp). A single C header, MIT.
    FetchContent_Declare(cgltf
        URL https://github.com/jkuhlmann/cgltf/archive/refs/tags/v1.14.tar.gz
        URL_HASH SHA256=2f3c97a6b989943f50e7d7f228688f6558fe37b1411c13a350e3560d061707d8
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_GetProperties(cgltf)
    if(NOT cgltf_POPULATED)
        FetchContent_Populate(cgltf)
    endif()
    set(KIN_THIRD_PARTY_LICENSES "${KIN_THIRD_PARTY_LICENSES};cgltf.txt|${cgltf_SOURCE_DIR}/LICENSE" CACHE INTERNAL "")
    # Levels of detail (kin/render3d/mesh_lod3d.hpp) and clusters (mesh_clusters3d.hpp): the simplifier, the vertex-cache
    # optimiser, the meshlet builder and the cluster partitioner of meshoptimizer (MIT), compiled into the engine;
    # its other sources (codecs, rasteriser, stripifier) are not used.
    FetchContent_Declare(meshoptimizer
        URL https://github.com/zeux/meshoptimizer/archive/refs/tags/v0.25.tar.gz
        URL_HASH SHA256=68b2fef4e4eaad98e00c657c1e7f8982a7176e61dd7efdeaec67a025b8519be9
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_GetProperties(meshoptimizer)
    if(NOT meshoptimizer_POPULATED)
        FetchContent_Populate(meshoptimizer)
    endif()
    set(_kin_meshopt_sources allocator clusterizer indexanalyzer indexgenerator partition simplifier vcacheoptimizer)
    list(TRANSFORM _kin_meshopt_sources PREPEND "${meshoptimizer_SOURCE_DIR}/src/")
    list(TRANSFORM _kin_meshopt_sources APPEND ".cpp")
    target_sources(kin_engine PRIVATE ${_kin_meshopt_sources})
    set_source_files_properties(${_kin_meshopt_sources} PROPERTIES COMPILE_OPTIONS
        "$<$<CXX_COMPILER_ID:GNU,Clang>:-w>;$<$<CXX_COMPILER_ID:MSVC>:/w>")
    set(KIN_THIRD_PARTY_LICENSES "${KIN_THIRD_PARTY_LICENSES};meshoptimizer.txt|${meshoptimizer_SOURCE_DIR}/LICENSE.md" CACHE INTERNAL "")
    # Normal maps baked in MikkTSpace need the same per-corner frames at import.
    FetchContent_Declare(mikktspace
        URL https://codeload.github.com/mmikk/MikkTSpace/tar.gz/3e895b49d05ea07e4c2133156cfa94369e19e409
        URL_HASH SHA256=aeba65ddee85a679133d510d71d00b108f603752f90b15b9ecf7777033f6e351
        DOWNLOAD_EXTRACT_TIMESTAMP TRUE
    )
    FetchContent_GetProperties(mikktspace)
    if(NOT mikktspace_POPULATED)
        FetchContent_Populate(mikktspace)
    endif()
    target_sources(kin_engine PRIVATE src/render3d/mesh_tangents.cpp "${mikktspace_SOURCE_DIR}/mikktspace.c")
    set_source_files_properties("${mikktspace_SOURCE_DIR}/mikktspace.c" PROPERTIES
        COMPILE_OPTIONS "$<$<C_COMPILER_ID:GNU,Clang>:-w>;$<$<C_COMPILER_ID:MSVC>:/w>" SKIP_PRECOMPILE_HEADERS ON)
    set_source_files_properties(src/render3d/mesh_tangents.cpp PROPERTIES INCLUDE_DIRECTORIES "${mikktspace_SOURCE_DIR}")
    # The upstream license is in the header.
    set(KIN_THIRD_PARTY_LICENSES "${KIN_THIRD_PARTY_LICENSES};mikktspace.txt|${mikktspace_SOURCE_DIR}/mikktspace.h" CACHE INTERNAL "")
    if(KIN_ENABLE_LIGHTMAP_UV_GENERATION)
        # Lightmap UVs (generate_lightmap_uv, kin/render3d/baked_lighting3d.hpp): xatlas (MIT), one source file. It has no
        # release tags; pinned at a commit.
        FetchContent_Declare(xatlas
            URL https://github.com/jpcy/xatlas/archive/f700c7790aaa030e794b52ba7791a05c085faf0c.tar.gz
            URL_HASH SHA256=57b56dbedab3bf0a487e4c0ed3cc3fe79210d4a008d59a8326af59196a3487eb
            DOWNLOAD_EXTRACT_TIMESTAMP TRUE
        )
        FetchContent_GetProperties(xatlas)
        if(NOT xatlas_POPULATED)
            FetchContent_Populate(xatlas)
        endif()
        target_sources(kin_engine PRIVATE "${xatlas_SOURCE_DIR}/source/xatlas/xatlas.cpp")
        set_source_files_properties("${xatlas_SOURCE_DIR}/source/xatlas/xatlas.cpp" PROPERTIES COMPILE_OPTIONS
            "$<$<CXX_COMPILER_ID:GNU,Clang>:-w>;$<$<CXX_COMPILER_ID:MSVC>:/w>" SKIP_PRECOMPILE_HEADERS ON
            COMPILE_DEFINITIONS XA_MULTITHREADED=0)
        set_source_files_properties(src/render3d/lightmap_uv3d.cpp PROPERTIES
            COMPILE_DEFINITIONS KIN_ENABLE_LIGHTMAP_UV_GENERATION
            INCLUDE_DIRECTORIES "${xatlas_SOURCE_DIR}/source/xatlas")
        set(KIN_THIRD_PARTY_LICENSES "${KIN_THIRD_PARTY_LICENSES};xatlas.txt|${xatlas_SOURCE_DIR}/LICENSE" CACHE INTERNAL "")
    endif()
    target_sources(kin_engine PRIVATE
        src/render3d/model.cpp src/render3d/assets3d.cpp src/render3d/asset_preload3d.cpp
        src/render3d/material_asset3d.cpp src/render3d/material_graph3d.cpp src/render3d/material_import3d.cpp
        src/render3d/material_import_unity3d.cpp src/render3d/material_import_unreal3d.cpp
        src/render3d/image_decode3d.cpp src/render3d/import_decode.c src/render3d/model_batch3d.cpp
        src/render3d/mesh_lod.cpp src/render3d/mesh_clusters.cpp
        src/render3d/skeleton.cpp src/render3d/animation3d.cpp src/render3d/ik.cpp src/render3d/feet3d.cpp
        src/render3d/gait3d.cpp src/render3d/retarget3d.cpp src/render3d/clip_library3d.cpp
        src/render3d/spring3d.cpp src/render3d/clip_library_load3d.cpp)
    # Keep model use separate from import so static linking can omit glTF and asset loading.
    target_sources(kin_engine PRIVATE
        src/render3d/model_runtime3d.cpp src/render3d/model_draw3d.cpp src/render3d/model_morphs3d.cpp)
    target_sources(kin_engine PRIVATE
        src/render3d/camera3d.cpp src/render3d/frame_graph3d.cpp src/render3d/reflection_probes3d.cpp src/render3d/mesh.cpp
        src/render3d/renderer3d.cpp src/render3d/mesh_build3d.cpp src/render3d/mesh_cluster_cut3d.cpp
        src/render3d/scene3d.cpp src/render3d/graphics3d.cpp src/render3d/graphics_diagnostics3d.cpp
        src/render3d/shadow_cascades.cpp src/render3d/local_lights.cpp
        src/render3d/taa.cpp src/render3d/explain3d.cpp src/render3d/sky3d.cpp src/render3d/clouds3d.cpp src/render3d/particles3d.cpp
        # Live captures and precompiled shaders can link without HDR file I/O or runtime compilation.
        src/render3d/environment_runtime3d.cpp src/render3d/environment.cpp src/render3d/hdr_decode.c
        src/render3d/material_shader3d.cpp src/render3d/shader_compile3d.cpp
        src/render3d/readback3d.cpp src/render3d/snapshot3d.cpp src/render3d/terrain3d.cpp
        src/render3d/baked_lighting3d.cpp src/render3d/light_bake_mode3d.cpp
        src/render3d/bake_bvh3d.cpp src/render3d/lightmap_uv3d.cpp)
    set(_kin_renderer3d_sources
        src/renderer/gpu/gpu_renderer3d.cpp
        src/renderer/gpu/gpu_post3d.cpp
        src/renderer/gpu/gpu_mesh3d.cpp
        src/renderer/gpu/gpu_visibility3d.cpp
        src/renderer/gpu/gpu_clusters3d.cpp
        src/renderer/gpu/gpu_draw3d.cpp
        src/renderer/gpu/gpu_shadows3d.cpp
        src/renderer/gpu/gpu_shadow_pass3d.cpp
        src/renderer/gpu/gpu_lighting3d.cpp
        src/renderer/gpu/gpu_reflections3d.cpp
        src/renderer/gpu/gpu_atmosphere3d.cpp
        src/renderer/gpu/gpu_temporal3d.cpp
        src/renderer/gpu/gpu_compute3d.cpp
        src/renderer/gpu/gpu_setup3d.cpp
        src/renderer/gpu/gpu_pipelines3d.cpp
        src/renderer/gpu/gpu_warmup3d.cpp
        src/renderer/gpu/gpu_view3d.cpp
        src/renderer/gpu/gpu_surface3d.cpp)
    if(KIN_HAS_GPU_RENDERER)
        set_property(TARGET kin_engine PROPERTY KIN_GPU_3D_GROUPS "${KIN_GPU_3D_SELECTED_GROUPS}")
        if("gi" IN_LIST KIN_GPU_3D_SELECTED_GROUPS)
            target_sources(kin_engine PRIVATE src/renderer/gpu/gpu_gi3d.cpp
                src/renderer/gpu/gpu_area_lights3d.cpp src/renderer/gpu/gpu_area_lights_ltc.cpp)
        else()
            target_sources(kin_engine PRIVATE src/renderer/gpu/gpu_gi3d_disabled.cpp)
        endif()
        if("particles" IN_LIST KIN_GPU_3D_SELECTED_GROUPS)
            list(APPEND _kin_renderer3d_sources src/renderer/gpu/gpu_particle_draw3d.cpp)
            target_sources(kin_engine PRIVATE src/renderer/gpu/gpu_particles3d.cpp
                                              src/renderer/gpu/gpu_particle_composition.cpp)
        else()
            target_sources(kin_engine PRIVATE src/renderer/gpu/gpu_particles_disabled3d.cpp)
            # Keep particle pipeline setup and per-view work out of the shared passes.
            set_property(SOURCE src/renderer/gpu/gpu_setup3d.cpp src/renderer/gpu/gpu_warmup3d.cpp
                src/renderer/gpu/gpu_temporal3d.cpp src/renderer/gpu/gpu_shadow_pass3d.cpp
                APPEND PROPERTY COMPILE_DEFINITIONS KIN_OMIT_GPU_PARTICLES)
        endif()
        target_sources(kin_engine PRIVATE ${_kin_renderer3d_sources}
                                          src/renderer/gpu/gpu_portal_sun3d.cpp
                                          src/renderer/gpu/gpu_mesh_pool.cpp)
    elseif(KIN_HAS_WEBGL2_RENDERER)
        target_sources(kin_engine PRIVATE src/renderer/webgl2_renderer3d.cpp)
        list(APPEND _kin_webgl_shaders
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/webgl2/mesh.vert.glsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/webgl2/mesh.frag.glsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/webgl2/sky.vert.glsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/webgl2/sky.frag.glsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/webgl2/post.frag.glsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/webgl2/fog_volume.frag.glsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/webgl2/particle.vert.glsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/webgl2/particle.frag.glsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/webgl2/decal.vert.glsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/webgl2/clouds_noise.frag.glsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/webgl2/clouds_trace.frag.glsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/webgl2/clouds_resolve.frag.glsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/webgl2/clouds_apply.frag.glsl"
            "${CMAKE_CURRENT_SOURCE_DIR}/shaders/kin_graph.inc.glsl")
    endif()
    # Native ECS draws, component registration and asset resolution can each be linked separately.
    target_sources(kin_engine PRIVATE
        src/ecs/render3d.cpp src/ecs/render3d_animation.cpp src/ecs/joint_attachment3d.cpp
        src/ecs/scene3d_settings.cpp src/ecs/scene3d_tracks.cpp src/ecs/particles3d_validation.cpp
        src/ecs/scene3d.cpp src/ecs/scene3d_models.cpp src/ecs/scene3d_lights.cpp
        src/ecs/scene3d_settings_registry.cpp src/ecs/particles3d_components.cpp src/ecs/surface_details3d.cpp
        src/ecs/scene3d_assets.cpp src/ecs/animator3d_asset.cpp src/ecs/particles3d_asset.cpp src/ecs/surface_details3d_asset.cpp
        src/scene/scene_entity3d.cpp src/scene/joint_attachment3d.cpp
        src/scene/scene_frame3d.cpp src/scene/scene_loader3d.cpp)
    if(KIN_ENABLE_PHYSICS3D)
        target_sources(kin_engine PRIVATE
            src/scene/camera_rig3d.cpp
            src/scene/interaction3d.cpp src/scene/planar_views3d.cpp
            src/scene/reflection_probes3d.cpp src/scene/terrains3d.cpp
            src/scene/baked_lighting_scene3d.cpp
            src/ecs/physics3d.cpp src/ecs/physics3d_asset.cpp src/physics3d/assets3d.cpp)
    endif()
    option(KIN_RENDERER3D_O3 "Use -O3 for the GPU 3D renderer in Release (GCC/Clang only)" OFF)
    # Apply the same Release optimization to the coordinator and all code extracted from it.
    set_property(SOURCE ${_kin_renderer3d_sources} APPEND PROPERTY COMPILE_OPTIONS
        "$<$<AND:$<BOOL:${KIN_RENDERER3D_O3}>,$<CONFIG:Release>,$<CXX_COMPILER_ID:GNU,Clang>>:-O3>")
    set_source_files_properties(src/render3d/hdr_decode.c src/render3d/import_decode.c PROPERTIES COMPILE_OPTIONS
        "$<$<C_COMPILER_ID:GNU,Clang>:-w>;$<$<C_COMPILER_ID:MSVC>:/w>")
    # Both the archive and its optional widget object group retain these
    # private include directories' system-header classification.
    set(_kin_engine_private_system_includes
        "${cgltf_SOURCE_DIR}" "${meshoptimizer_SOURCE_DIR}/src" "${stb_SOURCE_DIR}")
    target_include_directories(kin_engine SYSTEM PRIVATE ${_kin_engine_private_system_includes})
    target_compile_definitions(kin_engine PUBLIC KIN_EXPERIMENTAL_3D)
    if(KIN_ENABLE_SCENE3D_RUNTIME)
        # Only the owning session needs the Lua lifecycle.
        add_library(kin_scene3d_runtime STATIC
            src/scene/scene_session3d.cpp
            src/scripting/lua_scene3d.cpp
            src/scripting/lua_scene3d_physics.cpp)
        add_library(kin::scene3d_runtime ALIAS kin_scene3d_runtime)
        target_link_libraries(kin_scene3d_runtime PUBLIC kin_engine kin_scripting_scenes)
        if(KIN_ENABLE_AUDIO)
            target_link_libraries(kin_scene3d_runtime PUBLIC kin_audio_ecs)
        endif()
        kin_enable_release_optimizations(kin_scene3d_runtime)
        target_link_libraries(kin_engine_components INTERFACE kin_scene3d_runtime)
    endif()
    # Sources that compute what the simulation starts from or the particles' randomness (body poses and kinematic targets,
    # the scene session, the sparks of a seed) get the physics glue's -ffp-contract=off below: a fused multiply-add rounds
    # once where two operations round twice, so a target with FMA (aarch64, or x86 with -mfma) would give other bits.
    foreach(_kin_fp_source src/ecs/physics3d.cpp src/scene/scene_session3d.cpp src/scene/scene_frame3d.cpp src/render3d/particles3d.cpp)
        set_property(SOURCE ${_kin_fp_source} APPEND PROPERTY COMPILE_OPTIONS ${KIN_NO_FP_CONTRACT})
    endforeach()
    if(KIN_ENABLE_PHYSICS3D)
        # kin/physics3d: Jolt Physics behind kin's own types (docs/physics_3d.md). Its sources are compiled apart
        # from the engine's, as an object library: Jolt's PUBLIC compile options (-mavx2, -mpopcnt, ...) and
        # definitions would otherwise reach every engine source and change what the rest of kin compiles to. Only
        # these files see Jolt's headers; no kin header includes them. -ffp-contract=off keeps the compiler from
        # fusing multiply-adds in the glue (determinism); -fno-rtti is Jolt's own build setting, which its classes
        # that these sources derive from need.
        add_library(kin_physics3d_objects OBJECT
            src/physics3d/shape3d.cpp src/physics3d/terrain_shape3d.cpp
            src/physics3d/world3d.cpp
            src/physics3d/character3d.cpp
            src/physics3d/traversal3d.cpp
            src/physics3d/traversal_character3d.cpp
            src/physics3d/ragdoll3d.cpp
            src/physics3d/rope3d.cpp
            src/physics3d/debug_draw3d.cpp
        )
        target_compile_features(kin_physics3d_objects PUBLIC cxx_std_23)
        target_include_directories(kin_physics3d_objects PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/include")
        target_link_libraries(kin_physics3d_objects PRIVATE Jolt)
        target_compile_options(kin_physics3d_objects PRIVATE "$<$<CXX_COMPILER_ID:GNU,Clang>:-fno-rtti>" ${KIN_NO_FP_CONTRACT})
        kin_enable_release_optimizations(kin_physics3d_objects)
        target_sources(kin_engine PRIVATE $<TARGET_OBJECTS:kin_physics3d_objects>)
        target_link_libraries(kin_engine PRIVATE $<LINK_ONLY:Jolt>)
    endif()
endif()
if(KIN_SHIPPING)
    target_compile_definitions(kin_engine PUBLIC KIN_SHIPPING)
endif()
if(KIN_ENABLE_DETERMINISM_CHECK)
    target_sources(kin_engine PRIVATE src/runtime/determinism_check.cpp src/runtime/state_hash.cpp)
endif()

add_library(kin_core_allocation_instrumentation OBJECT
    src/core/allocation_instrumentation.cpp
)
add_library(kin::core_allocation_instrumentation ALIAS kin_core_allocation_instrumentation)

target_compile_features(kin_core_allocation_instrumentation PUBLIC cxx_std_23)
target_include_directories(kin_core_allocation_instrumentation PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/include"
)

target_link_libraries(kin_engine PUBLIC
    flecs::flecs_static
    SDL3::SDL3-static
)
# 3D Lua argument checks are local to its bindings; retain sol2 defaults for 2D games.

if(KIN_ENABLE_TTF)
    target_sources(kin_engine PRIVATE src/ui2/text_ttf.cpp)
    target_link_libraries(kin_engine PUBLIC SDL3_ttf::SDL3_ttf)
endif()
if(KIN_ENABLE_IMAGE_IO)
    target_link_libraries(kin_engine PUBLIC SDL3_image::SDL3_image)
endif()

target_link_libraries(kin_engine PRIVATE earcut_hpp::earcut_hpp) # used only inside the engine

if(KIN_ENABLE_AUDIO)
    # Third-party audio decoders, built as C without kin's warnings.
    add_library(kin_audio_codecs STATIC src/audio/codecs.c)
    target_include_directories(kin_audio_codecs SYSTEM PUBLIC "${dr_libs_SOURCE_DIR}" "${stb_SOURCE_DIR}")
    target_compile_options(kin_audio_codecs PRIVATE "$<$<C_COMPILER_ID:GNU,Clang>:-w>" "$<$<C_COMPILER_ID:MSVC>:/w>")
    target_link_libraries(kin_audio PRIVATE kin_audio_codecs)

endif()

if(KIN_HAS_WEBGL2_RENDERER)
    include(kin_webgl_shaders)
    kin_embed_webgl_shaders(kin_engine ${_kin_webgl_shaders})
endif()

if(KIN_HAS_GPU_RENDERER)
    # SDL_GPU backend shaders: GLSL -> SPIR-V via glslc (Vulkan SDK), built into
    # the engine (kin_embed_files), so a game needs no shader files beside it.
    # Without glslc the engine still builds; the GPU backend then has no shaders and
    # kin falls back to SDL_Renderer. Shipping builds require them (KIN_REQUIRE_GPU_SHADERS).
    # The .spv files stay in the build too, for tests that read every engine shader.
    kin_compile_glsl(_kin_gpu_spv OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}/shaders" SOURCES ${KIN_GPU_SHADER_SOURCES})
    # Isolate generation so dependency pruning retains the small data target,
    # rather than the full engine archive, as a build prerequisite.
    add_library(kin_gpu_shader_data OBJECT)
    kin_enable_release_optimizations(kin_gpu_shader_data)
    set(_kin_shader_storage)
    if(KIN_EXPERIMENTAL_3D AND KIN_COMPRESS_3D_SHADERS)
        find_package(Python3 QUIET COMPONENTS Interpreter)
        if(Python3_Interpreter_FOUND)
            set(_kin_shader_storage COMPRESS_SHADERS)
            target_include_directories(kin_gpu_shader_data PRIVATE src/renderer/gpu)
        else()
            message(STATUS "Python 3 unavailable, embedding native 3D shaders uncompressed")
        endif()
    endif()
    kin_embed_files(kin_gpu_shader_data NAME embedded_gpu_shader NAMESPACE kin::gpu
        ${_kin_shader_storage} FILES ${_kin_gpu_spv})
    target_include_directories(kin_engine PRIVATE
        "${CMAKE_CURRENT_BINARY_DIR}/kin_embed/kin_gpu_shader_data")
    target_link_libraries(kin_engine PRIVATE kin_gpu_shader_data)
    if(KIN_EXPERIMENTAL_3D)
        # Reuse the compiled 2D files. A separate lookup prevents references to
        # any 3D payload, even without dead-section elimination at final link.
        set(_kin_2d_spv)
        foreach(_shader IN LISTS _kin_gpu_spv)
            get_filename_component(_name "${_shader}" NAME_WLE)
            if(_name IN_LIST _kin_gpu_shader_names_2D)
                list(APPEND _kin_2d_spv "${_shader}")
            endif()
        endforeach()
        kin_embed_files(kin_renderer2d NAME embedded_gpu_shader NAMESPACE kin::gpu FILES ${_kin_2d_spv})
    else()
        target_include_directories(kin_renderer2d PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/kin_embed/kin_gpu_shader_data")
        target_link_libraries(kin_renderer2d PRIVATE kin_gpu_shader_data)
    endif()
    if(KIN_GLSLC AND NOT KIN_SHIPPING)
        # For runtime compiles of a game's shaders (kin/renderer/shader_compiler.hpp) on this machine.
        foreach(_target IN ITEMS kin_engine kin_renderer2d kin_renderer2d_common)
            if(NOT TARGET ${_target})
                continue()
            endif()
            target_compile_definitions(${_target} PRIVATE KIN_GLSLC_PATH="${KIN_GLSLC}" KIN_SHADER_INCLUDE_DIR="${KIN_SHADER_INCLUDE_DIR}")
        endforeach()
    endif()
    list(LENGTH KIN_GPU_SHADER_SOURCES _kin_gpu_wanted)
    list(LENGTH _kin_gpu_spv _kin_gpu_built)
    # Propagate only the shaders supplied by the linked renderer to the game.
    if(KIN_EXPERIMENTAL_3D AND _kin_gpu_built EQUAL _kin_gpu_wanted)
        set_property(TARGET kin_engine PROPERTY INTERFACE_KIN_EMBEDDED_3D_GROUPS "${KIN_GPU_3D_SELECTED_GROUPS}")
        set_property(TARGET kin_engine APPEND PROPERTY COMPATIBLE_INTERFACE_STRING KIN_EMBEDDED_3D_GROUPS)
    endif()
    if(NOT _kin_gpu_built EQUAL _kin_gpu_wanted)
        if(KIN_REQUIRE_GPU_SHADERS)
            message(FATAL_ERROR "The GPU backend has ${_kin_gpu_built} of its ${_kin_gpu_wanted} shaders: install "
                                "the Vulkan SDK (or your distribution's glslc), or pass KIN_SPIRV_DIR made by "
                                "cmake/kin_spirv.cmake; or set KIN_REQUIRE_GPU_SHADERS=OFF to ship without them")
        endif()
        message(STATUS "kin_engine: ${_kin_gpu_built} of ${_kin_gpu_wanted} SDL_GPU backend shaders (glslc not found)")
    endif()

endif()

kin_precompile_target(kin_foundation)
kin_precompile_target(kin_engine ECS)
if(TARGET kin_audio)
    kin_precompile_target(kin_audio)
endif()
if(TARGET kin_scripting)
    kin_precompile_target(kin_scripting SCRIPTING)
    kin_precompile_target(kin_scripting_scenes ECS SCRIPTING)
endif()
if(TARGET kin_scene3d_runtime)
    kin_precompile_target(kin_scene3d_runtime ECS SCRIPTING)
endif()

# Every file in this group already includes the same private preamble. Keep
# that PCH local: widget API edits must not invalidate the rest of the engine's
# standard-library/ECS PCH. The objects still belong to the existing archive.
if(KIN_ENABLE_PCH AND KIN_ENABLE_WIDGET_PCH)
    target_compile_features(kin_ui2_widgets PRIVATE cxx_std_23)
    # Retain the engine's private settings as well as its dependencies' usage
    # requirements. There is no link back to kin_engine, so no archive cycle.
    target_link_libraries(kin_ui2_widgets PRIVATE "$<TARGET_PROPERTY:kin_engine,LINK_LIBRARIES>")
    target_include_directories(kin_ui2_widgets PRIVATE "$<TARGET_PROPERTY:kin_engine,INCLUDE_DIRECTORIES>")
    if(_kin_engine_private_system_includes)
        target_include_directories(kin_ui2_widgets SYSTEM PRIVATE ${_kin_engine_private_system_includes})
    endif()
    target_compile_definitions(kin_ui2_widgets PRIVATE "$<TARGET_PROPERTY:kin_engine,COMPILE_DEFINITIONS>")
    target_compile_options(kin_ui2_widgets PRIVATE "$<TARGET_PROPERTY:kin_engine,COMPILE_OPTIONS>")
    foreach(property POSITION_INDEPENDENT_CODE MSVC_RUNTIME_LIBRARY CXX_VISIBILITY_PRESET VISIBILITY_INLINES_HIDDEN)
        get_target_property(value kin_engine ${property})
        if(NOT value STREQUAL "value-NOTFOUND")
            set_property(TARGET kin_ui2_widgets PROPERTY ${property} "${value}")
        endif()
    endforeach()
    kin_precompile_target(kin_ui2_widgets ECS)
    target_precompile_headers(kin_ui2_widgets PRIVATE
        "${CMAKE_CURRENT_SOURCE_DIR}/src/ui2/widget_chunk_preamble.hpp")
    get_target_property(_kin_engine_sources kin_engine SOURCES)
    list(REMOVE_ITEM _kin_engine_sources ${_kin_widget_sources})
    set_property(TARGET kin_engine PROPERTY SOURCES "${_kin_engine_sources}")
    target_sources(kin_engine PRIVATE $<TARGET_OBJECTS:kin_ui2_widgets>)
endif()
