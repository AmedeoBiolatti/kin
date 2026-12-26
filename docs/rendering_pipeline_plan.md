# Rendering pipeline and 3D quality plan

Status: implementation underway; F1–F6 status reconciled on 10 November 2026. Sections below retain the delivery requirements; the E1 status table distinguishes implemented fixes from outstanding acceptance evidence. Completed work and validation are recorded in [rendering progress](rendering_progress.md).

Kin should provide a fast default renderer whose materials, passes and output can be customized without forking the backend. The next work should establish correct visibility and composition, reduce repeated CPU work, account for GPU resources, and make imported art predictable. A compiled render graph should then support both the stock pipeline and developer pipelines, including ASCII rendering, alternative shadows and experiments with finite light propagation.

The intended result is a coherent default configuration with explicit overrides. Expensive features remain choices with visible costs. A game can keep using `SceneSession3D`, submit a direct `Scene3D`, extend the stock pipeline, or construct a separate pipeline using the same assets and resource services.

## Scope and current baseline

The baseline for this plan is main at `6245258`. The existing [3D plan](3d_plan.md) remains the historical design and measurement log; [3D rendering](rendering_3d.md) documents current APIs. Deliverables without an implementation status remain proposals; use the current guide and progress log to establish availability.

The concurrent `exp/realtime-lighting` work was inspected at `77b76c8`, with additional edits in progress. Recheck that branch before implementing overlapping changes. Its committed work already includes clustered local lights, anisotropic filtering, texture mip bias, specular anti-aliasing, TAA improvements, SDF and probe GI, fog sunlight through shadows, pre-pass depth reuse, asynchronous image readback and a dedicated GI sun map. Finer occupancy within GI voxels is in progress. Quality work here must incorporate those results rather than implement them again. Benchmark identities must include the commit, local patch, shaders and content used.

| Requirement | Delivery in this plan |
| --- | --- |
| Flexible and efficient rendering | Resource declarations, graph compilation, reusable geometry and lighting operations, stock pipeline migration, custom pipeline examples. |
| Remove repeated CPU scans | Mutation and structural revisions, dependency barriers, incremental transforms and extraction, a conservative path for untracked writes. |
| Better GPU memory | Allocation ledger, lifetime tests, descriptor-based accounting, transient reuse, measured cache policies and explicit budgets. |
| Better imported content | Correct material semantics, tangents, independent texture bindings, cooked assets, staged loading, atomic reload and an extended export profile. |
| Better defaults | Versioned quality and style settings, capability resolution, scene-based calibration and temporal quality tests. |
| Better materials | A canonical surface model and a versioned shader interface shared across colour, depth, shadows, picking and motion. |
| Correctness fixes | F1 culling bounds, F2 transparent order, F3 emission, F4 flat-mesh LOD, F5 cluster overflow and F6 texture samplers. |

The generic graph belongs to rendering and must remain usable in 2D-only builds. Geometry and material nodes that require experimental 3D remain optional. Existing SDL_Renderer operation and CPU-only scene testing must continue to work. WebGL2 supports an explicitly smaller set of operations; unsupported required passes must be diagnosed before execution.

Hardware ray tracing is an optional follow-on investigation, described in [additional Vulkan features](#additional-vulkan-features-and-hardware-ray-tracing). A visual graph editor, arbitrary multi-queue scheduling and a wholesale physics replacement remain later choices. The interfaces should allow alternative tracers and simulations, while the first implementation uses the current backend seam and command submission model.

## Design decisions

1. Compile a resource-aware graph into an execution plan. Start with validation, dependency resolution and resource lifetime planning; add optimizations incrementally against an unoptimized reference mode.
2. Keep graph compilation separate from shader compilation, graphics pipeline creation, draw preparation and temporal content caches. Each has different invalidation rules.
3. Make the default pipeline a maintained graph recipe. Custom pipelines and stock rendering must use the same operations and resource ownership rules.
4. Keep scene extraction independent of rendering strategy. A pipeline consumes a frame snapshot and optional motion/history data; it does not own gameplay simulation.
5. Track supported writes explicitly. Preserve correctness for existing raw mutable access through a conservative path rather than assume every write emits an ECS notification.
6. Measure total resource behaviour before choosing new memory defaults. Distinguish logical bytes, pooled allocations, in-flight storage and externally observed GPU usage.
7. Preserve complete object coverage under capacity pressure. A detail budget may select a coarser representation; it must not silently remove triangles.
8. Preserve authored appearance through import, cooking, reload and material customization. Unsupported content must produce actionable diagnostics.

## Delivery sequence

Milestones are ordered by dependencies, not calendar estimates. Keep changes reviewable and record measurements with each completed milestone.

| Milestone | Main deliverables | Depends on | Completion gate |
| --- | --- | --- | --- |
| E0 Baselines | Reproduction scenes, scan counters, resource inventory, capture protocol, ground-truth image set with its noise floor, and current lighting snapshot. | Existing tools. | Correctness, image-quality and performance baselines are reproducible. |
| E1 Rendering fixes | F1 through F6, with minimal shared material changes needed for emission and samplers. | E0. | Each regression fails before its fix and passes afterward. |
| E2 Incremental CPU work | Tracked mutation contract, validation revisions, dirty transforms and retained extraction. | E0; F1 for bounds. | Static and sparse-edit workloads meet the scan-count gates. |
| E3 Graph foundation | Logical resources, validation, compilation, caching, raster/compute operations and ASCII example. | E0 memory inventory. | Optimized and reference execution agree; stable frames reuse the plan. |
| E4 Materials and imports | Surface interface, tangents and UV bindings, shader variants, cooking, staged upload and reload. | E1; E3 for resource declarations. | Direct and cooked content agree across relevant passes. |
| E5 Stock pipeline composition | Migrate stock passes, custom shadow/geometry example and bounded slow-light example. | E2, E3, E4a; stable lighting integration. | Stock rendering preserves behaviour and examples use public APIs. |
| E6 Memory policy | Transient reuse, cache experiments, budgets and pressure behaviour. | Ledger in E0; E3; migration in E5 for final results. | Memory tests pass with complete rendering and bounded retention. |
| E7 Quality defaults | Calibrated, versioned presets and effective-settings diagnostics. | E1, E4a; stable lighting branch; E6 measurements. | Selected defaults pass visual, temporal, performance and memory gates. |
| E8 Release readiness | Backend matrix, migration guide, packaging, examples and regression reports. | E1 through E7. | Required capability tests run and supported workflows are documented. |

Deliver E4 as E4a material/shader semantics, E4b cooking/loading/reload and E4c the extended model profile. E5 and quality calibration need E4a, while importer tooling and palette extensions can proceed independently. Begin quality captures in E0, calibrate stable combinations as soon as the relevant fixes land, and repeat the final comparison after pipeline and memory changes.

Instrumentation, importer fixtures and quality captures can progress independently where their inputs are stable. Avoid introducing graph, material, resource and quality migrations in one change. Rebase or integrate lighting changes before measuring overlapping renderer paths.

## E0 Baselines and measurements

### Representative workloads

Reuse the existing reference tool, asset preview and gameplay examples. Add small synthetic scenes only where an existing workload cannot isolate the requirement.

| Workload | What it isolates |
| --- | --- |
| Static hierarchy with 10,000 and 100,000 entities | Repeated scans, transforms, extraction and retained uploads. |
| The same hierarchy with 1 percent edits and with one edited ancestor | Sparse updates and descendant propagation. |
| Grove and Industrial Yard | Masked foliage, transparent effects, local shadows, mixed object counts and moving instances. |
| Summit and Lovely Night | Gameplay phase ordering, hierarchy edits, sharp stylized materials, fixed-step presentation and scene transitions. |
| Sponza and the existing Bistro comparison | Imported PBR, dense indoor/outdoor lighting, GI, temporal detail and overdraw. |
| Material reference objects and a furnace | Texture interpretation, tangents, emission, BRDF energy and exposure. |
| Six focused regression scenes | The F1 through F6 failures below. |
| One, two and eight views | Per-view history, shared assets, resource ownership and memory growth. |

Use available content with recorded identities. CI must have small redistributable fixtures; large external scenes supplement those fixtures.

### Required counters

CPU counters should include entities visited by domain and phase, local transforms compared, world transforms recomputed, unchanged results reused, particle validations, animation poses built, extracted records changed, structural rebuilds and fallback scans. Separate useful updates from visits whose only result is finding no change.

Graph counters should include compilation count and time, cache hits, invalidation reasons, passes retained/culled/merged, execution recording time, planned resource slots and requested versus executed features. CPU recording time must not be labelled GPU pass time.

Memory counters are specified in E6. Keep counters cheap and bounded; optional detailed traces may add overhead but their cost must be labelled. Ordinary rendering must not wait for GPU counter readback.

### Comparison protocol

- Record source and shader identities, compiler flags, content hashes, backend, device, driver, resolution, samples, feature settings, frames in flight and worker configuration.
- Separate startup, graph/shader/pipeline compilation, warm-up, steady frames, edits, reloads and scene transitions. Include first-use hitches as their own result.
- Use alternating before/after runs, identical routes and at least five independent runs for consequential performance decisions. Start with 300 warm-up and 1,500 measured frames; extend runs when variance prevents a conclusion.
- Report CPU frame and relevant stage p50/p95/p99, GPU frame timing, upload bytes, peak memory and allocation events. Use external pass markers when measuring individual GPU work; fence scopes that split submissions are a separate instrument.
- Keep GPU readbacks asynchronous except explicit inspection operations. Exclude capture overhead from throughput runs and test the capture path separately.
- Compare native Release builds on real hardware; use software Vulkan for functional coverage. Record thermal throttling and background load instead of claiming a controlled comparison under uncontrolled conditions.

Initial performance gates are review thresholds, not promised speedups: investigate a repeatable regression above 5 percent in a relevant CPU/GPU metric, a new steady-frame allocation, or an unexpected full upload. Treat differences below measurement noise as inconclusive. Correctness and deliberate quality improvements may justify a cost, but it must be attached to that feature and configuration.

### Image quality against ground truth

Image quality is measured against a path-traced ground truth, beside the truth's own noise floor, with the same scene, cameras, light and display transform in every renderer. Matched pictures from the original Godot game are a second comparison and are scored against the same truth; they are not the reference. Two tool sets exist. Kin's `tools/reference` renders engine scenes against Cycles (G0 in the [3D plan](3d_plan.md)). The Bistro port's `tools/eval` (gallery repository, `bistro/tools/eval`, bistro `e7279fc` to `293e3ae`) holds a complete imported game against Cycles and Godot, with perceptual and temporal metrics. E0 should bring the second method's floor, display model, metrics and camera ways into `tools/reference`, keeping Bistro as the imported-game case.

#### Data

| Item | Content |
| --- | --- |
| Scene | Jamsers/Bistro-Demo-Tweaked at `6844fe7` (Godot 4.4), the Amazon Lumberyard Bistro exterior, as the port's baked content: 152 glTF models (116 MB) and 207 DDS textures (BC1/BC3 sRGB base colours, BC5 normal maps, mostly 2048 square; 738 MB, about 3 GB decoded). The level's data (`content/level/level.json`: statics, bodies at rest, materials, times of day) is extracted from the original by the port's `tools/extract_level.py`. |
| Light | The original's times of day in physical units. Afternoon: a 75,000 lux sun at 4,250 K with a 22,500 nit sky. Noon: 100,000 lux, 5,500 K, 30,000 nits. Dusk: 20,000 lux, 2,000 K, 6,000 nits. Night: a 3 lux moon; its lamps are not yet mapped to Cycles. |
| Views | `tools/eval/views.json`: `start` (the game's first view), `street` and `terrace` by afternoon; `start_noon` and `start_dusk`; one way, `start_walk`. Each view is an eye in the level's coordinates, a yaw and pitch, and a vertical field of view of 75 degrees. |
| Picture | 3,408 by 2,130, the timing laptop's native panel, at Normal quality. |
| Held equal | Fixed exposure at the time of day's ISO (afternoon 450; with Godot's exposure normalization, 1 nit is ISO / 3,072,007). No fog, bloom, glow, particles or player mannequin in any renderer. |
| Engine scenes | `tests/reference/scenes` (Cornell box, furnace, spheres, Sponza and others; the lighting branch adds `canyon`) isolate single effects against Cycles. |

#### Cycles ground truth

`cycles_truth.py` builds the scene in Blender 5.2.2 from the same content and level data and renders it with Cycles (OptiX on an RTX 4080 Laptop GPU).

- Units are Blender watts at 683 lm/W. The sun is lux / 683 W/m² in Godot's temperature colour and has the real sun's 0.53 degree size. The sky is Godot's ProceduralSkyMaterial with its default colours, as a panorama at nits / 683. Emission is nits / 683; the night-only emissives are dark by day.
- What glTF does not carry is rebuilt as Cycles shaders. Godot's additive blend (window panes, lamp glass) becomes a transparent BSDF added to the surface. Godot's backlight (foliage, awnings) becomes a translucent lobe of base colour times backlight colour.
- No denoiser, sample clamping or adaptive sampling. Up to 16 bounces: 8 diffuse, 8 glossy, 12 transmission, 64 transparent.
- 1,024 samples a still, with mean noise near one level of 255; 512 samples a frame of a way. Diagnostic truths render at 852 by 532 in about 20 seconds.
- Each picture is rendered with two seeds. The second seed against the first is the floor: no renderer can be shown nearer the truth than that. At the start view the floor is FLIP 0.021, JOD 9.90 and PSNR 40.0 dB.
- The truth is reviewed before its scores are trusted. `--probe` reports the object and material at a pixel. Three material errors were found this way and fixed: night-only emissives lit by day, opaque additive glass and missing backlight.
- Cost: 0.27 to 0.55 seconds a sample at full size (4.5 to 9 minutes a still). Peak host memory is about 6 GB, of which Cycles' decoded textures are 3 GB, so render one at a time. Textures are imported unpacked; packed images would add about 0.7 GB.

#### Godot comparison

The original game (its Godot 4.4 build) is driven by `tools/godot/baseline.gd`:

- `eye=`: a camera of its own at the view, with the mannequin hidden;
- `fixed_iso=`: the auto exposure off;
- `nofog=1` (with its FogVolume) and `noglow=1`;
- `mode=path path=` for ways.

It must run fullscreen at the panel's size, because a window is shrunk by the desktop's bars. The same script's `mode=bench` gives frame times for the speed comparison under the protocol above. Godot's errors are measured, not inherited: by day it is brighter than the truth (bias +8.7 levels at the start view).

#### Display transform

All three pictures are compared as the original's output would show them, in 8-bit sRGB:

- **Truth:** linear radiance × 683 × ISO / 3,072,007, then Godot's ACES (Hill's fit, white 6), the sRGB encoding, and the original's `adjustment_saturation` of 1.17 on the encoded colour.
- **Port:** captured before its output colour table, with its exposure scaled by its tonemap match (0.91), then the same saturation.
- **Godot:** as presented.

A shared transform separates rendering from grading. The remaining difference between kin's tonemap fit and Godot's (−2 levels in the brights, +1 in the darks) is reported on its own.

#### Camera ways

A way is a JSON camera path: `{"fps": 120, "hold": 600, "keys": [{"t": 0, "camera": [x, y, z, yaw, pitch, fov]}, ...], "capture": 12}`.

- The camera holds at the first key for `hold` frames, so that TAA and GI histories settle. The port's GI gave the same result at frames 600, 1,200 and 2,400.
- It then advances one frame at a time at `fps`, whatever the clock says: frame hold + k is at k / fps seconds. Eye, yaw, pitch and field of view are interpolated linearly between keys.
- The same definition drives the port (`--path`, `src/core/camera_path.hpp`), Godot (`mode=path`) and Cycles (`--frames`: each frame a separate render, without motion blur, in one Blender session a seed).
- The last `capture` frames are scored, frame by frame, against the truth of the same frame.

The first way, `start_walk`, moves 0.84 m and turns 18 degrees in 0.6 seconds (walking pace, 30 degrees a second). Its frames 661 to 672 are scored, at 120 frames a second.

Runs with the camera at rest (16 frames) measure shimmer. They cannot decide temporal settings. At rest, TAA sharpening and mip bias changed only detail (0.93 to 1.84 of the truth's) while FLIP and JOD stayed flat. Such choices need a way.

#### Metrics

| Metric | Tool | Measures |
| --- | --- | --- |
| FLIP | NVIDIA's `flip-evaluator`, LDR | Mean of the per-pixel error map (0 identical, 1 most different), and the map itself. |
| JOD | ColorVideoVDP (`cvvdp`, module `pycvvdp`) | Visible difference for a display model: a 16-inch 3,408 by 2,130 panel at 0.6 m, 500 nits, 1,000:1, under 250 lux (`display_models_bistro.json`). 10 means no visible difference. Image mode for stills, video mode for clips. Video mode scores about 2 JOD lower for the same picture, so compare clips only with clips; the clip floor is 9.84. |
| PSNR and bias | numpy | Bias is the mean level difference (8-bit), overall and over the truth's darker and brighter halves. Shade and sunlit energy errors show separately. |
| Detail | numpy | Variance of the luminance Laplacian over the truth's. 1 is as much fine contrast as the truth; above 1 is over-sharpening or aliasing. |
| Shimmer and stepping | numpy | Runs at rest: luminance standard deviation over the frames, and the share of pixels stepping more than 8 levels between frames. |
| Temporal error | numpy | Ways: mean of \|(test(t) − test(t−1)) − (truth(t) − truth(t−1))\| on luminance, which catches flicker, ghosting and lag. The second seed gives its floor. |
| CGVQM | Intel Labs (Apache-2.0) | Planned for clips: a video metric trained on rendering artefacts. |

Diagnostic runs locate a difference once the metrics show one:

- `light_ratio.py`: linear-light ratios by quarter of the truth's brightness.
- One light at a time: `--light=sun|sky` in both the port and Cycles, plus `--flat-sky`.
- GI resolution: `--gi-cell`, `--gi-side`; `--gi-intensity` and `--no-ao`.
- Kin's `gi_view` pictures (albedo, radiance, irradiance) to see the GI scene itself.

#### Tools

| Tool | Where | Role |
| --- | --- | --- |
| `cycles_truth.py` | bistro `tools/eval` | The truth. `--frames` for ways, `--probe`, `--light`, `--flat-sky`. |
| `capture.py` | bistro `tools/eval` | `truth`, `port`, `godot` or `all` for `views.json`. `--frames N` for runs, `--tag` and `--port-args` for variants, `--samples`, `--seeds`. Keeps outputs that exist, so interrupted work resumes. |
| `score.py` | bistro `tools/eval` | The pictures as shown, FLIP maps, `scores.json` and `scores.md`; caches each picture's score. |
| `baseline.gd` | bistro `tools/godot` | The original's camera, exposure, switches, ways and frame timing. |
| Port switches | bistro | `--camera`, `--path`, `--size`, `--no-fog`, `--no-bloom`, `--no-ao`, `--exposure`, `--capture` (`.ppm` for speed), `--capture-from`, `--capture-count`, and the diagnostics above. |
| Metrics environment | Python venv, about 7 GB | PyTorch with CUDA, `cvvdp`, `flip-evaluator`, OpenEXR, numpy, scipy, av, Pillow. |
| `tools/reference` | kin | Engine scenes against Cycles: `blender_truth.py`, `compare.py` (PSNR, SSIM, p99, pixels more than 8 levels apart), `run.py`. |
| `kin_render3d_tests` | kin `tests` | GPU regression tests on hardware Vulkan and lavapipe (`VK_ICD_FILENAMES=.../lvp_icd.json`), including focused GI tests on the lighting branch (sun map, narrow gaps). |

#### Budget and growth

Start with sparse pictures: a few views, one time of day and two seeds. Then add positions, times of day and consecutive frames gradually, each step answering a question the earlier set could not. Never queue tens of hours of rendering. The current set is five stills and one 12-frame way, each with two seeds: about 1.5 hours of stills and 1 to 2 hours for the way at 512 samples. Truths are kept by view, seed and frame, and an existing output is never re-rendered.

#### First results

Start view, afternoon, Normal quality; kin `exp/realtime-lighting` at `c0fa9a0`, before the GI sun map:

| Picture | FLIP | JOD | PSNR (dB) | Bias (levels) | Detail |
| --- | --- | --- | --- | --- | --- |
| Cycles, second seed (floor) | 0.021 | 9.90 | 40.0 | 0.0 | 1.00 |
| Kin port | 0.195 | 7.14 | 23.2 | −4.7 | 1.84 |
| Godot original | 0.290 | 6.61 | 19.9 | +8.7 | 2.75 |

- Both engines show about twice the truth's fine contrast, so more apparent detail than the original was the wrong goal. Matching the truth's detail (no TAA sharpening, mip bias −0.5: detail 1.05) waits for the way's scores.
- The port's shade receives 0.79 of Cycles' light. Its sky light is 0.83, because conservative voxelization thickens thin geometry such as festoon cables; finer cells reach 0.94. Its sun bounce is 0.54, because voxel sun rays marched through coarse levels close narrow gaps. The GI sun map (`77b76c8`) raised the bounce to 0.68; finer occupancy within voxels is in progress.
- A GI intensity of 1.25 matches the overall brightness and improves FLIP from 0.195 to 0.165. It is not accepted as a fix, because it hides both causes.

#### Use in decisions

- Score a change that affects appearance on the whole set, before and after. Treat differences within the seed-to-seed floor as inconclusive.
- Accept temporal settings (TAA, sharpening, mip bias, GI update rates) only from ways, not from stills.
- A brightness correction must name its cause through the separated-light runs. A global gain is a diagnostic, not a fix.
- Record identities: kin and port commits, local patches, content, Blender version, samples, seeds, display model and transform. `view.json` records the ISO used; `truth_s<seed>.json` records the build and render times.

## E1 Rendering correctness fixes

All six fixes have implementations and recorded native regression coverage. The requirements and acceptance criteria below remain the completion contract; the combined E1 acceptance gate stays open pending the evidence listed in [E1 acceptance follow-up](#e1-acceptance-follow-up).

The following mapping comes from current source/tests and the [Stage 1 progress record](rendering_progress.md#stage-1-correctness-and-material-fidelity). Its hardware/software Vulkan passes and browser smoke are historical results, not new runs from this documentation review. The [validation guide](rendering_validation.md#automated-checks) defines how to qualify a changed implementation. A general browser smoke pass does not establish each focused F1–F6 acceptance case.

| Fix | Implemented behaviour | Existing regression evidence |
| --- | --- | --- |
| F1 Bounds | Shared conservative `stretch_bound()` for shear/mirrors, posed bounds, visibility and LOD, including browser use. Unusable active skin bounds make the whole pose unbounded. | [CPU affine tests](../tests/render3d_cpu_tests.cpp) check transformed corners, 64,000 directions and unbounded poses; [bounds image tests](../tests/render3d_bounds_tests.cpp) compare culling on/off with groups, retained copies, skinning, shadows, picking and CPU/GPU cluster cuts. The [browser fixture](../experimental/webgl2/render_checks.cpp) adds six direct/grouped/retained shear/mirror comparisons. |
| F2 Transparency | Native mesh copies and sprites share camera-depth composition; only consecutive compatible packed records batch. `sort=false` source depth uses admitted sprites only. Browser meshes sort per copy; browser particles are unsupported. | [Fidelity tests](../tests/render3d_fidelity_tests.cpp) compare batched/separate mesh copies, sprites on both sides of glass and additive light behind alpha in gamma/linear working spaces. `particle_capacity_composition` also checks a capped source against its survivor-only reference. |
| F3 Emission | Independent linear RGB factor and strength, explicit legacy mode, material-file/import/shader support and GI invalidation rules. | [Fidelity tests](../tests/render3d_fidelity_tests.cpp) cover imported factors, blue base/vertex/tint independence, HDR strength, legacy appearance, GI colour, strength reuse, texture updates, zero-factor membership and material-file round trips; [material assets](../tests/material_assets3d_tests.cpp) cover sharing, variants and reload. The [browser fixture](../experimental/webgl2/render_checks.cpp) checks independent/textured RGB and strength before its LDR output clipping. |
| F4 Flat LOD | Uniform-attribute shortcut plus seam-aware remapping/attribute simplification; level zero retained and flat normal-map frame repaired. Minority authored normals prevent whole-mesh flat reconstruction; indexed cluster welding skips unused vertices. | [Mesh-cluster suite](../tests/mesh_cluster_tests.cpp) checks indexed/unindexed UV and colour/alpha seams, mixed normals, unused vertices and versioned bakes, and reports fixture build time/extra storage; [fidelity tests](../tests/render3d_fidelity_tests.cpp) compare flat/smooth normal-map output. |
| F5 Capacity | Reserve a complete finest-cut upper bound per submitted draw for the camera and, for casters, sun views; otherwise draw complete level-zero meshes in dependent passes. CPU counters require no GPU readback. | [Fidelity tests](../tests/render3d_fidelity_tests.cpp) check zero/tiny/exact-fit budgets on CPU/GPU paths, including `cluster_shadow_reservations` with mixed casters/noncasters and one/four sun maps; [renderer tests](../tests/render3d_tests.cpp), `test_gpu_cut_overflow_clamps`, check cascades, two views, recovery and no render-time waits with debug readback off, alongside occlusion-pressure coverage. |
| F6 Samplers | Independent per-map wrap/min/mag/mip descriptors with shared images, material-file inheritance/clearing and native/browser binding paths. | [Fidelity tests](../tests/render3d_fidelity_tests.cpp) cover 108 imported filter/wrap combinations and same-image sampler differences; [model asset tests](../tests/model_assets3d_tests.cpp) check image sharing with independent filters. The [browser fixture](../experimental/webgl2/render_checks.cpp) checks 108 sampler combinations, actual minification, independent AO/emission samplers on one image, no-mip/nearest intent under quality settings and missing-mip fallback. Stage 1 also records cutout-shadow/picking coverage. |

Reconfirm an issue against the implementation before changing it. Reuse these fixtures independently of graph work, and attach before/after regression evidence when repairing a newly reproduced failure.

The [10 November F2/F5 follow-up](rendering_progress.md#f2f5-capacity-follow-up--2026-11-10) records two newly reproduced capacity cases, their fixes and focused hardware/software Vulkan synchronization-validation passes. Broader F2/F5 acceptance and performance work remains in the follow-up list below.

The [F1/F3/F4/F6 follow-up](rendering_progress.md#f1f3f4f6-correctness-and-browser-follow-up--2026-11-10) records additional bound/LOD fixes, native validation, focused browser fidelity checks and small LOD fixture measurements.

### F1 Conservative bounds under general affine transforms

Starting points: `sphere_of` in [gpu_renderer3d.cpp](../engine/src/renderer/gpu/gpu_renderer3d.cpp), `instance_box` in [scene3d.cpp](../engine/src/render3d/scene3d.cpp), posed bounds and cluster culling.

The largest matrix-column length does not conservatively bound a sphere under shear. A scaled parent and rotated child can produce shear without an explicit shear component. Establish one documented affine stretch bound and use equivalent maths wherever it affects visibility, spatial groups, LOD error, shadow reach and temporal matching distances.

The implemented [stretch bound](../engine/src/render3d/skeleton.cpp) forms G = transpose(A) * A and bounds stretch by `sqrt(max_i(sum_j(abs(G[i,j]))))`, using double intermediates and outward float rounding. The row sum bounds the largest eigenvalue of G; its square root bounds stretch and reduces to the maximum axis scale for orthogonal columns before rounding. A comparison with a Frobenius bound or transformed boxes is a cost/tightness experiment. Use a tighter or specialized path only when its conservativeness is established; an unconverged power iteration is not an upper-bound proof.

Preserve negative scales and singular transforms where supported. Define failure or conservative visibility behaviour for nonfinite transforms. Custom deformation must provide conservative bounds or opt out of affected culling; ordinary rest bounds cannot prove visibility for arbitrary vertex code.

Acceptance:

- Randomized affine tests show transformed geometry inside reported bounds, including shear, mirrored/nonuniform scales and nested parents.
- A scaled parent with a rotated child remains visible at all camera and shadow-frustum edges.
- Grouped, retained, streamed, clustered and skinned submissions use conservative bounds. Browser and native implementations agree on the safety property.
- LOD projected error remains bounded under shear. Measure false-positive visibility and added CPU/GPU cost separately.

### F2 Transparent composition across meshes and particles

Starting points: `cull_and_upload`, `order_draws`, `order_particle_batches` and `main_pass` in [gpu_renderer3d.cpp](../engine/src/renderer/gpu/gpu_renderer3d.cpp).

Define a common transparent submission representation carrying view/layer, geometry or sprite reference, material, stable identity and camera-space sort depth. Sort visible transparent copies across compatible mesh and particle submissions, then form consecutive draw runs. Batching must preserve the selected composition order. Do not derive a batch's global order from its first submitted instance or mean depth.

Use deterministic ties. Keep overlays in their own defined space. Specify where additive effects belong relative to alpha layers: additive layers commute with each other, but their placement relative to an alpha foreground changes the result. Preserve explicit artistic layer ordering as a documented override.

The current default sorts transparent copies and sprites together, including additive effects behind alpha foregrounds. Explicit particle `sort=false` keeps that source in one run at its mean depth and opts into approximate ordering. Browser particles remain unavailable; browser mesh composition is the supported subset. See [particle drawing](rendering_3d.md#particles-and-weather) for current controls and ordering diagnostics.

Object-depth sorting remains approximate for intersecting geometry. Document that limit and evaluate weighted blended OIT as an optional path for dense effects after the sorted path is correct. Do not substitute approximate OIT for all alpha materials or change the meaning of existing authored materials silently.

Acceptance:

- Three nonintersecting translucent planes at distinct depths produce the same result when mesh/material batching and submission order change.
- A near/far pair in one batch correctly interleaves with another material between them.
- Smoke cards compose on both sides of glass; additive effects behind alpha foregrounds follow the documented rule.
- Masked depth, soft intersections, premultiplied alpha, zero-alpha additive emission, TAA coverage and picking policies remain correct.
- Record sort time, draw-run count and GPU cost on Grove and mixed effects. Batch only where order permits.

### F3 Authored RGB emission

Starting points: material import in [model.cpp](../engine/src/render3d/model.cpp), [Material3D](../engine/include/kin/render3d/scene3d.hpp), material codecs and `kin_emissive` in [kin_material.inc.glsl](../engine/shaders/kin_material.inc.glsl).

Represent emission as independent linear RGB radiance/factor and a scalar strength, multiplied by the decoded emissive texture. A missing texture contributes white. Base colour, vertex colour and instance tint must not implicitly recolour imported glTF emission. Preserve legacy base-relative emission as an explicit compatibility mode at the conversion boundary.

Carry the same semantics through native APIs, `.kinmaterials`, scene editing, Lua, custom materials, browser shaders, batching keys, appearance revisions and GI. Define one canonical representation; avoid two independently authoritative legacy/new fields. Provide a migration helper and diagnose ambiguous combinations.

The lighting branch already separates emission strength from voxel reconstruction. Preserve that optimization: intensity-only changes update radiance, while emission colour/texture or emitter membership changes invalidate the required attributes. Define zero/nonzero transitions explicitly.

Acceptance:

- White base with red emission, blue base with red emission, textured RGB emission and HDR strength match the authored values.
- Direct, cooked, native, browser and custom-material paths use the same semantics within declared precision.
- GI receives the emitted colour, not the base colour. Re-run the Cornell panel reference.
- Legacy native examples and material files retain their intended appearance through the migration.

### F4 Flat-mesh LOD attribute preservation

Starting point: the flat triangle-soup path in [mesh_lod.cpp](../engine/src/render3d/mesh_lod.cpp).

Position-only welding may discard different UVs or colours at the same position. Retain the shortcut only when attributes required for appearance are compatible. Otherwise use seam-aware remapping and attribute-aware simplification, retaining distinct corners where needed. Flat shading may reconstruct geometric normals, but must not discard a usable normal-map frame merely because the mesh is flat shaded.

Keep level zero unchanged. Define geometric and attribute error policies separately: a geometric pixel bound alone does not bound a texture seam or colour discontinuity. Include importer/LOD algorithm versions in bake and cooked keys.

Acceptance:

- Missing-normal glTF meshes and procedural triangle soups preserve UV seams, distinct vertex colours and alpha-mask boundaries through LOD transitions.
- Compare indexed and unindexed versions of equivalent assets.
- Normal maps and tangent handedness remain valid where the selected representation promises them.
- Retain the cheap memory path for genuinely uniform flat meshes; report build time, extra vertices and resident indices for both paths.

### F5 Complete coverage when cluster capacity is exhausted

Starting points: `Lod3D::max_cluster_triangles`, GPU cluster scan/args/gather shaders and CPU cluster fallback.

Partial cluster truncation has been replaced by conservative admission before CPU/GPU cut selection. Each submitted draw reserves the upper bound of its complete finest cut for its copies, the camera and, for casters, sun views. Noncasters reserve camera capacity only. A draw that cannot fit uses its complete level-zero meshes across depth, colour, motion, pick and shadow passes. `cluster_budget_fallbacks` and `cluster_budget_reserved_triangles` are CPU diagnostics available without GPU readback. See the current [cluster contract](rendering_3d.md#clusters).

This safety policy can fall back even when the actual coarser cut would fit, and fallback geometry can exceed the intended detail/performance target. A possible optimization is GPU admission based on actual per-object cut counts, with full-mesh fallback indirect draws and suppression of every rejected object's partial gathered draw across dependent passes. A reserved complete coarse cut is another option. Neither is required to repair the original missing-geometry bug; measure the current fallback cost before choosing either.

Account for all views and shadow passes sharing the allocation. Ensure arithmetic and prefix sums cannot wrap at supported limits. Grow within the configured budget, select coarser complete cuts, or use the safe fallback; failed resource creation must return a clear operation failure rather than present missing geometry as success.

Publish delayed, nonblocking overflow and fallback counters in ordinary diagnostics. Detailed GPU readback may add exact counts, but correctness and user-visible reporting must not depend on debug readback being enabled.

Acceptance:

- Intentionally tiny budgets, exact-fit boundaries and multiple cascades produce complete object silhouettes and casters.
- Offscreen casters, two views in one GPU frame and an exhausted allocation remain correct.
- No partial triangles or out-of-bounds writes occur. The fallback is exercised with debug readback off.
- Measure the pathological fallback cost, and document that coverage is preserved even when the detail/performance target cannot be met.

### F6 Independent imported texture samplers

Starting points: material/texture import in [model.cpp](../engine/src/render3d/model.cpp), [Material3D](../engine/include/kin/render3d/scene3d.hpp), sampler selection and material assets.

Separate texture image identity from sampler state. Preserve each map's wrap U/V, minification, magnification and mip filter. Respect explicit no-mip sampling; when glTF leaves filters unspecified, use a documented default. A texture's nearest magnification choice must not automatically discard separately requested mip filtering.

Intern samplers by their full descriptor and backend capability, while textures continue to share by image and colour/data role. Quality anisotropy and bias policies must preserve explicit pixel-art and no-mip intent. Extend `.kinmaterials` with per-map settings and explicit inheritance/clear semantics. Broader per-map UV placement is delivered in E4.

Acceptance:

- Cover the six glTF minification modes, both magnification modes and all supported wrap combinations.
- Two maps sharing an image but using different samplers do not overwrite each other or duplicate decoded images unnecessarily.
- Check base-repeat/occlusion-clamp, mixed nearest/mipmapped filtering, mask shadows, picking and GI voxelization.
- Native/browser capability differences resolve explicitly. Existing files using material-wide wrap settings convert predictably.

### E1 acceptance follow-up

Reuse or link existing results where they satisfy a criterion; add focused cases only for uncovered behaviour. Record the reviewed commit, backend, effective capabilities and any skips. Retain the E1 gate that each regression must demonstrably fail before its fix; the status mapping above alone does not establish that history for every case.

1. **F1:** Extend the current direct/grouped/retained browser comparisons to the remaining streamed-submission evidence mapping. The skin-bound helper now returns an unbounded result for unusable active joints, and GI clips unbounded boxes to its requested area before integer grid conversion; this does not make an invalid pose renderable. Record false-positive visibility and CPU/GPU cost separately from correctness. Custom deformation bounds/fallbacks belong to E4/E5.
2. **F2:** Map masked depth, soft intersections, premultiplied/zero-alpha additive output, TAA coverage and picking to existing regressions. Record sort time, draw-run count and GPU cost on Grove/mixed effects. Resolve the artistic-layer override requirement against the supported API. Keep intersecting-geometry sorting and `sort=false` documented as approximations; weighted blended OIT is an optional later feature, not an E1 blocker.
3. **F3:** Native/browser RGB fidelity and material-file round trips now have focused evidence. Complete the direct/cooked, custom-material, scene-editing and Lua workflow mapping, and attach the Cornell panel reference result with renderer/content identities. Existing native/GI pixels do not by themselves establish every serialization or editing path. Verify migration and ambiguous-field diagnostics through those paths.
4. **F4:** Procedural indexed/unindexed seams, mixed authored normals, unused vertices, and fixture build time/extra vertex/index payload are covered. Attach missing-normal imported visual transition comparisons and remaining normal-map/handedness evidence. Keep returned LOD payload separate from GPU residency, and geometric limits separate from appearance error; explicit tangent-stream support belongs to E4.
5. **F5:** Measure pathological full-mesh fallback cost and confirm the allocation-failure, arithmetic-limit and shared-view/pass ownership policies against the current implementation. Preserve existing zero/tiny/exact-fit, cascade, two-view and no-readback coverage. Optimize actual-cut admission only if these measurements justify it; complete silhouettes/casters and ordinary fallback counters remain mandatory.
6. **F6:** The browser filter/wrap matrix, independent maps, missing-mip fallback and nearest/no-mip intent under quality settings now pass focused checks. Map native mask shadows, picking and GI voxelization to exact cases; browser picking/GI are unsupported and cannot be claimed as parity passes. Preserve predictable conversion of legacy material-wide settings.

Continue the remaining workflow/pass evidence mapping needed to close E1. For performance work, start with F5 fallback measurements and F2 composition costs under E0's comparison protocol. The dated follow-ups distinguish new results from historical evidence; broader platform acceptance remains in E8.

## E2 Remove repeated CPU scans

### Mutation contract and revisions

Starting points: [scene_frame3d.cpp](../engine/src/scene/scene_frame3d.cpp), [render3d.cpp](../engine/src/ecs/render3d.cpp), scene editing and physics presentation.

Introduce separate revisions for structure, local transforms, world transforms, render membership, material content, pose content, particle configuration and environment settings. Revisions express real changes; reading a component or recomputing an identical result should not itself mark content changed. Include entity generations and prefab source identity so recycled IDs and inherited component moves cannot reuse stale data.

Built-in systems, scene transactions, Lua setters, physics writeback and asset reload should publish affected entities/domains. Provide scoped mutation helpers for C++ and explicit batch notifications for external producers. Describe read/write domains for systems that opt into scheduling optimizations.

Existing writes through mutable component pointers and `world.raw()` are a compatibility requirement. ECS OnSet notifications alone cannot detect arbitrary pointer writes. Keep a conservative comparison/scan path for untracked domains and unknown systems. A pointer that can escape a scope cannot be assumed inactive at the next frame boundary. Fully incremental operation requires a documented tracked-access contract; do not silently enable it for legacy callers.

### Consumer barriers

Preserve existing gameplay phase semantics. At each point where a consumer requires current state, flush only dirty work relevant to that consumer. Consumers include physics preparation/writeback, animation and root motion, IK and joint attachments, particle placement, audio, editor queries and render extraction.

Coalesce flushes only when no intervening producer can write a dependency. A later Editor or gameplay edit must still affect that frame's collection. Unknown callbacks keep the conservative barrier. Fixed-step simulation revisions and render interpolation are distinct: a changing presentation alpha can require new visual poses without changing simulation state.

### Incremental transforms and extraction

- Maintain parent/child topology by structural revision. Reparenting, inherited source changes and component addition/removal invalidate the affected subtree and cached bindings.
- Recompute dirty roots and affected descendants in parent order. Compare parent/local revisions and publish a new world revision only when appropriate.
- Maintain render/light/emitter membership from structural events. Update transform, material and visibility records by their revisions instead of rebuilding all buckets each collection.
- Preserve `Scene3D` snapshot ownership and `InstanceBatch3D` fixed-size semantics. Handle changing populations using bounded chunks or replacement batches; do not resize storage still referenced by older scenes.
- Preserve stable history identities and transparent sort inputs when records are compacted. Sorting dynamic transparent items remains necessary even when their source records are retained.
- Replace repeated whole-world particle capacity validation with per-emitter contributions plus an aggregate, including disabled retained emitters. Revalidate edited emitters and retain conservative validation for untracked edits.
- Reuse pose/matrix results only when all dependencies agree. Advancing clips, events, root motion, IK targets, ragdolls and GI/shadow consumers may require work even when the character is offscreen.

Avoid adding an unbounded second world snapshot merely to detect changes. Account for any comparison storage, dirty queues and retained metadata in CPU-memory reports. Worker jobs consume a stable snapshot; mutations are applied at defined barriers.

### Acceptance gates

In a tracked static hierarchy after warm-up, world-transform recomputations and extracted-record updates should be zero until a producer changes state; camera-dependent culling remains separate. Editing 1 percent of leaves should update those leaves and actual dependants, not visit the entire hierarchy for every phase. Editing an ancestor must update every affected descendant.

For the compatibility path, remove duplicate full-domain scans where phase dependencies permit, while retaining immediate visibility of raw writes. Report these residual scans explicitly. Compare tracked and compatibility output for the same edit sequence.

Tests must cover direct pointer writes between stages, Lua edits, transactions, inherited prefabs, reparenting, removal/readdition, deferred spawning, rollback, sleeping/waking bodies, render-only frames, several fixed steps per frame, sockets and live reload. Separate camera movement from object changes in the benchmark.

## E3 Resource aware graph and compilation

### Definition and execution interfaces

The current [RenderGraph](../engine/include/kin/renderer/render_graph.hpp) orders callbacks by named dependencies. Its [executor](../engine/src/renderer/render_graph.cpp) needs cycle detection and missing-dependency diagnostics before it is used as a broader extension surface. Add those checks early; migrate existing callbacks through an adapter with explicit side effects.

Introduce a logical graph definition, a compiler and an immutable compiled plan. The following names illustrate responsibilities and are not final API signatures:

```mermaid
flowchart LR
    D[Graph definition and capabilities] --> C[Compile and cache plan]
    S[Simulation and asset changes] --> F[Extract frame snapshot]
    F --> B[Bind current frame inputs]
    C --> R[Record raster compute and copy passes]
    B --> R
    R --> O[View output and UI]
```

```cpp
GraphDefinition definition;
auto world = definition.stock_scene(scene_descriptor);
auto display = definition.tonemap(world.hdr_colour, exposure_binding);
auto ascii = definition.fullscreen("ascii", ascii_shader,
    {.sampled = {display, glyph_atlas}, .output = output_descriptor});
definition.export_texture("game_view", ascii);
auto compiled = compiler.compile(definition, capabilities, budget);
// Each frame: bind current scene/resources/parameters, then record the plan.
```

Resource handles are typed and generation checked. Describe dimensions or relative resolution, format, samples, mip/layer range, usage and colour semantics. Distinguish imported resources, transient intermediates, exported outputs and persistent history. Writes produce new logical versions; a frame's history reads the previous version and writes a distinct next version.

Passes declare sampled/storage reads, attachment writes, depth access, buffer ranges, load/store requirements and observable side effects. Supported operation types include fullscreen raster, scene geometry, compute, copy/resolve, upload integration and asynchronous readback. Declare graphics pipeline state and shader requirements without exposing SDL/Vulkan handles in the public contract.

An execution context resolves only declared resources and provides a backend-neutral encoder. Cache plan structure, not closures containing stale scene pointers or old physical texture handles. Bind actual frame inputs on every execution and validate their descriptors and identities.

### Compilation stages

1. Resolve selected features and explicit fallback choices against backend capabilities, formats, shader interfaces and configured budgets.
2. Validate resource ownership, versions, producers, dimensions, usages, samples and subresource access. Reject cycles, missing required producers, invalid handles, unsupported attachment feedback and conflicting writes with named diagnostics.
3. Root the graph at presented/exported resources and explicit side effects. Remove passes with no observable result. Readback, persistent simulation writes and history updates are side effects when requested.
4. Build a deterministic topological order and resource hazard schedule. Separate pass ordering from CPU gameplay system scheduling.
5. Compute first/last use and compatible resource slots. Imported, exported and history resources retain their ownership; exported resources stay live while an external consumer holds them.
6. Derive attachment load/store/resolve operations and backend-legal pass boundaries. Fuse passes only when dependencies, attachments, state and the backend permit it. Keep a reference mode with fusion/reuse disabled.
7. Collect graphics/compute pipeline requirements for warm-up. Return the plan, diagnostics, resource estimate, capability resolutions and an inspection representation.

SDL_GPU owns its native resource transition machinery. The compiler should express correct operations and boundaries through supported SDL APIs; it must not pretend to expose arbitrary native barriers, heap aliasing or async compute queues that the backend seam does not provide. WebGL2 can lower supported raster/copy nodes and choose declared alternatives for compute nodes. Required unsupported nodes fail compilation; optional bypasses need a valid defined output.

### Caching and graph changes

Compile at pipeline creation or when topology/resource requirements change. A structural key includes graph revision, shader interface revisions, resolved capabilities, attachment formats, sample counts, output size classes/descriptors and selected feature structure. Bound the plan and pipeline caches and expose invalidation reasons.

Uniform values, camera poses, object counts within bound resources and ordinary scene edits should not trigger compilation. Rebind dynamic inputs. A resize can reuse scheduling structure where possible, but must recompute resource descriptors/lifetimes and history validity before execution. Material permutations that change resources or pass requirements must invalidate the relevant variant.

Full graph compilation means a reusable plan for ordering, resources, legal pass grouping and pipeline requirements. It does not mean baking per-frame draw commands or specializing shaders for every entity. Shader compilation and native pipeline warm-up remain separate, measurable steps.

Runtime caches such as retained shadow maps and GI volumes require explicit content-validity revisions. A skipped cached pass may expose an already-valid persistent result; skipping a producer of uninitialized transient data is invalid. The compiler cannot infer shadow or GI content validity from topology alone.

### Public data semantics

Document every stock output's colour encoding, radiometric/exposure convention, alpha convention, coordinate space, depth convention, jitter, sample count and valid viewport. Export only requested data. A custom outline should not force albedo, normal, motion and object-ID targets into every default frame.

Expose stable stages for scene-linear HDR work, exposure/tonemapping, display-referred effects, UI and final output encoding. Decode/encode once at the documented boundaries. A graph must be able to replace those stages for an alternative renderer.

History resources need policies for first use, camera cuts, resize, scene replacement, graph variants, shader reload and rollback. Swap history only after successful work is recorded with valid outputs, and keep in-flight ownership safe. Repeated views in one GPU frame must not overwrite resources still consumed by an earlier view.

### Initial examples and gates

The first example renders ASCII from scene colour and a glyph atlas. A second variant uses requested depth/normals and a cell-resolution intermediate, optionally retaining glyph IDs with hysteresis. UI is composed after glyph drawing; conventional TAA runs before glyph selection. No ordinary frame reads its picture back to the CPU.

Acceptance includes cycle paths and missing input diagnostics, culled unused passes, valid fallback outputs, exported resource lifetime, multiview ownership, resize/cut history, allocation failure and shader reload. Stable scenes must report zero graph recompilations. Compile/reference execution must produce equivalent stock images before enabling optimizations. Measure record overhead separately on small and large graphs; any repeatable overhead above E0 thresholds needs explanation or a cheaper path.

## E4 Materials and imported content

### Canonical surface and texture bindings

Extend the current PBR foundation rather than replace its BRDF without evidence. Define a canonical surface description with linear floating-point factors, independent emission, metallic/roughness, normal mapping, occlusion, coverage and blend policy. Keep byte sRGB tints as explicit convenience inputs converted at a defined boundary; imported floating-point factors should not be forced through byte quantization.

Each texture binding owns its image reference, sampler, UV set and UV transform. Preserve colour versus data interpretation independently of filtering. Initially support the UV sets needed by the accepted profile, with explicit resource limits; missing or excessive sets produce diagnostics. Base, normal, occlusion and emissive maps may use different placements.

Import authored tangent vectors and handedness. Generate MikkTSpace tangents when needed and absent, after required vertex splits and UV selection. Normal-map transforms, mirrored UVs, negative model transforms, skinning and LOD must use consistent frames. Specify degenerate-UV fallback behaviour. Reuse the current derivative fallback where appropriate and compare it with authored tangent fixtures.

Store normal encoding explicitly, including two-channel maps, instead of inferring it from arbitrary sampled texel values. Generate colour mips in the correct colour space, normal mips with an appropriate normalization policy, and masked mips with measured coverage preservation. Include these choices in cooking keys and quality comparisons.

### Shader interface and consistent passes

Define a versioned material interface with typed/reflected parameters, declared textures/buffers, required scene services and optional deformation/coverage functions. Ordinary parameter values remain uniforms; compile variants for real structural differences and bound permutation growth.

Provide reusable functions for stock lighting, clustered local lights, GI, fog, alpha handling and output encoding. Custom stock-lit materials should receive the same available lighting as equivalent stock materials. Keep restricted legacy interfaces available through documented adapters; expose their limits in diagnostics.

Use shared deformation and coverage code for depth, shadows, colour, picking, motion and relevant GI geometry. Motion needs previous deformation state, not just a previous object matrix. Require conservative deformation bounds. A material unable to provide these must declare a supported fallback or exclude itself from the affected feature explicitly.

Reflect resource counts against actual backend limits, including the lighting branch's extra GI and light-grid bindings. Do not hard-code the current sampler/uniform layout into every future effect. Preserve custom parameter values across compatible shader reloads; incompatible reloads retain the last good material with diagnostics.

Before adding more physical models, validate existing PBR using furnace, rough metals, grazing normals, HDR highlights and alpha fixtures. Add clearcoat, transmission or other lobes only when content requires them and their lighting/ordering contract is specified. Stylized shading should be implementable through the same surface and graph interfaces.

### Import and cooking workflow

Split content processing into stages:

1. Inspect and validate source content and dependencies on workers, retaining semantic diagnostics by node, primitive, material and texture role.
2. Build a canonical CPU representation with stable source identities. Apply tangent generation, seam-preserving optimization, LOD/clusters and selected texture processing outside the render loop.
3. Produce versioned portable cooked sections for the shipping target. Store source/dependency hashes, importer and algorithm versions, content profile, material interface and target texture encoding. Never serialize pointers or native device handles.
4. Load cooked sections with bounded CPU work, then schedule uploads on the renderer thread under byte/time budgets. Expose pending, uploading, ready, failed and cancelled states.
5. Publish a complete asset generation atomically at a safe frame boundary. Keep the previous generation when validation, upload or resource admission fails.

The existing machine-local BakeCache remains a development accelerator. Portable cooked content should live in `.kinpak` and build dependency reports, avoiding mandatory startup simplification or collision cooking. Define explicit section layouts, byte order and compatibility checks. A target-specific Jolt binary section must identify its Jolt/build configuration and have a portable recipe or geometry fallback; relabelling the existing native cache does not make its bytes portable. Reuse current compressed texture and packaging facilities; evaluate optional glTF decompression/transcoding in the cooker before adding large runtime dependencies.

Retain synchronous loading as a wrapper for small tools/loading screens. Worker jobs must not call renderer-thread-only APIs. Bound decoded bytes, queued staging, work concurrency and simultaneous old/new generations. Cancellation and scene teardown must release abandoned work without touching a destroyed device.

### Export profile and iteration

Extend [kin-gltf/1](gltf_profile3d.md) through an explicit new profile/version as capabilities land. Priorities are emission/samplers, tangents, independent map UVs and predictable native/browser acceptance. Then add multiple palettes with a pose per part and mixed rigid/skinned animation; keep configurable per-palette limits and existing four-influence support until a measured use case needs more. Morph targets and skinned LOD are separate extensions with full shadow, motion and bounds requirements.

Offer a CLI preflight/cook/preview workflow with machine-readable diagnostics, dependency lists and effective profile. Command names should be chosen with existing asset tools during implementation. Preview imported materials, normals/tangents, UV sets, skin poses, clips and each LOD, using the game's actual shaders.

Reload uses dependency generations and updates bounds, material layouts, poses and any explicit collision consumers together. Changes to a skeleton or collider require an explicit compatible rebind or a reported failure. Keep gameplay entity identity independent from transient asset-generation identity.

Acceptance compares source and cooked versions at clip endpoints/midpoints and through LOD changes. Include two UV sets, conflicting samplers, coloured emission, mirrored tangents, multiple material roles sharing one image, multiple palettes and rejected unsupported content. Test interrupted loads, failed reloads, pack remounts, cancellation, low upload budgets and repeated scene transitions. Report cold/warm load time, peak CPU decoded bytes, staging and final GPU payload.

## E5 Stock pipeline migration and alternative rendering

### Migration order

First wrap stock rendering as one node, with explicitly requested outputs and imported resource ownership. Then extract operations in small steps: view output/post effects, depth/normal/motion production, shadows, screen-space effects, main geometry, transparency and the lighting branch's GI/fog passes. Keep shared scene preparation and retained instance data outside pass-local copies.

Keep temporary A/B/reference execution until a migrated stage passes image and lifetime tests. Reuse the lighting branch's invariant-position and pre-pass depth work. Express feature conditions and cached map validity explicitly. A graph change should not accidentally create a second pre-pass or duplicate a full instance upload.

The core geometry operation should support a view/camera, a selection of extracted records, material overrides, raster/depth state and declared outputs. Reuse mesh ownership, skin palettes, bounds, stable history IDs and draw preparation. Developers should not copy internal ECS iteration or mesh upload code to draw a custom shadow map.

Allow a pass to choose compatible stock visibility tests, supply conservative bounds or provide its own visible-record list. Current-camera rejection must not remove records needed by another light, camera, deformed view or delayed-time model. Reuse scene extraction without making the stock camera's visibility decisions a permanent part of that snapshot.

### Extensibility examples

The finite-speed lighting experiment is a standalone prototype/example, not an engine feature. The first direct-light prototype is now implemented as `kin_slowlight3d`; see [its model, controls and run instructions](render_graph.md#standalone-slow-light-prototype). Keep its propagation model, bounded history, simulation settings, shaders and diagnostics in the example, using the public graph/material APIs. It must not add a slow-light mode, simulation policy or history solver to the engine or stock renderer. Any reusable engine extension should have a separate, general rendering use case; start the prototype with the APIs already available.

| Example | Required extension surface | Acceptance |
| --- | --- | --- |
| ASCII renderer | Colour, optional depth/normals, glyph atlas, reduced-resolution processing and optional history. | Stable glyphs, sharp final output, correct cell aspect and independent UI; no synchronous readback. |
| Alternative shadow technique | Geometry rendering from a light, custom targets, optional filtering and a material lighting hook. | Animated/masked geometry and offscreen casters remain correct through all required passes. |
| Wind or dissolve material | Shared vertex deformation/coverage and previous-state data. | Colour, depth, shadows, picking and motion agree. |
| Slow-light prototype (example only) | Custom camera/geometry or tracer, explicit time and motion/history inputs, replaceable lighting. | Analytic cases agree with delayed visibility; history use is bounded and reported. |

Start slow light with stationary/constant-velocity geometry so past positions can be evaluated analytically. At a simulated light speed of 100 km/h, 10 metres corresponds to 0.36 seconds of propagation delay. Verify delayed visibility, spawn/despawn times and a moving occluder within the declared model. A later history-backed variant needs retention, interpolation, discontinuity and insufficient-history policies.

Finite propagation with ordinary gameplay physics and a special-relativity simulation are distinct modes. Relativistic motion/clocks, Doppler and aberration require their own simulation/shader model. Stock instantaneous shadow maps, camera culling and TAA assumptions may need replacement. The graph schedules the implementation; it does not make these algorithms physically correct automatically.

## E6 GPU memory accounting and experiments

### Allocation ledger

Record Kin-owned resource descriptors, owners and lifetimes at the lowest shared allocation layer. Cover textures, buffers, transfer staging, mesh pages, cluster pools, cached samplers/pipelines where measurable, view targets, shadow maps, retained instance data, GI and debug/readback resources.

Report at least:

- Live logical payload and estimated allocated payload by category and view/scene owner, with high-water marks.
- Pooled idle capacity, retired/in-flight resources and pending destruction, separately from live resources.
- Upload staging capacity, bytes submitted, allocation/cycle requests and queued decoded CPU bytes.
- Exported/pinned resources, persistent histories and transient planned peak, including retained scene snapshots.
- Allocation failures, budget admission failures, evictions, fallback choices and time to return to a steady plateau.

Calculate descriptor payload from format block size, dimensions, mip chain, layers and samples. Driver alignment, compression, hidden allocations and SDL cycling backings may not be observable exactly; label estimates and compare with vendor/OS telemetry where available. Do not add shared resources to multiple owners' totals twice. Process RSS is a separate CPU-memory metric.

A single 3840 by 2160 RGBA16F image has about 63.3 MiB of texel payload, before extra mips or samples; D32 at that size has about 31.6 MiB. Several histories or multisampled targets therefore matter even when instance caches are tightly capped. These are illustrative payloads, not device allocation guarantees.

Recompute GI estimates from actual descriptors. The current lighting work adds a dedicated 4096-square D32 map, whose texel payload is 64 MiB, and in-progress occupancy adds eight bytes per voxel. Default GI memory must be measured after those changes settle rather than reuse an earlier approximate total.

### Experiments before policy changes

| Experiment | Compare | Decision measure |
| --- | --- | --- |
| Transient textures | Existing targets, pooled reuse and compiled lifetime-slot reuse. | Peak live/pooled bytes, create/destroy count, CPU record cost and images. |
| Feature retention | Current 120-unused-render policy versus time- and budget-aware retention with hysteresis. | Toggle hitch, memory plateau and churn at 30/60/144 Hz. |
| MSAA and TAA targets | 1/4 samples, TAA on/off and requested depth/normal/motion exports at 720p/1440p/4K. | Payload, hidden cycling observations, bandwidth and temporal quality. |
| Multiple views | One, two and eight views sharing assets with independent histories. | Correct sharing, per-view growth and release after view destruction. |
| Upload staging | Current adaptive staging versus bounded chunks and capped queued uploads. | Peak staging/in-flight storage, throughput, p99 and same-frame multiview safety. |
| Mesh and cluster storage | Pool occupancy, fragmentation and churn with small and large asset generations. | Live versus allocated capacity, fence retirement and complete overflow fallback. |
| Shadow allocation | Current arrays versus resolution classes or an atlas with guard bands. | Wasted capacity, filter correctness, redraw cost and light-selection stability. |
| GI quality and storage | Levels, voxel dimensions, probe spacing/rays, update budgets and resolve resolution. | Memory, p95/p99 cost, leaks, thin structures and convergence time in seconds. |
| Texture processing | Existing formats versus selected cooked/compressed formats and appropriate mip chains. | Resident bytes, load cost, sampling quality and backend availability. |

Physical resource reuse within a compiled graph is allowed only for compatible descriptors after the previous logical resource's last use. Respect in-flight GPU frames, multiple views, externally held outputs and backend rules. Reusing an SDL texture object is different from arbitrary overlapping native heap allocations; implement the former first. Keep a reuse-disabled mode to expose lifetime errors.

Run long sequences: 100 scene load/unload cycles, repeated shader/asset reloads, 1,000 resize/feature changes, alternating views in one frame and a sustained moving GI scene. Sample memory after GPU retirement and after the relevant cache expiry. A stable plateau is the gate; an ever-rising high-water allocation requires attribution even if live logical bytes are flat.

### Budget policy

Introduce explicit budgets for transient targets, persistent features, caches and queued uploads, with a summary of total Kin-owned estimates. Use artificial 128/256/512 MiB caps to exercise admission paths; these test values are not final device tiers or guarantees about total driver memory.

Evict reusable idle cache capacity first. Defer optional work or resolve a caller-approved quality fallback next. Preserve owned meshes, active outputs and required rendering. If required resources cannot be admitted, return actionable diagnostics and retain the last complete frame where the API permits it. Cluster coverage and authored material semantics must not silently degrade.

Budget resolution should happen before recording a new plan/variant. Expose requested/effective settings and reasons. Avoid oscillation with hysteresis; a temporary allocation spike must not repeatedly rebuild graphs or histories. Developer-owned asset residency remains explicit and visible even when it cannot be evicted by Kin.

## E7 Tune quality and defaults

### Build on the concurrent lighting work

Take a stable integration snapshot of `exp/realtime-lighting` before final calibration. Re-run its scenes using the same content, exposure and paths. Preserve its clustered lights, filtering, specular AA, TAA, pre-pass reuse and GI work while testing their combined costs and limitations.

In particular, evaluate thin structures with the finer GI occupancy, the dedicated sun map's coverage/bias and memory, custom-material lighting parity, animated geometry inclusion and lighting response after moving doors or switching lamps. Report convergence in seconds at several frame rates; frame-count schedules alone can hide sluggish behaviour on slower devices.

### Preset and override model

Provide Performance, Balanced and Quality tiers, plus independent style choices such as PBR and crisp stylized rendering. A tier controls cost; a style controls aesthetic choices. Neither should overwrite explicitly authored values.

Resolve settings in a documented order: engine baseline, selected tier/style, explicit scene settings, explicit runtime overrides, then capability/budget resolution. Track whether a field was omitted versus explicitly disabled. Preserve existing fully authored environments through a compatibility path. Store preset versions so changing future defaults does not change an existing game's appearance unintentionally.

Expose requested values, resolved values and fallback reasons through native inspection and machine-readable reports. Complete capability queries for actual required operations and view features; `rendering_3d == true` alone does not promise HDR, picking, compute, GI or a particular shadow technique.

### Calibration candidates

| Area | Candidate policy to measure |
| --- | --- |
| Colour and exposure | HDR and current tonemapping for PBR where supported, with documented light units and reference exposure. Preserve deliberate stylized/SDR paths. |
| Texture filtering | Anisotropy candidates of 4 and 8 for oblique mipmapped PBR surfaces; preserve authored nearest and no-mip textures. Start mip bias at zero and tune only against temporal tests. |
| Anti-aliasing | Improved TAA for detailed PBR scenes; MSAA for crisp styles where appropriate. Apply AA before glyph/palette processing that requires sharp output. |
| Specular detail | Measure the lighting branch's roughness limiter at zero and modest strengths, including 0.25; inspect normal-map detail and glossy bevels. |
| Shadows | Scene-scale-aware coverage and conservative fitting, measured resolution/cascade choices, stable bias and optional contact detail. Avoid a universal oversized shadow box. |
| Ambient occlusion | Test half resolution and short radius with a colour-aware/bilateral reconstruction; keep its reach compatible with GI/probe spacing to avoid excessive darkening. |
| GI | Enable only in an appropriate supported tier with a measured memory/time allowance; provide a documented environment/baked alternative. |
| Bloom and fog | Restrained defaults consistent with exposure; preserve black levels, legibility and the intended stylized look. |

These values are experiment inputs. Select final defaults from the combined image, temporal and performance results rather than adopt every feature at once.

### Visual and temporal gates

Score candidates with the E0 ground-truth method. Compare material and lighting references against known inputs, and the reference scenes and the Bistro set against Cycles, each result beside the seed-to-seed floor. Use matched Godot scenes as an additional comparison with documented differences, not as ground truth for every artistic decision. Accept a default on the whole set (every view, time of day and way), not on one picture.

Capture static and moving sequences as camera ways (E0), with a per-frame truth where Cycles can render the content: slow pans at fractional pixels per frame, fast turns, disocclusions, thin rails/cables, fine text, shiny bevels, normal maps, masked foliage, glass/smoke, changing shadows, night scenes, lamp toggles and room transitions. Include camera cuts, scene swaps and rollback. Measure flicker, edge stability, ghost trails and convergence as well as still-image error: the temporal error and ColorVideoVDP on clips, and CGVQM once integrated.

Balanced should be the recommended new-project starting point once calibrated. Demonstrate it on an imported asset, a small interior and an exterior with no manual renderer tuning beyond scene scale and artistic content. Include user-overridden presets, native/browser differences and failed optional features in the tests.

## E8 Validation and release

### Backend matrix

| Environment | Required coverage |
| --- | --- |
| Linux hardware Vulkan | Full stock/custom rendering, performance, memory and capture comparisons. |
| Linux software Vulkan | Required functional graph, shader and image tests; no hardware throughput assertions. |
| Windows selected SDL_GPU backend | Required supported rendering features, resource lifetime and shader interface checks; make skips explicit. |
| D3D12 and Metal when supported by Kin's selected configuration | Enable the backend deliberately and record actual exercised features before claiming support. Compile-only success is insufficient. |
| WebGL2 | Supported raster graphs, independent material bindings, capability/fallback tests and browser pacing; required compute graphs report incompatibility. |
| SDL_Renderer and CPU-only sessions | Existing 2D behaviour, scene simulation, asset diagnostics and deterministic state tests. |

Run native tests under the real selected backend and require GPU execution for relevant CI jobs. A missing device is a reported skip or infrastructure failure, not evidence of image correctness. Add sanitizer/validation runs where they can expose lifetime, concurrency and resource hazards.

### Compatibility and documentation

- Preserve existing immediate 2D ordering around 3D views and `View3D` output ownership. Ordinary games should not have to construct a graph.
- Provide migrations for material emission, samplers/UVs, tangent streams, shader interfaces, cooked versions and preset selection.
- Update the public rendering guide, asset profile, preview/cooking workflow and examples when each capability lands. Keep proposals out of current API documentation until implemented.
- Package cooked assets and required shader variants with desktop/browser exports. Record importer, material interface, graph recipe and preset versions in reports.
- Document remaining approximations: object-level transparency sorting, chosen GI model, deformation bounds and the scope of slow-light simulation.

### Final acceptance checklist

- [x] F1 through F6 have implementations and recorded native regression coverage; see the E1 status table.
- [ ] F1 through F6 meet every acceptance criterion with complete native/browser policies and linked evidence; see [E1 acceptance follow-up](#e1-acceptance-follow-up).
- [ ] Static and sparse-edit workloads show the intended reduction in scans and updates without hiding raw writes.
- [ ] Stock and custom pipelines share resources/operations and stable frames reuse compiled plans.
- [ ] ASCII, custom shadows/deformation and a bounded slow-light example use public interfaces.
- [ ] Source and cooked imports agree, and failed loads/reloads retain valid active content.
- [ ] Custom stock-lit materials receive the supported stock lighting features.
- [ ] Memory totals distinguish live, idle, in-flight and estimated bytes; stress runs reach a plateau.
- [ ] Budget exhaustion keeps complete geometry and reports effective choices without a synchronous frame wait.
- [ ] Quality presets pass still, moving, dark-scene, memory and performance checks on the declared target tiers.
- [ ] Required backend tests actually execute, and migration/packaging workflows are complete.

## Additional Vulkan features and hardware ray tracing

Status: proposed, 11 November 2026. This track does not change the E0–E8 acceptance gates or claim new runtime
support. Start with a bounded feasibility investigation; schedule implementation after its backend decision.

### Current integration boundary

Kin already selects Vulkan through SPIR-V in `engine/src/renderer/gpu/gpu_device.cpp`, but records commands and
owns resources through SDL_GPU. `cmake/dependencies.cmake` pins SDL 3.4.10. This is not a native Vulkan renderer
that can acquire ray tracing merely by compiling a different shader. `ComputeBindings` has no acceleration-structure
binding, and ordinary mesh buffers have not been established as suitable acceleration-structure build inputs.

SDL exposes [Vulkan device creation options](https://wiki.libsdl.org/SDL3/SDL_GPUVulkanOptions), including feature
chains and extension lists. Enabling device features alone does not provide acceleration-structure allocation,
descriptors, native command recording or synchronization with SDL's resource cycling. SDL's
[GPU documentation](https://wiki.libsdl.org/SDL3/CategoryGPU) currently places ray tracing and mesh shaders outside
its near-term public feature set. Verify the pinned headers/source during the investigation; current web documentation
does not establish the exact interoperability available in Kin's dependency version.

Reuse the existing `RendererCapabilities3D`/`Backend3D` seam, mesh revisions and retirement rules, memory ledger,
prepared scene data, graph compiler, geometry/surface operations and image fixtures. `tools/outline3d` is the closest
depth/normal consumer; `tools/surface3d` demonstrates explicit lighting and composition. These are starting points,
not evidence that either currently accepts ray-traced visibility. Keep Vulkan handles inside the implementation.

### Feature priorities

Treat each feature as a separate measured proposal rather than a Vulkan version upgrade bundle.

| Candidate | Problem to solve | Proposed order and admission gate |
| --- | --- | --- |
| Native timing and debug instrumentation | Separate acceleration-structure builds, tracing and filtering from CPU recording and fence-based whole-frame estimates. | Establish the measurements needed by the first prototype; use existing tools where sufficient. |
| Hardware ray queries | Visibility against off-screen triangle geometry for shadows, then potentially GI. | First visual experiment after native integration is proven. |
| Descriptor indexing / bindless materials | Reduce material binding overhead when measured scene diversity makes it significant. | Independent benchmark; not a prerequisite for an opaque shadow query. |
| Subgroup operations | Reduce a demonstrated compute bottleneck in culling or lighting. | Per-kernel comparison with a portable reference and supported subgroup sizes. |
| Mesh/task shaders | Replace costly geometry submission or cluster processing where measurements justify it. | Later; compare with existing indexed/indirect cluster paths and preserve complete geometry. |
| Variable rate shading | Reduce shading cost in an appropriate visual mode. | Later; establish quality limits for fine detail, cutouts and UI. |
| Ray-tracing pipelines | Support workloads that benefit from separate ray generation/hit/miss stages. | Reconsider after ray-query results; shader binding tables and new shader stages are additional work. |

No candidate should become a new minimum device requirement for ordinary Kin rendering. Report supported, enabled
and effective features separately, including why a requested optional feature fell back. A graph requiring a missing
feature must fail admission before recording, following the existing graph contract.

### V0: decide native access before changing rendering contracts

Compare three concrete routes: supported SDL interoperation, a narrowly maintained SDL extension, and a separate
native Vulkan backend behind Kin's existing seam. Prefer supported interoperation only if it covers the actual
ownership and synchronization requirements. A source patch is a maintenance commitment: Kin already has a guarded
compute-sampler barrier patch in `cmake/kin_sdl_gpu.cmake`, which is not a general native command interface.
Do not grow that patch into an implicit renderer fork or build a second backend before evaluating the cost.

The investigation must demonstrate:

- Device feature/extension negotiation, complete dependencies and limits, and safe baseline-device fallback when
  optional initialization fails. Start by evaluating Vulkan 1.2 plus the required extensions; do not require 1.4
  without a feature that needs it. Probe feature bits, not GPU names or Vulkan version alone.
- Legal access to the selected device, queue, command recording and required buffers/images; explicit ownership of
  memory, descriptors and native object destruction. Do not cast opaque SDL objects or rely on undocumented layouts.
- GPU-produced output consumed by an ordinary Kin pass, with explicit image layout/access transitions, queue ordering,
  resource-cycle handling and fence-based retirement. A second device or CPU readback is not the intended frame path.
- A tiny triangle acceleration structure and ray-query output, plus repeated execution, resize and teardown under
  core and synchronization validation with shader-access analysis enabled. Account for all added allocations.

Completion: record the working route, required dependency changes, limitations, measured submission/copy overhead
and estimated maintenance scope. If none of the routes is acceptable, retain the investigation result and defer RT.
Keep any disposable proof inside an existing suitable tool/test target; add an executable only if isolation requires it.

#### V0 investigation results — 11 November 2026

The initial source audit and device-negotiation probes are complete. **Unmodified SDL 3.4.10 has no supported route
for this integration.** A Kin-owned SDL bridge is the recommended next experiment; it has not yet been implemented
or proven. V0's triangle traversal, SDL-consumed output, synchronization and lifetime acceptance gates remain open.
Do not start V1 or claim RT capability from the device-negotiation result.

Examined Kin `f3e66e1d92498e28a3823286f9bffc0bc8a3103d` with existing local edits, and the clean SDL
`release-3.4.10` checkout at `8e37db5e797b6167f3a00d697d816a684bd259c7`. Findings refer to that pinned source:

| Requirement | Evidence and consequence |
| --- | --- |
| Enable RT feature bits | `VULKAN_INTERNAL_TryAddDeviceFeatures_Vulkan_11` and `_Vulkan_12_Or_Later` accept a fixed set of core feature structures. Ray-query and acceleration-structure structs fall through without being copied. Device creation reconstructs a core-only chain. Passing the RT chain through `SDL_GPUVulkanOptions` therefore does not enable it. |
| Enable RT device extensions | Additional device extensions are checked by device selection, but `GetDeviceExtensionCount`, `CreateDeviceExtensionArray` and `VULKAN_INTERNAL_CreateLogicalDevice` do not append them to `vkCreateDevice`. Instance-extension forwarding is separate and does not repair this omission. |
| Access native objects | `SDL_gpu.h` provides opaque device/resource/command handles. Device properties expose identifying strings, with no native Vulkan handles. `SDL_render.h` has Vulkan properties for the separate SDL_Renderer API; they do not apply to SDL_GPU or Kin's GPU resources. |
| Reuse mesh build inputs | `VULKAN_INTERNAL_CreateBuffer` does not set acceleration-structure build-input or shader-device-address usage. The allocator has no `VkMemoryAllocateFlagsInfo` device-address path. Existing SDL mesh allocations cannot simply become addressable RT inputs. |
| Resolve and retain resources | Buffer/texture containers can change their active backing through cycling and defragmentation. `VULKAN_INTERNAL_TrackBuffer`/`TrackTexture` retain the actual backing per command buffer. A cached native image/buffer handle would bypass these rules. |
| Record and synchronize | SDL owns the native command buffer, compute descriptor/pipeline state, resource usage transitions, queue submission lock and retirement fences. Native queue access alone would leave ordering, barriers and lifetimes unresolved. |

Source references: pinned [feature filtering and option processing](https://github.com/libsdl-org/SDL/blob/release-3.4.10/src/gpu/vulkan/SDL_gpu_vulkan.c#L11763),
[extension builders](https://github.com/libsdl-org/SDL/blob/release-3.4.10/src/gpu/vulkan/SDL_gpu_vulkan.c#L11275),
[device creation](https://github.com/libsdl-org/SDL/blob/release-3.4.10/src/gpu/vulkan/SDL_gpu_vulkan.c#L12540),
[buffer creation](https://github.com/libsdl-org/SDL/blob/release-3.4.10/src/gpu/vulkan/SDL_gpu_vulkan.c#L4204),
[cycling](https://github.com/libsdl-org/SDL/blob/release-3.4.10/src/gpu/vulkan/SDL_gpu_vulkan.c#L5960) and
[compute pass resource preparation](https://github.com/libsdl-org/SDL/blob/release-3.4.10/src/gpu/vulkan/SDL_gpu_vulkan.c#L8267).

The executable probe compiled the actual extracted SDL feature-filter and extension-builder functions, without
modifying the dependency checkout. Both RT feature structures were rejected; a `VkPhysicalDeviceVulkan12Features`
request successfully copied `bufferDeviceAddress`. The extension builder emits only its fixed recognized set;
the omission of additional extension names from its caller was established by source inspection.

An independent native Vulkan probe enumerated only `llvmpipe (LLVM 21.1.8, 256 bits)`, Vulkan 1.4.335. It reports
buffer-device-address, acceleration-structure and ray-query features. Both baseline device creation and RT-enabled
device creation succeeded. For the Vulkan 1.2 prototype baseline, request `bufferDeviceAddress`,
`accelerationStructure` and `rayQuery`, plus the device extensions `VK_KHR_acceleration_structure`,
`VK_KHR_ray_query` and `VK_KHR_deferred_host_operations`. Core 1.2 satisfies the promoted extension dependencies;
this does not require enabling arbitrary bindless-material features. See the Khronos
[acceleration-structure dependencies](https://docs.vulkan.org/refpages/latest/refpages/source/VK_KHR_acceleration_structure.html)
and [ray-query dependencies](https://docs.vulkan.org/refpages/latest/refpages/source/VK_KHR_ray_query.html).

This is software device negotiation only: no triangles were built/traced, no native result was consumed by SDL,
and no hardware speed or submission/copy overhead was measured. The Khronos validation layer is absent from this
environment's installed layer inventory, so this run provides no core/synchronization validation evidence.
Local evidence is retained in `out/runs/vulkan-native-access-20261111/`: `probe.cpp`, `probe.json`, `probe.stderr`,
`source_identity.json` and `summary.json`. The summary records source hashes, compiler, commits, driver identifiers
and loader overrides. The probe binary is in the existing `build/` tree; no build was configured or dependency changed.

Reproduce the bounded probe with the retained source and pinned SDL headers:

```sh
c++ -std=c++17 -O0 -I build/_deps/sdl3-src/src/video/khronos \
  out/runs/vulkan-native-access-20261111/probe.cpp -ldl -o build/vulkan_native_access_probe
build/vulkan_native_access_probe
```

The route comparison is now concrete:

| Route | Decision |
| --- | --- |
| Public SDL_GPU interoperation on the current pin | Rejected for V0: missing feature forwarding and native command/resource access. |
| Kin-owned SDL bridge | Investigate next. It preserves the existing renderer and allows same-device, same-command-buffer work, but requires an explicit maintained extension and dependency upgrade review. |
| Separate native Vulkan backend | Retain as the alternative if the bridge grows too broad. It would require device/swapchain/resource/pipeline/descriptor/upload/retirement services and parity with Kin's 2D composition and 3D callers; this investigation does not justify that migration yet. |

The smallest bridge proof should own native BLAS/TLAS, build-input buffers, scratch and descriptors separately from
SDL's allocator. Initially duplicating a tiny mesh avoids changing every SDL buffer allocation. Reassess GPU-only
copies or shared addressable mesh storage after measuring the cost. The bridge itself must:

1. Correct extra-extension forwarding and explicitly query/enable the RT feature chain, with baseline initialization
   preserved when optional negotiation fails. Verify the selected device's support before publishing capability.
2. Supply a version-checked internal device context and native recording callback between SDL passes. Keep private
   SDL structures inside the patched translation unit and Vulkan objects inside Kin's GPU implementation. Do not add
   a public game-facing native-handle API. Handle direct SDL calls and the optional SDL dynamic API deliberately.
3. Resolve declared SDL inputs/outputs at recording time; prepare usage transitions, pin the actual cycled backings,
   and restore SDL's expected usage and pipeline/descriptor state. Initially support only the texture shapes/formats
   needed by the proof. Native work records into SDL's command buffer and SDL remains the sole queue submitter.
4. Retain native resources/descriptors and build scratch through submission completion, including canceled/failed
   recording and renderer teardown. Use bounded ownership tied to real SDL submission fences; do not assume frame
   count alone proves completion. Include native allocations in Kin's ledger.
5. Build one triangle, query hit/miss into an SDL storage texture, then sample it in an ordinary Kin pass without CPU
   readback in the frame path. Check repeat, resize, cycling, resource release with work in flight, and optional-feature
   fallback under core and shader-access synchronization validation. Test readback is acceptable for verifying pixels.

Keep the bridge source transformation isolated from the existing sampler-barrier fix, with explicit source identity
guards. Its maintenance scope spans negotiation, command/resource access and lifetime/state integration; it is not
a one-line extension toggle. Stop and reconsider the native backend if the proof requires pervasive changes to SDL's
allocator, descriptor system or normal draw paths. Until this proof passes, the selected route remains provisional.

#### V0 bridge proof — experimental branch

`exp/vulkan-native-access` now contains an opt-in implementation and isolated executable under
[`experimental/vulkan_native_access`](../experimental/vulkan_native_access/README.md). The bridge forwards the
required device extensions, queries/enables RT features and records native compute work into SDL's command buffer.
It uses SDL's current-backing resolution, cycling, resource tracking and usage transitions for one RGBA8 output.
The proof owns addressable triangle/instance buffers, BLAS/TLAS, build scratch and immutable per-record descriptors.
Real SDL submission fences retain native owners; their buffer allocation sizes participate in Kin's memory ledger.

On 11 November 2026, the proof passed analytic hit/miss pixel checks after Kin's stock 2D geometry batch sampled the
ray-query output. Eight frames cover four resize/image checks, with cancellation, partial-record failure, allocation
budget refusal, output/pass admission and unavailable-feature fallback checks. Hardware was an NVIDIA GeForce RTX
4080 Laptop GPU, driver 580.178.04. The earlier restricted probe exposed only software Vulkan; these native runs
used the host GPU through a virtual X11 display.

Both `KIN_ENABLE_SDL_DYNAMIC_API=ON` and `OFF` builds passed hardware core validation, hardware synchronization
validation and llvmpipe synchronization validation with Khronos layer 1.4.341.0. Shader-access analysis was explicitly
enabled for synchronization runs, and loader logs confirmed layer insertion. No validation errors or synchronization
hazards were reported. Runtime SDL library replacement is rejected before private-ABI access. The existing renderer
suite and renderer startup-policy checks passed in the focused native configuration; this is not full 3D or platform
matrix validation. The source upgrade guard also rejected an altered dependency without modifying generated output.

The static owner's native buffer allocations total 9,472 bytes on this GPU and 83,000 bytes on llvmpipe. These sizes
include native buffer memory requirements, not driver pipeline/descriptor allocations or total physical residency.
The proof demonstrates GPU-only tracing-to-raster composition; CPU readback is used only for validation. Its reported
elapsed time includes test setup/readback and is not a GPU throughput or submission-overhead measurement.

Evidence is retained under `out/runs/vulkan-native-access/` in the experimental worktree. The README documents the
commands, dependency guard, format limits and ownership rules. The shared SDL source checkout remains unchanged.
This makes the small bridge viable for further investigation; production native lifetime integration, declared
native texture inputs, scene/material coverage, cross-vendor hardware checks and isolated overhead measurements
remain open. V1 scene shadows are not implemented by this proof.

#### Native ownership and sampled-input follow-up

The experimental backend now registers native payloads through `GpuDevice::own_native` and records them through
`GpuFrame::record_native`. Frames retain owners before callbacks; submissions move them into a bounded device queue
with independent SDL fence references. Cancellation releases owners only after command cancellation. Device teardown
closes registered resources before destroying Vulkan, even if a caller retains an ownership token. The internal token
solves the concrete problem of native resources surviving frame submission or a caller surviving the renderer.

Bridge ABI 2 accepts matching single-sample, single-level D32F depth and signed RG16F octahedral world normals as
sampled inputs to its RGBA8 output. Device ownership, formats, extents, missing inputs and output feedback are checked
before the callback. SDL pins the actual current texture backings. The proof releases all three texture wrappers
before submission, changes background depth and signed normals between images, and checks the resulting raster-sampled
query output. These are controlled raster-clear fixtures, not a full scene-geometry or camera-unprojection test.

Native passes must precede swapchain acquisition so callback failure can leave the frame cancelable. A failed callback
poisons the frame and prevents submission/acquisition; admission failure leaves it usable. A failed fence-producing
submission retains uncertain resources until teardown, following SDL's consumed-command-buffer contract. Actual device
loss and failed fence allocation have not been injected. Limits are 64 owners per frame, 128 live owners per device
and eight pending native submissions; pressure waits for completion. Tokens and cleanup are renderer-thread operations.

Focused evidence is retained in `out/runs/vulkan-native-inputs-20261111/` in the experimental worktree. Hardware and
software core/synchronization coverage, the existing renderer suite, startup policy, and experiment-disabled source
checks are recorded there. Scene BLAS/TLAS caching, geometry/material coverage, graph/stock shadow integration,
cross-vendor hardware validation and isolated overhead measurements remain later work.

#### Static scene BLAS/TLAS follow-up

The experimental branch now has an internal `NativeRayScene` cache using the existing mesh level-zero triangle
soup. It supports static stock opaque casters, exact scene/retained instance rows, nonuniform and mirrored transforms,
and one-/two-sided materials. It scans submissions independently of camera, cluster and group culling. Unsupported
caster kinds fail preparation explicitly; failed preparation cannot trace the previous scene.

Each mesh backend/revision reuses one BLAS. Unchanged instance bytes reuse a TLAS; changes allocate a fresh snapshot,
while fences retain old snapshots and mesh owners. Successful submission publishes build state, so cancellation retries
missing builds safely. Default limits are 64 meshes, 1,024 instances and 32 MiB for cached plus in-flight native buffers.
Per-dispatch descriptors retire with their submission. This implements TLAS rebuilds, not in-place refits.

The guarded SDL patch tracks pass/submission state without debug mode and repairs a canceled fresh backing's initial
layout before reuse. The 3D proof covers indexed/soup meshes, 36 stable camera-motion frames without new builds,
instance mutation, queued snapshots, replacement/removal, facing, cancellation/retry and budget/refusal cases.
The depth/normal inputs remain raster-clear fixtures: camera-correct receivers and selected directional-light
visibility/composition are the next V1 work. See the [experiment's limits and checks](../experimental/vulkan_native_access/README.md).
Both SDL API modes passed hardware core/synchronization and llvmpipe synchronization validation, plus the focused
renderer, startup-policy, 3D direct-cache and attachment-graph suites. Evidence is under
`out/runs/vulkan-native-scene-20261111/` in the experimental worktree.

#### Camera-correct directional visibility follow-up

The experimental proof now records actual standalone raster depth/normals, ray-query sun visibility, linear surface
shading and output conversion through a compiled resource graph. It unprojects top-left pixel centres with the exact
inverse unjittered camera matrix, preserving reverse-Z depth and the homogeneous divide. Per-dispatch push constants
retain camera/light/distance/offset values independently of later edits. Rays have an explicit world-distance bound,
normal-origin offset and minimum distance; background pixels are visible.

The existing custom-material `KIN_DIRECT_LIGHT` callback replaces only the selected sun's visibility, respecting
`receives_shadow`. Its stock BRDF, fill/local light terms, ambient/IBL and emission remain separate. An independent
CPU camera-ray/plane oracle checks rasterized receivers and a raster-culled off-camera caster across perspective,
orthographic, cropped and moved cameras, world transforms, resize and light/distance edits. The proof also checks
parameter admission/retry, self-intersection and stable AS reuse. There is no readback between graph stages.
Both SDL API modes passed hardware core/synchronization and llvmpipe synchronization validation without reported
errors/hazards, plus seven focused existing checks. Two foreign-device cases passed separately on llvmpipe.

This is an internal single-light opaque/static hard-shadow proof. Stock-renderer RT selection/fallback, transparent or
jittered receivers, broader caster support, cross-vendor hardware coverage and whole-frame 720p/1440p performance and
quality signoff remain open before V1 acceptance. Details and retained local validation evidence are in the
[experiment README](../experimental/vulkan_native_access/README.md) and `out/runs/vulkan-native-shadow-20261111/`.

#### Stock selection and whole-frame cost follow-up

The experimental build now exposes explicit native device creation and `Lights3D::ray_query_shadow` selection.
Supported stock frames reuse view-owned BLAS/TLAS caches, skip the raster sun map/contact march, share the ordinary
geometry prepass with AO and feed the existing screen-space sun visibility binding. Unsupported geometry/receivers,
settings, budgets and unavailable features select raster before fitting/culling; debug stats retain the reason.
Late native/receiver recording failures fail the render. No public graph/material interface is added.

The stock fixture checks sun-only composition, receive-shadow flags, camera reuse, resize, AO, empty scenes and
unsubmitted builds, and compares known fallback cases byte-for-byte with explicit raster output. The existing proof
executable also measures first-render and warmed CPU-plus-GPU completion latency at 720p/1440p for 400 retained cubes
and a floor, against cached and uncached raster maps. Frames are serialized with `wait_idle()`, with no timed readback;
this is neither GPU timestamps nor pipelined throughput. See the [protocol and evidence](../experimental/vulkan_native_access/README.md#whole-frame-measurement)
and `out/runs/vulkan-stock-shadow-20261111/`. On the RTX 4080 Laptop GPU, two warmed runs measured RT median
completion latency of 0.302–0.341 ms at 720p and 0.943–0.950 ms at 1440p; cached raster measured 0.205–0.206 ms and
0.568–0.577 ms respectively. RT held at two BLAS/one TLAS builds and 206,720 native buffer bytes. This fixture shows
no RT performance win. Both SDL modes passed hardware core/synchronization and software synchronization validation,
and eight focused existing checks. Broader caster/receiver coverage, cross-vendor hardware and quality/performance
acceptance remain open; a synthetic hard-shadow timing comparison alone does not close V1.

#### Blockfield real-game follow-up

The actual Blockfield flight/edit/streaming route now has a controlled `--shadow-mode raster|rt` profile. Both modes
use the same PBR sun/sky, one sample, no fog/TAA/local lights, distance three and optional native device features.
RT fails on fallback. The existing scene runtime forwards a guarded device opt-in before mesh creation, including
server startup. Two alternating repeats at 720p/1440p compare 900 measured frames after 180 warm-up frames.

All eight runs matched world, edits, streaming, camera and main visibility. Each RT run stayed active for 1,080
frames, with 29 edits, 56 evictions, 149 BLAS and 156 TLAS builds; 792 camera-only reuse checks passed. Native peak
buffer usage stayed at or below 5.57 MiB. Input smoke tests and bounded game core/synchronization validation passed.
RT's 1440p median interval improved, but means and tails worsened at both resolutions: p95 was 3.63–3.73 ms versus
1.96–2.03 ms at 720p and 4.07–4.14 ms versus 1.90–2.02 ms at 1440p. CPU submission spikes coincide with source/AS
replacement, making native allocation/scratch/snapshot reuse the next investigation. These are actual game frame
intervals, not GPU timestamps or the serialized stock microbenchmark protocol. See the
[real-case method, results and captures](../experimental/vulkan_native_access/README.md#blockfield-real-game-case)
and `out/runs/vulkan-blockfield-20261111/`. Broader feature/quality acceptance remains open.

The fixed-pool follow-up now reserves 32 MiB in two native allocations and reuses fence-retired AS/descriptor slots.
All eight new RT routes (including profiled repeats) had zero native memory allocation/free calls and zero new AS
or descriptor objects in their 900-frame measured windows, with edits/streaming still active. Hardware/software
synchronization validation and unchanged-world pixel checks passed. The memory reservation replaces the previous
5.57 MiB peak; capacity growth in other workloads is counted separately. See the
[fixed-pool evidence and scope](../experimental/vulkan_native_access/README.md#fixed-pool-follow-up).

Opt-in native timestamps now attribute GPU intervals to their source renders using a fixed query pool and the
existing fence/cancellation owners, with no per-frame idle/query wait. Eight timed paired routes returned 897/900
measured source frames each (three unobserved after the final poll), with build attribution and zero allocation churn intact.
At 1440p the RT prepass median was .086–.094 ms, ray dispatch .318–.335 ms, combined AS work on rebuild frames
.462–.463 ms, and main terrain/sky shading 1.982–2.044 ms. Main shading dominates overall; AS builds remain the
rebuild-frame spike. A terrain BLAS fast-build/fast-trace A/B is the next RT experiment. These GPU boundary intervals
include scheduling/barriers and can perturb overlap; untimed controls and all timing limits are in the
[source-attributed results](../experimental/vulkan_native_access/README.md#source-attributed-gpu-timestamps).

The BLAS preference A/B is complete: four alternating trace/build pairs at each resolution preserved world/pixels,
source build attribution and zero warmed allocations. Fast-build reduced median BLAS construction time by 11–21%,
but increased median ray time in every pair (8–11% at 720p, 2–13% at 1440p). Combined build+ray mean cost was higher
in three of four pairs at each resolution, with substantial scheduling/clock noise. Fast-trace remains the default;
the build preference is opt-in for further workloads. See the
[policy comparison and limits](../experimental/vulkan_native_access/README.md#blas-build-preference-comparison).

### V1: a bounded ray-query shadow experiment

Start with static opaque triangle meshes and one directional light. Build one bottom-level acceleration structure
(BLAS) per reusable mesh and a top-level structure (TLAS) for scene instances. Reuse stable mesh/instance identity and
revisions; camera motion alone must not rebuild static mesh structures. Transform edits update or rebuild the TLAS
according to Vulkan's update constraints. Geometry replacement/removal invalidates structures and retires them only
after pending consumers finish. Do not assume current pooled SDL mesh buffers have the required usage/address flags;
measure additional build-input copies if native sharing is unavailable.

Use hardware ray queries in a compute pass to produce directional-light visibility from the existing standalone
depth/world-normal contract. Unlike a full ray-tracing pipeline, this needs no shader binding table or new raygen/hit
shader stages. The Vulkan feature set includes `VK_KHR_acceleration_structure`, `VK_KHR_ray_query`, buffer device
addresses and their version-dependent dependencies; resolve the full list during V0. See the
[Khronos ray tracing guide](https://docs.vulkan.org/guide/latest/extensions/ray_tracing.html).

First export the visibility image through a custom graph for inspection. Then add the smallest explicit surface
input needed to replace the selected light's shadow-map visibility. Apply it to that light's direct illumination;
multiplying final scene colour would also darken ambient, emission and unrelated lights. Keep the stock renderer as
the comparison path. One ray per receiver toward a point-like directional light gives a deterministic hard-shadow
baseline before soft-light sampling, temporal accumulation or denoising.

Visibility must include relevant off-camera casters, independent of raster camera culling and cluster cuts. Define
the supported scene coverage and a bounded RT distance. Unsupported skinned, cutout, displaced or transparent casters
must cause an explicit fallback or prototype refusal; never silently drop them. Handle background depth, mirrored and
nonuniform transforms, winding/two-sided policy, ray origin offsets and self-intersection consistently.

Keep capability names and new public types provisional until V0 succeeds. Initially backend-owned acceleration
structures can use graph dependency tokens with real barriers in their recorder; do not pretend a token allocates
or synchronizes native memory. Introduce typed graph resources/accesses when multiple public operations need to
exchange acceleration structures. Declare the visibility image as an ordinary graph resource.

Completion: correct visibility and direct-light composition, unchanged supported raster fallback, no steady-state
BLAS builds for an unchanged scene, bounded allocations, no validation errors, and recorded whole-frame cost at 720p
and 1440p. Demonstrate a useful off-screen visibility case; no performance improvement is assumed in advance.

### V2 and later: broaden only after measuring V1

Add alpha-tested material coverage and two-sided semantics before claiming foliage support. Handle deformed/skinned
geometry with explicit posed build inputs and measured BLAS update/rebuild costs. Static BLAS compaction, scratch
reuse and bounded scheduling can then address measured memory/build pressure. Reuse an RT scene between views, but
retain per-view visibility images and temporal histories.

Choose the next effect from evidence: local/soft shadows, AO, probe-GI visibility or reflections. Probe visibility
could replace distance-field traversal while retaining the existing irradiance representation; it would not by
itself solve radiance injection or GI convergence. Reflections additionally need hit-material evaluation and a
defined lighting model. Noisy effects need motion-aware history rejection, filtering and disocclusion tests before
becoming quality presets. A full path tracer remains a separate proposal.

### Validation and budgeting

Extend existing renderer suites for capability/fallback behavior and deterministic triangle visibility. Native
required-RT jobs must execute on a device reporting the required features; software Vulkan only proves baseline
fallback unless it actually exposes and executes them. Record GPU, driver, enabled features, commit, shaders and
content. Add a second hardware vendor before describing support as cross-vendor validated.

Exercise off-screen casters, instance motion/removal, mesh replacement, resize, multiple views and destruction with
work in flight. Test budget exhaustion: keep the complete raster shadow path or refuse a required custom operation
before recording rather than render an incomplete caster set. Compare deterministic hard-shadow images separately
from stochastic quality tests; use existing reference images and moving clips for later noisy effects.

Report BLAS/TLAS/build-input/scratch/filter-history bytes, retained and in-flight peaks, build/update counts, rays,
fallback counts, CPU recording time, GPU pass time and total frame p50/p95/p99. Set the target GPU tier, millisecond
budget and memory cap before promoting the experiment. Keep captures under `out/runs/<task>/`. This planning change
requires document/link checks only; it does not require a new build or GPU run.

## Optional adaptive voxel GI experiment

Status: proposed, separate from the clipmap continuity fixes. Keep the current dense clipmap backend as the default
and the comparison baseline until an alternative passes the same quality, movement and lifetime checks.

Kin already increases voxel size with distance through clipmaps. The additional experiment is spatial adaptivity:
allocate fine cells near relevant surfaces and detail, keep empty or demonstrably simple regions coarse, and retain
a coarse representation farther away. Aim for world-stable coarse coverage over the known scene area, with fine
camera-local refinement, so distant occluders do not disappear at a moving camera box. Keep a bounded memory budget
and a smooth fallback when that budget cannot cover the requested area. Retain the regular irradiance-probe grids first; adaptive geometry storage
and adaptive probe placement are separate changes and need separate measurements.

1. **Measure the opportunity.** Record resident/occupied 8-cubed bricks, geometry and radiance bytes, probe bytes,
   traversal steps, update work, CPU submission time and GPU time separately. Compare Sponza, Bistro, Yard and a
   small emissive interior at 720p and 1440p, including moving cameras, teleports and geometry changes. Dense outdoor
   foliage and almost-empty scenes should both be represented. Do not infer whole-renderer memory savings from GI
   occupancy alone.
2. **Sparse storage before adaptive resolution.** Prototype a bounded brick pool and page table using the existing
   8-cubed dirty-work granularity, preserving current cell sizes and probe/ray budgets. Build coarse occupancy for
   empty-space skipping. This isolates the cost/benefit of sparsity from the error introduced by merging geometry.
   Compare a shallow hierarchy/page table against a compact linear octree; GPU traversal divergence, indirections,
   texture filtering and rebuild cost can outweigh saved voxel work.
3. **Adaptive leaves.** Refine using distance/ray footprint plus conservative geometry/visibility error and material
   or emission variation. A large flat wall can be crucial to occlusion; low triangle count or low colour variation
   alone is not a merge rule. Preserve thin occluders, openings, foliage coverage, two-sided surfaces and small bright
   emitters. Coarser lighting stores must preserve energy and directional information rather than dropping detail
   that changes a bounce. Keep larger nearby cells only where the error bound permits it.
4. **Stable updates.** Use separate split/merge thresholds, minimum residence time, bounded upload/update work,
   world-stable identities and a coarse fallback while children are prepared. Blend radiance across resolution
   changes, but keep visibility conservative; blending away a wall is a light leak. Cache imported static geometry
   separately from moving/skinned objects and test invalidation for edits, removals and material/emission changes.
5. **Optional backend and acceptance.** Select explicitly through an experimental option/prototype harness. Report
   fixed-memory quality and fixed-quality speed comparisons against dense clipmaps, including p95/p99 frame times,
   startup/convergence, allocated and peak bytes, overflow/fallback counts and CPU/GPU work. Use both Cycles seeds
   for the reference noise floor and retain moving clips: an attractive still does not establish temporal quality.
   Test the largest supported scene against pool exhaustion and a dense worst case. Promote only after repeatable
   benefits without regressions in leaks, popping, memory bounds, validation or supported GPU backends.

Starting reference: [Laine and Karras, Efficient Sparse Voxel Octrees](https://research.nvidia.com/publication/2010-02_efficient-sparse-voxel-octrees).
This is an implementation candidate, not evidence that an octree will be faster than Kin's current distance-field
marching. Extending GI coverage and blending its edges remain necessary with either storage layout.

## References

Internal starting points are the [render graph](../engine/include/kin/renderer/render_graph.hpp), [3D backend](../engine/include/kin/render3d/backend3d.hpp), [scene frame](../engine/src/scene/scene_frame3d.cpp), [ECS rendering](../engine/src/ecs/render3d.cpp), [asset library](../engine/include/kin/render3d/assets3d.hpp), [material assets](../engine/include/kin/render3d/material_asset3d.hpp), [export profile](gltf_profile3d.md), [asset preview](asset_preview.md), [shipping workflow](shipping.md) and [profiling guide](profiling.md).

- [SDL GPU API](https://wiki.libsdl.org/SDL3/CategoryGPU) for the backend's command, shader and resource model.
- [Filament FrameGraph](https://github.com/google/filament/blob/main/filament/src/fg/FrameGraph.h) as a reference for declared resources, compilation and lifetimes.
- [Khronos glTF specification](https://registry.khronos.org/glTF/specs/2.0/glTF-2.0.html) for material, sampler, tangent and asset semantics.
- [MikkTSpace](https://github.com/mmikk/MikkTSpace) for a tangent basis shared with normal-map authoring tools.
- [Weighted Blended Order Independent Transparency](https://jcgt.org/published/0002/02/09/) for the optional approximate effects path.
- [OpenRelativity](https://github.com/MITGameLab/OpenRelativity) for the separation of scene motion, geometry processing and relativistic shading in a concrete implementation.
