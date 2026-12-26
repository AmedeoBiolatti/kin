# Native Vulkan access experiment

Original experiment: `exp/vulkan-native-access`, based on Kin `f3e66e1d`. It owns the
bridge, its isolated proof, internal scene cache, device/ledger hooks, optional
runtime device flag, GPU timestamp profiling, Blockfield comparison adapter and
opaque Bistro geometry benchmark and experimental probe GI gather. The
renderer CPU optimization edits in the original worktree are outside this experiment.

Current integration is on `fix/gi-native-lighting`, rebased onto local `main`
`25cd849b` on 2026-11-13. Renderer changes from main are inherited; native/GI
hooks remain this branch's responsibility. Blockfield has moved to the
[kin gallery](https://github.com/AmedeoBiolatti/kin-gallery). Its engine-local
adapter and route runner are no longer included. The Blockfield commands and
measurements below describe the historical experiment, retained in
`backup/gi-native-lighting-before-main-20261113`; a porting patch is saved at
`out/runs/gi-main-rebase-20261113/blockfield-experiment.patch`.
The standalone proof, GI room and Bistro tools remain here. Their comparison
runners use `compare_common.py` and do not depend on gallery example files.

The experiment tests whether Kin can add native ray-query work while retaining
SDL_GPU's device, command submission and normal raster rendering. Enable it explicitly:

```sh
cmake --preset dev -DKIN_EXPERIMENTAL_VULKAN_ACCESS=ON
cmake --build --preset dev --target kin_vulkan_access_probe
xvfb-run -a out/build/dev/bin/kin_vulkan_access_probe --require-rt
```

Use an existing display instead of `xvfb-run` when appropriate. The isolated
`kin-vulkan-access` CTest returns 77 if optional RT support is missing. Set
`KIN_REQUIRE_GPU_TESTS=1` to require actual execution. A software Vulkan driver
may support ray queries; passing there establishes functionality, not hardware throughput.

To include the real scene-mesh cache checks, enable 3D in the same development build:

```sh
cmake --preset dev -DKIN_EXPERIMENTAL_VULKAN_ACCESS=ON -DKIN_EXPERIMENTAL_3D=ON \
  -DKIN_ENABLE_PHYSICS3D=OFF -DKIN_ENABLE_SCENE3D_RUNTIME=OFF
cmake --build --preset dev --target kin_vulkan_access_probe
KIN_REQUIRE_GPU_TESTS=1 xvfb-run -a ctest --preset dev -R '^kin-vulkan-access$' --output-on-failure
```

The build option requires a native GPU renderer and the reviewed SDL 3.4.10 source.
It adds Python for the guarded source transformation and `glslc` for the ray-query
shader. Generated SDL code stays in this worktree's build tree. The shared SDL
checkout is never patched. Normal configurations leave this code out.

## Scope and ownership

`patch_sdl.py` fixes additional device-extension forwarding, queries/enables the
specific RT feature structs and appends `bridge.c` to the same generated translation
unit as Kin's existing sampler-barrier correction. Both transformations retain
source identity guards. Dependency upgrades require review.

Only the appended bridge knows SDL's private structures. Its versioned context
and callback are internal experiment interfaces. ABI 8 accepts the two
prepass textures and an optional RGBA8 material guide as an alternative
to the three GI atlases for the storage buffer output. ABI 10 extends
the reflection lighting inputs to five sampled textures. ABI 11 changes
the fourth to a 2D array. ABI 12 adds the optional pair of read-only
area light buffers. SDL tracks their current backings, the three
volumes, specular array and irradiance map with their samplers through
submission.
For sun visibility, an RGBA8, single-sample,
one-level 2D storage/sampler texture is the only supported output. Inputs are matching
sampled D32F depth and signed RG16F octahedral world normals, following the
[standalone geometry contract](../../docs/render_graph.md#geometry-operations-and-data-attachments).
All three textures must have the same extent, one layer/level and one sample. Inputs
cannot alias the output. `GpuFrame::record_native` validates device ownership before
entering the bridge. Record on the renderer thread, outside SDL passes and before
acquiring a swapchain image, so a failed frame remains cancelable.
There is no game-facing native-handle API, generic resource import or native queue submission.

The bridge resolves and pins all three current texture backings for each recording,
invokes SDL's prepare/cycle/track logic for the output, records native compute work
and restores SDL's default resource usage and compute state. Inputs use SDL's default
sampled layout after their raster/upload passes end. Resolved image views cannot
escape the callback. Releasing texture wrappers after recording is safe because SDL
retains the actual backings through completion.
The following Kin raster pass rebinds its own pipeline and descriptors.

The original single-triangle proof owns its BLAS/TLAS, build-input buffers, scratch, pipeline and descriptors.
It creates one descriptor set per recording to avoid updating a set still in flight.
The descriptor budget is 32 recordings and the native buffer allocation budget is
32 MiB; this is a bounded proof, not a reusable production cache. Native allocation
sizes enter Kin's ledger under `buffer_bytes`. They are tracked until the fence
owner releases them; they are not SDL descriptor payload or measured physical residency.
Driver allocations for native pipelines/descriptors remain outside this estimate.

`GpuDevice::own_native` registers an internal ownership token with an idempotent,
`noexcept` cleanup function. `GpuFrame::record_native` retains that token before
calling native code. Successful `submit()` and `submit_with_fence()` transfer owners
to the device's completion queue. Caller-held fences have independent references;
releasing one does not release backend retention. Completed submissions retire on
frame creation or `wait_idle()`. Eight pending native submissions are the limit;
pressure waits for completion before admitting another. A frame admits at most 64
owners and a device at most 128 live registered owners. Registration of the same
payload/cleanup/submission-callback tuple reuses its token. An optional `noexcept`
submission callback publishes build state only after successful queue submission.

Cancellation completes before frame-held owners are released. A callback failure or
exception poisons the frame: submission and swapchain acquisition are refused, and
normal frame destruction cancels it. Admission rejection leaves the frame usable.
A failed fence-producing submission consumes its command buffer and keeps uncertain
native resources until device teardown; later retirement reports that teardown is
required. Actual device-loss/fence-allocation failure has not been injected in tests.

Device and frame moves transfer ownership. Device teardown waits for outstanding
GPU work and closes all registered native resources while Vulkan and the memory
ledger are still valid, even when callers retain tokens. Closed tokens return null.
Use and release tokens on the renderer thread. Payload destructors must tolerate
cleanup having run already; the triangle payload clears its native handles.
The original triangle payload is discarded after cancellation; the scene cache instead
leaves canceled builds unbuilt and retries them on the next recording. No CPU
readback is needed between tracing and raster sampling; readback is used only for
pixel verification.

The guarded SDL patch also tracks pass/submission state independently of SDL debug
mode. When a canceled command buffer contains the first layout transition for a
fresh texture backing, a separate repair submission establishes only that backing's
default layout before reuse. Canceled drawing and acceleration-structure builds
remain canceled. This exceptional repair avoids reusing an undefined image layout;
normal tracing-to-raster composition stays within the existing submission.

SDL's dynamic API can remain enabled, but runtime `SDL_DYNAMIC_API` replacement
is rejected because another library would have a different private ABI. The direct
SDL configuration is also a required check for the experiment.

## Static scene acceleration-structure cache

With 3D enabled, internal `NativeRayScene` reuses `GpuMesh3D::gi_triangles`, the
existing level-zero triangle soup. Static, non-skinned/non-morphed meshes retain
that data when native ray queries are enabled, even with GI disabled. Indexed and
unindexed raster meshes share this path. The cache uploads its own addressable
build-input buffers; it does not assume SDL's pooled vertex buffers have native
address usage, duplicate the CPU triangle array or read geometry back from the GPU.

`prepare(scene, error)` scans actual scene submission rows, including retained
instance batches and directly exposed instance edits. Camera, frustum, cluster and
group bounds do not remove casters. Each live mesh backend/revision has one BLAS;
exact serialized instances reuse the TLAS. Transform, membership and sidedness
changes rebuild into a fence-retired TLAS slot. Pending frames retain immutable
old snapshots and their BLAS slots through fences. Removal or
replacement evicts the cached mesh; in-flight consumers can finish safely.
Camera motion alone creates no acceleration-structure build.

Supported casters are stock opaque static triangle meshes, with finite invertible
affine transforms. Nonuniform scales, mirrored transforms and one-/two-sided
materials are covered. Mirrored one-sided instances explicitly flip facing because
[Vulkan determines facing in object space](https://docs.vulkan.org/refpages/latest/refpages/source/VkGeometryInstanceFlagBitsKHR.html).
`casts_shadow=false` submissions are excluded. Cutout, blended, custom-surface,
skinned, morphed, dynamic, particle, overlay and portal-conditional casters are
refused with a diagnostic, as are rejected source submissions and foreign meshes.
A failed preparation invalidates readiness, preventing accidental tracing of the
previous scene.

Default limits are 64 cached meshes, 1,024 instances and 32 MiB of native buffers.
The byte budget reserves two buffers on first preparation: one quarter for
persistently mapped coherent host inputs, and the remainder for device AS storage
and scratch. The default reservation is 32 MiB; the pool never spills into another
native allocation. Aligned ranges coalesce when unused slots grow. Exhaustion
invalidates readiness and reports a diagnostic. Raster/GI CPU data and driver
pipeline/descriptor memory are outside this buffer budget.

AS objects use capacity classes and can be overwritten only when the pool is their
sole owner. Snapshots retain all referenced BLAS slots. Submitted/canceled recording
tokens keep slots and descriptors pinned until the existing fence/cancellation path
releases them. Nine TLAS slots are precreated at the configured instance limit;
loading opportunistically warms eight BLAS spares at the largest observed capacity.
A 64-set descriptor pool covers concurrent recordings; sets are updated only after
their prior owner retires. Recording payloads and collector scratch retain capacity.
Generations distinguish canceled recordings from later uses of the same payload.
`clear()` releases the pool after pending consumers retire; device teardown closes
AS/descriptors before freeing the arena. Counts, allocation/free calls, AS object
creations, descriptor sets and current/peak reserved bytes are exposed by `stats()`.
See the fixed-pool measurement below for the precise zero-allocation scope.

Builds become reusable only on successful submission. Another recording that would
use an unsubmitted build is refused until the first frame submits or cancels;
this also applies to a second recording in that frame. Cancellation does not
publish build counts, and retry records the missing builds. Already-built snapshots
can be recorded repeatedly. Keep the bound `GpuDevice` at a stable address while
using the cache, and call it on the renderer thread. The normal renderer backend
already has a fixed address; the cache is not transferable across devices.

The cache regression fixture creates meshes through the real 3D renderer and uses
controlled raster-clear depth/normal inputs with the analytic triangle ray kernel.
The directional-shadow proof below adds actual rasterized receivers and lighting.

## Directional-light visibility proof

With 3D enabled, `shadow_proof.cpp` records a compiled resource graph:

```text
raster geometry (D32F + RG16F) -> ray-query sun visibility (RGBA8)
                             -> linear mesh surface -> output conversion
```

The graph owns ordinary texture attachments and the exported visibility image.
AS allocation, build barriers and fence retention stay inside `NativeRayScene`'s
recorder. No readback occurs between these stages. The proof reads final images
only to verify pixels. `GpuRenderer2DBackend::record_native_shadow` is an internal,
experiment-only hook that flushes pending 2D geometry, records into the current
frame and retains the texture wrappers. It does not expose a public native API.

`NativeRayShadow` supplies the exact camera that produced the standalone geometry
attachments, a direction **toward** the light, maximum ray distance, normal offset
and minimum ray distance. The recorder copies a 96-byte push-constant block into
the command buffer for each dispatch, so subsequent camera/light edits do not
change queued parameters. It validates finite/invertible camera matrices, finite
nonzero direction, nonnegative offsets/minimum distance and a finite maximum
greater than the minimum before native recording. Directions are normalized on
the CPU. Admission refusal leaves the frame usable.

`shadow.comp.glsl` converts top-left pixel centres to clip X/Y, preserves reverse-Z
depth in [0,1], and applies the inverse unjittered view-projection matrix followed
by the homogeneous divide. This handles perspective, orthographic, cropped and
moved cameras. Background depth zero produces visibility one. Signed octahedral
world normals offset the ray origin into the light's hemisphere, including the
back of a two-sided receiver. The offset and both distances use world units; ray
distances are measured from the displaced origin. Defaults are 100 maximum, .001 minimum and .002 normal
offset. Rays use opaque first-hit queries with the cache's existing sidedness
policy. Output RGB is binary linear visibility (one visible, zero blocked); alpha
is one. This is a deterministic hard-shadow baseline.

`shadow.frag.glsl` uses the existing `KIN_DIRECT_LIGHT` material callback and one
extra sampled texture. It replaces visibility only for `KIN_LIGHT_SUN` when the
material receives shadows. The stock BRDF, fill/point/spot lights, ambient/IBL,
emission and output conversion keep their own terms. Disabling the material's
visibility parameter or `receives_shadow` shades the receiver without this sun
shadow. The proof uses matching stock-material source geometry for RT admission
and custom materials only for the surface consumer; it does not bypass the cache's
refusal of arbitrary custom casters.

Scope remains one selected directional light, static stock opaque caster geometry,
single-sample unjittered world geometry and matching receiver/output extents.
Callers must keep camera, geometry, visibility and surface versions aligned.
The material fixture samples by fragment pixel at that extent; it is not suitable
for transparent/overlay receivers, TAA or mismatched projections. Stock selection
and raster fallback are described below; temporal filtering, soft-light sampling
and denoising remain later work.

## Experimental stock renderer selection

The experimental build adds a provisional C++ device opt-in and per-scene sun
selector. Normal builds omit these fields/arguments; defaults retain raster:

```cpp
Renderer2D renderer(make_render_backend(window, false, true, /*native_ray_query=*/true));
Renderer3D r3d(renderer);
auto view = r3d.create_view(size, {.samples = 1}).value_or({});
scene.lights.ray_query_shadow.enabled = true;
scene.lights.ray_query_shadow.max_distance = 100;
// Keep the ordinary nonempty lights.shadow_area and a sun that casts shadows.
if (!r3d.render(view, scene)) return;
const auto& status = r3d.debug_stats();
// status.ray_shadow_active; status.ray_shadow_fallback (owned reason, empty when active/off).
```

Device creation still falls back to baseline Vulkan when optional RT feature
initialization fails. A device created without the opt-in uses raster even if a
scene requests RT. These C++ experiment settings are not serialized/editor/Lua
quality options. `max_native_bytes` defaults to 32 MiB per view; the existing 64
mesh/1,024 instance limits remain. Each view owns a cache and full-size RGBA8
visibility image. The compute shader is embedded in the engine binary; deployed
copies do not depend on a build-tree shader path.

Selection runs before sun-map fitting and caster culling. Active RT skips raster
sun-map allocation/draw requests and the short contact-shadow march. It uses the
stock D32F/RG16F prepass (shared with AO) and feeds visibility through the existing
screen-space sun binding. Stock BRDFs, material receive-shadow flags, other lights,
ambient/IBL, emission and sun-shadow strength keep their existing semantics.
Geometry and ray work remain inside the stock prepass graph operation with real
native barriers; there is no new public graph resource kind or material slot.

Known unsupported input takes the ordinary raster path with an owned diagnostic:
missing RT device features, native budgets/admission failure, invalid ray settings,
MSAA, TAA, partial views, nonopaque/custom receivers, unsupported casters, overlays,
particles/weather, GI/borrowed GI, fog and decals. Inactive suns/empty shadow areas
retain the ordinary unshadowed behavior. A second recording that depends on a
first unsubmitted AS build takes raster fallback. Supported stable frames reuse
submitted structures; disabling RT drops cache/visibility references and lets
in-flight work retire through its fences. The per-view pipeline can remain cached.

A recording/device failure after GPU work starts cannot safely change rendering
paths: it fails the render instead of publishing an unshadowed success. Native
callback failures still poison the frame under the existing cancellation contract.
Device-loss and failed fence allocation have not been fault-injected.

`RenderDebugStats3D` reports active/fallback status. Active RT frames also report
cumulative submitted BLAS/TLAS builds observed at recording time, and current/peak
native buffer bytes; these counters are zero on off/fallback frames. The
current frame's newly recorded build counts appear only after successful submission
and a subsequent observation. `feature_bytes` includes the RT visibility image;
native buffer accounting remains separate and participates in the device ledger.
Driver pipeline/descriptor memory and SDL cycle backings are outside those estimates.

The stock fixture checks sun-only pixels, `receives_shadow=false`, stable camera
motion, AO sharing, resize, empty scenes and queued recordings. It compares fallback
images byte-for-byte against explicit raster selection for a baseline-only device,
cutout/transparent geometry, TAA, allocation budgets and invalid distances.

## Whole-frame measurement

Run the existing executable separately from validation, on hardware and with a
virtual display large enough for the requested window sizes:

```sh
xvfb-run -a -s '-screen 0 2560x1440x24' \
  out/build/dev/bin/kin_vulkan_access_probe --benchmark-stock \
  > out/runs/vulkan-stock-shadow-20261111/benchmark.log 2>&1
```

This uses stock `Renderer3D::render()` for a floor and 400 retained cube instances,
one directional sun, 2,048-square raster shadow map, one sample, and no AO/TAA/GI,
fog or postprocessing options. The view and window both render at 1,280×720 or
2,560×1,440. All modes use the same RT-enabled device: raster with map caching off,
raster with caching on, and RT. Each mode uses a fresh preallocated view. The first
render is recorded separately, followed by at least 500 ms/12 warm-up frames and 240 samples.
`BENCH_SAMPLE` lines retain per-frame wall/CPU recording times; `BENCH_CSV` lines
contain first-render, p50/p95 frame and CPU-p50 times plus memory/build counters.

The measured interval starts before clear/render, includes submission/presentation,
and ends after `wait_idle()`. It contains no readback and serializes frames, measuring
CPU-plus-GPU completion latency, not GPU timestamp duration or pipelined throughput.
First render includes native pipeline/AS startup but excludes view allocation and
is affected by prior driver/shader caches. Steady RT samples assert unchanged build
counts; cached raster asserts a map hit. Hard RT and filtered raster shadows have
different edge filtering, so these timings alone are not a quality/performance signoff.

Measured on 11 November 2026, RTX 4080 Laptop GPU / driver 580.178.04, Release
development configuration with SDL dynamic API enabled, hidden X11/mailbox window.
Two runs with the warm-up/sample protocol above produced these median completion
latencies (range of the two per-run medians, milliseconds):

| Mode | 720p | 1440p |
| --- | ---: | ---: |
| Raster, map rebuilt | 0.217–0.238 | 0.601–0.603 |
| Raster, map cached | 0.205–0.206 | 0.568–0.577 |
| RT | 0.302–0.341 | 0.943–0.950 |

RT was slower than both raster paths in this static fixture. Its first render was
5.80 ms at 720p and 7.79–9.19 ms at 1440p with prior driver/shader caches present.
Native buffer current/peak usage was 206,720 bytes; RT geometry/visibility target
payload was 10.55 MiB at 720p and 42.19 MiB at 1440p. Both runs held at two submitted
BLAS builds and one TLAS build throughout steady samples. Payload is not measured
physical residency. Different filtering and this small static scene limit the
comparison; it does not establish general game throughput or a hardware win.
GPU telemetry snapshots were 80–81°C at idle clocks before/after runs; in-run clock
and thermal behavior were not controlled. A short pilot run preceded the retained
240-sample runs and is excluded from the table. Aggregates, all raw samples and
telemetry are in `out/runs/vulkan-stock-shadow-20261111/benchmark-{2,3}*` and
`gpu-{before,after}.txt`.

## Blockfield real game case

The existing Blockfield executable now has `--shadow-mode raster|rt`; its ordinary
presets keep their behavior. The comparison uses the actual seeded voxel terrain,
mesher, chunk streaming, Jolt collision rebuilds and flight/edit route. Its bounded
PBR sun/sky profile disables fog/TAA/MSAA/local lights, enables cached raster sun
maps and defaults to distance three (49 resident chunks). Both modes request the
same RT-capable device and retain the same source geometry. `WindowedAppConfig`'s
experimental `native_ray_query` flag forwards device creation through ordinary and
driven-server startup, before meshes are created. A requested RT frame with a
fallback diagnostic aborts the comparison.

Run [the game comparison](../../examples/README.md#experimental-vulkan-sun-comparison)
with `examples/blockfield/run_ray_compare.py`. Two repeats alternate raster/RT order
at 720p and 1440p, each with 180 stationary/loading warm-up and 900 measured frames.
Paired rows check source mesh revisions, resident geometry, world hash, edits,
streaming, main draw/triangle counts and camera position, orientation and FOV.
RT rows check admission on every frame, 32 MiB native budget and unchanged submitted
AS build counts across camera-only changes, allowing the documented one-render
observation lag. The runner reuses the existing bounded sequential process helper;
it does not build a separate terrain or renderer workload.

On the RTX 4080 Laptop GPU / driver 580.178.04, all eight full-route runs matched
source state. Every RT run completed 1,080 active frames, including 29 block edits,
56 chunk evictions, 149 source-mesh/BLAS builds and 156 TLAS builds. Each run checked
792 moving-camera/unchanged-source frames without extra AS builds. Peak native
buffer usage was at most 5.57 MiB, below the 32 MiB limit. The input smoke tests also
passed movement/jumping, mining/placement, FOV/distance controls, save/reload and
streaming in the RT and raster profiles and the unchanged basic preset.

Ranges across two repeats, milliseconds of real frame interval (the game runs
unpaced with the existing bounded in-flight submission/timing system):

| Size | Raster p50 | RT p50 | Raster p95 | RT p95 | Raster mean | RT mean |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 720p | 0.326–0.343 | 0.340–0.344 | 1.960–2.029 | 3.632–3.733 | 0.547–0.564 | 0.747–0.757 |
| 1440p | 1.362–1.374 | 1.244–1.328 | 1.900–2.023 | 4.069–4.136 | 1.409–1.410 | 1.511–1.590 |

The lower 1440p median is not an overall win: RT has worse means and tails at both
sizes. Source-change frames show RT CPU render-submission medians of 1.09–2.25 ms,
versus roughly .06–.12 ms with unchanged source. These spikes coincide with chunk
and AS replacement. Investigating native allocation/scratch/snapshot reuse is the
next performance target. This is an observed correlation, not isolated GPU build
timing or proof that one allocator call explains the whole spike.

Frame telemetry includes gameplay, deterministic worker waits, rendering, HUD,
submission and presentation. It uses real wall intervals and CPU callback wall
work; it does not insert the stock microbenchmark's per-frame `wait_idle()`. Delayed
fence timing lacks source-frame attribution, so the comparison does not report
GPU percentiles. Shader/sky setup is warmed; clocks and thermals are uncontrolled.
Hard RT and filtered cascades differ at shadow edges. These results do not establish
quality parity or general game throughput outside this controlled preset.

Full-route and stationary captures at both sizes were visually checked. Four paired
captures have matching dimensions and identical sky regions, with different terrain
shadow pixels. Captures are qualitative evidence; no image score is treated as a
shadow-ground-truth oracle. Local evidence is under
`out/runs/vulkan-blockfield-20261111/final-comparison/`: raw CSV/JSONL frames, run
reports, process commands/RSS, paired-state checks, captures and `summary.json`.
Hardware core/synchronization validation covered 240 actual game frames; llvmpipe
synchronization validation covered a bounded 24-frame low-resolution loading case.
No validation errors/hazards were reported. `kin-blockfield`, `kin-runtime` and the
complete native proof passed. Experiment-disabled runtime/server/game syntax and
2D windowed-startup syntax checks cover the shared guarded boot flag.

### CPU attribution of the streaming difference

The follow-up reuses Kin's source profiler (`KIN_ENABLE_PROFILING=ON`, runner
`--profile --skip-captures`) with scopes around native preparation, resource
creation, memory allocation/free, retirement and command recording. Eight profiled
routes and eight unprofiled controls use the same alternating pairs and source-state
checks as above. Profiling changes wall timings; these runs attribute CPU work and
do not replace the previous throughput results. Controls varied in presentation
time, including one slower 1440p raster repeat. Host load/clocks were uncontrolled.

At 1440p, the two profiled RT repeats spent the following CPU wall time over 900
measured frames, after the 180-frame warm-up:

| Native operation | Calls per route | Total CPU ms, two-repeat range |
| --- | ---: | ---: |
| `vkFreeMemory` | 618 | 213.9–219.7 |
| `vkAllocateMemory` | 618 | 81.8–88.4 |
| Record native commands, including CPU build/dispatch encoding | 900 | 11.3–12.1 |

Those memory calls are disjoint; together they cost 295.7–308.1 ms, or
0.329–0.342 ms per measured frame averaged across the route. There were 100 new
BLAS and 106 new TLAS snapshots during measurement, each with three separately
allocated buffers (input, AS storage and scratch). About 91–96% of memory-call
time across all four RT routes occurred on a source-change frame or the next
frame. Retirement may be recorded against the preceding runtime frame, so this
cohort is descriptive rather than an exact GPU lifetime attribution.

The 1440p median game render-submission time was 2.075–2.083 ms on source-change
frames versus raster's 0.091–0.094 ms; unchanged-source medians were RT
0.113–0.116 ms versus raster's 0.092–0.096 ms. Native preparation's unchanged-source
median was only 0.019 ms. Allocation and destruction, rather than CPU command
encoding, are the largest measured native costs. Reusing input/storage/scratch
allocations and TLAS snapshots after their fences retire is the first optimization
target. The inclusive prepare, retire, constructor and buffer scopes overlap;
their totals must not be summed as independent costs. Memory destruction can also
run outside the `render3d.scene` scope.

An Nsight Systems 2025.1.3 Vulkan trace independently showed allocation/free API
cost, but captured no GPU workload rows. It warned that the installed Vulkan 1.4
runtime exceeds its newest supported 1.3 version. The trace therefore supplies no
ray shader or GPU AS-build duration. CPU `vkCmd*` recording time is not GPU execution
time. The source-attributed timestamp follow-up below supplies the GPU intervals.

Evidence is in `out/runs/vulkan-blockfield-profile-20261111/`: `source-profiles/`,
`control/`, raw Nsight report/SQLite, `analyze.py`, `attribution.json` and
`evidence.json`. The native proof, Blockfield suite and GPU geometry suite passed
after the scope additions; the foreign-backend geometry case skipped because this
test guards simultaneous live hardware devices unless explicitly enabled. No
rendering algorithm or allocation strategy changed in this measurement follow-up.


### Fixed-pool follow-up

The fixed pool replaces the allocation/free hotspot measured above. Across eight
new paired routes (four RT) and eight profiled routes (four RT), all source-state,
edit/stream, cache-reuse and RT-admission checks passed. Each RT run used two native
memory allocations during startup and zero frees during rendering. After 180 warm-up
frames, all 900 measured frames had **zero `vkAllocateMemory`, `vkFreeMemory`, new
BLAS/TLAS objects and descriptor allocations**. The source profiler independently
recorded no native memory-allocation/free events in those intervals. Every route
still submitted 149 BLAS and 156 TLAS builds, including loading, so this reuses
storage while retaining required geometry updates. Native reservation stays fixed
at 32 MiB, versus the earlier grow/destroy path's roughly 5.57 MiB peak.

The zero-allocation claim covers native Vulkan memory during rendering and the
measured game's warmed AS/descriptor objects. A different workload can require new
AS objects or CPU bookkeeping up to pool limits when capacities grow; it still
cannot allocate additional native buffer memory. Game, SDL and profiler host
allocations are outside this claim. Disabling/clearing the cache releases its two
allocations after fences complete; re-enabling starts another pool.

At 1440p, profiled RT source-change render-submission medians were 0.243–0.252 ms,
versus the earlier capture's 2.075–2.083 ms. Native preparation totaled 17.6–19.7 ms
across 900 frames, versus 208.2–238.8 ms before. Allocation/free calls fell from
618 each to zero in that window. These wall-time observations came from separate
captures with uncontrolled host load/clocks; allocation counts are the direct
acceptance check, and no overall FPS or isolated GPU speedup is claimed.

The extended scene proof verifies 96 replacement meshes with varying geometry
capacity, canceled slot retries, queued old/new geometry visibility, fixed-arena
exhaustion/recovery, warmed object reuse and complete arena retirement. Native,
Blockfield and geometry suites passed. The full native proof passed hardware and
llvmpipe synchronization validation; hardware core and synchronization validation
also covered each full 1,080-frame game route. A bounded llvmpipe game case and RT /
unchanged-basic input smoke tests passed. Eight world captures (stationary/end route,
both modes and sizes) match the pre-pool images pixel for pixel after excluding the
resolution-scaled dynamic HUD.

Evidence: `out/runs/vulkan-blockfield-zero-alloc-20261111/` contains paired runs,
source profiles, captures/pixel checks, `attribution.json`, validation summaries,
smoke results, build/test logs and `evidence.json`.


### Source-attributed GPU timestamps

`Scene3D::debug.native_gpu_timestamps` opts the stock renderer into a fixed query
pool per view on the experiment's RT-capable Vulkan device. The Blockfield runner
selects it with `--gpu-timestamps`; the executable uses `--gpu-metrics FILE` with
`--shadow-mode raster|rt`. Normal runs create no timestamp pool. ABI 3 adds queue
family identity and a timestamp-only bridge entry point, retaining pass/device/
submission guards. No native command-buffer handle is exposed to game code.

Each pool holds nine slices of 16 timestamp queries. Cached ownership tickets pin
it through the existing submission/cancellation path. A slice is reset/reused only
when its previous frame releases ownership; query pressure skips a sample and
increments a counter. Collection reads completed slices with 64-bit values and
availability flags, without `WAIT_BIT` or a per-frame idle wait. Queue-family
`timestampValidBits` and device `timestampPeriod` govern wrap masking and conversion.
Unsupported clocks report a diagnostic. The probe checks canceled/unsubmitted
samples, reset/reuse, 36-/64-bit wrap, active-pass rejection, all nine completed
results in one batch and bounded pressure without spill allocation.

Marks bracket raster sun maps, receiver depth/normals, BLAS builds, TLAS builds,
ray dispatch, main terrain/sky shading, HDR output and the inclusive stock graph.
Skipped/cached phases have no mask bit. AS counts come from the recorded callback,
not the following frame's observed counters. `*.gpu.csv` contains zero-based source
and observation frames. The runner joins each sample to its original CSV state
and verifies submitted build deltas. All eight timed routes produced 897 of 900
measured source frames: the final three were not polled after loop completion;
no shutdown timing drain is performed. No interior
frames were missing and no query samples dropped.

These are [bottom-of-pipe timestamp boundary intervals](https://docs.vulkan.org/refpages/latest/refpages/source/vkCmdWriteTimestamp.html),
including barriers/scheduling rather than isolated active shader cycles. Timestamp
writes can affect overlap. The view total contains the phase intervals; do not add
it to them. Separate untimed controls are retained, and their wall-time variation
prevents a precise observer-overhead or overall throughput claim. Reading debug
stats itself never polls GPU queries; collection occurs during the next render.

Ranges of GPU medians across two alternating repeats, milliseconds on the same
RTX 4080 Laptop / driver 580.178.04 (reported period 1 ns, 64 valid bits):

| Phase | 720p raster | 720p RT | 1440p raster | 1440p RT |
| --- | ---: | ---: | ---: | ---: |
| Raster sun maps, when drawn | .055–.060 | — | .063–.071 | — |
| Receiver depth/normal prepass | — | .035–.036 | — | .086–.094 |
| Ray dispatch | — | .091 | — | .318–.335 |
| Main shading, including terrain and sky | .256–.300 | .219–.220 | 2.312–2.469 | 1.982–2.044 |
| HDR output | .022–.024 | .022 | .085–.090 | .070–.071 |
| Inclusive stock graph | .339–.395 | .407–.420 | 2.496–2.646 | 2.511–2.621 |

On the 106 measured rebuild frames per RT route, the median of the combined
BLAS+TLAS intervals was .454–.457 ms at 720p and .462–.463 ms at 1440p. Their masks
were absent on reuse frames. All 100 measured BLAS and 106 TLAS builds were
attributed to their original source frames. Main shading is the largest overall
budget. RT's lower main-pass time offsets much of the extra ray/prepass work; GPU
AS construction still creates the rebuild spikes. A terrain BLAS fast-build/fast-trace
A/B is the next focused RT experiment, measuring its effect on both build and ray
intervals. General main-pass optimization needs a further terrain/sky split.

All timed routes retained zero native buffer allocation/free and zero new AS /
descriptor objects after warm-up, with one timestamp query pool per view. Hardware
core/synchronization validation covered the full RT route, and synchronization
validation covered the raster route too. Both modes ran bounded llvmpipe timing
cases. The complete probe passed hardware/software synchronization validation;
Blockfield, geometry and runtime suites and RT/unchanged-basic input smoke tests
passed. Eight captured world regions match the pre-timestamp renderer after
excluding the scaled dynamic HUD.

Evidence: `out/runs/vulkan-blockfield-gpu-timing-20261111/` contains timestamp and
untimed paired runs, source-joined summaries/raw GPU CSV, captures, validation and
regression logs and `evidence.json`. The earlier delayed fence estimate remains a
separate metric; it is not substituted for these query results.


### BLAS build preference comparison

`Lights3D::ray_query_shadow.blas_fast_build` selects Vulkan's
[fast-build preference](https://docs.vulkan.org/refpages/latest/refpages/source/VkBuildAccelerationStructureFlagBitsKHR.html)
for BLAS only; false retains fast-trace. TLAS always uses fast-trace. Each immutable
pool uses the same flags for size queries and build commands. Changing the setting
recreates the scene cache; old fence-held pools retire normally. This is a cold
reconfiguration, while constant-policy rendering retains the zero-allocation path.
The debug result reports the actual cached BLAS build flag.

Blockfield exposes `--blas-mode trace|build` with `--shadow-mode rt`. The existing
runner's `--compare-blas` enables GPU timestamps and compares both settings. For
example, after the ordinary experiment build:

```sh
xvfb-run -a -s '-screen 0 2560x1440x24' python3 examples/blockfield/run_ray_compare.py \
  out/build/dev/bin/blockfield out/runs/blockfield-blas-compare --compare-blas --repeats 4
```

Four alternating pairs at each of 720p/1440p ran the same 180 loading/warm-up and
900 measured frames. All sixteen routes matched source geometry, main visibility,
camera, edits and stream state. Reports verify requested and applied preferences.
Paired GPU comparisons join common source frames, require matching masks/build
counts, and separate build/reuse cohorts. Each pair had 897 common measured frames,
including all 100 BLAS and 106 TLAS builds. All sixteen runs retained two startup
buffer allocations, zero frees, zero new warmed AS/descriptor objects, a fixed
32 MiB buffer reservation, one query pool and zero query drops. Four stationary /
end-route image pairs have identical world pixels outside the scaled dynamic HUD.

Median of four per-run GPU medians, milliseconds (the same NVIDIA host/driver):

| Phase | 720p trace | 720p build | 1440p trace | 1440p build |
| --- | ---: | ---: | ---: | ---: |
| BLAS construction, active builds | .325 | .288 | .385 | .329 |
| TLAS construction, active builds | .103 | .103 | .118 | .116 |
| Ray dispatch, every sampled frame | .085 | .094 | .349 | .375 |

Fast-build lowered the BLAS median in every pair: 11–12% at 720p and 11–21% at
1440p. Ray medians increased in every pair: 8–11% and 2–13%, respectively. The
construction benefit occurs on 100 of 897 sampled frames; traversal runs on every
sampled frame. The measured mean of combined BLAS+TLAS+ray intervals was higher
with fast-build in three of four pairs at each resolution. Paired mean deltas
(build minus trace) ranged from -.016 to +.061 ms/frame at 720p and -.083 to
+.029 ms/frame at 1440p. These means include scheduling outliers; this is no
consistent net win and does not justify changing the default.

Whole-view timing also varied substantially, including phases whose policy was
unchanged. Clocks and other GPU scheduling were uncontrolled. The results establish
this build/traversal tradeoff for this route, not a general hardware ranking or
controlled FPS gain. Fast-trace stays the default; fast-build remains an experimental
opt-in for other mesh lifetimes/workloads. Main shading is still the larger overall
budget, and a terrain/sky split is the next general profiling target.

The full scene-cache regression runs both policies through replacement/growth,
cancellation, queue overlap, budget failure/recovery, slot reuse and timestamp
checks. The stock proof switches a live view to fast-build and back, verifying
cache invalidation, applied flags and pixel parity. Hardware core/synchronization
validation covered the full fast-build route; synchronization validation also
covered fast-trace. Both ran bounded llvmpipe game cases, and the complete probe
passed hardware/software synchronization validation. Blockfield, geometry and
runtime suites, both policy input smoke tests, and the legacy raster/RT runner
path passed.

Evidence is in `out/runs/vulkan-blockfield-blas-20261111/`: raw paired CSV/GPU
samples, per-source/cohort deltas in `pairs.json`, reports/captures, pixel checks,
validation summaries, regression logs, `attribution.json` and `evidence.json`.

### Larger opaque Bistro geometry benchmark

`kin_vulkan_scene_bench` isolates larger BLAS construction and traversal using
the same stock sun ray-query path, pool and GPU timestamps as Blockfield. Its
separate process/CLI accepts bounded external geometry without adding benchmark
controls to a game or changing renderer contracts. `prepare_bistro.py` reads the
existing Bistro port's baked content; it downloads nothing and commits no assets.

```sh
cmake --build --preset dev --target kin_vulkan_scene_bench
python3 -B experimental/vulkan_native_access/prepare_bistro.py \
  --content /path/to/baked/bistro/content --out out/runs/bistro-blas/geometry
xvfb-run -a python3 -B experimental/vulkan_native_access/run_scene_compare.py \
  out/build/dev/bin/kin_vulkan_scene_bench out/runs/bistro-blas/geometry \
  out/runs/bistro-blas/comparison
python3 -B experimental/vulkan_native_access/test_prepare_bistro.py
```

Use the existing experiment-enabled 3D configuration above. The default sweep is
100k, 500k and 1M actual input triangles, four equally sized meshes, and static
reuse or one mesh replaced every 1, 4, 16 or 60 frames. Parts are selected by
distance from Bistro's fixed start camera, retaining complete opaque parts where
possible; a final clipped part reaches the requested triangle count. Placements
are baked into world-space geometry, not extra instances of a shared stress mesh.
The four BLASes therefore contain 25k, 125k or 250k triangles each. The subsets
change scene coverage as well as complexity; this is not a fixed-image LOD study.

Cutout, transparent and additive surfaces, moving bodies, textures, custom
materials, GI, fog, TAA and MSAA are excluded. A neutral double-sided material,
single HDR view, fixed camera and directional sun keep the comparison within the
supported RT profile. This uses real scene geometry but is not the full Bistro
game or an image-quality comparison with its authored materials.

Each replacement uploads identical geometry into a new mesh identity, cycling
through one quarter of the scene. This forces a full BLAS build plus a TLAS build;
it does not exercise refitting or claim a particular game's update frequency.
CPU mesh creation/upload time is recorded separately. Native buffer memory uses
the same fixed 512 MiB arena for both policies, including input/storage/scratch
and spare slots. The renderer's ordinary 32 MiB default is unchanged. Warmed
native buffer allocation/free, AS creation and descriptor creation must stay
zero; replacing raster meshes still allocates CPU/SDL mesh resources.

The runner reuses Blockfield's sequential process/RAM guard and source-frame
policy comparison, with 180 warm-up and 600 measured frames, three alternating
pairs per case at 720p. It checks the exact requested rebuild schedule against
GPU build counts and next-frame cumulative counters, completed-sample coverage,
matching masks/source frames, fixed allocation counters and byte-identical policy
captures. Captures run after timing. It adds no timing-only GPU waits or per-frame
readbacks; the last few unresolved samples remain explicitly excluded.

`provenance.json` hashes the source level/models and every generated buffer;
`results.json`, `summary.json`, CSVs, captures, process commands/RSS and per-run
NVIDIA telemetry retain the comparison. Pass `--provisional` when concurrent GPU
work is known. Telemetry is evidence of load, not a guarantee of GPU exclusivity;
boundary timestamps include scheduling and can change with contention/thermals.

On 11 November 2026, the RTX 4080 Laptop / 580.178.04 completed all 90 runs
(45 pairs, 54,000 measured frames). The source contained 1,998,278 opaque static
triangles; 337,971 cutout/transparent/additive triangles were excluded. The
100k/500k/1M subsets retained 99,999/500,000/999,999 triangles from complete parts,
plus 1/0/1 triangles from one final partial part respectively. Every
measured frame retained two native buffer allocations, zero frees, 64 descriptor
sets and no warmed native AS/descriptor creation. Peak process RSS was 811.5 MiB.
All 15 decoded capture pairs were identical. Completed GPU samples were matched
by source frame, with only the unresolved tail excluded.

These timings are **provisional**: a concurrent CUDA training process occupied
about 9.5 GiB VRAM, another renderer was active during part of the work, and GPU
telemetry showed load/thermal pressure. The user explicitly selected collection
under this load. Unchanged raster phases also varied; this is not an idle-device
throughput result or a reliable crossover threshold.

At 1M input triangles, the mean combined BLAS + TLAS + ray boundary interval had
the following paired differences. Positive means fast-build took longer; each
column is a separate alternating pair, not a confidence interval:

| Replace one quarter of geometry | Pair 1, build minus trace ms/frame | Pair 2 | Pair 3 |
| --- | ---: | ---: | ---: |
| Never, after initial build | +0.948 | +0.548 | +0.270 |
| Every frame | -2.398 | +0.428 | -1.328 |
| Every 4 frames | +1.560 | -0.322 | -0.113 |
| Every 16 frames | +0.282 | +0.925 | +0.478 |
| Every 60 frames | +1.335 | +1.247 | +0.200 |

With a rebuild every frame, the BLAS interval shortened by 2.814/0.083/1.800 ms
per frame across the three pairs, while the ray interval grew by
0.412/0.495/0.457 ms. The unchanged main raster interval moved by
-0.310/+0.541/+0.122 ms. Larger geometry exposes construction/traversal costs,
but the combined result changes sign between repeats. Keep fast-trace as the
default and repeat the same cases on an idle GPU before choosing a rebuild policy.
CPU mesh replacement/upload costs are separate and prevent treating these GPU
interval deltas as complete game frame-time savings.

Evidence is under `out/runs/vulkan-bistro-blas-20261111/`: geometry provenance,
`sweep/` raw samples/captures/telemetry and paired summaries, `analysis.txt`,
`analyze.py` and `evidence.json`. The asset-free preparation checks and existing
native-access/GPU-geometry suites passed. Large-scene validation logs and effective
commands are retained alongside the timing evidence.
Hardware core validation covered 420 renders of the 1M-triangle every-frame
replacement case; hardware synchronization validation covered the same case under
both policies. Both policies also passed bounded llvmpipe synchronization checks
(32 renders, 100k triangles, 320 x 180). The Khronos 1.4.341 layer was confirmed
inserted, with synchronization shader-access analysis enabled; no validation
errors or synchronization hazards were reported. These are focused checks, not
full platform or complete Bistro game coverage.

### Raster versus RT on the same Bistro geometry

The same executable now accepts `--shadow-mode raster|rt` (RT remains the default).
`run_scene_compare.py --compare-raster` compares raster with RT fast-trace; its
original BLAS-policy comparison remains available without that flag. For example,
after preparing the geometry above:

```sh
python3 -B experimental/vulkan_native_access/run_scene_compare.py \
  out/build/dev/bin/kin_vulkan_scene_bench out/runs/bistro-blas/geometry \
  out/runs/bistro-raster/720p --compare-raster --triangles 1000000 \
  --height 720 --repeats 4
python3 -B experimental/vulkan_native_access/run_scene_compare.py \
  out/build/dev/bin/kin_vulkan_scene_bench out/runs/bistro-blas/geometry \
  out/runs/bistro-raster/1440p --compare-raster --triangles 1000000 \
  --height 1440 --repeats 4
python3 -B experimental/vulkan_native_access/test_scene_compare.py
```

Use a working X11 display or wrap each comparison with `xvfb-run -a`. Add
`--provisional` when collecting with known concurrent GPU work. The selected modes
use the same RT-capable device, retained CPU geometry, neutral material, camera,
sun, four meshes, 250-unit camera/ray reach and replacement schedule. Raster uses
four 2048-square cascades (Bistro's daytime map count/resolution), fitted over
250 camera units, with conventional 3x3 PCF and the existing exact shadow cache.
RT uses full-size depth/normals and hard sun visibility. This is a comparison of
those feature settings, not equal shadow quality or the full authored game.

Raster's cache first confirms two matching recordings, so changing a mesh may
redraw maps on both the replacement frame and the following unchanged frame.
The harness retains this behavior and validates actual draw/cache counters and
timestamp masks. Paired source-frame cohorts distinguish replacement, confirmation
and settled reuse; `shadow_work` is raster sun work versus RT prepass + BLAS + TLAS
+ ray work. The inclusive `view` interval is reported separately and contains
those costs; it is never added to them. All phases also retain means and p50/p95.

The CPU CSV adds actual shadow selection, map draws/cache/cascades, feature-target
bytes and the GPU memory ledger's texture/buffer/transfer payload. The latter is
an accounting estimate, including the native arena reservation, not physical VRAM
or driver allocations. Raster allocates no native AS pool; RT keeps its fixed
512 MiB stress-test pool. Both use the same CPU mesh creation/upload path, whose
time is separate from GPU view time. There are no timing-only waits/readbacks.
Each mode's captures must remain identical across replacement cadences; raster/RT
captures are retained for visual inspection and are allowed to differ.

On 11 November 2026 the same RTX 4080 Laptop / 580.178.04 completed 80 runs:
1M triangles, two resolutions, five cadences and four alternating pairs per case,
with 180 warm-up plus 600 measured frames each. Each pair shared 597–599 completed
GPU source frames; no interior frames were missing. Raster's mean inclusive GPU
view interval was lower in all 40 pairs. The table is the median of four run means,
in milliseconds per view, using only common source frames:

| Replace one quarter of geometry | 720p raster | 720p RT | 1440p raster | 1440p RT |
| --- | ---: | ---: | ---: | ---: |
| Never, after initial build | 2.15 | 3.48 | 3.17 | 7.46 |
| Every frame | 4.21 | 11.77 | 6.53 | 16.29 |
| Every 4 frames | 3.55 | 5.82 | 4.63 | 9.53 |
| Every 16 frames | 2.27 | 3.85 | 3.98 | 7.27 |
| Every 60 frames | 1.89 | 3.76 | 3.97 | 6.77 |

These are **provisional contended-GPU intervals**, not idle-device timings or
game FPS. The CUDA training process remained present at about 9.5 GiB VRAM, with
load/thermal variation visible in the retained telemetry and unchanged phases.
Typical-frame medians alone hide rebuild spikes: at 720p/every-four-frame updates,
the median of run medians was 3.35 ms raster versus 3.29 ms RT, while the means above
favor raster in every pair. Source-matched means/p50/p95, deltas and cohorts are
retained so neither that median nor a separately aggregated ratio becomes a
general speed claim.

For every-frame replacements, the median of run-mean BLAS+TLAS intervals was
8.79 ms at 720p and 9.42 ms at 1440p. Raster sun draws instead cost 3.50/3.30 ms;
RT's receiver prepass plus rays added 1.18/4.47 ms. These phase intervals include
scheduling under contention. Static raster reused its maps throughout measurement;
RT had no AS rebuilds there but continued its prepass/rays. This profile does not
show a performance advantage for RT. It still needs an idle-GPU repeat before
drawing conclusions beyond this workload and load condition.

The static GPU ledger payload was approximately 198.29 MiB raster versus
656.82 MiB RT at 720p, and 251.02 versus 741.20 MiB at 1440p. Raster's four D32 maps
account for 64 MiB. RT reserves 512 MiB for its arena and reports 10.55/42.19 MiB
for receiver/visibility targets. The arena supports large replacement meshes and
spares with zero warmed native allocation calls; this reservation is not a minimum
RT memory requirement. All 80 runs retained zero warmed native buffer allocation/
free, AS-object creation and descriptor creation; raster created none of those
native resources. Peak process RSS in the sweep was 829.5 MiB.

All 20 captures were stable across cadences within each mode. Raster/RT background
silhouettes matched exactly; their different shadow pixels were inspected at both
resolutions. RT preserves distinct thin-railing shadows with hard aliased edges;
the raster maps blur/bias those edges. No ground-truth quality equivalence or
temporal stability claim follows from this fixed-camera comparison.

Evidence is under `out/runs/vulkan-bistro-raster-20261111/`: `720p/` and `1440p/`
contain source-matched phase/cohort reports, raw CPU/GPU samples, captures and
per-run GPU telemetry. `analyze.py`, `analysis.txt` and `evidence.json` retain memory
and capture checks. The original BLAS-policy runner still passes its paired smoke
and identical-capture checks. Three asset-free comparison tests cover cached
raster admission, invalid timestamp-mask rejection and source-identity/cohort
joining; the native-access and GPU-geometry suites passed. Hardware core and
synchronization validation covered the 1M-triangle 1440p/every-four-frame case;
both modes passed hardware and bounded llvmpipe synchronization checks with shader
access analysis enabled and no reported errors/hazards. This is focused validation.

## Checks

The original triangle proof checks optional-initialization fallback using an unsupported extension,
ABI mismatch, bounded allocation failure, analytic triangle hit/miss pixels after
sampling through Kin's stock `GpuGeometryBatch`, repeated frames, output resizing
and cycling, native retirement, command cancellation, partial-recording failure and
invalid output admission. Eight frames use one static BLAS/TLAS owner. Raster clears
alternate receiver depth, background depth and a signed world normal pointing along
-X; the sampled output must change accordingly. This is a controlled input-binding
fixture, not general camera-depth unprojection or a scene-shadow implementation.
Additional checks release all texture wrappers and caller owners before submission,
move frames/devices, reject invalid input formats/extents/aliasing, refuse submission
of failed frames and retain a token beyond device teardown.

On 11 November 2026, both dynamic-API-enabled and direct SDL builds passed hardware
core validation, hardware synchronization validation and software synchronization
validation. Hardware: RTX 4080 Laptop GPU, driver 580.178.04. Software: llvmpipe
(LLVM 21.1.8). Khronos layer: 1.4.341.0, with shader-access analysis explicitly enabled
for synchronization checks. The existing renderer suite and startup-policy checks
also passed in the focused native configuration. This is not full 3D/platform coverage.

Native buffer allocations for the static owner were 9,472 bytes on the RTX and
83,000 bytes on llvmpipe. Runtime replacement and unreviewed dependency-source
rejection were checked separately. The current local `out/build/dev` configuration
disables unrelated optional engine components. The ownership/input follow-up is
validated in both SDL configurations; its local evidence is under
`out/runs/vulkan-native-inputs-20261111/`, including the existing renderer checks,
backend lifetime/input checks and experiment-disabled source checks.

For validation, use an installed Khronos layer or a separately unpacked layer package:

```sh
VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LOADER_DEBUG=layer \
  xvfb-run -a out/build/dev/bin/kin_vulkan_access_probe --require-rt
VK_INSTANCE_LAYERS=VK_LAYER_KHRONOS_validation VK_LOADER_DEBUG=layer \
  VK_VALIDATION_VALIDATE_SYNC=1 VK_VALIDATION_SYNCVAL_SHADER_ACCESSES_HEURISTIC=1 \
  xvfb-run -a out/build/dev/bin/kin_vulkan_access_probe --require-rt
```

Verify that the layer was inserted and inspect logs for validation errors and
synchronization hazards even if the process exits successfully. Retain logs and
effective environment settings under `out/runs/vulkan-native-access/`.

The 3D cache checks cover indexed/soup meshes, off-camera casters, 36 unchanged
frames without new builds, exposed and retained instance edits, mirrored/nonuniform
transforms, queued old/new snapshots, mesh replacement/removal, cancellation/retry,
refused materials/transforms and byte/instance limits. Cache release returns native
buffer bytes to zero after completion. Evidence for this follow-up is under
`out/runs/vulkan-native-scene-20261111/`, including direct build logs,
dynamic/direct validation environments and focused renderer/direct-cache/attachment-graph
checks, source-guard refusal and experiment-disabled syntax checks. The scene proof
passed hardware core and synchronization validation and llvmpipe synchronization
validation in both SDL API modes, without reported validation errors or hazards.

The directional-shadow fixture compares the GPU visibility image against an
independent camera-ray/plane intersection oracle. A raster-culled off-camera caster
shadows the visible receiver. Checks cover perspective/orthographic/cropped and
moved cameras, a translated/rotated world, non-workgroup-multiple resize, light
changes, distance cutoff, receiver self-intersection, parameter refusal/retry,
steady AS reuse and `receives_shadow=false`. A red sun, green fill, ambient light
and blue emission verify that shadowing removes only the sun's contribution.
The complete graph records before readback. Evidence is under
`out/runs/vulkan-native-shadow-20261111/` in this worktree.
Both SDL API modes passed hardware core/synchronization validation and llvmpipe
synchronization validation with shader-access analysis enabled and no reported
errors/hazards. Seven focused renderer, startup-policy, geometry/preparation,
material-input/lifetime and attachment-graph tests passed in each mode. Two live
foreign-device cases deliberately skipped on NVIDIA; both passed separately on
llvmpipe. Experiment-disabled syntax checks passed; corrected 2D-only checks are
recorded with the stock follow-up. This is focused
local validation, not a full platform or cross-vendor hardware matrix.

Stock integration validation and measurement evidence is retained under
`out/runs/vulkan-stock-shadow-20261111/`. Alpha-tested/skinned caster support,
transparent/jittered receiver support, public graph acceleration-structure resources,
cross-vendor hardware checks and broader performance/quality signoff remain separate work.

The stock follow-up passed hardware core/synchronization and llvmpipe synchronization
validation in both SDL API modes with no reported errors/hazards. Eight existing
renderer, startup-policy, direct-cache, geometry/preparation, material-input/lifetime
and attachment-graph checks passed in each mode. Experiment-disabled factory/backend
syntax and corrected 2D-only syntax checks passed. Shared SDL sources remain clean.


## Experimental triangle-hit probe GI

See [GI_FIXED.md](../../GI_FIXED.md) for the guide comparison, implemented blend
and voxel-lighting fixes, remaining work, validation criteria and measurement limits.

With both experimental build options enabled, set
`scene.global_illumination.probes.native_ray_query = true` and
`scene.global_illumination.emitters = GiEmitters3D::Probes`. The flag defaults off.
This replaces the voxel ray gather with closest triangle hits; it keeps the existing
voxel placement, probe scheduling, irradiance/distance histories,
classification and half-resolution resolve. Direct sun shadows remain raster maps.
Native gathering skips voxel lighting and its dedicated GI sun map unless the Radiance debug view needs them; that
debug view refreshes the whole volume, including strength-only emission edits made
while lighting was skipped. Voxel gathering and unsupported-scene fallback retain
voxel lighting. Fresh probe histories initialize the whole radiance volume before
voxel gathering, including the first render after switching back from native mode.
Native admission now runs before shadow-map planning. Failed native preparation
therefore still gets a voxel sun map in the same render. Cold native-only views
do not allocate that map; a map created by an earlier voxel/debug consumer stays
cached, and is refreshed on demand after caster or sun changes. Raster direct sun
shadows are unchanged.
It is a correctness/performance prototype, with no production material parity claim.

### Q6.2 textured probe hits

Static stock opaque and masked meshes support material colour, instance tint,
base-relative and independent emission, and two-sided surfaces. Mapped hits
interpolate mesh UVs and shading normals. Geometry still decides back faces and
ray offsets. Both probe and sun visibility rays test masked candidates against
the base alpha cutoff, including material and instance opacity. Plain opaque
instances require no candidate checks. The separate native camera-shadow
experiment still requires opaque casters.

The gather binds the raster base and emissive textures directly. Material UV
scale, offset, wrapping and filter settings apply. The explicit mip footprint
uses a quarter of the probe ray angular spacing, hit distance and the triangle's
UV-to-world area ratio. This isotropic estimate can soften distant foliage or
miss grazing-angle detail. Hardware decodes sRGB textures. The shader decodes sRGB bytes in UNORM views, including BC1, BC3, BC7 and ASTC 4 × 4. Like voxel GI, the bounce treats metals as diffuse
and ignores normal, occlusion and metallic-roughness maps. Raster shading keeps
its full material.

The mapped variant needs nonuniform sampled-image indexing and room for 128
map/sampler pairs plus three atlases. Repeated pairs share one slot. Devices
without that feature can still use plain hits. Changing a texture, sampler or
UV transform wakes adaptive probes while reusing geometry. Changing a draw
between opaque and masked updates the instance flags and rebuilds the TLAS.
A mesh on a mapped-capable native device retains 60 bytes of UVs and normals
per static level-zero triangle on the CPU. The native arena uploads those
attributes once per mapped BLAS slot. The scene uses at most 2,048 meshes and
2,048 instances. Set the per-view ceiling with `probes.max_native_bytes`.
See [Q6.3](#q63-scene-preparation-and-memory) for the allocation policy.

Unsupported maps, exhausted budgets, blending, non-white vertex colours,
custom surfaces, skinned/morphed/dynamic meshes, local/fill lights, sky or
environment maps, exact area emitters, particles, weather and overlays select
voxel gathering. Check `RenderDebugStats3D::ray_gi_fallback` for the reason.
Changing gather backend invalidates history. Native recording failures after
admission fail the frame.

The optional workload uses the external Bistro port's baked content directory
containing `level/level.json` and `models/`. In a native Vulkan build, run
the following from a writable capture directory with `BENCH` set to the
absolute path of `kin_vulkan_scene_bench`.

```sh
"$BENCH" --gi-bistro "$CONTENT" rt R1
"$BENCH" --gi-bistro "$CONTENT" voxel V1
"$BENCH" --gi-bistro "$CONTENT" off D
"$BENCH" --gi-bistro "$CONTENT" rt RT --track
"$BENCH" --gi-bistro "$CONTENT" voxel VT --track
"$BENCH" --gi-bistro "$CONTENT" off DT --track
```

The three 512 × 320 cameras use a daytime sun, black environment and the same
non-blended surfaces. Night-only placements and additive and blended parts are
excluded. Baked emission strengths use a fixed 0.02 scale. The native run allows
up to 1,536 MiB. Each prefix yields a CPU and a source-frame GPU timing CSV
and final images. For each 384-frame GI shot, compare frames 128–255 at rest
and 256–351 in motion. Compare the paired images from the separate tracking
runs at frames `i` and `606 - i` for `i = 255, 259, ..., 299`. Their readbacks
disturb timing. The GI-off control uses 16 frames per shot by default.
With `--track` it follows the same 384-frame sweep as both GI paths. Use
the matching GI-off image at each position to identify surfaces in shade.
The control also checks that the direct lighting agrees on the return trip.

### Q6.3 scene preparation and memory

A view with a probe budget above 32 MiB sizes its two buffers on first use.
The CPU collects each unique mesh in first-draw order and includes UVs and
normals if any of its draws uses a map. The allocator queries Vulkan for
bottom-level acceleration structure (BLAS) storage and scratch space using
each actual triangle count. It also accounts for nine top-level structures
(TLAS), material snapshots, query counters and alignment. The remaining
budget allows up to 8 MiB extra for inputs and 24 MiB for device storage.
These views skip preallocating eight spares sized for the largest mesh.
Small probe budgets and the camera-shadow path retain the fixed split of
one quarter host input and three quarters device storage.

The buffers stay fixed while the view uses this cache. Large changes to the
mesh set can exhaust its spare space even below the configured ceiling.
In that case the stock renderer uses voxel GI for that frame, releases the
cache through the existing retirement path and sizes a fresh one on the next
attempt. A scene above the ceiling stays on voxel GI. Check `ray_gi_native_bytes`
for actual allocation and `ray_gi_fallback` for rejected requests.

The mesh lookup table persists across frames. The renderer verifies mesh
lifetime, serial and content before reuse. Reordering draws changes instance
order without invalidating unchanged BLASes. The lookup table never determines
shader indices. The ordered draw list does, and queued snapshots retain
ownership of the structures they reference.

For a comparison, use independent processes and alternate build order.
Match GPU samples by source frame and compare CPU render-call times separately.
The CPU CSV's `payload` includes the native buffers. The GPU CSV's `blas` and
`tlas` counts show work in the source frame, while the CPU CSV reports builds
through the previous submission. Compare captures against the same gather path
with direct image equality, including the separate `--track` runs.

### Q6.4 probe input placement

Masked candidates and committed hits read positions, UVs and normals from
the input buffer on every gather. For probe budgets above 32 MiB, allocate
the required device storage for acceleration structures and scratch first.
Then prefer a device-local memory type for the input buffer that also allows
coherent CPU writes. Check the buffer's allowed types and heap sizes. If no local
memory type qualifies or the local allocation returns
`VK_ERROR_OUT_OF_DEVICE_MEMORY`, use a compatible coherent host type when
available. Smaller pools and camera shadows keep their original placement.

This can increase video memory use on discrete GPUs. The two buffer sizes,
allocation ceiling, mapping lifetime and snapshot retirement rules stay the
same. Compare device memory telemetry alongside Kin's tracked bytes. Use
the Q6.2 commands with identical assets, ray counts and camera paths.

### Q6.5 distance bounds for alpha-tested surfaces

A ray through a dense canopy can test hundreds of triangles after its mip
footprint has made every leaf transparent. For a square power-of-two BC3
texture with a complete mip chain, Kin bounds the alpha of the last two
levels at upload. Both levels fit in one block each. The bound includes
the explicit opaque selector and leaves two alpha codes of headroom below
the material cutoff. Other textures keep the full test.

The mesh cache records the smallest UV area per unit surface area across
all triangles. Degenerate triangles disable the optimization. A bound on
the instance transform's area expansion converts the result to world
space. Instances covering at least one UV tile per square unit before
material tiling can join the short-range group. Changing a texture or
cutoff across that eligibility boundary updates the TLAS instance mask.
The BLAS stays valid. UV and sampler edits only affect the query range.

For the smallest adjusted density `d` in the group and `n` rays per probe,
the existing footprint reaches the 2 × 2 mip at `sqrt(n / (pi * d))`.
The CPU adds 12.5% distance headroom. Unknown samplers, disabled mips,
anisotropy, nonzero sampler bias or an unusable range select the original
single traversal. With a valid range, a primary or sun ray checks all
geometry up to that distance. On a miss it traces the full interval again
with the short-range group excluded. The overlap avoids a gap at the
boundary. All other surfaces still participate at every distance.

Repeat the Q6.2 commands and compare against Q6.4 with the same sampler
settings and budget. The native proof covers near leaves, opaque surfaces
behind cutouts, changes to tiling, scale and mip filtering, secondary sun
blockers and the opaque BC3 selector.

### Q6.6 filtered cutout distance and frame timing

For the Q6.5 group, the CPU now also bounds the 4 × 4 mip. Let `a` be the
previous upper bound across 2 × 2 and 1 × 1, `b` the 4 × 4 bound and
`k = 255 * cutoff - 2`. Membership already guarantees `a < k`. With
linear mip filtering, a blend with weight `w` on the finer level has
alpha at most `a + w * (b - a)`. The cutoff is therefore safe one mip
earlier when `b <= k`, or `(k - a) / (b - a)` mips earlier otherwise.
Nearest mip filtering switches half a level earlier. A missing 4 × 4
level uses 255 as the upper bound.

For an advance of `f` levels, multiply each draw's UV density by
`2^(2*f)` before taking the group minimum. This scales its required
distance by `2^-f`. The two-code allowance, distance headroom, overlapping
queries and sampler restrictions still apply. The native proof checks
the different coverage of nearest and linear filtering and an opaque
selector in the last texel of the 4 × 4 block.

To compare frame pacing, run the Q6.2 commands while sampling GPU clocks
and power limits. The CPU CSV appends `start_unix_us` just before the timed
render call. The GPU CSV appends `reported_frame`, the CPU frame in which
the timing became available. Use the source frame's start and the end
of the reporting render call to locate nearby telemetry. These times
bound the work only approximately. Keep using the source frame for
camera windows and GPU durations.

### Q6.7 voxel block updates

Hardware and voxel probe gathering both use the distance field for probe
placement. When a window gains a slab, the voxelizer now distributes the
wide triangles of each 64-triangle run across up to four teams. A single
wide triangle retains the full workgroup. The material pass checks the
owner selected by the coverage pass, which already tested triangle overlap
and cutout alpha. Keep the dirty-block check in both passes. Entries
outside the updated blocks can hold unrelated scratch data.

The jump flood seeds every voxel of each disjoint flood box before reading
any temporary seeds. Only the persistent textures need toroidal addressing.
Scratch addresses use window coordinates and a level offset. The final
round writes distances only inside the write box and produces no seeds.
The five rounds, search radius, tie breaking and placement rules are unchanged.

Use both Q6.2 gathering modes. In each moving window, join the CPU CSV's
`blocks` column to the GPU CSV by source frame. For these cameras, frames
287, 320, 640 and 735 each rebuild 96 blocks. Compare their view times
separately as well as keeping them in the usual motion percentiles.
In `kin_render3d_tests test_gpu_gi_scene_scrolls`, moving one slab in
each direction must reproduce a fresh build byte for byte, including
distances and material data in a 96 × 64 × 96 window.

### Q6.8 pacing the Bistro comparison

The Q6.2 commands run uncapped by default. To compare GPU work at a
similar submission rate on a laptop with variable clocks, add `--fps N`
to the benchmark. Use a positive integer. For example, run both modes
with the same limit and separate output prefixes.

```sh
"$BENCH" --gi-bistro "$CONTENT" rt paced-rt --fps 240
"$BENCH" --gi-bistro "$CONTENT" voxel paced-voxel --fps 240
```

After presenting, the benchmark waits until one frame period has passed
since the start of the render call. A frame that overruns its period
does not borrow time from the next frame. The wait is outside `cpu_ms`
and the GPU timestamps. Frame numbers, camera motion, GI settings and
CSV columns are unchanged. Keep `--track` in a separate run.

Check the actual spacing of consecutive `start_unix_us` samples. A cap
sets a minimum interval and the wait can overshoot. Report that spacing
alongside the GPU view time. A lower GPU time under a cap can coexist
with fewer frames per second. Interleave capped and uncapped runs, and
record both core and memory clocks, power limits and temperature.

For the street motion check, frames 641 through 734 exclude the two
slab updates. Compare these same 94 source frames across runs. Keep the
updates in the ordinary motion window. The clock readings near a frame
are approximate and several frames can share a reading.

### Q6.10 probe coverage on the Bistro sweep

The street camera puts the far façade near the end of the original probe
window. Use `--grid` to compare wider coverage at the same ray budget.

| Grid | Cells per level | Cell size | Probe spacing | Horizontal width | Total probes |
|---|---|---|---|---|---:|
| `base` (default) | 96 × 64 × 96 | 0.5 m | 2 m | 48 m | 9,216 |
| `coarse` | 96 × 64 × 96 | 0.75 m | 3 m | 72 m | 9,216 |
| `wide` | 128 × 64 × 128 | 0.5 m | 2 m | 64 m | 16,384 |
| `two-level` | 96 × 64 × 96 | 0.5 and 1 m | 2 and 4 m | 48 and 96 m | 18,432 |

Each grid updates 1,024 probes per frame with 32 rays each. The two
levels share that budget, so a probe can take longer to refresh. The
setting applies to both `rt` and `voxel`. GI-off runs have no probe grid.

```sh
"$BENCH" --gi-bistro "$CONTENT" rt base --track
"$BENCH" --gi-bistro "$CONTENT" rt outer --grid two-level --track
"$BENCH" --gi-bistro "$CONTENT" rt timed --grid two-level --fps 240
```

Compare the two settled street images in the 56 × 108 rectangle starting
at (266, 65) from the top left. Check the near wall at (363, 45), 95 × 128,
and all the paired views too. Measure frame times without `--track` and
include block updates. Their frame numbers depend on the grid.

### Q6.11 street travel and lighting response

Use `--response step` to run a single 3,840-frame street shot. The
camera moves 12 m along X and back. After it stops, the sun dims to
10% and then returns to full strength. `bright` and `dim` hold the sun at
the respective intensities throughout the same path. Omitting the option
retains the original three shots. Keep separate output prefixes.

```sh
for grid in base two-level
do
    for light in step bright dim
    do
        "$BENCH" --gi-bistro "$CONTENT" rt "$grid-$light" --grid "$grid" --response "$light" --track
    done
    "$BENCH" --gi-bistro "$CONTENT" rt "$grid-timed" --grid "$grid" --response step --fps 240
done
"$BENCH" --gi-bistro "$CONTENT" off direct --response step --track
```

| Frames | Step run |
|---|---|
| 0–383 | Warm up at the street camera with full sun |
| 384–623 | Move 5 cm per frame from X = −14 m to −2 m |
| 624–863 | Return at the same speed |
| 864–1279 | Hold the starting pose |
| 1280–2559 | Hold the dim sun |
| 2560–3839 | Restore full sun |

The frame numbers in both CSVs are zero-based. With `--track`, compare
frames `i` and `1246 - i` for `i = 383, 393, …, 613`. The benchmark also
captures three frames on either side of every 2 m of travel. Use the
`blocks` column to locate updates. The base window scrolls in 4 m
increments and the second in 8 m increments. Compare each change with
neighbouring frames and the same camera movement with GI off.

The light changes are sampled at offsets 0–15 and then every 16 frames
through 1264. Frame 2559 ends the dim hold. The final unsuffixed street
PNG is frame 3839. Compare each step image with the constant-light
control for that frame, using the same grid. The control images retain
the same camera and probe update sequence. Measure timing separately
without `--track`, with and without the cap.

### Q6.12 adaptive sunlight history

Set `scene.global_illumination.probes.native_adaptive_history` to respond
to changes in sunlight and [emission](#q615-changing-emission). It defaults off, requires
native gathering and works with or without `native_adaptive_updates`.
The latter controls classification and skipping. The history option
preserves the schedule, ray budget, visibility moments and probe age.
Voxel fallback always uses normal history.

The first native render with the option enabled establishes a baseline.
Divide the largest absolute channel change in linear sun RGB since the
last render by the largest channel in either colour (at least 0.0001).
A fraction above 0.1 starts a new response. Q6.12 initially used the
fraction directly as the weight of the new light. Q6.13 also responds
to direction and adjusts recovery as described below.

Compare against the [same street controls](#q611-street-travel-and-lighting-response)
with the option off. The only extra benchmark argument is `--adaptive-history`
for `rt`. For example, run the following in a fresh output directory.

```sh
"$BENCH" --gi-bistro "$CONTENT" rt fixed --grid two-level --response step --track
"$BENCH" --gi-bistro "$CONTENT" rt adaptive --grid two-level --response step --adaptive-history --track
```

Compare pre-step images byte for byte. Measure the error against the
matching held-light images throughout each transition. Check variation
during recovery and late in each hold. Omit `--track` for timing.

### Q6.13 changing sunlight and mixed illumination

The direction trigger compares the normalized direction to its value
at the last trigger or initialization. A chord longer than 0.1 (about
5.7 degrees) with a peak channel above 0.0001 counts as a turn. Small
rotations accumulate. Changing only the length of the vector has no effect.

The initial weight of the new light is the smoothstep of the colour
fraction between 0 and 1, with a minimum of 0.5 on a turn. For weight
`w`, the old irradiance counts as `1/w - 1` samples. Add one per full
level of round-robin slots, then two per level after the first two
sweeps. New-probe priority slots do not advance the count. With `n`
prior samples, the level retains at most `n/(n+1)` of the old light,
subject to the usual young-probe and hysteresis limits. The cap applies
to a whole batch on that level. In Q6.13 it also shortened the history of
steady lamps and signs. [Q6.14](#q614-separate-sunlight-history) limits
the sunlight cap to indirect sunlight. Changes to ambient light or
emission alone do not trigger this cap.

The [street benchmark](#q611-street-travel-and-lighting-response) keeps
the same captures, camera, sample schedule and 3,840 frames. These extra
`--response` values use zero-based frame numbers.

| Value | Sun |
|---|---|
| `pulse` | Alternate 10% and full light every 128 frames from 1280 through 2559 for five cycles, then hold full light |
| `sweep` | Move the X component from +0.6 to −0.6 in 128 linear steps over frames 1280–1407, then back over 2560–2687 |
| `west` | Hold the mirrored direction throughout |

For `pulse`, compare each interval with `bright` or `dim`. For `sweep`,
compare with `west` from frame 1408 and `bright` from 2688, after each
move. Pass `--baked-emission` to keep the lamps and signs at their
original strengths instead of the 0.02 daytime scale. Apply the same
option to both controls. For example, to run the mixed test use

```sh
for light in pulse bright dim
do
    "$BENCH" --gi-bistro "$CONTENT" rt "mixed-$light" --grid two-level --response "$light" \
        --baked-emission --adaptive-history --track
done
```

### Q6.14 separate sunlight history

With `native_adaptive_history` enabled and no [group tags](#q616-independent-lamp-groups), each native lighting ray supplies
two answers. The first carries combined light and distance. The second
carries emission, sky light and their diffuse bounces. They share the
same hit, material evaluation, probe weights and visibility. A sky miss
contributes to both. The sun visibility ray is still issued at most once.
One-sided back hits contribute no light to either history.

The left half of the RGBA16F irradiance atlas stores combined light.
The right half stores the second contribution using normal hysteresis
unless an [emission change](#q615-changing-emission) shortens it.
During a sunlight response, subtract that contribution from each of
the new and previous combined values, clamp negative differences to zero,
then blend the two sunlight estimates using the level cap. Add the normally
filtered contribution back. When the weights agree, blend combined light
directly. The surface resolve always reads the combined tile. Feedback
reads both tiles in the same direction. Saturation and half precision
can hide weak sunlight beside very strong emission.

The second tile adds 512 bytes per stored probe. The second answer
array follows all primary answers in the same buffer and adds 16 bytes
per lighting slot. Classification rays have no second answer. With
adaptive updates, persistent state follows both arrays and convergence
requires both histories to settle. Placement and recovery reset both.
Switching atlas widths, including on voxel fallback, starts fresh probes.
The default and voxel paths keep a single tile.

Use the [mixed benchmark](#q613-changing-sunlight-and-mixed-illumination)
and its two held controls with the same build. Check the pre-switch
captures for equality. Compare error and variation in shaded regions
where steady emitters contribute, then repeat at the daytime emission
scale. Include the atlas and answer buffer in GPU payload measurements.

### Q6.15 changing emission

With `native_adaptive_history` enabled, compare each instance's linear
emission RGB with the previous native material snapshot. Divide the
largest absolute channel change by the peak channel across both colours
(with a floor of 0.0001). A change in the sampled emission texture,
version, sampler or UV transform counts as a full change. A base-relative
emitter without a separate emission map uses its base map for this check.

When the maximum change exceeds 10%, apply the [same recovery curve](#q613-changing-sunlight-and-mixed-illumination)
independently to the second tile on each level. The cap affects the
whole grid, including other emitters and ambient light in that tile.
The sunlight response has its own counter. Changing ambient light alone
does not start an emission response.

A switch from lit to completely dark has a faster path. It requires
black sky and ground ambient, unchanged geometry, material order and
maps, with only emission factors changing to zero. The gather keeps
sampling the previous factors using the same rays. The combined tile
shows sunlight alone as each probe updates. The second tile keeps the
estimate for the lamps, including their bounces. When the same group
returns, probes add that contribution back on their next visit.
Both switches wake settled probes. A different material snapshot or
geometry invalidates the hidden estimate. Untagged partial switches, a cold
start with the lamps already off and scenes with ambient light use the
ordinary emission response.

The second tile's negative alpha marks a hidden estimate and identifies
its material snapshot. Native feedback adds this estimate back only
for a matching snapshot. The surface resolve still reads just the
combined tile. The update stores the probe age in the combined alpha
as before. This uses the Q6.14 atlas and ray buffers without growing
either one.

The street benchmark changes all emitting draw strengths with
`Scene3D::set_draw_material`. Sunlight stays constant. With
`--baked-emission`, the on state uses the original material strengths.
The off state sets the strengths to zero, so voxel emitter membership
also changes. Use `bright` and `lamps-off` as the held controls.

| Response | Zero-based switch frames |
|---|---|
| `lamps` | Off at 1280, back on at 2560 |
| `lamps-pulse` | Off at 1280, then alternate every 128 frames through 2432 |
| `lamps-off` | Off from the first render |

```sh
for light in lamps lamps-pulse bright lamps-off
do
    "$BENCH" --gi-bistro "$CONTENT" rt "emission-$light" --grid two-level --response "$light" \
        --baked-emission --adaptive-history --track
done
```

Compare against the held image at the same frame and check that
`pulse` with steady lamps retains its existing sunlight response.
Omit `--track` for timing.

### Q6.16 independent lamp groups

Use `native_ray_query` and `native_adaptive_history` with
`GiEmitters3D::Probes`. Tag the materials before warming the view.
The two groups may use different strengths, colours and emission maps.
Untagged materials stay with skylight. For example, assign one material
to a shop window and the other to a street lamp.

```cpp
using Group = Material3D::EmissionGroup;
window_material.native_emission_group = Group::A;
street_material.native_emission_group = Group::B;
```

Use `Scene3D::set_draw_material` to change `emissive` on every
emitting draw in the group. Keep the tag when turning it off. Either
group can turn off, both can turn off, or the groups can swap in one
render. Sun, sky, ground ambient and untagged lamps keep contributing.
Tags are experimental C++ inputs. They have no effect on voxel GI or
when adaptive history is disabled.

Q6.16 applied switches as each probe updated. [Q6.17](#q617-dimming-and-tinting-lamps)
applies changes during shading, using the same four 8×8 tiles per
probe. The top row holds ungrouped lighting and its non-solar part.
The bottom row holds the two reference groups including their bounces.

The extra row costs 1,024 bytes per stored probe beyond Q6.15. Two extra
RGB answers in vec4 slots cost 32 bytes per scheduled lighting ray.
Classification keeps its existing slots and adaptive state follows all
four answer ranges. Placement clears the whole atlas entry. Changing
between tagged and untagged layouts starts the volume over.

The Bistro benchmark alternates the 96 emitting draws between A and B
in submission order. It keeps sunlight and linear ambient RGB
`(0.04, 0.05, 0.06)` fixed. Starting with both groups on, `groups`
visits the following states at 128-frame intervals from frame 1280.

| Frame | Active groups | Held control |
|---:|---|---|
| 1280 | B | `groups-b` |
| 1408 | Both | `groups-on` |
| 1536 | A | `groups-a` |
| 1664 | Both | `groups-on` |
| 1792 | B | `groups-b` |
| 1920 | Neither | `groups-off` |
| 2048 | A | `groups-a` |
| 2176 | B | `groups-b` |
| 2304 | A | `groups-a` |
| 2432 | Both | `groups-on` |

```sh
for light in groups groups-on groups-a groups-b groups-off
do
    "$BENCH" --gi-bistro "$CONTENT" rt "bank-$light" --grid two-level --response "$light" \
        --baked-emission --adaptive-history --track
done
```

Compare each switch with the held destination at the same frame.
Omit `--track` for timing. Check `lamps-pulse` and `pulse` separately
to cover untagged scenes.

### Q6.17 dimming and tinting lamps

Give each group a lit reference with the [Q6.16 tags](#q616-independent-lamp-groups).
For independent emission, copy the authored material each frame before
applying the new strength and colour. For example, with `t` between zero
and one, repeat these operations on the original materials for all
draws in their respective groups.

```cpp
auto dimmed = window_material;
dimmed.emissive *= 1.f - .875f * t;
scene.set_draw_material(window_draw, dimmed);

auto tinted = street_material;
tinted.emission_color = street_material.emission_color *
                        LinearRgb{1.f - .75f * t, 1.f - .5f * t, 1.f + .5f * t};
scene.set_draw_material(street_draw, tinted);
```

The renderer compares each instance's linear emission with its stored
reference. Within a group, all emitting instances must have the same
multiplier for each channel to within floating-point rounding. This
works with different colours, strengths and maps. A reference channel
of zero can stay zero. A nonzero channel can fade to zero and return.
Changes to the base colour of a base-relative lamp also affect its
albedo and require an ordinary material update.

The geometry, draw order, textures, samplers, UVs and other material
inputs must stay fixed. Inconsistent multipliers, a newly lit channel
without a reference, or a multiplier beyond 65,504 cause a fresh
snapshot. When replacing a scaled reference the renderer retires
the old generation for both groups. Its contribution is unavailable
until the updated probes gather new samples. Ordinary edits at unit
gain retain the existing change filter. Very high radiance can saturate
the half-precision tiles, limiting the accuracy of rescaling.

While the snapshot matches, native rays and bounce feedback keep
estimating both reference groups. Gain changes leave settled probes
on their existing update schedule. Each group's tile stores its generation
in alpha. The surface resolve, irradiance debug view and voxel lighting
feedback read the two matching groups and apply the current multipliers.
A view borrowing another view's probes also uses its multipliers.
Every grouped lookup reads three tiles per direction. No additional
probe or ray storage is needed beyond Q6.16. Changing gains discards
the previous resolved GI for that frame when temporal antialiasing is
active. This does not reset the probe volume.

The `groups-fade` benchmark uses the formulas above under the same
sunlight and ambient lighting as `groups`. From frame 1280, `t` rises
from zero to one over 128 frames and returns over the next 128.
Five cycles finish at frame 2560. Compare frames every 32 steps with
the matching held light at 0%, 25%, 50%, 75% or 100% of the fade.

```sh
for light in groups-fade groups-on groups-fade25 groups-fade50 groups-fade75 groups-fade100
do
    "$BENCH" --gi-bistro "$CONTENT" rt "fade-$light" --grid two-level --response "$light" \
        --baked-emission --adaptive-history --track
done
```

Omit `--track` for timing. Include the full view in the comparison.
The gather interval excludes the extra texture reads during resolve.

### Q6.18 voxel reuse during lamp animation

Use the same materials and benchmark as [Q6.17](#q617-dimming-and-tinting-lamps).
Keep the draw list stable and use `scene.set_draw_material` to change a
lamp's strength or linear emission colour. While a tagged lamp uses
independent emission and stays lit, the voxelizer keeps the uncoloured
emissive map sample, or white for an unmapped lamp. A numbered emitter
supplies the current colour times strength. Each draw gets its own slot,
so even lamps in the same group can diverge. In that case the native
gather may replace the reference as described above.

The emission and radiance views and `read_gi_scene` use those live
values. The emitter buffer now holds four floats per entry. RGB scales
the voxel sample and the fourth component retains the scalar strength
for exact area lights. At the 2,048-entry limit this uses 32 KiB,
up from 8 KiB. Draws without a slot still bake their full emission.
A mapped lamp can differ slightly from the old readback because
half-precision rounding now precedes the colour multiplication.

A fully dark material loses emissive priority when triangles share
a voxel. Crossing that boundary still invalidates the affected blocks.
Merging or splitting draws can change their slots. Entering or leaving
grouped native GI rebuilds every level together, including on the first
frame of voxel fallback.

In the `groups-fade` CSV, check the `blocks` column. The initial build
and camera motion still do work. Expect zero blocks from frame 1280
through the final hold. Use `groups` as a separate on/off control.

### Q6.19 fading lamps on a 1080p walk

The ordinary street response separates camera travel from lamp edits.
Add `--walk-1080p` to `--response groups-fade` or `--response groups-on`
to combine the Q6.11 route with a 1920×1080 view and default temporal
anti-aliasing. The benchmark checks for a TAA dispatch each frame
and a history reset only on the first frame.

```sh
for light in groups-fade groups-on
do
    "$BENCH" --gi-bistro "$CONTENT" rt "walk-$light" --grid two-level --response "$light" \
        --walk-1080p --baked-emission --adaptive-history --track
done
```

Frames 0–383 warm the stationary view. During frames 384–863 the camera
travels 12 m along X and back in 5 cm steps. In `groups-fade` the lamps
follow two [Q6.17](#q617-dimming-and-tinting-lamps) cycles. They reach
the strongest tint at frames 511 and 767 and return to the original
light at 639 and 895. Frames 896–1023 hold the original light.
`groups-on` follows the same camera path with steady lamps.

Compare the `blocks` column frame by frame across both responses.
The two-level grid still has to build new slabs as the camera moves.
`--track` keeps the samples around grid crossings, the ramp endpoints,
the transition into the final hold and the last frame. Omit it for
timings. Use GPU timestamps by source frame and report the 480 moving
frames separately from the warm-up and stationary frames.

### Q6.21 preparing voxel coverage before a crossing

Repeat the [1080p walk](#q619-fading-lamps-on-a-1080p-walk). The last
two columns of the frame CSV, `prepared` and `reused`, count blocks.
A preparation selects triangle owners in scratch storage on a frame
with no visible rebuild. A crossing can use those owners when every
window matches the prediction and the scene inputs are unchanged.
The `blocks` column still counts only the visible rebuild.

Compare the highest GPU view time across a crossing and the two
preceding frames. Check the sum too, since the renderer visits the
scene on two frames. Include the first step and turnaround in the
whole-walk statistics. The first step has no prior motion to predict
it, and an approach to a boundary can reverse before crossing it.

### Q6.22 reusing the selection for a predicted slab

Use the same walk and frame counters as Q6.21. The view keeps the
CPU selection for one predicted slab, including a search that found
no runs. An empty result has no GPU coverage to count in `prepared`
or `reused`. At the crossing it still contributes to `blocks`.
Compare `cpu_ms` at preparation and delivery separately and as a
pair. The walk includes two empty crossings at frames 424 and 584.

### Q6.23 extracting the GI scene during lamp fades

Use the [1080p walk](#q619-fading-lamps-on-a-1080p-walk) with
`groups-fade`. The draw revision of the scene changes with every
lamp edit. The static draws keep their own revisions. Check the
CPU render time in `cpu_ms` over moving frames 384–863 and on
stationary frames 256–383 and 928–991. Compare the same frames
with tracking disabled for both builds. For the image check use
`--track` on both `groups-fade` and `groups-on`.

### Q6.24 profiling native scene preparation

Use the same Q6.23 walk and compare the same source frames. Time
`select_ray_gi` separately from frame graph recording. It includes
scene validation, preparing geometry for ray queries and packing the
probe materials. The first frame checks support before allocating
the scene. On subsequent frames with the same budget,
`prepare_probes` performs the only validation. Changing a material
can still select voxel lighting before sun shadows are planned.

For CPU submission costs, use `RenderDebugStats3D::graph_pass_ms`
with the pass indices from `stock_frame_graph3d()`. The main, sun
shadow and prepass times include recording draw commands. Use the
GPU timestamps in the benchmark CSV for the cost on the device.
Run the benchmark without extra timers for the full `cpu_ms`
comparison.

### Native ray reflections

Create a [ray-capable renderer](#experimental-stock-renderer-selection)
and enable [ray reflections](../../docs/rendering_3d.md#experimental-vulkan-ray-reflections).
The option defaults off. It needs a perspective view with a
single-sample D32F prepass and octahedral RG16F normals. The colour
pass may use MSAA. TAA uses the same
normal channels in an RGBA16F texture with velocity. Reconstruction uses
the current jittered projection. The default mirror mode traces a
reflected path per covered prepass pixel, including for receivers that
may later reject it.

The ray scene accepts static stock opaque and base-masked meshes with
white vertex colours, shadow casting and reception, retained triangles
and up to 2,048 meshes and instances. Rigid transforms can change.
Base and emission maps use the same material descriptors and alpha
tests as GI, with mip selection based on the reflected pixel footprint.
Hits combine emission with the stock metallic-roughness BRDF from
`kin_brdf.inc.glsl`. The view direction points back along the
last ray segment, including after a portal crossing. Green and blue in the linear
metallic-roughness map scale the roughness and metallic factors.
Normal maps use the transformed edges and UV differences of the hit
triangle. Mirrored tiling and back faces turn the tangent frame.
A degenerate UV frame keeps the mesh normal. On devices retaining hit
attributes, curved meshes also interpolate their vertex normals without
a texture. These attributes share the fixed ray arena and can exhaust
the budget on large meshes. Two-channel normals reconstruct positive Z.
Visibility rays still start on the geometric normal's side of the triangle.

The 96-byte material record keeps its stride. The attribute offset is
in floats, with `UINT32_MAX` for geometry alone. In reflection dispatches,
`triangles.w` holds four one-based texture indices, from low to high
byte, for metallic-roughness, normal, baked finish and occlusion.
`maps.z` retains the colour decoding flags in the low bits and stores
occlusion strength as UNORM16 in the high half.
`emission.w` stores roughness, `mask.w` stores
metallic and `maps.w` stores the normal scale bits. A GI dispatch keeps
its emission group in that last word and uses its own material upload.

The sun and shadowed fill use visibility rays over the configured
distance. At each hit the shader rotates the sun direction back
through each link using the transposed rotation of `through`. The
same solar disc sets the minimum width of base and coat highlights
for both straight and linked paths. The fill stays local.

Each ray portal stores a bit mask of possible second openings in
`opening.z`. The CPU rejects pairs with incompatible facing. The
shader unfolds the sun direction through each candidate pair.
`direct_path` tests the nearest aperture on each segment and requires
the specified entry from the front. It stops at an unexpected opening
even with shadows disabled. The shadow rays share `ssr.max_distance`
for the sun. A blocker applies shadow strength once across all segments.

The 32 lamp records hold physical points and spots first, then ranked
one-link images, then two-link images. The virtual position and rotated
cone account for distance and direction along the whole path. For this
dispatch, `cone.y` stores the shadow reach and `cone.zw` the one-based
link indices, zero for absent links. A shadowed lamp tests each segment
when the full path falls within reach. These hard shadows use no raster
shadow slots.

Reflection binding 11 holds three sampled volumes from `gi_atlases`.
They use the active probe field's irradiance, moments and probe data,
including a lender's field and emission group gains. The hit reads
the normal direction for diffuse light and a roughness-dependent
reflection direction for specular light. A view without GI binds
dummy volumes and skips the lookup.

Binding 12 holds the raster pass's GGX specular array. Layer zero is
the environment. Binding 13 holds its 2D diffuse irradiance map.
With no environment the shader uses hemispheric ambient light.
The view supplies intensity,
last specular level and the XZ rotation, with identity rotation for
a procedural sky. Under GI coverage, the ratio of probe luminance to
open irradiance estimates how much sharp environment light survives.
The smooth share is `(1 - roughness)²`, as in the main light pass.
The view keeps its environment even when it borrows another view's GI.

The other array layers hold local captures, with diffuse irradiance
one level past the last specular mip. Up to 16 box records follow the
fixed portal array. Camera-visible boxes take slots first. Offscreen
boxes can use spare slots for ray hits. Both light passes include
`kin_reflection_probes.inc.glsl` for box projection and blending.
At the final hit GI takes precedence over local diffuse light, while
local specular takes precedence over GI. Changing the selected boxes,
replacing a capture or recapturing all six faces at once resets glossy
history. A live probe that updates a few faces per frame still refilters
each published panorama, but lets the glossy filter accumulate across
updates. This can delay the response to sudden lighting changes.

For smooth triangles the shader projects the edges perpendicular to
the final ray and uses the change in interpolated vertex normal across
the ray's pixel footprint to set a minimum specular mip. This estimate
omits normal-map derivatives. Material maps retain their own filtering
and 128 slots. A mapped reflection pipeline needs 136 sampled images
and samplers.

For views with a resolved exact area pass, bindings 2 and 9 read the
main pass's LTC tables and emitter records. Probe dispatches use the
same slots for their list and optional counters. The reflection shader
reads the emitter count from `local.probes.z`. A zero count leaves the
bindings pointing at the parameter buffer and skips area lighting.
The area pass uploads radiance with current emitter strengths, so the
hit uses the values as supplied. Borrowed GI and probe-only lighting
leave the count at zero.

The hit uses the clipped polygon form factor from
`kin_area_emitter.inc.glsl`. Four weighted visibility samples per
eligible polygon estimate its unblocked share against the native ray
scene. The segments start above the geometric surface and stop short
of the emitter. A triangle uses Gauss–Jacobi weights along its widening
axis. The result fades with GI coverage and follows probe intensity.
As in the main view, `kin_area_specular.inc.glsl` evaluates the GGX
highlights using linearly transformed cosines and a common visibility
derived from the diffuse light. Narrow blockers can fall between the
four samples. Only geometry present in the ray scene can block them.

Stock occlusion uses the linear red channel and the material's strength.
Packed ORM with a common sampler takes one slot and one lookup. A hit
without retained UVs or a free slot keeps full ambient visibility.
Occlusion scales diffuse and specular indirect light, including clear
coat. Emission and direct lighting are independent of that visibility.
The coat shares the base normal and filters the environment and local
probes at its own roughness.

With `scene.ssr.native_second_bounce`, a polished hardware hit can
continue the path once. The same loop evaluates both hits against the
current TLAS and material table. The mapped shading normal sets the
direction. The geometric normal offsets the origin and rejects rays
that would enter the surface. The weight fades out between 0.06 and
0.18 effective roughness and fades in as the strongest channel of the
integrated specular response rises from 0.05 to 0.15. This skips weak
dielectric reflections while allowing strong grazing reflections.
The base and coat compute these weights separately. Both use the same
ray direction, so a single additional query covers both. On a miss
the fallback restores each layer at its own filtered brightness.

Only that share of the first surface's indirect specular light changes.
A miss keeps the filtered fallback. A hit supplies current lighting
tinted by the first surface's specular response. The extra leg gets
only the remaining fog opacity. The receiver filter and SSR blend keep
the first distance. Switching the option resets native glossy history.
The reflection dispatch uses `batch.x` for the switch. GI dispatches
keep their cutout distance in that word.

MSAA, fog, sky or environment lighting, point, spot or fill lights,
skinning, morphs, surface shaders and alpha blending select hybrid
reflections. With a previous picture, the native dispatch reads the
current SSR trace at the same pixel, reprojects its hit and checks
the previous picture's depth at each of four taps. Reliable hits
skip the hardware query. Partial hits blend with ray hits. In glossy
mode the shader checks SSR along the mirror direction and fades the
screen weight to zero between 0.06 and 0.18 roughness. The independent
SSR intensity lives in `local.probes.w`. The roughness ceiling stays in
`tuning.w`.

Only the ray scene is reduced. Opaque surfaces with a GI stand-in and
no vertex offsets can supply baked base colour and linear emission
when material descriptors are available. The raster passes keep the
original scene. A skinned mesh retains triangle-order joint indices
and quantised weights. The CPU poses positions and smooth normals once
per distinct palette, including offscreen copies. A pose revision
replaces that BLAS while in-flight recordings keep their snapshots.
This applies to reflections only. Native GI and shadow queries retain
their own admission rules. Morphs, transparency and portal pictures
can still appear in the screen result. A hit includes distance fog.
Decals, an empty ray scene or a rejected native allocation keep
ordinary SSR.
`ray_reflections_hybrid` identifies the combined mode.
`ray_reflection_instances` and `ray_reflection_proxies` count all
native instances and the subset using baked stand-ins respectively.

For these stand-ins the first hardware reflection request also draws
the normal and occlusion/roughness/metallic channels at the original
bake time. A first reflection upgrades any 64×64 GI-only bake to
128×128, including base colour and emission. One 128×128
linear RGBA16F texture with mips stores signed tangent XY, roughness
and metallic. This costs 174,760 bytes of texels per distinct material.
The hit reconstructs positive tangent Z and uses the triangle's UV
frame. The graph already applied its UV transform and normal strength.

The same draws leave one minus coat strength in the normal target's
alpha and coat roughness in the ORM target's alpha. Older cooked
shaders wrote coverage there, so they decode as uncoated. Public
surface captures still write coverage. The private normal target stores
`-2 - specular` in the unused Y component. Older shaders leave a component
in [−1, 1], which decodes to the stock specular of 0.5.
A second resolve packs occlusion, coat strength, coat roughness and
dielectric specular into a 128×128 linear RGBA8 texture with mips,
adding 87,380 bytes per distinct stand-in. GI alone
skips both reflection textures. The 128-entry table binds required
maps first, then baked finishes, then occlusion and coat. A missing
finish leaves the material's scalar factors and mesh normal in use.

Reflection rays use the same eight one-way apertures as voxel probes.
Each query ends at the nearest front-facing opening or the remaining
distance limit. A nearer geometry hit wins. On reaching an opening the
shader transforms the point and direction and queries the same TLAS
from the exit. Both bounces share the distance budget and a limit of
four crossings. A fifth counts as a miss on the current bounce.
Texture footprints, cutout tests and fog use the accumulated distance.
Shading, probe lookups and shadow queries start at the final hit in
world space. A linked light's crossing is independent of the
reflection's budget. Screen hits at or beyond an opening cannot override the
linked result. Apertures come from the original scene even when the
hybrid path filters out the portal surface. Link changes invalidate
glossy history and leave the acceleration structures intact.

The main pass reads two packed half pairs (linear RGB and hit distance)
and the receiver depth in the existing three-word trace buffer.
Misses have zero distance. Before the main pass, the renderer builds
a pyramid of current hit colours and receiver depths in the space
normally used for the previous picture. A sharp mirror keeps its
full-resolution hit. A glossy receiver reads adjacent levels based
on roughness and hit distance, reducing the contribution of texels
whose average depth disagrees with its own. After temporal resolve
the renderer replaces this pyramid with the lit picture for possible
SSR fallback on the next frame.
`ssr_traces` counts only screen-space traces.

When a view renders part of a larger texture, the dispatch, unprojection
and texture footprint use the active extent. The stored picture begins
after the full allocation for trace records. Hybrid reprojection uses
the half-size grid of the previous picture, even when the current part
has grown or shrunk. Resizing the backing texture resets history.

Views rendered with `lit_by` resolve the lender's diffuse probes when
available. They still use their own reflection inputs and standalone
reflection budget, including before the lender has any light. A borrowed
view can share a compatible reflection arena with other cameras.
It does not build GI or reuse the lender's native GI material snapshot.

The dispatch uses its own fence-retired parameters, material upload
and descriptors. A view with active native GI uses that scene's arena
and acceleration structures. A pending build may be reused only when
its recording is retained by the same frame. GI may gather against a
reference emission when the lamps change. Reflection hits always read
the current emission. `ray_reflections_shared` reports reuse of the GI scene.

Without native GI, views on the same renderer can share a reflection
arena for the same source scene, byte budget and ordered mesh instances.
The renderer checks the eligible meshes for each camera. Mesh revisions
still invalidate their BLAS. The TLAS is reused only when the packed
instances match, including transforms, masks, facing and BLAS addresses.
The renderer can build another TLAS over pending meshes on the same
command buffer. Each dispatch keeps its own inputs and descriptors.
If all nine input slots are busy, another arena can serve the next
camera. Views own the arenas and the renderer holds weak references.

`ray_reflections_native_bytes`, `ray_reflections_blas_builds` and
`ray_reflections_tlas_builds` describe the arena used by the view.
Build counters advance on submission. Count shared memory only once.

For a paired measurement add `--reflections ssr` or `--reflections rt`
to the same [Bistro walk](#q619-fading-lamps-on-a-1080p-walk). Compare
the GPU `view` times and CPU render calls over frames 384–863. The
benchmark checks the selected backend and sharing on each frame.

### Glossy reflections

Set `scene.ssr.native_glossy` alongside native ray reflections and TAA,
or select `--reflections glossy --walk-1080p`. The two existing benchmark
modes, `rt` and `ssr`, keep the mirror and screen-space paths respectively.

The rigid and skinned velocity prepass writes an extra RGBA8 target
containing octahedral world normals and the roughness factor times the
green channel of the metallic-roughness map. A surface stand-in instead
supplies evaluated roughness from the finish texture's blue channel.
Hybrid scenes with fog, local lights, a full-sized TAA view and a
compatible material set can use this guide. An overlay, decals,
morphs, custom material shaders, vertex offsets or
custom alpha masks prevent the guide from replacing the normal prepass. This lets the ray pass skip
rough receivers outside the reflection range. It samples one visible
GGX microfacet normal per traced pixel with a spatially rotated sequence,
using squared perceptual roughness for the GGX width. The fourth half
of each trace holds the outgoing Smith masking weight with a negative
sign for misses. Samples below the surface have zero weight.

The first frame after a history reset traces every eligible pixel.
Later frames rotate the sampled corner of each 2×2 block. Receivers
with roughness below 0.18 still trace every pixel. From 0.18 to below
0.32 the opposite corner also traces. At 0.32 and above a single
corner suffices on a uniform surface. Each candidate for skipping
checks the selected corner's depth, packed normal and roughness.
An incompatible or absent corner forces a local ray. Skipped pixels
write their own receiver depth and zero weight, so they contribute
neither hits nor misses. The resolve and both histories stay full size.
Sparse sampling can increase noise and lose small highlights.

The resolve filters incident radiance and hit coverage together. It
uses the local depth, normal and roughness to select neighbours. The
main pass fills uncovered directions from probes or the environment
and applies its usual specular BRDF. This approximation factorises the
BRDF and the incoming radiance. It can miss narrow highlights.

Motion vectors and the change in jitter locate the previous sample.
Each camera owns its own history. A cut, skipped frame, resize, large
camera step, changed trace distance or roughness limit discards it.
Switching a draw's emission on or off, changing its metallic or
roughness factors, changing occlusion strength or editing the normal,
metallic-roughness or occlusion maps
resets the view's reflection history, including offscreen changes.
Changing the area lighting mode, emitter budget, minimum size or an
emitter's sidedness also invalidates history.
Continuous lamp fades retain history and can lag behind rapid changes.
In hybrid mode, updates to a planar picture and UV scrolling on a normal
map alone leave history available elsewhere in the view. A change to the
normal map itself still invalidates history.
Moving geometry, depth edges, changed normals and changed roughness
reject history locally. A sharp mirror at roughness 0.06 or below skips both filters.
The history still precedes the ordinary full-view TAA pass.

Two four-word histories and the material guide cost 36 bytes per pixel
(71.2 MiB at 1920×1080) in addition to the mirror path. They live
outside the acceleration structure arena. Each history has a 128 MiB
limit. Unavailable guides, missing TAA or larger views keep the
deterministic native path when possible. Check `ray_glossy_active`
and `ray_glossy_history` alongside the ordinary reflection status.

### Native probe recording

The probe entry point takes two SDL storage buffers and three sampled
single-level 3D atlases (probe data RGBA16F, irradiance RGBA16F, moments RG16F).
ABI 6 adds the optional 2D map/sampler array and retains the ABI 5 option of preserving the writable ray buffer between recordings for adaptive
state; ordinary gather still cycles it. The bridge resolves current buffer/texture backings, uses SDL's compute prepare/
cycle/track transitions, and restores default usage. Views and buffers cannot escape
the callback. GI reuses the sun implementation's AS cache/pool code; each view's GI state owns
its own cache, pipeline and descriptors. Nine fence-retired host ranges retain immutable
parameters/materials while queued recordings finish. A warmed static scene creates
no additional native buffer allocations, AS objects or descriptor sets. This does
not assert zero CPU heap allocation: the existing GI scheduler uses CPU vectors.
The default native pool remains 32 MiB in two allocations; descriptor/pipeline driver
memory and the existing voxel/probe textures are additional.

The `Rays` GPU timestamp interval records either native sun visibility or probe gather.
For the voxel comparison it brackets the corresponding voxel gather. Whole-view cost
still includes voxel geometry/distance passes, probe update and resolve. Attempted probe rays
include sleeping probes, which exit before tracing; secondary sun rays are additional.

For actual shader-level query counts, opt into `scene.debug.native_gi_query_counts`.
This selects a separate counted shader; uncounted gathering has no counter atomics/readback.
`ray_gi_counting_active` describes the current dispatch, while
`ray_gi_queries[0..ray_gi_query_count)` contains fence-completed samples with a
one-based, per-view `source_render`. Results can arrive after counting is disabled
or native gathering falls back, and completion order is not guaranteed: join by
`source_render`. The counters separate scheduled probes/slots,
sleeping/inside/active states at gather entry, invalid entries, primary queries,
misses, geometric front/back hits, double-sided back hits, secondary sun queries
and invalid hit metadata. In ordinary mode, inside probes still trace. Double-sided backs are a
subset of back hits; active does not assert a later lighting contribution.
The counters count logical rays. A Q6.5 ray that continues after a near miss
issues two Vulkan queries and contributes one outcome. Hardware node visits
and candidate intersection counts are outside this telemetry.

The [D validation record](../../GI_FIXED.md#67-d-correctness-and-quality-validation-2026-11-12)
covers hardware/software correctness and bounded image comparisons. The subsequent
[performance follow-up](../../GI_FIXED.md#68-performance-follow-up-without-competing-compute-2026-11-12)
finds improvements in settled fixtures and unfavorable changing-scene medians.
All new image gates pass, but thermal/clock variation also affects unchanged
controls, so the general timing gate remains open and D stays off by default.
The [CPU-parity rebase rerun](../../GI_FIXED.md#69-cpu-parity-rebase-and-rerun-2026-11-12)
includes all changes through `perf/render3d-cpu-parity` at `53a07924`. Native and
shared-renderer validation pass with unchanged images. The small GI fixtures
show little direct timing change from that rebase; D's settled/changing pattern
and the thermal measurement limits remain.
The subsequent [interleaved A/A and A/B calibration](../../GI_FIXED.md#610-interleaved-aa-and-ab-calibration-2026-11-12)
records CPU activity and substantial identical-binary timing variation. Small
CPU-rebase effects and the changing-scene D penalty remain unresolved.

Opt into `probes.native_adaptive_updates` only with native gathering. It adds 16
fixed diagnostic rays to the configured 16–256 lighting rays; the total million-slot
cap includes both. Diagnostics do not enter lighting/moments or issue sun queries.
Inside probes trace diagnostics alone and recover lighting in the same visit.
After 64 lighting updates and eight quiet irradiance checks, settled probes refresh
once every eight candidate visits. A significant refresh resumes continuous updates.
Noisy probes can remain active indefinitely. Moments are held during skips.

Geometry, materials, lighting, camera, layout or placement changes wake the entire
volume and restart the warm-up period. The existing candidate list stays on the
CPU; 16 bytes per stored probe retain epoch/convergence state on the GPU in the
ray buffer, without scheduling readback/waits. Newly active, relocated and recovered
inside probes reset their histories. The flag defaults off and voxel fallback is
unchanged. `scene.debug.native_gi_force_updates` bypasses skips while retaining the
same fixed classifier for image comparisons.

`classification_queries` counts additional diagnostic queries; `primary_queries`
and its hit outcomes count lighting queries only. `lighting_probes * rays` equals
`primary_queries`; `settled_probes` counts candidates skipped by convergence.
These are separate from sleeping probes and entry-state `inside_probes`.
`ray_gi_adaptive_active`, `ray_gi_wake_epoch` and
`ray_gi_classification_slots` describe the current dispatch. `gi_probes_updated`
and `gi_rays` retain candidate/scheduled-lighting-slot semantics, including sleepers
and settled candidates. Actual work needs the asynchronous counters.

Nine aligned counter ranges reuse the existing device arena; each counted dispatch
clears its counters, performs atomics and copies 64 bytes to its fence-retired
host-input slot. No extra native buffer allocations are needed for counting.
Completion storage is bounded to nine samples per view; `ray_gi_query_dropped`
reports cumulative overflow. CPU collection only polls existing fences. The counted
gather's timestamp includes this instrumentation, so measure its overhead separately
and use the normal shader for ordinary performance comparisons.

The asset-free room uses the existing proof executable, with cached raster direct
shadows, 1,728 probes and 64 rays per probe. Frame 120 moves the occluder; frame 240
changes the ceiling emitter from white to blue. Captures happen only after each run.
The room disables the separate GI sun map, using the existing voxel sun march so
all GI passes are inside the timed stock graph.

```sh
cmake --build out/build/dev --target kin_vulkan_access_probe
KIN_RENDER_BACKEND=gpu SDL_VIDEO_DRIVER=x11 SDL_AUDIO_DRIVER=dummy \
  out/build/dev/bin/kin_vulkan_access_probe --gi-room rt out/runs/probe-room 360 480
python3 experimental/vulkan_native_access/run_probe_compare.py \
  out/build/dev/bin/kin_vulkan_access_probe out/runs/probe-comparison
```

Append `64 1` after the room's width to use 64 rays per probe and enable counting,
for example `--gi-room rt out/runs/probe-counts 360 480 64 1`. This writes
`*.queries.csv` with zero-based source/observation frames and verifies query
conservation, complete coverage, zero completion drops and no device-idle waits
inside render. After capturing frame 359 it disables counting, waits once and
records one untimed render to drain the final samples. That drain is excluded
from the ordinary timing CSVs and identified in JSON; the PNG still shows the
requested final frame. Normal room runs retain their existing timing/capture behavior.

The room's `rays` argument selects rays per probe (16–256, default 64).
The runner exposes the same setting as `--rays`; the fixed grid retains 1,728
probes, so 128/256 rays schedule 221,184/442,368 primary rays per update. For example:

```sh
python3 experimental/vulkan_native_access/run_probe_compare.py \
  out/build/dev/bin/kin_vulkan_access_probe out/runs/probe-rays-256 \
  --rays 256 --repeats 4 --skip-captures
```

An optional final `case.json` after `counts` supplies bounded validation controls:

```json
{"fixture":"thick","spacing":4,"per_render":1728,"phase":2,
 "emission_only":true,"sun_map":false,"timestamps":false}
```

Fixtures are `historical` (unchanged defaults), `thick` (0.6-unit solid walls,
same interior faces), `dense` (256 additional 960-triangle spheres), `furnace`,
and `isolation-left`/`isolation-right` with optional `-thick` suffixes. Isolation
closes the exterior and divides the rooms; only the left room contains an emitter.
`phase` is -1 for the historical timeline or 0/1/2 for a fixed scene state;
`spacing` is 2/4/8 voxels and `per_render` is 1–16,384 requested probe updates,
subject to the engine's ray cap. Unknown keys, invalid types and out-of-range
values are refused. Report JSON/CSV records effective budgets and actual work.
`"adaptive":true` selects D for native room runs; add `"force_updates":true`
for the same fixed classification with continuous lighting updates. Both default
false. Counting also exports diagnostic queries, settled candidates and actual
lighting probes; ordinary timing runs should keep counters disabled.

Case runs write `PREFIX.scene.json` containing the actual meshes, camera and
linear material/light values. `probe_truth.py` reuses the reference tool's
coordinate/camera/light mapping, renders CPU Cycles, and writes raw EXR/NPZ plus
Kin ACES/sRGB PNG. For a case capture at `out/runs/gi-case`, for example:

```sh
mkdir -p out/runs
out/build/dev/bin/kin_vulkan_access_probe --gi-room rt out/runs/gi-case 512 320 64 0 case.json
blender -b -t 8 --python experimental/vulkan_native_access/probe_truth.py -- \
  out/runs/gi-case.scene.json out/runs/gi-truth-seed0 512 0
```

Use a second seed for noise measurement. The final optional truth argument sets
diffuse bounces (default 8); increasing to 16 provides a reference convergence
check. Emission-only rooms avoid the known ambient mapping difference. This is
an approximate Principled-to-diffuse-gather comparison, not full BRDF parity.
Compare eroded common interior masks so black backgrounds/exterior faces cannot
dilute error. Keep reference noise separate from candidate error.

For normal frame measurements, set `timestamps:false`, keep `counts=0` and
disable validation layers. CSV additionally records CPU work through present
and start-to-start intervals for the **preceding** frame, including logging.
Collect GPU timestamp attribution in a separate run; the view interval does not
include every operation outside the stock graph, such as GI sun-map preparation.
Captures/scene export occur after timing. Keep binaries, settings and telemetry
with results and require an idle GPU window for performance signoff.

The [2026-11-12 validation](../../GI_FIXED.md#66-performance-and-quality-validation-2026-11-12)
records two-seed reference errors, density/ray controls, energy/isolation gates,
lighting-change response and the dense geometry case. Quality controls pass with
measurable approximation error; the shared, unstable GPU prevents a clean timing
verdict. No GI algorithm or backend default changed in this validation step.

The standard `run_probe_compare.py` comparison alternates off/voxel/native order, matches geometry/probe/shadow
schedules and source-frame timing cohorts, and checks warmed native object counts.
It writes raw timings, telemetry, final captures and a JSON report. Extra captures
at frames 96/128/240/248 show convergence and changes without readbacks in timed
runs. The full proof checks analytic radiance/distance, closest hits, back faces,
sun occlusion/strength, previous-probe feedback/intensity, queued material snapshots,
cancellation, admission recovery, static
cache reuse and pixel-identical voxel fallback. It also exercises lighting turns
with no work in a small voxel volume; those turns skip upload/dispatch.

Query-accounting evidence is retained in `out/runs/gi-native-query-counts-20261112/`.
Two alternating normal/counted 360-frame pairs produced all 360 count samples
without drops, conserved the query totals and kept byte-identical room captures.
In renders 96–119, 1,728 probes/110,592 scheduled slots comprised 302 sleepers,
three inside probes and 1,423 active probes: 91,264 primary queries and about
15,830 secondary sun queries per render. After movement, 308 sleepers and about
three inside probes left 90,880 primaries plus about 15,571–15,580 sun queries.
The inside-probe budget is therefore small in this fixture; these data alone do
not establish a benefit from a new inside-probe scheduling policy.
Across 261 common measured source frames per pair, normal/counted median gather
intervals were 0.083616/0.087040 ms and 0.082848/0.086400 ms (about 4.1–4.3% higher
with instrumentation). These are provisional overhead observations: telemetry
records concurrent GPU workloads and uncontrolled thermals/clocks. They are not
an ordinary gather-throughput result. NVIDIA and lavapipe passed the native proof
and four focused GI suites with core/synchronization/shader-access validation;
there were no reported errors or hazards. Existing maintenance9 layer-count
warnings remain. Experiment-disabled renderer/GI syntax checks passed.


### Room evidence (2026-11-11, provisional)

`out/runs/vulkan-probe-gi-20261111/final/` contains six 360-frame runs at
480 x 360 and twelve convergence/change captures. Each final pair has 261 matched
source frames after 96 warm-up frames; the final three frames are not collected.
The room has 120 triangles, 1,728 probes and 110,592 attempted primary rays per
update. Both gather modes visibly differ from GI-off; the emitter colour change
also changes indirect lighting away from the emitter. These display-space checks
establish a working lighting path, not error against a reference renderer.

| Paired repeat | Interval | Voxel median / mean (ms) | Native median / mean (ms) |
|---|---|---:|---:|
| 0 | Gather | 0.084 / 0.175 | 0.083 / 0.177 |
| 1 | Gather | 0.084 / 0.159 | 0.082 / 0.100 |
| 0 | Inclusive view | 0.296 / 0.511 | 0.284 / 0.652 |
| 1 | Inclusive view | 0.298 / 0.507 | 0.280 / 0.404 |

The RTX 4080 Laptop was at 88 C, with another CUDA process holding about 9.7 GiB
and varying GPU load. An earlier pass gave native gather medians near 0.15 ms
against voxel 0.09–0.11 ms; the final means also change ordering between repeats.
There is no reliable throughput win established under this contention. This tiny
room is a correctness/convergence fixture; larger geometry and an idle GPU are
needed before a performance decision. Retained voxel passes and the coarse probe
grid also mean this prototype establishes neither memory savings nor a general
quality advantage over the existing GI implementation.

Across motion and emission changes, native storage stays at 32 MiB in two
allocations, with zero frees and no warmed AS-object/descriptor growth. One BLAS
build is followed by two total TLAS builds (initial and moved occluder); changing
emission rebuilds neither. Five focused CTest suites passed: GI resolve, GI surface
history, GI history, geometry and runtime. The expanded native proof passed on
NVIDIA and llvmpipe under Khronos core plus synchronization/shader-access
validation; full 360-frame native/voxel hardware rooms and a 16-frame software
native room also produced no validation errors. SDL's existing 3D-image
`layerCount` maintenance9 compatibility warnings remain in the logs. Three affected
translation units also passed syntax checks with the experiment disabled.


### Larger ray budgets (2026-11-11, provisional)

`out/runs/vulkan-probe-rays-20261111/` records 36 runs: 64/128/256 rays per probe,
four alternating-order repetitions of off/voxel/native at each count, 360 frames
per run, with the same room/grid, raster direct shadows and movement/emission
schedule. Counts were swept in increasing order. Each voxel/native pair retained
261 common source-frame samples after warm-up. Each run checks its actual ray
budget, unchanged warmed native allocation/object counts, AS build attribution and
nonidentical GI-on/off captures. `summary.json` summarizes the raw per-count reports.

Values below are the median of the four run medians, not independent GPU-exclusive
throughput measurements:

| Rays/probe | Scheduled primary rays/update | Voxel gather (ms) | Native gather (ms) | Voxel view (ms) | Native view (ms) |
|---:|---:|---:|---:|---:|---:|
| 64 | 110,592 | 0.084 | 0.082 | 0.303 | 0.280 |
| 128 | 221,184 | 0.127 | 0.136 | 0.414 | 0.411 |
| 256 | 442,368 | 0.287 | 0.268 | 1.119 | 0.925 |

At 256, gather run medians ranged 0.243–0.318 ms for voxel and 0.213–0.411 ms for
native: native won two of four paired medians. Four times the scheduled rays cost
about 3.4x voxel / 3.3x native gather in these summaries, with no repeatable native
crossover established. CUDA contention persisted; telemetry snapshots showed
87–89 C and graphics clocks of 1,080–1,290 MHz. The view interval also includes
probe-update work whose cost rises with rays. Sleeping probes still exit before
traversal, and native sun-visibility rays are additional to the scheduled budget.

All native runs retained two 32 MiB-total buffer allocations with no warmed
allocation/AS-object/descriptor growth. The SDL ray-result buffer does scale with
budget: 1.69 / 3.38 / 6.75 MiB of logical payload per backing (cycling/driver storage
is additional). Maximum-budget native/voxel runs and the 16-ray lower bound passed
Khronos core/synchronization validation; 15/257-ray CLI inputs were rejected.
No engine rendering algorithm or ray-count cap changed for this sweep.
