# Kin 3D renderer refactoring plan

**Status — R0–R7 foundation and R8–R15 [native feature extraction](#native-source-map).**
`Renderer3D::render(view, scene)` remains the default path. The sections below cover
the delivered work and the remaining migration and release checks.

The goal is for a game to replace one effect, compose a different pipeline or use the stock
renderer without paying for unused flexibility in the draw loop. An engine contributor should
be able to edit that effect and rebuild it without recompiling geometry, shadows and GI.

This plan describes the implementation work behind E3, E5 and E6 of the
[rendering pipeline and quality plan](docs/rendering_pipeline_plan.md). It uses the current
[3D API](docs/rendering_3d.md) and [resource graph contracts](docs/render_graph.md).
The [progress log](docs/rendering_progress.md) covers the earlier rendering work.

[Target design](#target-design) · [Migration](#migration) · [Verification and release criteria](#verification-and-release-criteria)

## Foundation results

| Stage | Delivered |
|---|---|
| R0 | [Fidelity sequence](tests/render3d_fidelity_tests.cpp) with two alternating HDR views, exposure, stock bloom, a camera cut and odd-size resize. The compiled and declaration-order views are compared every frame. |
| R1–R2 | [Native postprocessing](engine/src/renderer/gpu/gpu_post3d.cpp) builds separately. Its [private state](engine/src/renderer/gpu/gpu_post3d.hpp) separates device, view and frame inputs. The 2D backend header no longer includes the native 3D renderer. |
| R3 | [Stage identities and per-view plan](engine/src/render3d/frame_recipe3d.hpp) connect declarations, recording and markers. The server and debug stats expose the actual [compiled graph and CPU timings](docs/render_graph.md#showing-a-graph). |
| R4 | Bloom, metering and output share the selected camera input. Stock bloom binds its second texture from a compiled scratch slot. A replacement has no scratch slot. Adaptation remains per view. |
| R5 | The [recipe](engine/src/render3d/frame_graph3d.cpp) identifies prepass depth, normals and motion or motion from the main pass. Screen consumers share the prepass. Tokens describe shadow caches, borrowed probes, fog, cloud, reflection and temporal histories. Native recorders still decide cache validity and own those resources. |
| R6 | [Stock view effects](docs/render_graph.md#customizing-a-stock-view) accept a game-owned bloom replacement and a camera filter on either side of temporal resolve. Try `kin_surface3d --stock` and `kin_outline3d --stock`. Both examples also retain their standalone graphs. |
| R7 | Two cached plans per view, a reused glow texture and an independent path for checking the combined blur. See [measurements and remaining checks](#measured-r7-results). |

### Local edit-loop evidence

GCC 15.2, Ninja, `dev-3d` Release, effective `-O2`, project PCH enabled,
`KIN_RENDERER3D_O3=OFF`, `CCACHE_DISABLE=1`. Each series starts with a no-op build of
`kin_render3d_fidelity_tests`, then touches only the implementation before each of three builds.
Each timed edit compiled one object, archived `kin_engine` and linked the test, with zero shader
compiles. Peak RSS is from the median-time run. Times exclude test execution.

| Implementation touched | No-op | Three edits (s) | Median | Peak RSS (KiB) |
|---|---:|---|---:|---:|
| R0 `gpu_renderer3d.cpp` | 1.10 s | 59.31, 58.31, 55.31 | 58.31 s | 1,287,964 |
| R2 `gpu_post3d.cpp` | 0.95 s | 10.35, 10.29, 17.06 | 10.35 s | 366,240 |
| R6 with view effects and scratch binding | 1.63 s | 15.11, 12.71, 14.14 | 14.14 s | 382,780 |

The measured change applies to a local output edit and this one test link. Clean builds,
header and shader edits, game relinks, physical GPU timings, memory budgets and cross-platform
verification remain open. No timing target for R7 follows from a software Vulkan run.

### Local correctness checks

On Mesa lavapipe (LLVM 21.1.8), both the core and synchronization validation runs passed
all 21 cases with no skips or validation errors. The logs contain
`WARNING-VkImageSubresourceRange-layerCount-compatibility` for 3D images in both modes.
The ten-frame HDR sequence produced digest `3810575184677954435` on R0 and in both final
runs. This comparison is specific to the same device, driver and scene. The test itself
checks each pair of frames on the device running it.

The CPU renderer, resource graph, server, scene session and surface detail tests passed.
The 2D backend and scene server passed syntax checks without 3D defines or PCH. Full 2D-only
and WebGL2 builds remain CI checks. Local logs and timing samples live in
`out/runs/foundation/` and are excluded from the branch.

### Measured R7 results

The [comparison commands](docs/rendering_validation.md#comparing-stock-frame-plans) run in the
existing CPU and fidelity suites. They isolate plan selection, glow texture reuse and
combined screen-space blur. Local logs are under `out/runs/renderer-r7/`.

**CPU plan selection.** Median of five Release runs, each averaging 3,000 warm selections.
The base HDR recipe uses bloom, exposure, prepass motion and shadow caches. The second enables
screen-space reflections and the third uses volumetric fog instead. Both cache sizes run in
the same binary. Times include graph construction on a miss and exclude rendering.

| Sequence | 720p one entry | 720p two entries | 1440p one entry | 1440p two entries | Compiles with one / two entries |
|---|---:|---:|---:|---:|---:|
| A | 30.2 ns | 29.6 ns | 11.5 ns | 11.3 ns | 0 / 0 |
| A, B | 37.47 µs | 18.3 ns | 36.56 µs | 18.4 ns | 3,000 / 0 |
| A, B, C | 39.27 µs | 37.64 µs | 37.18 µs | 37.51 µs | 3,000 / 3,000 |

The alternating case justifies keeping the previous plan. No gain is claimed for a constant
recipe or a three-way cycle. The cache holds immutable descriptions and operation tables.
Changing resolution drops both old entries. It retains no extra textures, buffers or history.

**Native work and storage.** Three paired runs on Mesa lavapipe produced identical full-size
RGBA images and repeated the same counters. Each workload used a fixed recipe to isolate
the effect from cache switching. Numbers below cover the tracked feature targets and the
selected effect's dispatches, excluding depth-chain construction.

| Workload | Reference bytes | Default bytes | Bytes saved | Reference / default dispatches |
|---|---:|---:|---:|---:|
| 720p wide glow, ghosts, streaks and dirt | 7,677,440 | 5,834,240 | 1,843,200 | 14 / 14 |
| 1440p wide glow, ghosts, streaks and dirt | 30,717,440 | 23,344,640 | 7,372,800 | 16 / 16 |
| 720p full-size AO and contact shadows | 12,902,400 | 12,902,400 | 0 | 6 / 4 |
| 1440p full-size AO and contact shadows | 66,355,200 | 66,355,200 | 0 | 6 / 4 |

Each two-frame sample recorded six staged uploads, zero explicit copies, zero new tracked GPU
allocations and zero device waits. Main draws stayed at two for glow and one for the shadows.
Keep the existing combined blur. The reference now runs its two directions separately for
each input. Glow composition reuses the first downsample texture after its last read.
These byte counts exclude driver storage. Physical frame-time percentiles, GPU timing and
peak in-flight memory remain unverified. Run the same pairs on hardware before claiming a
frame-rate improvement.

The built-in shader manifest still selects 28 sources for 2D and 225 with 3D enabled.
No measured shader rebuild or package-size issue called for a separate shipping profile.

### Native source map

These are private implementations of the same renderer in
[`engine/src/renderer/gpu/`](engine/src/renderer/gpu/). The coordinator still owns frame
ordering, device admission, failure handling and publication. Recorders share the current
frame by reference through `gpu_frame3d.hpp`. Mesh storage, GI and postprocessing build
without that header. Changes to shared frame state still rebuild its direct consumers.

| Stage | Implementation | Responsibility |
|---|---|---|
| R8 | `gpu_mesh3d.cpp` | Mesh storage, morphs, asset readback and retirement |
| R8 | `gpu_visibility3d.cpp` | Prepared scenes, retention, visibility, joint and instance uploads |
| R8 | `gpu_clusters3d.cpp` | Cluster selection, occlusion and indirect commands |
| R8 | `gpu_draw3d.cpp` | Ordering, batching, geometry, fused surface draws, velocity and picking |
| R9 | `gpu_shadows3d.cpp`, `gpu_shadow_pass3d.cpp` | Sun and local map allocation, caster gathering, cache keys, atlas placement and pass recording |
| R10 | `gpu_lighting3d.cpp`, `gpu_reflections3d.cpp` | Light selection and grids, GI stage recording, AO and contact shadows, subsurface scattering, environments, captures and screen-space reflections |
| R11 | `gpu_atmosphere3d.cpp` | Sky lighting, fog integration, cloud tracing, weather and cloud shadows |
| R12 | `gpu_temporal3d.cpp` | Velocity selection, jitter, matching copies across frames, temporal history and resolve, motion blur and depth of field |
| R13 | `gpu_particle_draw3d.cpp` | Particle and weather selection, ordering, upload, transparency, motion history and shadow draws |
| R14 | `gpu_setup3d.cpp`, `gpu_pipelines3d.cpp`, `gpu_warmup3d.cpp` | Device resources, shaders, material inputs, pipeline selection and scene warm-up |
| R15 | `gpu_view3d.cpp`, `gpu_surface3d.cpp` | View targets and retirement, readbacks, picking, output wrappers and prepared surface rendering |

Shader setup, material pipeline selection and warm-up compile without the frame header.
When the scene has a bake and lighting is active, warm-up passes the draw and velocity
choice to the same baked shader selector as the draw loop. It can prepare those variants
without constructing a temporary frame or statistics block.

Two ordering constraints matter when editing these files. Reflection captures can borrow
lighting, so the GI stages must check the source view before building a scene or updating
probes. Temporal setup selects the velocity path before the coordinator determines prepass
requirements. It allocates targets and jitters the drawing projections afterwards, leaving
the original projections available for culling and picking.

Through R12 on the local `dev-3d` build, the coordinator went from 20,062 to 5,232 lines. Ninja
reported one object depending on `gpu_temporal3d.cpp` and ten depending on the shared
frame header. The coordinator and all eleven extracted sources used the same effective
`-O2`. These checks establish the rebuild boundaries. Edit times and physical GPU
performance for R8–R12 still need measurement.

The R12 build passed the paired 720p and 1440p glow and AO/contact comparisons on
lavapipe. All eight rows of `--frame-cost` counters matched the R7 run, including draw
counts, dispatches, copies, staged uploads, waits and allocation counts.
Core and synchronization validation each passed all 21 cases with zero skips and errors.
Both produced the foundation HDR digest and the same 61 layer-count compatibility
warnings. Local reports are under `out/runs/renderer-stack/`.

### R13–R15 extraction checks

The coordinator shrank from 5,232 lines at R12 to 583 at R15. The view implementation
receives the target groups used by a completed frame. The coordinator counts a normals
target as used by either the prepass or main-pass velocity. The view keeps its idle
counters, resource ownership and 120-render release policy.

Ninja reported one object for each of the six new implementation files. Twelve objects
include the shared frame header, including the particle and prepared surface recorders.
Device setup, pipeline selection, warm-up and view lifetime can change independently of
that header. All 18 sources in the renderer optimization list used the same effective
`-O2` in the local Release build. These checks cover dependencies and flags. Clean-build
cost, edit times and physical GPU performance remain unmeasured for these stages.

On Mesa lavapipe, all 12 warm-up configurations created zero graphics pipelines on
the first render after warm-up. The particle, weather, shader, baked lighting, view
retirement and picking checks passed. The paired 720p and 1440p comparisons passed and
all eight rows of render counters matched R12.
Core and synchronization validation each passed all 21 cases with no skips or errors.
Both matched the R12 HDR digest and the same 61 layer-count compatibility warnings.
Local reports are under `out/runs/renderer-r13-r15/`.

### Remaining migration

Keep the fused main recorder and shared AO/contact blur until measurements justify a split.
Replace each token with a physical resource declaration once the recorder's attachment,
cache and history rules can be verified. General transient aliasing across native
features remains separate work.

## Starting point at ac61806d

| Observation | Consequence |
|---|---|
| [gpu_renderer3d.cpp](engine/src/renderer/gpu/gpu_renderer3d.cpp) contains mesh upload, culling, lighting, draw submission, camera effects and output. | A local change to bloom recompiles the hottest geometry code. |
| [gpu_renderer3d.hpp](engine/src/renderer/gpu/gpu_renderer3d.hpp) also reaches 2D code through [gpu_renderer2d_backend.hpp](engine/src/renderer/gpu/gpu_renderer2d_backend.hpp) in 3D builds. | A private 3D layout change can rebuild unrelated callers. Splitting source files alone can widen this dependency. |
| The [stock graph](engine/src/render3d/frame_graph3d.cpp) describes 18 stages with tokens. Recording callbacks and profiling labels follow the same order in separate arrays. | Adding a stage requires synchronized edits. The compiler cannot see most texture lifetimes or remove work conditional on a feature. |
| `setup_frame()`, `warm_up()` and individual passes select overlapping sets of features and targets. | A new variant can work at draw time yet still hitch on its first frame. |
| The [scene server](engine/src/runtime/scene_server.cpp) recompiles the static recipe for inspection. | Once the recipe varies per view, tools will need the plan that actually ran. |

For scale, at `ac61806d` the native implementation and private header were 20,479 and
2,397 lines. One local GCC `dev-3d` Ninja log from a build based on that revision recorded
67.9 seconds for the implementation object. That observation includes concurrent build load.
The paired local measurements above use the same test target throughout.

## Target design

### Three ways to render

1. **Stock.** A game submits a scene or uses `SceneSession3D`. Kin chooses supported paths,
   prepares the view and records the frame. Existing games need no migration.
2. **Customize the stock pipeline.** Replace bloom or insert an effect before output. The game
   declares the inputs it needs and returns a new logical resource. Kin retains the rest of the
   recipe, including exposure, temporal history and 2D composition.
3. **Compose a pipeline.** Use prepared geometry, shadows, surface shading and output independently.
   [Surface](tools/surface3d/main.cpp), [outline](tools/outline3d/main.cpp) and
   [ASCII](tools/ascii3d/main.cpp) are the first consumers to check. Keep game-specific shaders,
   algorithms and simulation in their callers.

All three paths should share recording functions. Public operations validate handles and retain
resources for their callers. A stock frame can call the same internal recorder with validated
bindings while keeping its command buffer open.

### Code boundaries

| Responsibility | Home and direction |
|---|---|
| Graph compilation and resource binding | Keep [ResourceGraphCompiler](engine/src/renderer/resource_graph.cpp) and [GraphResources](engine/src/renderer/graph_resources.cpp) available in 2D-only builds. Keep 3D policy out of both. |
| Scene inputs and stock recipe | Keep [Renderer3D](engine/include/kin/render3d/renderer3d.hpp), preparation contracts and the stock recipe in `render3d`. Describe required outputs without SDL types. |
| Native frame | Keep device admission, 2D suspension and resumption, command recording order, failure handling and publication in a small coordinator. |
| Native features | Start beside `gpu_gi3d.cpp` in `engine/src/renderer/gpu/`. Separate postprocessing, geometry preparation, shadows, lighting, atmosphere and surface submission as their dependencies become clear. Group related files in subdirectories when useful. |
| Device services | Reuse the device, pipeline cache, buffers, texture allocator, memory ledger and submission fences. Keep backend-specific handles here and in the native recorders. |

Prefer private functions and concrete data structures. Pass only the inputs a feature consumes.
Keep tight loops and the data they traverse together. Avoid a base class per pass, a global
feature registry or a library target per effect. Introduce a shared interface when two real
implementations need it.

### Ownership and lifetime

| Lifetime | Owns | Boundary |
|---|---|---|
| Device | Shaders, samplers, pipeline cache, mesh pools | Retire resources after the last submission that uses them. |
| Scene or asset | Geometry revisions, retained instance data, reusable material data | Track content changes independently of camera motion. |
| View | Output, TAA, exposure, occlusion and other histories | Invalidate affected histories on resize, camera cut or incompatible inputs. Make borrowing between views explicit. |
| Compiled plan | Execution order, resource lifetimes, compatible slots, required variants | Cache structural decisions. Never retain frame pointers or callbacks capturing a stack frame. |
| Frame | Prepared draws, per-camera visibility, light selection, current bindings | Respect the existing frame-scoped `PreparedScene3D` validity rules. Reuse preparation across compatible consumers. |
| Pass | Parameters, attachment bindings and scratch use | Declare reads and writes. Release transient slots after the last consumer. |

Keep previous and next history values distinct. Publish a new history only after its producer
and required consumers succeed. On recording failure, stop dependent work, preserve or invalidate
history according to its contract, retain in-flight resources and resume 2D safely. Already
recorded commands cannot be rolled back.

### What gets compiled and when

| Change | Work to perform |
|---|---|
| Camera motion, time, light intensity, positive bloom strength adjustment | Update frame data, visibility or uniforms. Reuse the plan while requirements stay unchanged. |
| Object or material content changes | Update affected retained data and histories. Reconsider draw variants if coverage, deformation or bindings change. |
| Resize, render scale, sample count or colour format change | Reevaluate resource descriptors, compatible slots, affected pipelines and histories. |
| Feature selection, capabilities, required outputs or graph structure change | Select or compile the matching plan. Validate dependencies and budgets before recording. |
| Shader code or interface change | Rebuild affected shader variants and GPU pipelines. Revalidate bindings and recompile the graph only if its contract changed. |

Keep C++ compilation, shader cooking, graph compilation and driver pipeline creation separately
measurable. The public compiler caches one structural variant. The stock native view keeps
two compiled variants to handle the measured cost of switching between two recipes.
Use the same feature decisions for warm-up and rendering. Keep per-frame cache hits, visibility
and similar dynamic decisions out of the structural key whenever the bindings remain compatible.

## Migration

Each stage should leave a usable renderer. Land mechanical moves separately from changes to
resource ownership, rendering algorithms or public APIs. Record the base commit and overlapping
renderer work in each PR. Use the existing fixed-order reference and pre-change captures until
the replacement is independently verified.

Start with R0–R2 to establish the build and ownership boundaries. R3 makes the stock recipe
the source of execution decisions. R4 proves it on output. Once R4 passes, the bloom example
in R6 can proceed alongside R5. The outline example depends on R5's depth and normal outputs.
Evaluate R7 optimizations independently after their target features have a measured baseline.

### R0 — Establish the baseline

- Inspect the existing build and follow [the edit-loop procedure](docs/build_times.md#measure-the-edit-loop).
  Measure a no-op, an output implementation edit, a private renderer header edit, a shader
  include edit and a representative game relink. Record rebuilt objects and shader variants.
- Capture a simple view, an HDR view with bloom and exposure, and a moving scene with TAA,
  shadows, transparent meshes and particles. Include a second view, a resize and a camera cut.
  Use the existing reference scenes for heavier geometry and GI measurements.
- Record the compiler, flags, cache state, worker count, GPU, driver, content, resolution,
  feature settings and camera path. Keep results under `out/runs/<task>/`.

**Exit when** repeated baseline runs establish the noise range and the same inputs can be
replayed on the candidate. Choose workload-specific regression limits before comparing results.

### R1 — Extract output without changing the frame

In the first implementation PR, reuse the current `kin_engine` target and add a private
`gpu_post3d.cpp` next to the native renderer.

1. Move the relevant helpers and definitions for `post_pass`, `record_bloom`, `record_glow`,
   `meter_exposure`, `record_output`, `record_output_effects`, `finish_view` and their public
   operation wrappers. Keep unrelated helpers such as subsurface material selection in place.
2. Preserve shader selection, texture ownership, validation, read tracking, counters and command
   order. Keep the existing graph and stock output stage intact. Leave TAA, motion blur, depth
   of field and the geometry loops for later changes.
3. Register the source in [engine/CMakeLists.txt](engine/CMakeLists.txt). Check source-specific
   optimization flags, including `KIN_RENDERER3D_O3`, PCH compatibility and formatting coverage.

In a follow-up PR, forward-declare the 3D implementation in the 2D backend header where
possible. Put operations requiring complete types in the implementation file. Inspect actual
compiler dependencies before extending the split.

**Exit when** editing only the extracted implementation rebuilds its object and triggers only
the necessary archive and link steps. Verify a shorter median edit-to-run time and check clean
build time and peak compiler memory too. Require the same images, shader selection, draw counts,
GPU copies and waits as the baseline.

### R2 — Narrow state and dependencies

Start with output. Separate its device resources, per-view exposure history, current colour
inputs and temporary targets. Pass explicit references to the recorder. Keep owning storage
where it already has the correct lifetime. Avoid moving the entire `FrameCtx` definition into
a header shared by every feature.

Repeat for geometry preparation, shadow caches and atmosphere as they are extracted. Preserve
shared instance uploads and keep camera, light and reflection visibility decisions independent.

**Exit when** output implementation details can change without rebuilding unrelated feature
code. Verify two views with different exposure, alternating renders, resize, failed allocation,
teardown with work in flight and 2D drawing before and after the view.

### R3 — Describe each stock operation once

Give each stock operation a stable identity. Associate its graph declaration, requirements,
recorder and profiling label through that identity. Keep the portable declaration independent
of native implementation types. Validate that every active operation has a recorder. Derive
warm-up requests and execution from the same resolved feature choices.

Initially preserve the existing order and timing indices. Before allowing variable schedules,
update graph inspection and diagnostics to report the actual compiled plan and its timings.
Keep the stock template available for inspection before the first render. Resolve required
capabilities before recording and explain any optional fallback.

Keep the steady-state schedule compact. Resolve names to indices at compilation, bind the
current frame's resources at execution and dispatch once per operation. Avoid new allocations,
string lookups and per-draw virtual calls on an unchanged, warmed frame.

**Exit when** a missing recorder or unsupported required operation fails before execution.
The server, markers and timings agree with the recorded view. An unchanged warmed scene
reuses its plan and creates no additional graphics pipelines.

### R4 — Make postprocessing resources explicit

Migrate the output stage first. Model the following dependencies for an HDR view with bloom
and automatic exposure targeting SDR.

```mermaid
flowchart LR
    C[Linear camera colour] --> B[Bloom or custom glow]
    C --> E[Exposure meter]
    H[Previous exposure] --> E
    C --> O[View output]
    B --> O
    E --> O
    E --> N[Next exposure]
    O --> V[View texture for 2D]
```

- Preserve linear premultiplied RGBA16F input, additive colour at zero coverage and transparent
  output. Meter the source before adding bloom. For an HDR 2D working target, leave final
  exposure and tone mapping to the 2D finishing stage.
- Start with imported view resources and existing recorders. Keep bloom's two distinct
  intermediates live through its internal blur rounds. Model persistent adaptation separately
  from transient scratch. Keep the plain direct-output path cheap when effects are disabled.
- Move eligible scratch textures to graph-managed slots one family at a time. Compare against
  reuse disabled. Retain tokens for operations whose actual resource access cannot yet be
  described safely, including unsupported multisample layouts.

**Exit when** disabling bloom removes its work and scratch requirement. Test stock and explicit
paths across SDR and HDR, manual and automatic exposure, glow, resize and histories. Verify
that a graph change adds no implicit copies, extra tone mapping or readback.

### R5 — Migrate geometry and lighting incrementally

Proceed by consumer dependency. Split each group into independently reviewable changes.

1. Expose compatible depth, normal and motion outputs. Reuse the prepass and shared instance
   data. Keep previous transforms and material coverage consistent across all draw variants.
2. Describe sun and local shadow inputs, cache validity and consumers. Preserve off-camera
   casters and complete geometry under capacity pressure.
3. Migrate screen-space effects, opaque shading, transparency, decals and particles. Preserve
   the global transparency order, shared AO/contact blur and compatible depth reuse.
4. Migrate atmosphere, GI, reflections and temporal resolve with explicit history and capture
   dependencies. Check borrowed lighting, probe updates, cuts and multiple cameras.

A logical operation can share a physical GPU pass with its neighbours. Keep existing combined
implementations where a split would add attachment stores, reloads or synchronization. Keep
dispatch decisions outside per-object loops.

**Exit each group when** parity holds against the reference, with no duplicate extraction,
prepass, instance upload or loss of batching. Compare physical passes and bandwidth-sensitive
work alongside graph node counts.

### R6 — Expose customization through proven operations

Start with one game-owned bloom replacement in the existing surface example. It consumes the
linear camera image and returns a compatible bloom image. Stock exposure still reads the
original image. Stock output consumes both. A strength adjustment updates parameters only.
Removing the replacement restores stock bloom without changing scene submission.

Use an outline reading depth and normals as the second case. Let the caller choose whether
the outline participates in temporal filtering. Request those inputs only when needed.
Expose small typed C++ helpers once the two examples establish their common requirements.
Keep direct graph construction available for complete custom pipelines.

**Exit when** both extensions work outside the backend without editing the stock pass list,
duplicating scene preparation or including a private GPU header. Test incompatible formats,
missing features, output feedback and explicit fallback on a reduced-capability backend.

### R7 — Optimize where measurements justify it

Compare transient reuse, combined recorders and cached variants independently. Preserve a
reference configuration for diagnosing lifetime and ordering errors. Consider grouping the
[shader manifest](cmake/kin_gpu_shaders.cmake) by feature if shader rebuilds or package size
justify it. A reduced shipping profile must include transitive dependencies, diagnose missing
required variants and preserve the default package. Keep 2D-only builds free of 3D shaders.

**Exit when** each retained optimization demonstrates a repeatable gain on its target workload
within the agreed correctness, frame-time and memory limits. Defer native backend replacement,
general plugin infrastructure, new lighting algorithms and visual graph editing to separate
proposals.

## Verification and release criteria

For the first extraction, reuse a compatible `dev-3d` build with tools, tests, GPU shaders and
a working display. Configure with `cmake --preset dev-3d` only if needed. Build the targets
before selecting tests. From the repository root on Linux, run

```sh
cmake --build --preset dev-3d --target kin_render3d_postprocess_tests \
  kin_render3d_fidelity_tests kin_surface3d
KIN_REQUIRE_GPU_TESTS=1 ctest --preset dev-3d --no-tests=error --output-on-failure \
  -R '^kin-(render3d-postprocess|render3d-fidelity|surface3d-graph)$'
```

Confirm all three actually ran. For ownership changes include the foreign-device case on
software Vulkan. For graph changes add `kin-resource-graph`, attachment, preparation-lifetime
and surface-stage coverage. Follow [GPU validation](docs/rendering_validation.md) for the
required inventory and synchronization checks. Exercise 2D-only, CPU-only and supported
WebGL2 paths when changing shared contracts. Use physical GPUs for performance decisions.

| Evidence to attach to each relevant PR | Acceptance |
|---|---|
| Builds | Report repeated median edit-to-run time, rebuilt objects, shader counts, link time and clean-build impact under matching flags and cache conditions. |
| Images and motion | Require exact parity for deterministic mechanical moves. For temporal work compare frame sequences, cuts, toggles, history resets and picking against recorded baselines. |
| CPU and GPU | Compare paired runs at 720p and 1440p for affected workloads. Report frame p50/p95/p99, CPU recording time, available GPU timings, draw calls, copies, uploads and waits. Keep CPU recording and GPU execution measurements distinct. |
| Memory and lifetime | Compare retained, transient, peak and in-flight bytes. Repeated resize and toggle cycles must settle. Check for stale reads, validation errors and extra steady-state allocations. |
| Compatibility | Keep ordinary stock callers working. Update guides, diagnostics and the changelog with user-visible changes. Record untested platforms and skipped cases explicitly. |

If a stage regresses a workload beyond the baseline noise and agreed budget, isolate the
change and keep the last verified path while investigating. Retire temporary comparisons once
the replacement passes its checks. The core migration is complete when the two customization
examples and stock renderer share the same verified operations, a local effect edit stays
local, and measured frame cost and memory remain within budget.
