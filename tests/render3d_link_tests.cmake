execute_process(COMMAND "${NM}" -C --defined-only "${EXE}"
    OUTPUT_VARIABLE symbols COMMAND_ERROR_IS_FATAL ANY)
if(NOT symbols)
    message(FATAL_ERROR "No symbols to inspect in ${EXE}")
endif()

set(unused cgltf_parse "kin::Assets3D::load_" "kin::ClipLibrary3D::load("
    "kin::resolve_particles3d_assets(" "kin::compile_material_graph3d(")
if(CLIENT STREQUAL "geometry")
    list(APPEND unused ecs_init "kin::Model3D::part_transform(")
elseif(CLIENT STREQUAL "tracking")
    list(APPEND unused "kin::register_scene3d_settings(" "kin::register_particle3d_components(")
endif()
foreach(symbol IN LISTS unused)
    string(FIND "${symbols}" " ${symbol}" found)
    if(NOT found EQUAL -1)
        message(FATAL_ERROR "${EXE} unexpectedly links ${symbol}")
    endif()
endforeach()
