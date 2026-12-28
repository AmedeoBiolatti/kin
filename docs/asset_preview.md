# Inspecting a 3D asset

`kin_asset_preview` opens a glTF/GLB or a material on a built-in shape using the same `Assets3D`, material
bindings and renderer as a game. It needs a build with `KIN_EXPERIMENTAL_3D=ON`
and the GPU backend. It downloads no content and creates no physics world.

```sh
cmake --build build --target kin_asset_preview -j1
KIN_RENDER_BACKEND=gpu build/bin/kin_asset_preview \
  --model examples/content/models/crate.glb --hud

# A game's root makes sidecar texture/shader paths resolve as they do in-game.
KIN_RENDER_BACKEND=gpu build/bin/kin_asset_preview \
  --root /path/to/xc121/assets --model 3d/models/lander.glb --hud
```

The matching `.kinmaterials` sidecar is loaded automatically when present.
Use `--materials FILE --variant NAME` to select another binding or variant.
Without `--root`, the model's parent is the asset root (with an animator, the nearest
folder over both that has the files it names); supply the game root when sidecars refer to paths
such as `3d/materials/...`.

## Previewing a material

Pass `--materials` without `--model` for a sphere. Use `--shape cube` to check
edges or `--shape plane` to check tiling. The shape has one part named
`sphere`, `cube` or `plane`, with UVs and generated tangents. Use the actual model
for bindings that select its named parts or depend on its imported maps.

```sh
KIN_RENDER_BACKEND=gpu out/build/dev-3d/bin/kin_asset_preview \
  --root content --materials materials/enamel.kinmaterials --variant worn \
  --shape sphere --watch --hud
```

Without `--root`, a standalone preview uses the material file's directory.
The [material authoring guide](rendering_3d.md#authoring-a-graph-instance)
shows how to start a binding from a graph. The preview clock drives graph
time, including `--time` and the Space key. The report includes the active
shape, binding path, variant and each part's linear base colour.

## Controls

| Control | Action |
|---|---|
| Right drag / middle drag / wheel | Orbit / pan / zoom |
| Home | Frame the complete asset and reset the camera/clock |
| Tab | Cycle inspection mode |
| Period | Cycle individual parts, then return to all parts |
| B / G | Bounds / ground plane |
| S / A | Sun shadows / ambient occlusion |
| O | Perspective / orthographic |
| Space | Freeze camera input, turntable and animation clock (with an animator, only the clock) |
| R | Reload model, textures, shader and material binding |
| H | Preview information panel |
| K | Joints, drawn over the model, with the name of the one under the pointer |
| Right arrow | One step of 1/60 s, frozen |
| 1 to 9 | Play one of the animator's actions |
| F1 / F2 | Existing runtime diagnostic overlay / timing capture |

The modes are `lit`, `base`, `normals`, `uv`, `metallic`, `roughness`, `alpha`
and `wireframe`. All except wireframe reuse the decoded inputs of the stock
material shader. Normals include the normal map in world space; UVs show a
ten-cell checker and coordinate colours; metallic and roughness show the
effective PBR factors times their maps (including Kin's roughness floor).
Non-base diagnostic modes show opaque surfaces while retaining cutout masks.
They intentionally replace a custom game shader; lit mode preserves it.
Custom game shaders that need game-supplied data/time still need that game
context, and the preview is not a full simulation of such effects.
The data modes need the inspection shader compiled by `glslc` or supplied through
`KIN_SPIRV_DIR`; lit and wireframe remain usable without that optional shader.

The floor and camera frame the model in its authored units. The viewer translates
the bottom centre onto the floor without rescaling it; the HUD prints its original
dimensions. Skinned parts use their rest poses, or `--clip NAME --time SECONDS`
samples the chosen animation using the existing sampler. A turntable rotates the
camera with `--turntable DEGREES_PER_SECOND` on the fixed application clock.

## A character and its animator

`--animator` plays the model by a `.kinanimator`, as the `Animator3D` of a game would, so that blends, transitions,
layers, actions, springs and leaning can be worked on without the game:

```sh
KIN_RENDER_BACKEND=gpu build/bin/kin_asset_preview --root examples/camp_walk/content \
  --model kenney-character/survivor.glb --animator animations/survivor.kinanimator
```

A panel shows the state and the clips in the picture, with a slider for each parameter of its blends, layers and
transitions, a switch or a button for a flag or a trigger, and a button for each action. A blend of two parameters is
also a map of its clips, with a dot to drag among them. The last events, footsteps among them, are listed under them.
"time" slows everything down, and Space with the right arrow goes through a transition step by step.

The character goes over the ground as fast as the parameters of a blend that matches the speed say (see
[blends](rendering_3d.md#authored-animation-configuration)), over lines that stay where they are: a foot that slides
shows. "turning" sends it round a circle, for how it leans and its hair swings. Foot placers stand on that floor;
targets for hands and eyes are a game's, and stay off.

**What is saved is loaded again**: the `.kinanimator`, its `.kinanim`, the files of its `clips` and the model are
watched while the window is open. The parameters stay as they are. With a mistake in a file the character goes on as it
was, and the message is shown until it is put right.

`--set speed=2.5` (as often as there are parameters; `true` and `false` for flags) and `--turn 90` are where they start,
and `--time 2` how long it has been going when the first picture is made, for captures as below. `--clip NAME` is what
an animator without a machine plays: with only `"clips"` in it, that shows how another file's animation fits the model.
`--skeleton` starts with the joints shown, and `--no-panel` leaves the panel out.

## Repeatable captures

```sh
KIN_RENDER_BACKEND=gpu build/bin/kin_asset_preview \
  --root /path/to/game/assets --model 3d/models/lander.glb \
  --mode normals --no-ground --width 1920 --height 1080 \
  --headless --frames=2 --screenshot=/scratch/lander-normals.png \
  --report=/scratch/lander-normals.json
```

Use `--yaw`, `--pitch`, `--ortho`, `--part N`, `--ao`, `--bounds`, `--no-shadows`
and `--no-ground` for a controlled comparison. `--inspect` also prints imported
part names, material factors/maps and importer diagnostics at startup. The run
report includes those fields, selected mode, actual render dimensions and counts.
Standard Kin `--server` actions use the `preview.*` names exposed by
`--list-actions`, so scripts can inspect, reload and capture the same session.
F1/F2 belong to the ordinary application runtime; the driven server has no runtime
overlay. Its `preview.hud` action provides the compact information panel instead.

Reload prepares a replacement before changing the active asset. Failed edits
keep the last good preview and show an error even when the HUD is hidden.
Use R for a full reload. Character previews always watch the model and animator.
With `--watch`, the viewer polls the active model, binding, parent materials,
graphs and selected maps for changes. It reloads
after a save settles, preserving unaffected resources. A deleted file triggers
a reload when it reappears. If a failed edit introduced a new dependency,
press R after fixing it. The viewer does not rebake Blender materials.

The viewer retains one asset, material table, bounded pose data and one view.
It rejects model sources over 32 MiB, more than 256 parts or 16 skeletons; these
are preview limits, not engine limits. A 2048px sun depth map costs 16 MiB before
driver overhead. MSAA is 2x; AO is opt-in at half resolution. Source/lookup limits
do not cap texture residency, and successful reload briefly retains the old and
candidate GPU resources. Use the project's external RSS guard for large assets.
The viewer does not retain CPU mesh copies for inspection or frame history.

## Adding 3D diagnostics to a game

```cpp
#include <kin/render3d/diagnostics3d.hpp>

if (renderer3d.render(view, scene)) {
    kin::record_render3d_diagnostics(ctx.debug_options, renderer3d.stats(), view.size());
}
```

This feeds the existing F1/F2 overlay and profiling sinks. It reports CPU render
recording time, draws/triangles/instances, culling, shadow passes, compute
dispatches, upload bytes, pipeline creation and separately named allocation
counters. It adds no resource ownership, GPU readbacks or history; absent sinks
do no formatting. For multiple views these fixed labels show the last published
view; aggregate or use separate custom status labels if all views are needed.

The runtime's existing `gpu.frame` measurement is asynchronous, covers the whole
frame and can average several frames when the GPU falls behind. It is not a
per-pass timestamp. `render3d.cpu` measures CPU submission, not GPU execution.
Feature-target, local-shadow and shared-mesh counters are individual reported
allocations, not total VRAM or process RSS. XC121's native view now publishes
these diagnostics through this helper; its normal hidden-overlay rendering is
unchanged.
