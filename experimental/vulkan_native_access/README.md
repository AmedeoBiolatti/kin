# Native Vulkan access experiment

Branch: `exp/vulkan-native-access`, based on Kin `f3e66e1d`. This branch owns the
bridge, its isolated proof and the small internal device/ledger hooks. The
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
and callback are internal experiment interfaces. An RGBA8, single-sample, one-level
2D storage/sampler texture is the only supported output. The caller must supply
textures from the same device and record on the renderer thread, outside SDL passes.
There is no game-facing native-handle API, generic resource import or native queue submission.

The bridge resolves the current texture backing for each recording, invokes SDL's
prepare/cycle/track logic, records native compute work and restores SDL's default
resource usage and compute state. Resolved image views cannot escape the callback.
The following Kin raster pass rebinds its own pipeline and descriptors.

The proof owns its BLAS/TLAS, build-input buffers, scratch, pipeline and descriptors.
It creates one descriptor set per recording to avoid updating a set still in flight.
The descriptor budget is 32 recordings and the native buffer allocation budget is
32 MiB; this is a bounded proof, not a reusable production cache. Native allocation
sizes enter Kin's ledger under `buffer_bytes`. They are tracked until the fence
owner releases them; they are not SDL descriptor payload or measured physical residency.
Driver allocations for native pipelines/descriptors remain outside this estimate.

Pending submissions retain native owners through a real SDL fence, with at most
two retained submissions after each frame. Cancellation completes before native
owners are destroyed. Native owners must be released before the device. A failed
callback may leave recorded commands: cancel that command buffer and discard the
affected proof owner rather than reuse its build state. No CPU readback is needed
between tracing and raster sampling; readback is used only for pixel verification.

SDL's dynamic API can remain enabled, but runtime `SDL_DYNAMIC_API` replacement
is rejected because another library would have a different private ABI. The direct
SDL configuration is also a required check for the experiment.

## Checks

The proof checks optional-initialization fallback using an unsupported extension,
ABI mismatch, bounded allocation failure, analytic triangle hit/miss pixels after
sampling through Kin's stock `GpuGeometryBatch`, repeated frames, output resizing
and cycling, native retirement, command cancellation, partial-recording failure and
invalid output admission. Eight frames use one static BLAS/TLAS owner.

On 11 November 2026, both dynamic-API-enabled and direct SDL builds passed hardware
core validation, hardware synchronization validation and software synchronization
validation. Hardware: RTX 4080 Laptop GPU, driver 580.178.04. Software: llvmpipe
(LLVM 21.1.8). Khronos layer: 1.4.341.0, with shader-access analysis explicitly enabled
for synchronization checks. The existing renderer suite and startup-policy checks
also passed in the focused native configuration. This is not full 3D/platform coverage.

Native buffer allocations for the static owner were 9,472 bytes on the RTX and
83,000 bytes on llvmpipe. Runtime replacement and unreviewed dependency-source
rejection were checked separately. The current local `out/build/dev` configuration
uses direct SDL calls and disables unrelated optional engine components.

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

This does not implement scene shadows, mesh sharing, alpha-tested/skinned geometry,
native input texture bindings, graph acceleration-structure resources, automatic
native lifetime integration into the stock renderer or hardware performance signoff.
Those need separate changes after the V0 proof and its limitations are reviewed.
