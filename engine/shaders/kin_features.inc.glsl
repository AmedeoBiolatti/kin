// Features of the lit shaders that a whole frame either uses or not. Code a frame never runs still costs every pixel
// (the registers it would need, the values kept for it), so the renderer makes the main pass's pipelines without the
// features the scene lacks (gpu_shader_features.hpp, which names the same ids in the same order). All of them on is
// right for any scene: each only guards code whose own test in the frame's block is then false.
// A pipeline takes over from the whole one in the middle of a scene, so both must round alike: compare frames byte for
// byte after moving a guard (kin_spot_light keeps a value unknown for it).
#ifndef KIN_FEATURES
#define KIN_FEATURES
#ifdef VULKAN
#define KIN_FEATURE(id, name) layout(constant_id = id) const bool name = true
#else
#define KIN_FEATURE(id, name) const bool name = true
#endif
KIN_FEATURE(900, KIN_HAS_PORTALS);       // light carried through portals: the sun's beams, lamps, slits
KIN_FEATURE(901, KIN_HAS_SOFT_SUN);      // Lights3D::sun_shadow_angle
KIN_FEATURE(902, KIN_HAS_SCREEN_REFLECTIONS); // Scene3D::ssr, traced ones too
KIN_FEATURE(903, KIN_HAS_REFLECTION_PROBES);
KIN_FEATURE(904, KIN_HAS_LAMPS);         // any point or spot light
KIN_FEATURE(905, KIN_HAS_LIGHT_LISTS);   // lamps from the fixed blocks, where the light grid does not have them
KIN_FEATURE(906, KIN_HAS_FILL);          // Lights3D::fill
KIN_FEATURE(907, KIN_HAS_AREA_LIGHTS);   // exact emitters' highlights
KIN_FEATURE(908, KIN_HAS_CHANNELS);      // RenderDebugOptions3D::surface_channel and the surface pass
// The GI passes':
KIN_FEATURE(909, KIN_HAS_GI_HISTORIES);  // the lamps' (or the sun's) light kept apart in the probes
KIN_FEATURE(910, KIN_HAS_GI_CHANGES);    // places whose light has just changed
KIN_FEATURE(911, KIN_HAS_GI_GROUPS);     // the native ray probes' lamp groups (emission_scale)
#endif
