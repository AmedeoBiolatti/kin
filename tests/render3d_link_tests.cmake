cmake_minimum_required(VERSION 3.22)

execute_process(COMMAND "${NM}" -C --defined-only "${EXE}"
    OUTPUT_VARIABLE symbols COMMAND_ERROR_IS_FATAL ANY)
if(NOT symbols)
    message(FATAL_ERROR "No symbols to inspect in ${EXE}")
endif()

set(unused cgltf_parse "kin::Assets3D::load_" "kin::ClipLibrary3D::load("
    "kin::resolve_particles3d_assets(" "kin::compile_material_graph3d(" "kin::compile_glsl("
    "kin::Renderer3D::compile_surface_shader(" "kin::Renderer3D::compile_material_shader("
    kin_hdr_load "kin::encode_hdr3d" "kin::Renderer3D::read_mesh("
    IMG_Load_IO IMG_SavePNG "kin::decode_image(" "kin::decode_ktx2(" "kin::decode_dds("
    "kin::Path::flatten(" "kin::tessellate_fill(")
# The draw commands test captures live probes. The material inputs test uploads precompiled SPIR-V.
if(NOT CLIENT STREQUAL "draw_commands")
    list(APPEND unused "kin::Renderer3D::capture_reflection(")
endif()
if(NOT CLIENT STREQUAL "material_inputs")
    list(APPEND unused "kin::Renderer3D::create_material_shader(")
endif()
if(NOT CLIENT STREQUAL "geometry")
    # Geometry explicitly builds levels and clusters. Plain uploads and runtime cuts need neither builder.
    list(APPEND unused "kin::build_mesh3d(" "kin::build_mesh_levels(" "kin::build_mesh_clusters("
        "kin::generate_lightmap_uv(" "kin::lay_out_lightmap_uv("
        "kin::mesh_clusters_bake_key(" "kin::mesh_levels_bake_key("
        meshopt_buildMeshlets meshopt_partitionClusters meshopt_generateVertexRemap)
    if(NOT "gi" IN_LIST GROUPS)
        # Area-light meshes also use the simplifier.
        list(APPEND unused meshopt_simplify)
    endif()
endif()
if(NOT GENERATE_UV OR NOT CLIENT STREQUAL "geometry")
    list(APPEND unused "xatlas::")
endif()
if(NOT "gi" IN_LIST GROUPS)
    list(APPEND unused "kin::gpu::GpuRenderer3D::gi_scene(" "kin::gpu::area_light_ltc" "kin::gpu::build_area_light_mesh(")
endif()
if(NOT "particles" IN_LIST GROUPS)
    list(APPEND unused "kin::gpu::GpuRenderer3D::ensure_particle_pipelines(" "kin::gpu::GpuRenderer3D::particle_pipeline("
        "kin::gpu::GpuRenderer3D::prepare_gpu_particle_order(" "kin::gpu::GpuRenderer3D::prepare_particle_atlas("
        "kin::gpu::GpuRenderer3D::select_particles(" "kin::gpu::GpuRenderer3D::prepare_weather(")
endif()
if(CLIENT STREQUAL "geometry" OR CLIENT STREQUAL "draw_commands" OR CLIENT STREQUAL "material_inputs")
    list(APPEND unused ecs_init "kin::Model3D::part_transform(")
elseif(CLIENT STREQUAL "cpu")
    # This client animates a model directly, without running the property player.
    list(APPEND unused "kin::update_animators(" "kin::advance_animation_players(" "kin::AnimationEventDispatch::run(")
elseif(CLIENT STREQUAL "tracking")
    list(APPEND unused "kin::register_render3d_components(" "kin::register_light3d_components("
        "kin::register_scene3d_settings(" "kin::register_particle3d_components("
        "kin::register_surface_details3d_components(" "kin::update_animators(" "kin::advance_animation_players("
        "kin::AnimationPlayer3D::update("
        "kin::solve_two_bone(" "kin::plan_foot_placement(" "kin::retarget_clip("
        "kin::WorldRenderState3D::prepare_joint_attachments(")
endif()
foreach(symbol IN LISTS unused)
    string(FIND "${symbols}" " ${symbol}" found)
    if(NOT found EQUAL -1)
        message(FATAL_ERROR "${EXE} unexpectedly links ${symbol}")
    endif()
endforeach()
