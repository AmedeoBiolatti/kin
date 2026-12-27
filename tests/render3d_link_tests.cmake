cmake_minimum_required(VERSION 3.22)

execute_process(COMMAND "${NM}" -C --defined-only "${EXE}"
    OUTPUT_VARIABLE symbols COMMAND_ERROR_IS_FATAL ANY)
if(NOT symbols)
    message(FATAL_ERROR "No symbols to inspect in ${EXE}")
endif()

set(unused cgltf_parse "kin::Assets3D::load_" "kin::ClipLibrary3D::load("
    "kin::resolve_particles3d_assets(" "kin::compile_material_graph3d("
    IMG_Load_IO IMG_SavePNG "kin::decode_image(" "kin::decode_ktx2(" "kin::decode_dds("
    "kin::Path::flatten(" "kin::tessellate_fill(")
if(NOT GENERATE_UV)
    list(APPEND unused "xatlas::")
endif()
if(NOT "gi" IN_LIST GROUPS)
    list(APPEND unused "kin::gpu::GpuRenderer3D::gi_scene(" "kin::gpu::area_light_ltc" "kin::gpu::build_area_light_mesh(")
endif()
if(CLIENT STREQUAL "geometry")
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
