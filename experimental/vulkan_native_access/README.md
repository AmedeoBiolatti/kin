# Native Vulkan access experiment

Branch: `exp/vulkan-native-access`, based on Kin `f3e66e1d`. This branch owns the
bridge, its isolated proof, internal scene cache and device/ledger hooks. The
renderer CPU optimization edits in the original worktree are outside this experiment.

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
and callback are internal experiment interfaces (ABI 2). An RGBA8, single-sample,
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
changes create a fresh TLAS rather than refitting storage in place. Pending frames
retain immutable old snapshots and their BLAS owners through fences. Removal or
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
The shared byte budget covers cached and in-flight AS storage, scratch and input
buffers, including temporary old/new snapshot overlap. It excludes raster/GI CPU
data and driver pipeline/descriptor memory. Counts and current/peak bytes are
available through `stats()`. `clear()` drops cache references; submitted consumers
retire normally. There is one descriptor pool/set per dispatch, retired by its
fence, so repeated use does not exhaust the original proof's 32-recording pool.
This is not an allocation-free frame path.

Builds become reusable only on successful submission. Another recording that would
use an unsubmitted build is refused until the first frame submits or cancels;
this also applies to a second recording in that frame. Cancellation does not
publish build counts, and retry records the missing builds. Already-built snapshots
can be recorded repeatedly. Keep the bound `GpuDevice` at a stable address while
using the cache, and call it on the renderer thread. The normal renderer backend
already has a fixed address; the cache is not transferable across devices.

The proof creates meshes through the real 3D renderer but still uses controlled
raster-clear depth/normal inputs and the analytic triangle ray kernel. Camera-correct
receiver unprojection, directional-light visibility, graph integration and selected
light shading are the next stage; this cache does not yet produce scene shadows.

## Checks

The proof checks optional-initialization fallback using an unsupported extension,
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

Scene shadows, alpha-tested/skinned geometry, graph acceleration-structure resources,
stock-renderer shadow integration, cross-vendor hardware checks and hardware
performance signoff remain separate work.
