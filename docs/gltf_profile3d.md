# Kin glTF/export profile 2

This is the tested portable model subset for Kin's experimental 3D asset loaders.
Its profile ID is `kin-gltf/2`. It extends `kin-gltf/1` with authored tangent frames,
independent material UV placements and linear base factors. Existing single-placement assets remain supported.
It describes usable assets, not everything that a glTF parser can inspect. Models
outside a listed limit must be re-exported or split; the engine rejects unsupported
skin/deformation data instead of accepting a partly drawn or partly static model.
The file format remains glTF 2.0; this profile is a Kin contract, not a new extension.

## Export contract

| Area | Supported content | Export requirement |
|---|---|---|
| Container | `.glb`, or `.gltf` with embedded/external buffers and PNG/JPEG images | Prefer GLB for a self-contained delivery. Keep external dependencies under the content root; use relative URIs. |
| Geometry | Indexed/unindexed TRIANGLES; static node transforms; float POSITION/NORMAL/TANGENT/UV attributes; vertex colours | Convert curves to meshes and triangulate. Export normals (missing normals become flat faces). No Draco/meshopt compressed geometry or sparse accessors. |
| Materials | Metallic/roughness PBR, base colour, normal, occlusion and emissive maps; opaque/mask/blend; double-sided; unlit and emissive-strength extensions | Bake procedural shader inputs to images. Use the glTF channel packing and colour spaces. Other material extensions are outside this portable profile. |
| UVs | Independent `texCoord` and `KHR_texture_transform` per base, metallic/roughness, normal, occlusion and emissive map | Export each referenced `TEXCOORD_n` as a VEC2 per vertex. A transform's `texCoord` overrides the map's selection. |
| Tangents | Authored VEC4 with handedness +1 or −1, or generated MikkTSpace | Export the tangent frame used to bake the normal map, or export the UVs and let Kin generate it. |
| Skin | One distinct palette, at most 256 joints including intermediate nodes; multiple meshes may share it | All skins in the file must have identical joint order and inverse bind matrices. Remove unused distinct skins or split armatures into separate model files. |
| Influences | `JOINTS_0` u8/u16; `WEIGHTS_0` float/normalized u8/u16; four influences per vertex | Limit to four, normalize and remove invalid/zero-total weights. Extra influence sets and invalid joint references reject the asset. |
| Animation | Translation/rotation/scale and morph weights; LINEAR, STEP, CUBICSPLINE; skin clips or plain-node clips | Bake constraints/IK to transform keys. Do not mix a skinned character with separately animated rigid nodes needing another pose in one model. Attach rigid props under a joint instead. |
| Deformation | Linear blend skinning, rigid-node transforms and morph targets (POSITION and NORMAL offsets, sparse or not; at most 256 targets) | Shape keys export as morph targets; keep `extras.targetNames` for their names. Morph targets are blended before skinning; TANGENT offsets are ignored. Oversized or unsupported skins do not fall back to static geometry. |
| Scene content | Mesh parts from the default scene, or first scene when no default is selected | Author Kin cameras/lights/environment in `.kinscene`; model loading does not create them from glTF. |

The loader preserves the linear `baseColorFactor` including alpha. It resolves scale, rotation and offset
per map at import. On native GPUs the primary coordinates use float32 and the other maps store float16
differences from them. Keep UV magnitudes close for high-resolution detail. The unmodified second UV set
can still serve as lightmap charts where it meets the lightmap requirements.

Emission preserves the authored linear RGB factor independently of base colour and tint, multiplied by the decoded
emissive map and `KHR_materials_emissive_strength`. A missing emissive map is white. Each map preserves its sampler's
wrap U/V and independent min/mag/mip filters; shared images are independent of sampling. Unspecified filters resolve
to linear magnification/minification and linear mip interpolation; unspecified wrapping is repeat. [KHR_materials_unlit](https://github.com/KhronosGroup/glTF/tree/main/extensions/2.0/Khronos/KHR_materials_unlit)
uses base colour/alpha/vertex colour only; its PBR emission is fallback data and is disabled on import.

Quantized attributes and native compressed textures have additional implementation
support, but are not the portable export baseline above. Required extensions outside
the loader's allowlist reject the file. Optional extensions can use their glTF core
fallback; this is not support for the extension's additional appearance or behavior.
For predictable results, omit extensions outside the profile.

The coordinate/unit and packing conventions come from the
[Khronos glTF specification](https://registry.khronos.org/glTF/specs/2.0/glTF-2.0.html).
Use metres and +Y up in the exported file. Normal maps follow glTF's tangent-space
convention; metallic/roughness images use the blue/green channels respectively.

## Blender export recipe

Use **File → Export → glTF 2.0**, selecting GLB. The
[Blender glTF manual](https://docs.blender.org/manual/en/5.0/addons/import_export/scene_gltf2.html)
describes the exporter; option labels vary with Blender versions. This recipe targets
the file contract above. The automated tests exercise exported glTF data, not a
particular Blender binary or every exporter version.

1. Select only the intended meshes and, for a character, its one armature. Remove
   unused armatures/skins. Apply intended mesh modifiers before binding/export,
   and check the bind pose after any change to object transforms.
2. Use Principled BSDF inputs that map to core glTF metallic/roughness, or an unlit
   material. Bake procedural textures. Use PNG/JPEG, export the UV layers used by each map and
   mark data maps as non-colour data in Blender.
3. Export normals, UVs, materials and skinning. Limit bone influences to **4** and
   disable exporting all influences. Keep the exported joint count, including
   intermediate nodes, within 256. Multiple character mesh objects are fine only
   when they export the same palette.
4. Export the intended actions/clips with baked transform sampling where constraints
   or IK drive them. Turn off mesh compression. Shape keys may stay (exported as morph targets); their
   animations are read as morph weight channels.
   Export a separate model for independently animated rigid scenery.
5. Validate the file with the
   [Khronos glTF Validator](https://github.com/KhronosGroup/glTF-Validator), then
   load it in Kin. A successful generic glTF validation does not imply that it
   fits Kin's palette, UV or deformation limits.

Preview a real export with the same asset loader used by a game:

```sh
cmake --preset 3d
cmake --build build-3d --target kin_asset_preview
KIN_RENDER_BACKEND=gpu build-3d/bin/kin_asset_preview --root path/to/content --model models/hero.glb \
  --clip Walk --time=0.5 --headless --frames=2 --screenshot=hero.png --report=hero.json
```

Omit `--clip` for a static model. On initial rejection the preview exits with an
error; on a failed live reload it retains the last good model and reports
`reload_error`. Check the bind pose and each clip's beginning/middle/end visually.

## Acceptance tests

`kin-model-profile3d` runs without a GPU; `kin-model-profile3d-gpu` exercises the
same structural acceptance rules with the native renderer. They cover GLB/static/PBR
fixtures, external PNG and embedded JPEG images, u8/u16 joint indices, float/u8/u16 weights,
equivalent multi-mesh skins, a skinned mesh with a morph target and its weight channel (applied with
`apply_clip_morphs` on the GPU), rejection of distinct palettes/oversized skins/bad joint indices/mixed poses, independent map transforms, missing UV sets, mirrored tangents and
repair after rejection. The GPU case also submits both parts of an equivalent-skin
character and verifies that a rejected direct load has no drawable fragments and
that a failed polling reload retains its last good model.

`kin-skeleton` checks pose/channel values, interpolation, joint ordering and baked
texture coordinates; `kin-model-assets3d` and `kin-render3d` cover textures,
materials and image rendering. All run against local generated/checked-in fixtures;
there are no downloads during tests. The lavapipe CI job includes both profile cases.

```sh
cmake --build build-3d --target kin_model_profile3d_tests kin_skeleton_tests kin_navmesh3d_tests
ctest --test-dir build-3d -R '^kin-(model-profile3d(-gpu)?|skeleton|navmesh3d)$' --output-on-failure
```

`read_model_data` is deliberately useful for inspection of unsupported content.
It can return true and retain multiple skeletons or repaired data. Check its
`asset_diagnostics` before treating that data as a supported asset. `Assets3D`
checks these diagnostics on CPU and GPU; failed assets are never cached.
GPU loading stages the complete decoded geometry before creating meshes, so
large models temporarily retain that geometry alongside source and texture
buffers. External buffers retain their content owners: packed spans and loose-file
storage are passed to cgltf without a second buffer copy. CPU-only models do
not decode images or upload resources. Geometry/skin/UV checks
apply there; texture decoding and device-format/upload checks require a GPU load.

## Navigation geometry

For character navigation, build with the character's radius and upright height
in the same world units as its collision controller. Pass static walls/ceilings
as well as floor triangles. Winding identifies walkable floors; obstruction tests
are two-sided. Configure `up` and slope limits to agree with the character.

Height tests the whole floor footprint against source triangles. Radius erodes
the resulting boundaries, including regions blocked by headroom. Radius tests
follow nearby floor connectivity, so distant ramps do not project a balcony's
border onto lower floors. Boundary-only contact with a stair riser does not
block a tread's headroom. Uphill rise
across the radius adds a conservative margin from nearby connected slopes,
including the underside tilt of a soffit over steps, without spreading a
margin to distant doors. With step joining enabled, construction uses at least
`max_step_height` of vertical clearance: the effective height is
`max(agent_height, max_step_height)`. This removes hidden lower supports and also
blocks walls and low ceilings even when the requested agent height is zero. Set
both dimensions and `max_step_height` to zero for point-agent navigation;
changing any clearance dimension requires rebuilding.

Clearance removes whole triangles. With a positive `max_step_height`, construction
first conforms mismatched step edges and narrow tread strips; an upper tread may
overlap the lower one by up to that distance (for example a 3 cm nosing). Empty
horizontal gaps remain disconnected, and paths preserve their step points.
Use a tessellated walk surface: the regression fixtures use **0.1 m cells**.
A grid-aligned door can require two cells beyond the agent diameter. Coarse
triangles can remove excess area or the whole mesh; check `valid()` and preview
the resulting surface, rather than assuming a wide polygon will be inset. Vertices,
nearest points, raycasts, random samples and paths all use the filtered mesh.
The support/obstruction tolerance is 1e-5 world units. Static navigation remains
separate from collision-based movement: use the character controller to follow
the surface, handle slopes/steps and stop on dynamic obstacles.

`kin-navmesh3d` checks small/large agents at a doorway, short/tall agents under a
ceiling, partial sloping ceilings, embedded walls, slopes with headroom, stacked
layers joined by ramps, tread/riser stairs, alternate up axes and repeatable builds. See
[navigation queries and limits](hex_grids.md#navigation-meshes).
