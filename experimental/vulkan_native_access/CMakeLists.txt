# Isolated executable: Vulkan headers, private GPU APIs and optional device requirements.
set(bridge_headers "${sdl3_SOURCE_DIR}/src/video/khronos")
target_compile_definitions(kin_engine PUBLIC KIN_EXPERIMENTAL_VULKAN_ACCESS=1)
target_include_directories(kin_engine PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${bridge_headers}")
find_program(KIN_VK_GLSLC glslc REQUIRED)
set(shader "${CMAKE_CURRENT_BINARY_DIR}/triangle.comp.spv")
add_custom_command(OUTPUT "${shader}"
    COMMAND "${KIN_VK_GLSLC}" --target-env=vulkan1.2 -fshader-stage=compute -o "${shader}" "${CMAKE_CURRENT_SOURCE_DIR}/triangle.comp.glsl"
    DEPENDS triangle.comp.glsl VERBATIM)
add_executable(kin_vulkan_access_probe EXCLUDE_FROM_ALL proof.cpp "${shader}")
target_link_libraries(kin_vulkan_access_probe PRIVATE kin::engine)
target_include_directories(kin_vulkan_access_probe PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}" "${PROJECT_SOURCE_DIR}/engine/src/renderer/gpu" "${bridge_headers}")
target_compile_definitions(kin_vulkan_access_probe PRIVATE KIN_VK_SHADER="${shader}")
if(BUILD_TESTING AND KIN_BUILD_TESTS)
    add_test(NAME kin-vulkan-access COMMAND kin_vulkan_access_probe)
    set_tests_properties(kin-vulkan-access PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
endif()

if(KIN_EXPERIMENTAL_3D)
    # Separate process/CLI: bounded external-asset performance workload, never a CTest dependency/download.
    add_executable(kin_vulkan_scene_bench EXCLUDE_FROM_ALL scene_bench.cpp material_bench.cpp)
    target_link_libraries(kin_vulkan_scene_bench PRIVATE kin::engine)
    target_sources(kin_engine PRIVATE "${PROJECT_SOURCE_DIR}/engine/src/renderer/gpu/gpu_native_ray_scene.cpp")
    target_sources(kin_vulkan_access_probe PRIVATE scene_proof.cpp shadow_proof.cpp stock_proof.cpp probe_proof.cpp adaptive_proof.cpp probe_room.cpp)
    set_property(SOURCE stock_proof.cpp APPEND PROPERTY COMPILE_DEFINITIONS
        KIN_TEST_MATERIAL_SHADERS="${PROJECT_SOURCE_DIR}/tests/shaders")
    if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_link_options(kin_vulkan_access_probe PRIVATE "-Wl,--wrap=SDL_PushGPUDebugGroup"
            "-Wl,--wrap=SDL_CreateGPUTexture" "-Wl,--wrap=SDL_BeginGPURenderPass")
        target_compile_definitions(kin_vulkan_access_probe PRIVATE KIN_TEST_GI_MARKERS)
    endif()
    kin_compile_glsl(shadow_shaders OUTPUT_DIR "${CMAKE_CURRENT_BINARY_DIR}"
        SOURCES shadow.comp.glsl shadow.frag.glsl probe.comp.glsl probe_adaptive.comp.glsl reflection.comp.glsl
                near_light.comp.glsl)
    foreach(probe IN ITEMS probe probe_adaptive)
        set(counted_shader "${CMAKE_CURRENT_BINARY_DIR}/${probe}_counted.comp.spv")
        set(counted_depfile "${counted_shader}.d")
        set(depfile_tool "${PROJECT_SOURCE_DIR}/cmake/kin_shader_depfile.cmake")
        add_custom_command(OUTPUT "${counted_shader}"
            COMMAND "${KIN_VK_GLSLC}" -fshader-stage=compute -DKIN_PROBE_COUNTS -I "${KIN_SHADER_INCLUDE_DIR}"
                -MD -MF "${counted_depfile}" -MT "${counted_shader}" -o "${counted_shader}"
                "${CMAKE_CURRENT_SOURCE_DIR}/${probe}.comp.glsl"
            COMMAND "${CMAKE_COMMAND}" "-DDEPFILE=${counted_depfile}" "-DOUTPUT=${counted_shader}" -P "${depfile_tool}"
            DEPENDS "${probe}.comp.glsl" "${depfile_tool}" DEPFILE "${counted_depfile}" VERBATIM)
        list(APPEND shadow_shaders "${counted_shader}")
    endforeach()
    # Devices without non-uniform sampler indexing keep the existing plain shaders.
    foreach(probe IN ITEMS probe probe_adaptive reflection near_light)
        foreach(variant IN ITEMS maps maps_counted)
            if(probe MATCHES "^(reflection|near_light)$" AND variant STREQUAL "maps_counted")
                continue()
            endif()
            set(defines -DKIN_PROBE_MAPS)
            if(variant STREQUAL "maps_counted")
                list(APPEND defines -DKIN_PROBE_COUNTS)
            endif()
            set(mapped "${CMAKE_CURRENT_BINARY_DIR}/${probe}_${variant}.comp.spv")
            add_custom_command(OUTPUT "${mapped}"
                COMMAND "${KIN_VK_GLSLC}" -fshader-stage=compute ${defines} -I "${KIN_SHADER_INCLUDE_DIR}"
                    -MD -MF "${mapped}.d" -MT "${mapped}" -o "${mapped}"
                    "${CMAKE_CURRENT_SOURCE_DIR}/${probe}.comp.glsl"
                COMMAND "${CMAKE_COMMAND}" "-DDEPFILE=${mapped}.d" "-DOUTPUT=${mapped}" -P "${depfile_tool}"
                DEPENDS "${probe}.comp.glsl" "${depfile_tool}" DEPFILE "${mapped}.d" VERBATIM)
            list(APPEND mapped_shaders "${mapped}")
        endforeach()
    endforeach()
    target_sources(kin_vulkan_access_probe PRIVATE ${shadow_shaders} ${mapped_shaders})
    kin_embed_files(kin_engine NAME native_ray_shader FILES "${CMAKE_CURRENT_BINARY_DIR}/shadow.comp.spv")
    kin_embed_files(kin_engine NAME native_probe_shader FILES ${mapped_shaders}
        "${CMAKE_CURRENT_BINARY_DIR}/reflection.comp.spv" "${CMAKE_CURRENT_BINARY_DIR}/near_light.comp.spv"
        "${CMAKE_CURRENT_BINARY_DIR}/probe.comp.spv" "${CMAKE_CURRENT_BINARY_DIR}/probe_counted.comp.spv"
        "${CMAKE_CURRENT_BINARY_DIR}/probe_adaptive.comp.spv" "${CMAKE_CURRENT_BINARY_DIR}/probe_adaptive_counted.comp.spv")
    # The engine target lives in another CMake directory; give its generated source an explicit producer.
    add_custom_target(kin_native_ray_embed DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/kin_embed/kin_engine/native_ray_shader.cpp")
    add_dependencies(kin_engine kin_native_ray_embed)
    add_custom_target(kin_native_probe_embed DEPENDS "${CMAKE_CURRENT_BINARY_DIR}/kin_embed/kin_engine/native_probe_shader.cpp")
    add_dependencies(kin_engine kin_native_probe_embed)
    target_compile_definitions(kin_vulkan_access_probe PRIVATE
        KIN_VK_SHADOW_SHADER="${CMAKE_CURRENT_BINARY_DIR}/shadow.comp.spv"
        KIN_VK_PROBE_SHADER="${CMAKE_CURRENT_BINARY_DIR}/probe.comp.spv"
        KIN_VK_PROBE_COUNTED_SHADER="${CMAKE_CURRENT_BINARY_DIR}/probe_counted.comp.spv"
        KIN_VK_PROBE_ADAPTIVE_SHADER="${CMAKE_CURRENT_BINARY_DIR}/probe_adaptive.comp.spv"
        KIN_VK_PROBE_ADAPTIVE_COUNTED_SHADER="${CMAKE_CURRENT_BINARY_DIR}/probe_adaptive_counted.comp.spv"
        KIN_VK_SHADOW_MATERIAL="${CMAKE_CURRENT_BINARY_DIR}/shadow.frag.spv")
endif()
