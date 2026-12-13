# GI_FIXED: experimental ray-query GI audit and fix specification

Date: 2026-11-12. Branch: `exp/vulkan-native-access`.

Implementation reviewed: `a5853b6a` (triangle-hit probe gather) and `2757ccaa`
(larger ray-budget measurements), based on the native Vulkan experiment.

**Status update (2026-11-12): fix A and optimization B are implemented on
`fix/gi-native-lighting`, including the shared blending fix from
`fix/gi-backface-blending`. The unused GI sun-map follow-up is also implemented.**
Optional query/activity accounting (C) is also implemented. Bounded independent
quality/reference checks are recorded in section 6.6. Adaptive scheduling (D) is
implemented as an opt-in experiment (sections 5.3/6.7). Section 6.8 records the
subsequent timing follow-up: settled fixtures improve, changing workloads do not
clear a general nonregression gate, and thermal/clock variation affects controls.
Broad performance signoff and game-scene validation remain pending.
The GI branch is now rebased onto `perf/render3d-cpu-parity` at `53a07924`;
section 6.9 records the integration checks and timing rerun on that base.
It is subsequently rebased onto local `main` at `25cd849b` (2026-11-13);
section 6.11 records that integration. Earlier timing records retain their bases.
The arithmetic example and section 6 retain the pre-fix baseline evidence.

## 1. Purpose and conclusion

Kin can use hardware ray queries for diffuse global illumination while retaining
raster primary rendering and raster direct sun shadows. The current prototype
replaces the voxel ray gather inside the existing probe GI system. It is not a
full path tracer or a production material implementation.

The review found:

- The basic Vulkan query pattern and probe-lighting structure are appropriate.
- A confirmed shared probe-blending defect counts black back-face samples in
  the irradiance normalization. This can darken probes that remain valid.
- Native gathering retains voxel-lighting work whose radiance it does not read.
- Probe scheduling leaves opportunities to avoid unnecessary tracing and updates.
- The room and ray-count sweeps establish functionality and provisional costs,
  not a stable throughput or image-quality advantage over voxel GI.

The blending and unused voxel-lighting/sun-map fixes are implemented. Optional
query accounting now provides evidence for the next scheduling decisions.

This document supplements the [experimental implementation guide](experimental/vulkan_native_access/README.md#experimental-triangle-hit-probe-gi).
The [3D rendering guide](docs/rendering_3d.md#global-illumination) remains the
reference for the ordinary GI system.

## 2. Current implementation

### 2.1 Frame flow

The current sequence is:

1. Select native gathering if the device and submitted scene are supported,
   before planning the GI sun map for voxel-lighting consumers.
2. Update the voxel scene and its distance information.
3. Place, relocate or wake probes using the voxel distance field.
4. Light voxel surfaces, including previous-probe feedback, when voxel gathering
   or the Radiance debug view needs them.
5. Select the probe batch and generate its rotated spherical Fibonacci directions.
6. Gather radiance and hit distance using either voxel traversal or native queries.
7. Blend probe irradiance and distance moments; classify inside probes.
8. Resolve the probe lighting at half resolution and use it in the stock renderer.

Voxel geometry, distances, placement, probe update and resolve are retained in
native mode; voxel lighting and its sun map run for its Radiance debug view. Replacing
gathering does not remove the complete voxel GI pipeline or its allocated volumes.

### 2.2 Source ownership

| Responsibility | Existing source |
|---|---|
| Public probe settings and opt-in | [scene3d.hpp](engine/include/kin/render3d/scene3d.hpp) |
| Scene/probe scheduling, backend selection, pass recording | [gpu_gi3d.cpp](engine/src/renderer/gpu/gpu_gi3d.cpp) |
| Native triangle gathering and hit lighting | [probe.inc.glsl](experimental/vulkan_native_access/probe.inc.glsl) |
| Hit attributes, filtering and alpha coverage | [probe_material.inc.glsl](experimental/vulkan_native_access/probe_material.inc.glsl) |
| Voxel gathering baseline | [gi_probe_trace.comp.glsl](engine/shaders/gi_probe_trace.comp.glsl) |
| Probe placement | [gi_probe_place.comp.glsl](engine/shaders/gi_probe_place.comp.glsl) |
| Irradiance/moment blending and inside classification | [gi_probe_update.comp.glsl](engine/shaders/gi_probe_update.comp.glsl) |
| Probe lookup, filtering and visibility weighting | [kin_gi.inc.glsl](engine/shaders/kin_gi.inc.glsl) |
| Half-resolution resolve | [gi_resolve.comp.glsl](engine/shaders/gi_resolve.comp.glsl) |
| Native AS cache, material snapshots and dispatch | [gpu_native_ray_scene.cpp](engine/src/renderer/gpu/gpu_native_ray_scene.cpp) |
| Fixed native arenas and fence-retired slots | [gpu_native_ray_pool.hpp](engine/src/renderer/gpu/gpu_native_ray_pool.hpp) |
| SDL-private Vulkan access | [bridge.c](experimental/vulkan_native_access/bridge.c), [bridge.h](experimental/vulkan_native_access/bridge.h) |
| Numeric/native integration proof | [probe_proof.cpp](experimental/vulkan_native_access/probe_proof.cpp) |
| Asset-free room fixture | [probe_room.cpp](experimental/vulkan_native_access/probe_room.cpp) |
| Comparison runner and assertions | [run_probe_compare.py](experimental/vulkan_native_access/run_probe_compare.py) |

GI reuses the native sun implementation's AS cache/pool code. The per-view GI
state owns its own cache and pipeline; this is not one shared live AS cache for
every rendering effect.

### 2.3 Activation and fallback

Both `KIN_EXPERIMENTAL_3D` and `KIN_EXPERIMENTAL_VULKAN_ACCESS` must be enabled.
The renderer's device must also have been created with native ray-query support
requested and successfully enabled. A scene flag cannot enable device features
after device creation. The existing proof executable requests them itself.

For an otherwise configured, supported scene:

```cpp
scene.global_illumination.enabled = true;
scene.global_illumination.probes.enabled = true;
scene.global_illumination.emitters = GiEmitters3D::Probes;
scene.global_illumination.probes.native_ray_query = true;
scene.lights.fill.color = {0, 0, 0};
```

The scene still needs a valid GI area, cell size and volume configuration.
The native flag defaults off. The ordinary probe defaults are 128 rays,
2,048 probes per render and 0.97 hysteresis; the room overrides these settings.

Q6.2 accepts static stock opaque and alpha-tested meshes with white vertex
colours. It supports material colour, instance tint, base and emissive maps,
two-sided surfaces and rigid transforms. Materials must be lit and cast and
receive shadows. Blending, custom surfaces, skinning, morphing, dynamic meshes
and portal-conditional casters select voxel fallback. See the [map limits and
Bistro benchmark](experimental/vulkan_native_access/README.md#q62-textured-probe-hits).

Lighting is restricted to sun plus ambient/ground ambient, with probe-only
emitters. Local/fill lights, environment or sky maps, exact area-light mode,
particles and weather select voxel fallback. The current validator also rejects
an existing overlay object, even if it is empty; that conservative admission
restriction is broader than rejecting only visible overlay geometry.

`ray_gi_active` reports actual selection; `ray_gi_fallback` records a reason.
Changing gather backend invalidates probe history. Unsupported scenes follow the
ordinary voxel path. A native recording failure after admission fails the frame;
it does not attempt to replace partially recorded work with voxel work.

### 2.4 Ray and lighting contracts

Each scheduled ray writes a `vec4` into the existing ray buffer:

| Result | RGB | Distance component |
|---|---|---|
| Front-face hit | Emission plus diffuse direct and cached indirect lighting | Positive world-space hit distance |
| One-sided back-face hit | Black | Negative hit distance |
| Double-sided back hit | Shaded with the normal flipped | Positive distance |
| Miss | Ambient/ground-ambient hemisphere | `1e4` sentinel |
| Sleeping probe | Zero | Zero; the update workgroup also exits |

Primary queries find the closest accepted triangle, including backs for
classification. Opaque instances use hardware intersection directly. For a
masked instance the query tests base alpha times material and instance opacity
against the cutoff before accepting. A sun query can stop at the first accepted
blocker. Both queries use the same material sampler and coverage test.

The current hit-lighting equation, using Kin's units, is:

```text
hit radiance = emission
             + albedo * (sun colour * max(dot(normal, towardSun), 0)
                         * sun visibility
                         + previous probe lighting * feedback * probe intensity)
```

Sun visibility respects shadow strength. Geometric face normals control facing
and the secondary ray offset. Mapped hits shade with barycentrically interpolated
vertex normals, transformed with the inverse transpose and oriented to the face.
Plain hits retain face normals. Like voxel GI, bounce uses diffuse base colour
even for metals. Normal, occlusion and metallic-roughness maps still affect the
raster surface.

**Do not introduce an extra division by pi as a supposed fix.** Kin light colours
and stored probe lighting use irradiance divided by pi. The probe update's
cosine-weighted radiance mean and subsequent multiplication by diffuse albedo
are consistent with that convention. See [Kin's material unit contract](engine/shaders/kin_material.inc.glsl)
and compare the different storage/lookup factors in the [RTXGI math guide](https://github.com/NVIDIAGameWorks/RTXGI-DDGI/blob/main/docs/Math.md).

### 2.5 Native ownership and memory

Bridge ABI 6 takes two SDL storage buffers, three sampled single-level 3D
atlases (probe data and irradiance in RGBA16F, moments in RG16F), and up to 128
2D map and sampler pairs. It resolves the active SDL backings at recording,
tracks textures and samplers through submission or cancellation and keeps native
handles local to the callback. Adaptive state uses the buffer preservation
introduced in ABI 5.

The stock GI path allows 2,048 meshes and 2,048 instances per view. Direct
users of the lower-level cache default to 64 and 1,024. The default 32 MiB
arena uses two native buffer allocations. Set
`scene.global_illumination.probes.max_native_bytes` for larger scenes.
Above 32 MiB, [Q6.3](experimental/vulkan_native_access/README.md#q63-scene-preparation-and-memory)
treats the setting as a ceiling. The initial allocation depends on unique
geometry, mapped hit attributes and driver-reported build sizes. A later scene
that outgrows this cache can trigger voxel fallback and a fresh allocation.
Nine fence-retired ranges hold immutable parameter and material snapshots.
Each shader variant allocates 64 descriptor sets on first use.

Static geometry reuses BLASes. Instance changes can rebuild the TLAS; emission
changes update material data without rebuilding either AS. The room produced
one BLAS build and two total TLAS builds: initial and moved occluder.

Zero warmed native allocation growth does not mean zero CPU allocation, zero SDL
backing allocation, or 32 MiB total GI memory. Existing CPU vectors, voxel/probe
textures, ray buffers and driver pipeline/descriptor storage remain additional.

## 3. Guide and example comparison

The closest reference is [RTXGI's probe tracing example](https://github.com/NVIDIAGameWorks/RTXGI-DDGI/blob/main/samples/test-harness/shaders/ddgi/ProbeTraceRGS.hlsl):
our gather has the same overall roles of ray-result collection, hit lighting and
recursive probe feedback. Its separation from probe update/resolve is appropriate.

[Khronos documents compute-stage ray queries](https://docs.vulkan.org/guide/latest/extensions/ray_tracing.html#vk_khr_ray_query).
Using a compute shader is not evidence that Kin is bypassing hardware traversal.
Ray queries and a full ray-tracing pipeline expose different scheduling options;
an API migration needs workload evidence.

| Topic | Audit result | Consequence |
|---|---|---|
| Closest hit versus visibility query | Appropriate distinction | Keep closest-hit primary gathering and early-out sun visibility |
| Radiance plus distance histories | Appropriate structure | Preserve the existing probe-data contract |
| Lighting units | Internally consistent | Do not transplant RTXGI's pi factors without converting conventions |
| Back-face irradiance normalization | Confirmed defect, corrected by A | Exclude invalid radiance samples while retaining distance/classification inputs |
| Voxel radiance in native mode | Unused by native gathering; B skips its lighting | Keep Radiance debug consumption and first-frame fallback initialization |
| Probe activity and convergence | Limited avoidance of unnecessary work | Measure actual activity before adaptive scheduling |
| Surface attributes | Geometric normals and uniform materials only | Resolve smooth-normal/material parity before broader asset claims |
| Room geometry and sampling | Useful functional fixture, weak throughput/reference-quality test | Add controlled geometry/density cases |

The guide comparison identifies engineering work; it does not establish that every
RTXGI setting should be copied into Kin or that our current images match RTXGI.

## 4. Confirmed defect: back-face irradiance normalization

### 4.1 Pre-fix behavior

The gather correctly tags one-sided back hits with negative distances and black
radiance. The shared update kernel then includes every ray's cosine weight in
the irradiance denominator:

```text
current = sum(weight * rayRadiance) / sum(weight)
```

For a negative-distance sample, the numerator receives zero while the denominator
still grows. A probe with no more than 25% back hits remains active under Kin's
existing classifier, so this dilution can affect visible lighting.

The [RTXGI blending implementation](https://github.com/NVIDIAGameWorks/RTXGI-DDGI/blob/main/rtxgi-sdk/shaders/ddgi/ProbeBlendingCS.hlsl#L363)
excludes back-face samples from its radiance accumulation. This audit treats the
difference as a concrete normalization defect in the shared Kin update, inherited
by native GI. The separate inside classifier does not eliminate it.

### 4.2 Independent arithmetic example

Take Kin's unrotated 16-ray Fibonacci directions and evaluate the cosine weights
for normal `+Z`. Their positive weights sum to 4. The first ray has weight
0.9375. Give every other sample radiance 1 and designate the first as a black,
negative-distance back hit:

```text
Current result:  (4 - 0.9375) / 4              = 0.765625
Excluded back:  (4 - 0.9375) / (4 - 0.9375)   = 1
Back fraction:  1 / 16                       = 0.0625
```

The probe remains below the inside threshold. This is an arithmetic reproduction
of the normalization issue, not a GPU capture or a measured whole-scene error.
With the same construction, the current values are 0.938477 at 64 rays and
0.984436 at 256. More rays can reduce this particular sample's impact without
correcting the rule.

### 4.3 Fix A: shared blending correction — implemented

The implemented change is in the irradiance accumulation loop of
`gi_probe_update.comp.glsl`: exclude negative-distance samples from both the
radiance sum and its weight sum.

Keep negative-distance samples available to distance moments and inside
classification. Preserve the existing classifier threshold and distance-clamping
contract in this patch. When a texel has no valid positive weight, retain its
history without dividing by zero; inside classification must still execute.
Do not clear meaningful prior data merely because an update has no usable
radiance samples.

Extend an existing GPU test target with direct update-kernel cases. The current
GI test target embeds the resolve shader; exercising update requires embedding
that shader into the same target or using the existing native proof's resources.
A new executable is not needed solely for this coverage.

Acceptance criteria:

- A constant-radiance field with a minority of back hits retains the expected
  valid-sample irradiance, including the 16-ray arithmetic case.
- A nonconstant field verifies cosine-weighted normalization rather than an
  unweighted average or a hardcoded constant.
- Zero, threshold-boundary and above-threshold back-hit fractions exercise the
  unchanged classification behavior.
- All-back and zero-valid-weight cases produce finite results and preserve the
  defined history behavior.
- Negative distances still affect distance moments through the existing absolute
  distance/clamp rule; miss sentinels retain their current treatment.
- Hysteresis and history updates remain correct over multiple submissions.
- Both voxel and native callers are checked because this is a shared shader.

The existing negative-distance gather proof does not establish these blending
properties: it reads gather output before the update kernel.
`kin-render3d-gi-update` now dispatches the shared production update kernel
directly, with failing-before/passing-after normalization coverage. The native
proof also exercises the corrected update through its stock-renderer integration.

## 5. Performance and quality work

### 5.1 Optimization B: skip unused voxel lighting — implemented

The native shader samples triangle attributes and previous probe atlases. It does
not sample the voxel `radiance` or `radiance_back` volumes. `gi_probes` now skips
voxel lighting after native gathering is selected, unless the Radiance debug view
consumes it. That debug view lights every block to cover changes made during skipped
renders. A fresh probe history also lights the whole volume before voxel gathering;
switching back must not gather from newly allocated, partly uninitialized volumes.

The consumer rule is to skip lighting only when
native gathering has actually been selected and no other enabled consumer needs
those volumes. Retain voxel distances, placement, dirty-region handling and all
resources still required by downstream bindings. Removing the whole voxel scene
would require a separate placement design and is outside this local optimization.
The existing proof checks recorded SDL GPU pass markers on Linux GNU/Clang,
first-frame output against fresh views across live backend changes, moved geometry,
and debug refresh after strength-only emission edits. Other platforms retain the
pixel checks without the linker-wrapped marker observer.

Acceptance criteria:

- Supported native scenes visibly and numerically retain their lighting.
- Voxel mode and unsupported-scene fallback still perform the required lighting.
- Switching native/voxel mode does not reuse stale radiance or probe history.
- Debug modes that consume voxel lighting keep working.
- GPU markers or a capture demonstrate that the unnecessary pass is absent.
- Report inclusive GI/view cost as well as gather cost. A skipped voxel-lighting
  pass need not change the isolated gather interval.

The sun-map follow-up resolves native admission before planning auxiliary shadow
maps. It skips both allocation and recording of the dedicated GI sun map for
native beauty; ordinary raster direct sun shadows remain active. A failed native
preparation still plans the voxel map in that same render. GI volume recreation
preserves the already selected native cache/backend. Previously allocated maps
remain cached for later consumers, whose caster/light changes trigger a redraw.

### 5.2 Measurement C: issued queries and probe activity — implemented

The recorded `gi_rays` value is scheduled batch size times rays per probe. It is
not a hardware traversal counter. Sleeping probes exit without querying; inside
probes still receive the full primary budget and update work; sun visibility can
add a second query at a front-face hit.

A validation run should distinguish:

- Scheduled probes and ray slots.
- Sleeping, inside and contributing probes.
- Actual primary queries, misses, front hits and back hits.
- Secondary sun queries.

Prefer optional GPU-side instrumentation with bounded storage and an end-of-run
readback. Do not add a per-frame CPU wait to the timed path. Measure or separate
instrumentation overhead before comparing instrumented and uninstrumented times.
Report primary and secondary counts separately rather than labeling scheduled
slots as actual rays traversed.

Set `scene.debug.native_gi_query_counts = true` to select a separately compiled
counted gather. Its counters describe probe state at gather entry: zero is
sleeping, negative is inside, positive is active. Active does not mean that every
sample contributes to a later irradiance texel. Inside probes still trace their
full primary budget. Back hits include both one-sided and double-sided geometric
backs; `double_sided_back_hits` is a subset. Invalid probe indices and invalid
hit metadata are counted separately and should remain zero in stock rendering.
Secondary queries count calls to the sun-visibility query, including the existing
calls at zero sun-shadow strength. These are shader-level query counts, not
hardware traversal, node-visit or intersection-instruction counters.

`RenderDebugStats3D::ray_gi_counting_active` describes this render's dispatch.
`ray_gi_queries[0..ray_gi_query_count)` contains completed samples, each with its
one-based per-view `source_render`. A completion can arrive after counting is
disabled or the view switches to voxel gathering. Completion order is not
guaranteed; join samples by `source_render`. Each view has a nine-sample
completion queue; `ray_gi_query_dropped` reports cumulative overflow. Reading the
stats never waits. Counters use nine aligned ranges in the existing native device
arena and a 64-byte copy into each dispatch's host-input gap. CPU collection runs
only after submission-fence retirement. Cancellation publishes no sample. Neither
the bridge ABI nor the two-allocation default arena budget changes. Each shader
variant lazily owns its own pipeline and descriptor sets.

Counting uses a separate shader variant. It adds atomics, a clear,
copy and barriers, all included in the instrumented gather's timestamp interval.
Keep instrumented timings separate from ordinary throughput measurements. The
room accepts a final `counts=1` argument and writes source-attributed
`*.queries.csv`. After capturing the requested final frame, it disables counting,
waits once and performs one untimed drain render; that render is excluded from
the ordinary CPU/GPU CSVs and identified in the JSON report.

The existing native proof now checks analytic front/back/miss and secondary-query
totals, mixed active/inside/sleeping/invalid entries, bit-identical gather results,
cancellation, queued immutable results, bounded overflow, per-view attribution,
flag/backend changes and cache destruction before submission. Stock counted and
uncounted captures match. Focused NVIDIA/lavapipe validation and measurement
artifacts are under `out/runs/gi-native-query-counts-20261112/` in the integration
worktree.

The two 360-render counted room runs produced complete, identical source-query
totals with no dropped completions. In the stable pre-move cohort (renders
96–119), 302 of 1,728 probes slept and three were inside: 110,592 scheduled slots
became 91,264 primary queries plus about 15,830 sun queries per render. After
movement, 308 slept and about three remained inside, yielding 90,880 primaries
plus about 15,571–15,580 sun queries. This fixture gives little scope for savings
from the inside-probe budget alone; convergence scheduling still needs its own
quality/reactivation tests. Counted/default room PNGs matched byte for byte.
Two alternating pairs observed about 4.1–4.3% higher median gather intervals with
counting, on 261 common measured source frames each. Concurrent GPU workloads
and uncontrolled thermals/clocks make that an overhead observation, not a stable
performance claim. Raw counts, timings, binary hashes and telemetry are retained
in the task artifacts.

### 5.3 Optimization D: classification and convergence — opt-in implementation

The [RTXGI volume reference](https://github.com/NVIDIAGameWorks/RTXGI-DDGI/blob/main/docs/DDGIVolume.md#fixed-probe-rays-for-relocation-and-classification)
uses stable diagnostic directions for probe classification/relocation and avoids
blending those directions into lighting. Its variability mechanism can suspend
updates once a volume settles, then resume them after a scene change.

The default path retains voxel-distance placement, rotating-ray classification
and continuous updates. Native GI can opt into
`probes.native_adaptive_updates`; unsupported scenes still use the ordinary voxel
fallback. The performance follow-ups in sections 6.8–6.9 find scene-dependent results;
this flag stays off by default.

The opt-in path traces 16 additional, unrotated Fibonacci diagnostic directions
before lighting. More than four one-sided backs marks a probe inside; double-sided
backs do not. Diagnostic rays never enter irradiance or distance moments and issue
no secondary sun or bounce queries. An inside probe traces diagnostics only and
can recover its full lighting budget in the same visit. Recovery, relocation and
sleeping-to-active placement clear inaccessible history before blending.

`rays` remains 16–256 lighting samples per eligible probe. The million-slot cap
includes the extra 16 diagnostics, so it can reduce the candidate batch size.
The existing CPU round-robin candidate list is retained. A 16-byte GPU state per
stored probe shares the existing ray buffer; preserving that backing requires
bridge ABI 5. There is no per-frame CPU readback or wait for scheduling.

After at least 64 lighting updates in the current wake epoch, eight consecutive
quiet checks permit skipping seven of eight visits. Every irradiance interior
texel must agree with its current raw sample estimate within
`0.0001 + 1% * max(abs(old), abs(estimate))` per channel. A refresh exceeding that
tolerance resumes ordinary updates. This conservative rule can leave noisy or
changing probes continuously active; it does not guarantee a saving in every scene.
Moments are retained during skips, rather than independently converged.

Geometry/material revisions, lighting changes, probe layout/settings, camera
movement and replaced placement regions wake the entire volume. Global wake-up
allows indirect changes to propagate beyond their dirty blocks. Epoch changes
restart the warm-up period. `scene.debug.native_gi_force_updates` keeps fixed-ray
classification but disables convergence skips, providing a matched control.
Query accounting separates lighting, diagnostic and settled-probe work;
`gi_rays` still reports scheduled lighting slots, including skipped candidates.

Validation covers moved geometry, changed emission/sun/ambient,
camera scrolling, sleeping-to-active transitions and inside-to-outside recovery.
Indirect changes can propagate beyond a local dirty block; a wake-up policy must
account for that propagation.

This optional redesign is not required to fix A or skip the unused pass in B.
The focused validation and image evidence are recorded below; timing remains an
open gate and no speedup is claimed.

### 5.4 Fixture and image-quality controls — implemented for bounded cases

The room has a 0.5-world-unit probe spacing, 0.06-unit walls/floor/ceiling and a
0.04-unit emitter panel. Those dimensions require deliberate testing. The
[RTXGI geometry guidance](https://github.com/NVIDIAGameWorks/RTXGI-DDGI/blob/main/docs/DDGIVolume.md#rules-of-thumb)
warns about wall thickness relative to probe spacing and recommends using the
minimum probe density that meets the intended result. Those are content-dependent
guidelines, not a reason to adopt one universal spacing.

The validation harness retains the historical room and now supports these controls:

1. Thicker closed walls with the same lighting and probe settings, to isolate
   geometry-related leakage from sampling noise.
2. Probe-density changes with ray budget and update latency reported explicitly.
3. Denser opaque geometry using the existing material restrictions, to exercise
   meaningful BVH traversal rather than only the current 120 triangles.
4. A matched reference image, with the same camera, emission, material response
   and light units, to assess error instead of equating different images with
   better images.

The room exports its actual meshes/camera/material values for the CPU Cycles
reference tool. Emission-only cases remove the known ambient-light mapping
difference. Separate closed two-room fixtures provide a zero-light leakage
oracle, and a white furnace checks energy preservation. See section 6.6 for
measured errors, reference noise, update/memory tradeoffs and remaining limits.
The dense geometry case checks pass-removal image preservation and timing work;
it is not a complex-scene Cycles/material-parity signoff.

The earlier room-window mistake was corrected before the final measurements:
the volume must contain the room after grid snapping. The final fixture uses a
fixed area from `(-3, -1, -3)` to `(3, 5, 3)`, 48 voxels per axis at cell size
0.125, and 12 probes per axis. Keep an explicit GI-on/off image-difference check
so a successful dispatch counter cannot hide an ineffective fixture.

### 5.5 Query shader tuning and broader materials — deferred

The gather currently uses 64-thread workgroups. Profile 128 threads, register
pressure and traversal/data locality before declaring the group size wrong.
Changing the mapping of probes and directions may trade ray coherence against
coalesced writes; preserve the existing ray-buffer addressing and update rotation.
NVIDIA's [RTX best-practice guide](https://developer.nvidia.com/blog/best-practices-for-using-nvidia-rtx-ray-tracing-updated/#inline-ray-tracing)
recommends testing group size and watching inline-query state/register usage and
divergent hit shading. These are profiling candidates, not measured Kin wins.

For broader game assets, carry geometric and interpolated shading normals
separately and establish material parity before enabling textures, alpha testing
or complex shaders. Keep unsupported content on fallback until its behavior is
implemented and verified. A full RT pipeline can be evaluated if material
divergence becomes a measured constraint; it is not a prerequisite for fixing
the current prototype. See the [NVPRO ray-query example](https://nvpro-samples.github.io/vk_raytracing_tutorial_KHR/samples/16-ray-query/).

## 6. Recorded measurements

Results in sections 6.1–6.4 predate fix A and optimization B. They are not
post-fix measurements and must not be labeled as such.

### 6.1 Room configuration and timing method

The room uses ten box instances, 120 triangles, 1,728 probes, cached raster direct
sun shadows, one GI level and 0.9 probe hysteresis. The occluder moves at zero-based
frame 120; the emitter changes from white to blue at frame 240. The separate GI
sun map is disabled so the existing voxel sun march stays inside the timed graph.

Runs use 480 x 360 views for 360 frames, discard the first 96 for steady-state
timing summaries, and compare common source-frame cohorts. Each final pair has
261 matched measured source frames. The final three source frames are not
collected before loop exit; there is no shutdown timing drain. Captures occur
after the timed loop, and the runner checks for no interior sample gaps or
timestamp-pressure skips.

The `Rays` timestamp interval brackets gathering. The inclusive view includes
other graph work, including probe update/resolve and retained voxel passes.
These are GPU boundary intervals including barriers/scheduling, not isolated
RT-core execution time. CPU render timing is separate.

### 6.2 Initial two-repeat comparison

| Repeat | Interval | Voxel median / mean (ms) | Native median / mean (ms) |
|---:|---|---:|---:|
| 0 | Gather | 0.084 / 0.175 | 0.083 / 0.177 |
| 1 | Gather | 0.084 / 0.159 | 0.082 / 0.100 |
| 0 | Inclusive view | 0.296 / 0.511 | 0.284 / 0.652 |
| 1 | Inclusive view | 0.298 / 0.507 | 0.280 / 0.404 |

Evidence: [initial final report](out/runs/vulkan-probe-gi-20261111/final/results.json).
This comparison used 64 rays per probe. Both GI modes visibly differed from GI
off and responded to the geometry/emission changes. That establishes operation,
not reference-renderer accuracy.

### 6.3 Four-repeat ray-budget sweep

The sweep records 36 runs: four repetitions of off/voxel/native at each ray count.
Mode order alternates by repetition; ray counts themselves run in increasing
order. Each table value is the median of four run medians.

| Rays/probe | Scheduled primary slots/update | Voxel gather (ms) | Native gather (ms) | Voxel view (ms) | Native view (ms) |
|---:|---:|---:|---:|---:|---:|
| 64 | 110,592 | 0.084 | 0.082 | 0.303 | 0.280 |
| 128 | 221,184 | 0.127 | 0.136 | 0.414 | 0.411 |
| 256 | 442,368 | 0.287 | 0.268 | 1.119 | 0.925 |

At 256 rays, the individual gather medians range from 0.243 to 0.318 ms for voxel
and 0.213 to 0.411 ms for native. Native wins two of the four paired medians.
The summary gives about 3.4x voxel / 3.3x native gather cost for 4x scheduled rays.
It does not establish a repeatable native crossover.

Evidence: [ray sweep summary](out/runs/vulkan-probe-rays-20261111/summary.json)
and per-count `results.json`, raw CSVs, process reports, captures and telemetry in
[the sweep directory](out/runs/vulkan-probe-rays-20261111/).

### 6.4 Measurement limits and memory

The RTX 4080 Laptop shared the GPU with a CUDA workload holding roughly 9.7 GiB.
Telemetry snapshots during the sweep showed 87–89 C and graphics clocks of
1,080–1,290 MHz. The earlier comparison also changed ordering between repetitions.
Treat these data as provisional. More repetitions under contention do not create
an idle-GPU throughput measurement.

The scheduled slots include sleeping probes; secondary sun queries are additional.
Different back-face classifications can also change contributing work between
gather backends. These pre-fix sweeps did not measure issued queries. Section 5.2
records the later counted room runs separately.

Native buffers remained at two allocations totaling 32 MiB, with no warmed
allocation, AS-object or descriptor growth. Higher ray budgets still increase
the SDL result-buffer payload:

| Rays/probe | Bytes per result-buffer backing | MiB per backing |
|---:|---:|---:|
| 64 | 1,769,472 | 1.6875 |
| 128 | 3,538,944 | 3.3750 |
| 256 | 7,077,888 | 6.7500 |

SDL cycling and driver storage are additional. No whole-GI memory saving has
been established.

### 6.5 Fix A/B verification, 2026-11-12

The [new run directory](out/runs/gi-native-lighting-20261112/) records binary
hashes, baseline/candidate captures, raw view/gather timings and validation logs.
The baseline already includes A; these comparisons isolate B. Native and voxel
PNG captures at 128 and 360 renders match byte-for-byte before/after B, covering
the moved occluder and changed emission. The recorded-marker regression fails
against the old scheduling and passes with B.

One 360-render hardware run per mode/version gives these medians over 261 common
post-warm-up source frames:

| Mode | Gather before / after (ms) | Inclusive view before / after (ms) |
|---|---:|---:|
| Native | 0.0666 / 0.1223 | 0.2291 / 0.3760 |
| Voxel control | 0.0625 / 0.1178 | 0.2258 / 0.4380 |

Both modes changed substantially between runs. These are uncontrolled single
pairs, without matched thermal/load telemetry; they establish neither speedup
nor a repeatable regression. Pass removal and image preservation are verified;
a controlled alternating benchmark remains pending. No whole-GI memory reduction
or default-backend change is claimed.

### 6.6 Performance and quality validation, 2026-11-12

[The validation report](out/runs/gi-validation-20261112/report.md) retains input
cases, binary/source identities, raw CSVs, images, reference settings, scoring
scripts, a reference/error comparison image and telemetry. The engine remains at
`d3b25067`; only the validation harness/tools changed. No scheduling or shading
optimization followed these tests.

Quality uses actual exported geometry/cameras at 320 x 240, two independent
512-sample CPU Cycles seeds, no denoising, and Kin's ACES/sRGB display mapping.
Scores use the same 36,633 interior diffuse pixels for thin/thick rooms, eroded
three pixels from boundaries, with background/exterior faces and the emitter
excluded. Reference disagreement is retained separately, not subtracted.
The material mapping is approximate: Kin's gather does not reproduce the full
Cycles Principled BRDF. These are bounded reference comparisons, not production
material parity.

The unmasked comparison also retains visible residuals near window/occlusion
boundaries. Boundary-band and full-foreground scores are retained separately;
they include raster/Cycles antialiasing differences. Neither a small interior
mean error nor a near-zero mean radiance bias establishes whole-image parity.

| Case, 512 renders | RGB MAE (0–255 levels) | Estimated mean radiance / reference |
|---|---:|---:|
| Thin, native, 64 rays, 0.5 probe spacing | 2.174 | 0.912 |
| Thin, voxel, 64 rays, 0.5 spacing | 1.974 | 1.178 |
| Thin, native, 256 rays, 0.5 spacing | 2.189 | 0.920 |
| Thick, native, 64 rays, 0.5 spacing | 2.123 | 0.919 |
| Thick, voxel, 64 rays, 0.5 spacing | 2.011 | 1.185 |
| Thick, native, 64 rays, 0.25 spacing, same update budget | 1.447 | 1.019 |

Two-seed disagreement is 0.735/0.743 levels for thin/thick interiors. Increasing
the thin reference from 8 to 16 diffuse bounces changes its image by far less than
that noise. Increasing rays alone establishes no quality gain here. Finer probe
spacing matters more, but increases probes from 1,728 to 13,824: at the same
1,728 updates/110,592 slots per render, a full sweep takes eight renders and
owned feature payload rises from about 9.88 to 27.74 MiB. Updating all probes
raises scheduled slots eightfold and feature payload to about 39.60 MiB. Native
AS arenas remain 32 MiB. Radiance ratios are estimates recovered from 8-bit
display output; quantization bounds are in the report.

The furnace matches GI-off pixels exactly for both gather backends. Closed
two-room tests pass positive-signal/dark-room gates: native thin-wall leakage is
about 0.104% of the lit floor's mean radiance, voxel about 0.019%; thick-wall
results are zero. Pass-removal captures remain byte-identical for thin/thick
rooms and a 245,880-triangle scene. The blend fix does not visibly change these
8-bit room captures; its dedicated mixed-back-face update regression remains
the evidence for A.

At hysteresis 0.9, an emission change still has substantial residual lighting
after eight renders, falling near the rotating-ray sampling floor by 120.
Static 512-to-1,024-render drift is below one mean encoded level for both
backends. This is a checkpoint response study, not a consecutive-frame shimmer
or video-quality assessment. Scheduling changes still need explicit response
targets and wake-up tests.

Performance is **inconclusive**. Thirty-two normal timing processes disable
query counting, GPU timestamps and validation, alternate before/after order,
and cover both geometry sizes, 64/256 rays and 480 x 360/960 x 720 views. Four
separate timestamp runs retain source attribution. An unchanged voxel control
swings by about 63%; a native pair swings by about 99%. CUDA, MTGA and other
renderer tests share the GPU, with large clock/load changes. Those observations
establish neither speedup nor a performance regression. More contended repeats
would not clear the performance gate.

All cold-native pairs consistently avoid the 64 MiB GI depth texture (64.083
MiB less total Kin-owned payload); voxel controls save zero. Previously created
maps remain cached during backend switches. This is neither a physical-VRAM
claim nor a claim that every existing native view immediately releases a map.
An idle GPU window with stable observed conditions is still required before
performance signoff or further optimization decisions.

The final native proof and four focused GI suites pass on NVIDIA/lavapipe under
core, synchronization and shader-access validation, with layer insertion
confirmed and no errors/hazards. Four software closed-room cases also pass
runtime validation and image thresholds. Existing compatibility warnings remain.

### 6.7 D correctness and quality validation, 2026-11-12

D remains opt-in. This initial validation deferred timing; section 6.8 records the
subsequent performance follow-up. The
[adaptive validation report](out/runs/gi-adaptive-20261112/report.md) retains
capture commands, binary hashes, source-attributed query CSVs and quality scores.

The native proof and four focused GI suites pass on NVIDIA and lavapipe under
Khronos core, synchronization and shader-access validation, with layer insertion
confirmed and no validation errors/hazards. Existing maintenance9 compatibility
warnings remain. Tests cover stable diagnostic directions; separate 16/256-ray
lighting budgets; one-/double-sided backs; classification-only inside probes;
same-visit recovery; convergence warm-up, interruption and periodic refresh;
ordered queued state; cancellation; geometry, emission, albedo, sun/ambient and
camera wake-up; sleeping-to-active placement; scrolling two-level windows;
volume recreation; mode switches and unsupported-scene fallback. Production
render counters show zero device-idle waits and zero completion drops.

320 × 240 captures reuse the previous two-seed 512-spp Cycles references and the
same 36,633 eroded interior diffuse pixels. The matched scheduling control uses
fixed classification with convergence skips disabled.

| Capture | Adaptive versus continuous fixed classifier: MAE, RGB levels |
|---|---:|
| Thin room, 512 renders | 0.0032 |
| Thick room, 512 renders | 0.0000 |
| Eight renders after geometry move | 0.0170 |
| Eight renders after emission change | 0.0122 |
| 32 renders after emission change | 0.0021 |
| 120 renders after emission change | 0.0105 |

All pass the bounded scheduling gate (MAE ≤1 level, p99 ≤8). Cycles MAE remains
2.174/2.123 levels for thin/thick rooms; changing only the classifier yields
pixel-identical room captures here. The separate analytic tests establish the
classification contract. The legacy/default room and counted/uncounted adaptive
captures are pixel-identical to their respective controls. Furnace images equal
GI-off exactly. Closed-room estimated right/left radiance is 0.1035% for thin
walls and zero for thick walls, passing the existing leakage gates.

After the 96-frame warm-up, thin-room lighting queries average 54,782 versus
90,688 for continuous fixed classification; additional diagnostics average
13,743 versus 22,720. Thick-room lighting queries average 43,123 versus 62,208,
with 19,933 versus 24,704 diagnostics. Counts include remaining active/inside
probes and are issued-query evidence, not a timing result. The geometry/emission
change renders immediately report zero convergence skips across all candidates.

At 1,728 probes/64 lighting rays the extra ray answers and state add 470,016
Kin-owned bytes; the native arena remains 32 MiB. The classifier adds work to
unconverged/outside probes, moments are held during skips, and the conservative
rule can fail to converge noisy probes. These bounded results do not establish
complex-scene quality, shimmer limits or a performance gain by themselves.

### 6.8 Performance follow-up without competing compute, 2026-11-12

The GPU was idle before testing (0% utilization, no compute processes; small
desktop/Steam allocations remained). New telemetry contains only the benchmark's
compute processes. The [performance report](out/runs/gi-perf-20261112/report.md)
retains commands, binary hashes, raw timing/capture data and all controls. No
engine code was changed for this measurement.

D compares ordinary native gathering, fixed diagnostics with continuous updates,
and adaptive scheduling in the same `9cab66ab` binary. Four main cases use six
order-balanced process triplets; two stress cases use three. Static cases run
1,200 frames with 256 warm-up; the original geometry/emission timeline runs 360
with 96 warm-up. There are 90 normal processes and 30 separate GPU-timestamp
processes, with no counted shaders or validation layers. Timestamp cohorts match
by source frame (941 static/261 changing); captures occur after timing.

| D versus ordinary native | Paired frame-interval median change | Pair range |
|---|---:|---:|
| Settled room, 64 rays, width 480 | −12.1% | −14.0% to −11.5% |
| Settled dense geometry, 64 rays, width 480 | −8.5% | −10.0% to −8.0% |
| Changing room, 64 rays, width 480 | +5.9% | −1.8% to +21.1% |
| Changing dense geometry, 64 rays, width 480 | +10.7% | +2.2% to +31.7% |

Negative is faster. These are medians/ranges of independent process-pair changes,
not pooled frame samples or general speedup claims. All settled-case pairs
improve. Fixed classification alone costs about 3.5%/3.2% in the two settled
64-ray cases; adaptive scheduling beats that control by 15.1%/11.5%. The changing
room also worsens in both separate GPU-view pairs (+23.5%/+7.2%). Unconverged
probes pay the diagnostic cost; scene/camera changes restart the warm-up. Large
volumes with smaller update budgets and continuously moving cameras are not
represented by the fixture's full 1,728-candidate sweep each render.

All 30 new D image triplets pass the scheduling-control gate: maximum eroded
foreground MAE 0.006865 encoded levels, maximum p99 zero. Repeats of each profile
produce identical RGB pixels. The default-off comparison with the pre-D candidate
and all frozen pass-removal comparisons preserve images exactly.

The frozen pass-removal comparison was replayed exactly, then repeated with
longer static runs. The latter's 64-ray native frame-interval paired medians
improve about 5.8%/6.0% for room/dense; all three native GPU-view pairs improve
for both fixtures. Cold owned-payload savings remain 64.083 MiB. However the
unchanged voxel control varies from −11.6% to +10.2% in normal pairs and
+10.8%/+14.5%/−2.6% in GPU-view pairs. No general timing signoff follows.

D telemetry spans 74–92 °C and 210–2,460 MHz including process gaps; software
thermal slowdown appears in 331/453 samples and power-cap reasons in 324.
Clock-event masks were verified against the installed NVML header. Unchanged
raster phases in a default-off control shift alongside gather (about 9–19%),
consistent with shared device-rate variation. No other applications, clocks or power
limits were changed. Removing external contention did not remove these limits.
The measurement is complete, but changing-scene nonregression and the broad
controlled timing gate are not established. D remains off by default.

### 6.9 CPU-parity rebase and rerun, 2026-11-12

`fix/gi-native-lighting` was rebased from `c8248c01` onto
`perf/render3d-cpu-parity` at `53a07924`. The rebuilt engine tip is `93b91592`
(D maps to `ed1e46c5`). All 22 commits replayed without conflicts;
`git range-diff` marks every patch unchanged. The old tip remains at
`backup/gi-native-lighting-before-cpu-parity-20261112`. Historical results retain
their original hashes. The [rebase report](out/runs/gi-cpu-parity-20261112/report.md)
records exact old/new binaries, mappings, commands and results.

This branch owns the native/GI overlay; CPU batching, dense view outputs,
culling/light-grid and local-shadow implementations are inherited from the
target. No additional runtime fix or competing helper was required. The target
branch/worktree was not modified. The compatible development build was reused.

The native proof and seven focused suites pass on NVIDIA and lavapipe under
core, synchronization and shader-access validation, with verified layer insertion
and zero errors/hazards/skips. Coverage includes four GI suites plus the updated
direct-cache, draw-command and local-graph suites. The three affected device/GI/
renderer translation units also pass experiment-disabled syntax checks.
Existing maintenance9 compatibility warnings remain.

All 21 quality captures and their scores/query averages are exactly unchanged;
all twelve gates pass. All 18 performance-profile outputs match their earlier
decoded RGBA pixels, as do all sixteen paired old/new binary captures. The
thirty D image-triplet gates pass again (maximum MAE 0.006865 levels, p99 zero).

The direct old/new comparison uses four alternating pairs per case: 32 normal
processes plus eight separate GPU-timestamp processes. Paired frame-interval
median changes are −1.19%/0.00% for settled/changing room and −0.69%/+1.89% for
settled/changing dense geometry. Render-span wall medians change −1.82% to
+0.96%; this metric is not isolated caller-thread CPU time. The small GI scenes
do not exercise the many-light/maps and large independent draw lists behind the
CPU branch's Industrial Yard gains; no comparable CPU speedup is established here.

The full D matrix was rerun with the earlier parameters, balanced order and
warm-up: 90 normal processes plus 30 separate timestamp processes.

| D versus ordinary native on CPU-parity base | Paired frame-interval median change | Pair range |
|---|---:|---:|
| Settled room, 64 rays, width 480 | −12.65% | −14.68% to −12.04% |
| Settled dense geometry, 64 rays, width 480 | −9.62% | −15.49% to −8.51% |
| Changing room, 64 rays, width 480 | +8.05% | −1.91% to +41.38% |
| Changing dense geometry, 64 rays, width 480 | +11.70% | −6.77% to +38.13% |

Negative is faster. These are observed process-pair medians/ranges; separate
GPU intervals are mixed and sometimes differ in direction. D telemetry spans
78–91 °C and 210–2,460 MHz including gaps, with thermal limiting in 412/512
samples. No competing compute process was observed. The rebase preserves the
GI behavior and does not establish changing-scene nonregression or a general
timing signoff. D remains off by default.

### 6.10 Interleaved A/A and A/B calibration, 2026-11-12

The [A/A-calibrated rerun](out/runs/gi-ab-20261112/report.md) uses the same frozen
pre/post CPU-rebase binaries, with four conditions per block: two identical
current ordinary-native references, current adaptive GI, and pre-rebase ordinary
native. Eight order-balanced blocks per case rotate case order as well. There
are 96 normal timed processes, with counters/timestamps/layers disabled. The
two current references' geometric-mean p50 is used for the D/rebase comparisons;
the reference-to-reference ratio supplies the A/A control.

| Case | Identical-binary A/A range | Rebase frame-interval median | D frame-interval median |
|---|---:|---:|---:|
| Changing room | −19.19% to +33.45% | +4.10% | +7.61% |
| Changing dense geometry | −14.39% to +2.99% | +0.15% | +4.54% |
| Settled dense geometry | −12.84% to +1.85% | +0.81% | −8.74% |

Negative means lower frame cost. The large identical-binary variation prevents
treating small rebase effects as demonstrated regressions. D is slower in seven
of eight changing-case blocks, but wide control/D variation prevents assigning
a reliable causal penalty. Settled dense D is lower in all eight blocks
(−12.67% to −5.39%). A/A ranges are observations, not a formal acceptance band;
no noise floor is subtracted or outlier discarded.

This run adds interval CPU/per-core/top-process telemetry. Total host busy time,
including the benchmark/monitor, spans 6.3–19.5% across 32 logical CPUs. The
Python/FFmpeg jobs seen in the initial inspection were not observed active in
retained top-process samples, so they cannot be named as the cause. No competing
compute process appears in GPU samples. Thermal limiting occurs in 94/153 samples
at 76–89 °C. Sampling includes startup/capture/gaps and cannot attribute individual
timed frames to another process. Other applications and system policy were unchanged.

All 24 block/case image/work checks pass: identical-reference and CPU-rebase
RGBA images match exactly, and D matches its earlier validated output. The D
image gates pass (maximum MAE 0.004333 levels, p99 zero). This calibration supports
leaving the broad timing gate open; it does not establish that the CPU branch
made GI slower. D remains off by default.

**Metric/baseline clarification:** the rebase column is a frame-interval change,
not a measured CPU-execution cost. The GI harness's `cpu_render_ms` is also wall
time around `render()`. Industrial Yard's approximately 90% result instead uses
caller/process CPU clocks: Hard caller CPU falls from 23.584 to 2.773 ms
(88.3% paired reduction), while its frame-interval paired gain is about 16%.
That comparison is `6aadd75e` to `32f387ea`; the pre-rebase GI branch already
starts at `f3e66e1d`, eight CPU-work-series commits after `6aadd75e`. Our rebase
measures only the subsequent changes. The workloads also differ: Yard exercises
large draw/light/shadow lists, whereas the GI room has ten or 266 instances and
rejects local/fill lights. These frame measurements identify no added CPU
function cost. Attributing such a cost requires matched CPU-clock scopes and
CPU samples from the measured render window.

### 6.11 Rebase onto main, 2026-11-13

`fix/gi-native-lighting` was rebased from `aa34cd67` onto local main `25cd849b`.
The old tip is retained at `backup/gi-native-lighting-before-main-20261113`.
The [rebase record](out/runs/gi-main-rebase-20261113/report.md) includes the
commit mapping, archived Blockfield patch, build and validation logs.

Main's CMake/WebGL2 setup and gallery migration are preserved. Blockfield's
engine-local adapter/route runner are retired; their original work remains in
the backup and archived patch. The standalone GI/Bistro runners now import seven
unchanged shared functions from the experiment's `compare_common.py`, rather than
depending on the deleted example. The native/GI overlay remains this branch's
responsibility; the renderer changes inherited from main merged automatically.

The compatible development build was reused. Native proof and seven focused
suites pass on NVIDIA and lavapipe under core/synchronization/shader-access
validation, with verified layer insertion and no errors/hazards/skips. Existing
maintenance9 compatibility warnings remain. Three device/GI/renderer translation
units also pass native-experiment-disabled syntax checks.

Five Python tool tests, CLI import checks and a bounded off/voxel/native room
comparison smoke pass. The relocated helper bodies are AST-identical to their
originals. No performance or general platform signoff is inferred from these
rebase checks; historical measurements were not relabeled for the new main base.

## 7. Validation: completed versus still required

### 7.1 Completed for the prototype baseline

| Check | Recorded result |
|---|---|
| Analytic hit distance, closest hit, emission and sky miss | Passed |
| One-sided negative distances and double-sided hits | Passed at gather-output level |
| Sun lighting, secondary occlusion and shadow strength | Passed |
| Previous-probe feedback and intensity | Passed |
| Queued gathers with different material colours | Passed; snapshots remained independent |
| Cancellation and rejected-admission recovery | Passed |
| Static AS reuse and warmed native object/allocation counts | Passed |
| Unsupported-lighting fallback versus ordinary voxel image | Pixel-identical in the tested fresh-history fixture |
| GI resolve, GI surface history, GI history, geometry and runtime suites | Five focused CTest suites passed |
| Full native proof on NVIDIA and llvmpipe | Passed under Khronos core plus synchronization/shader-access validation |
| 360-frame native and voxel hardware rooms | No validation errors |
| 16-frame native software room | No validation errors |
| 256-ray native/voxel and 16-ray native boundary runs | Passed; 15/257-ray CLI inputs rejected |
| Experiment-disabled syntax checks | Three affected translation units passed |

Khronos layers were confirmed inserted. SDL's existing 3D-image `layerCount`
maintenance9 compatibility warnings remain in the logs; these are not zero-warning
runs. API validation does not prove the radiometric blend is correct, which is
why the audit can find fix A after those checks passed.

Recorded logs are under [the original GI run directory](out/runs/vulkan-probe-gi-20261111/)
and [the ray sweep directory](out/runs/vulkan-probe-rays-20261111/). These generated
artifacts are local evidence, not committed repository dependencies; another
checkout may need to reproduce them.

### 7.2 Validation gates

Fix A requires the direct blend regression cases in section 4.3 and focused
checks for both existing gather callers. Optimization B requires its consumer,
fallback, mode-switch and debug-view checks. Any classification or scheduling
change requires wake-up and convergence tests before performance claims.

For shared C++ or shader changes, rebuild the affected executable targets before
running CTest. Use a working Vulkan/display environment with GPU-required tests;
do not report a dummy-video-driver skip as a GPU pass. See
[testing](docs/testing.md) and [rendering validation](docs/rendering_validation.md).

Do not label the current proof as a full platform matrix or the current room
as a complex game-scene validation. CI and later integration work own broader
coverage.

### 7.3 Completed for fixes A/B

The full native proof and four focused GI suites (update, resolve, surface
history and history) pass on NVIDIA and software Vulkan under Khronos core,
synchronization and shader-access validation. Loader insertion is confirmed for
the proof and each suite; logs contain no validation-error markers. Existing
SDL 3D-image `layerCount` compatibility warnings remain.

The native proof checks pass markers, moved-geometry placement, first-frame
native/voxel and unsupported/supported transitions, Exact-area fallback cache
initialization, and Radiance debug refresh after strength-only emission changes.
Existing furnace, two-room isolation, colour bleeding and area-light scene tests
also pass on both devices. The GPU GI translation unit passes an
experiment-disabled syntax check. This is focused Linux coverage, not the full
platform matrix or a new reference-renderer accuracy study.

### 7.4 Sun-map follow-up validation

The [sun-map run directory](out/runs/gi-native-sun-map-20261112/) retains the
failing-before consumer regression, final binary identity and passing logs. The
proof observes SDL depth-texture creation and actual render passes: cold native
beauty allocates no GI sun map and records no pass into it. Native beauty matches
the explicit sun-map-off reference, while ordinary raster sun shadows remain on.

The same proof checks cold/grid-resized GI, live backend changes, eligible-profile
native preparation failure, sun/caster changes while the map is unused, debug
consumption and the sun-march/zero-shadow-strength controls. The retained map is
actually redrawn when a voxel consumer returns after caster/light changes.

The native proof and four focused GI suites pass on NVIDIA and software Vulkan
under core, synchronization and shader-access validation, with confirmed layer
insertion and no validation-error markers. Existing compatibility warnings remain.
Ordinary voxel sun-map, furnace, two-room and area-light scene tests pass on both
devices. Both affected renderer translation units also pass experiment-disabled
syntax checks. No throughput or physical-VRAM saving is inferred from these checks.

## 8. Reproduction

Run from the experimental worktree. Reuse its compatible `out/build/dev` build.
Do not reconfigure an existing build merely to reproduce documentation results.
For a new compatible development build, use the existing preset with the options
required by the experiment:

```sh
cmake --preset dev -DKIN_EXPERIMENTAL_3D=ON \
  -DKIN_EXPERIMENTAL_VULKAN_ACCESS=ON -DKIN_BUILD_EXAMPLES=ON
cmake --build out/build/dev --target kin_vulkan_access_probe
```

The experiment requires its reviewed SDL version and shader toolchain; see the
[experiment setup](experimental/vulkan_native_access/README.md). Use an existing
display or `xvfb-run -a` as appropriate.

Run the existing numeric/integration proof:

```sh
KIN_RENDER_BACKEND=gpu KIN_REQUIRE_GPU_TESTS=1 \
  SDL_VIDEO_DRIVER=x11 SDL_AUDIO_DRIVER=dummy \
  out/build/dev/bin/kin_vulkan_access_probe --require-rt
```

Run one 256-ray room, with output directories created first:

```sh
mkdir -p out/runs/gi-fixed
KIN_RENDER_BACKEND=gpu KIN_REQUIRE_GPU_TESTS=1 \
  SDL_VIDEO_DRIVER=x11 SDL_AUDIO_DRIVER=dummy \
  out/build/dev/bin/kin_vulkan_access_probe --gi-room rt \
    out/runs/gi-fixed/native-256 360 480 256
```

The room arguments are `MODE PREFIX [FRAMES=360] [WIDTH=480] [RAYS=64]`.
Modes are `off`, `voxel` and `rt`; supported ray arguments are 16–256.

Repeat the budget comparisons in separate output directories:

```sh
python3 experimental/vulkan_native_access/run_probe_compare.py \
  out/build/dev/bin/kin_vulkan_access_probe out/runs/gi-fixed/rays-64 \
  --rays 64 --repeats 4 --skip-captures
python3 experimental/vulkan_native_access/run_probe_compare.py \
  out/build/dev/bin/kin_vulkan_access_probe out/runs/gi-fixed/rays-128 \
  --rays 128 --repeats 4 --skip-captures
python3 experimental/vulkan_native_access/run_probe_compare.py \
  out/build/dev/bin/kin_vulkan_access_probe out/runs/gi-fixed/rays-256 \
  --rays 256 --repeats 4 --skip-captures
```

The runner sets the GPU/X11 environment, bounds each process, verifies schedule
and cache invariants, records a binary hash and writes telemetry. With
`--skip-captures`, each timed run still writes its final capture; the flag skips
the additional short convergence/change captures. Omit it to capture frames
96, 128, 240 and 248 as well.

Build and run the previously used focused suites when the changed behavior
requires them:

```sh
cmake --build out/build/dev --target kin_render3d_gi_tests \
  kin_render3d_geometry_tests kin_runtime_tests
KIN_RENDER_BACKEND=gpu KIN_REQUIRE_GPU_TESTS=1 \
  SDL_VIDEO_DRIVER=x11 SDL_AUDIO_DRIVER=dummy \
  ctest --test-dir out/build/dev --output-on-failure \
    -R '^(kin-render3d-gi-resolve|kin-render3d-gi-update|kin-render3d-gi-surface-history|kin-render3d-gi-history|kin-render3d-geometry|kin-runtime)$'
```

Use the rendering validation guide to enable Khronos core/synchronization checks
and the installed software ICD. Verify layer insertion and scan error markers,
including when a test exits zero. Performance comparisons should run without
validation and counter instrumentation, with GPU availability and thermals
recorded. Never stop unrelated GPU jobs without authorization.

## 9. Completion and decision criteria

The immediate repair is complete only when:

- [x] Fix A has a failing-before/passing-after GPU regression and both callers pass.
- [x] Optimization B's native, fallback, mode-switch and debug consumers are verified.
- [x] Issued-query and probe-activity accounting is available without per-frame CPU waits.
- [x] Post-change room captures and focused hardware/software validation are saved.
- [x] A diagnostic quality/performance report identifies isolated baseline/candidate binaries and data.
- [ ] A repeatable performance comparison clears the general timing gate.

Fixed-ray classification and convergence scheduling are opt-in experiments.
Broader material support and a full RT pipeline remain later decisions.
Do not mark them complete because an image looks different or a single timing is
lower. A performance decision needs controlled runs and useful image quality;
the current evidence does not justify replacing voxel GI by default.

## 10. Reference reading

- [RTXGI integration guide](https://github.com/NVIDIAGameWorks/RTXGI-DDGI/blob/main/docs/Integration.md): application and probe-update responsibilities.
- [RTXGI probe tracing example](https://github.com/NVIDIAGameWorks/RTXGI-DDGI/blob/main/samples/test-harness/shaders/ddgi/ProbeTraceRGS.hlsl): hit handling and cached-light feedback.
- [RTXGI blending shader](https://github.com/NVIDIAGameWorks/RTXGI-DDGI/blob/main/rtxgi-sdk/shaders/ddgi/ProbeBlendingCS.hlsl): compare radiance versus distance sample handling.
- [RTXGI math guide](https://github.com/NVIDIAGameWorks/RTXGI-DDGI/blob/main/docs/Math.md): estimator/storage conventions; reconcile units before translating equations.
- [RTXGI volume reference](https://github.com/NVIDIAGameWorks/RTXGI-DDGI/blob/main/docs/DDGIVolume.md): optional activity/convergence mechanisms and content configuration.
- [Khronos ray-tracing guide](https://docs.vulkan.org/guide/latest/extensions/ray_tracing.html): ray queries versus pipeline-based tracing.
- [Khronos ray traversal specification](https://docs.vulkan.org/spec/latest/chapters/raytraversal.html): intersection, culling and query semantics.
- [NVIDIA RTX best practices](https://developer.nvidia.com/blog/best-practices-for-using-nvidia-rtx-ray-tracing-updated/): workload-specific profiling of AS and inline tracing.
- [NVPRO ray-query tutorial](https://nvpro-samples.github.io/vk_raytracing_tutorial_KHR/samples/16-ray-query/): a compute-based example and shading/pipeline trade-offs.

External links track their upstream branches/pages and may change. This document
records the audit against the Kin commits named at the top; current Kin API and
project guides take precedence over historical measurements and proposed work.
