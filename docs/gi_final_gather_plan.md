# A surface final gather for Kin's diffuse GI

**Proposal, 16 December 2026.** Keep the world probes for reusable light.
Measure the difference between that estimate and the light arriving at
selected visible surfaces. Reconstruct the **difference** across each surface.
The [frozen-frame experiment](#triangle-gather-on-the-north-wall) found
that triangle hits improve both north panels. The [fixed-budget replay](#adaptive-filtering-at-a-fixed-query-budget)
retains much of that gain on average, with too much variation between runs.
[Progressive sampling](#progressive-sampling-on-the-north-wall) reduces that
variation, but smoothing still removes contrast the patch needs.
[Splitting the samples](#restoring-detail-from-two-ray-sets) recovers
some contrast at the cost of more visible-scale noise.
[Sharing directions](#sharing-ray-directions-between-receivers) improves
neighboring differences but creates broad blotches.
The [cross-engine control](#north-wall-control-in-kin-unreal-and-godot)
also shows how opposite errors can cancel within the marked patch.
The [moving camera](#tracking-the-north-wall-through-camera-motion)
separates intermittent probe updates from changes at column silhouettes.
[Matching the rays](#matching-ray-rotations-across-probe-schedules) recovers
most of the accuracy lost when spreading probe updates over the room.
[Freezing bounce feedback](#probe-age-and-bounce-feedback) shows why the
two schedules disagree most during a sweep. Delaying the switch until
the probes have warmed up recovers more accuracy in this test.
The [longer run](#how-long-the-warmup-advantage-lasts) shows that the
accuracy advantage fades while the reduction in jumps persists.
The current renderer stays the default until this wins on quality, movement
and cost. No new scene setting or content migration is needed for the experiment.

## Why split the work here?

A wall needs the projected area of each lit surface **as seen from that point
on the wall**. A nearby probe sees a different silhouette. Kin integrates
those directions into irradiance before it knows the receiver. Changing
eight weights afterwards cannot recover which side of a column the ray
should have seen. Even a perfectly placed ray can inherit the wrong
material or normal when a single voxel owner represents several faces.

| Evidence in Kin | Design consequence |
| --- | --- |
| [Probe weights](rendering_quality.md#do-probe-weights-cause-the-dark-patches-in-atrium) barely changed the two wall errors when visibility was bypassed. [Dense probes](rendering_quality.md#separating-probe-interpolation-ray-sampling-and-history) still disagreed most on the north right panel. | Preserve visibility for thin walls. Evaluate the final segment from the receiver. |
| [Triangle bounds](rendering_quality.md#checking-atrium-probe-hits-against-triangle-depth) still credited some rays missing the shaft. [Source isolation](rendering_quality.md#sources-of-the-north-wall-brightness-error) found +18.93 shaft error at an edge with +21.20 total error. | Check the actual first hit, its side and its lighting. Treat attribution as a diagnostic, never as an object-specific gain. |
| [The patch](rendering_quality.md#why-the-north-wall-looks-dark-above-the-ledge) is brighter than its reference in indirect light, yet too dark relative to its neighbors. The ledge fade also makes source contributions interact. | Score local contrast and total light independently. Avoid another brightness-dependent contact rule. |
| [West wall](rendering_quality.md#atrium-west-wall-after-surface-filtering) filtering suppressed variation across rotations. [Bistro](rendering_quality.md#q20-lighting-controls) had excess sky and deficient bounced sun. | Keep the stable estimate wherever a correction lacks support. Track sky, sun and lamps individually in diagnostics. A global gain would move some errors the wrong way. |
| [Timed room trials](rendering_quality.md#q26-hardware-ray-queries) found better lit-side accuracy with triangles. [Portal lamps](rendering_quality.md#atrium-lamp-history) need independent response through later bounces. | Test triangles for the visible segment first. Retain the existing world history, portal and emission rules. |

The separation between visible samples and cached secondary lighting has
precedent in [AMD GI-1.0, sections 2.1–2.2](https://gpuopen.com/download/GPUOpen2022_GI1_0.pdf)
and [Lumen's screen probe gather and world cache](https://dev.epicgames.com/documentation/en-us/unreal-engine/lumen-performance-guide-for-unreal-engine).
Kin already has a world field and a half-resolution resolve. The question
here is how much a small, independent receiver estimate can improve them.

## Two experiments before changing the renderer

Use Kin `6643d81c`, gallery `ecb0053`, hybrid reflections, fog and bloom off,
1280 × 720, frames 180 and 360. Use both north panels and the
[white receiver with matched lamp ranges](rendering_quality.md#sources-of-the-north-wall-brightness-error).
All errors below are in linear luminance of irradiance / π × 1,000,
before the wall material, AO and tone mapping. Average the metrics over
frames and reference seeds 0 and 37. Contrast RMS uses the 29 px mean
minus the 117 px mean of signed error, separately within each panel.
Patch error is the absolute value of the mean of that contrast error over
44 × 44 pixels at (1031, 533), taken **before** averaging cases.

### Can we just trace more rays from the wall?

A temporary GPU capture reused `gi_probe_trace.comp.glsl`, including portal
traversal, directional metals, sky and the current frame's lit voxels.
Sample 27 × 56 locations per panel at about 8 px spacing, including the
ends. At each location trace 64 independently jittered 8 × 8 stratified
sets on a cosine-weighted hemisphere, 4,096 rays in total. Apply the
scene's 0.97 intensity once and interpolate bilinearly. Exclude local
one-sided back hits from the denominator as in the probe update. The
black control retains their weight with zero light.

| Estimate | Wall MAE | Contrast RMS | Patch error | Right edge bias |
| --- | ---: | ---: | ---: | ---: |
| Current filtered GI | 18.70 | 3.62 | 6.38 | +21.20 |
| Gather 70 mm in front of wall | 29.98 | 4.79 | 0.51 | +36.32 |
| Same, count backs as black | 22.29 | 6.07 | 8.63 | +21.56 |
| Gather 135 mm in front of wall | 34.08 | 5.00 | 5.89 | +37.59 |

At 2 mm every ray reported a hit within 1 mm of its origin. At 70 mm
the fraction was 0.88%. Moving the start clear of the wall changes which
nearby surfaces are visible. The 70 mm result looks good at one patch
while the rest of the wall gets worse. Reconstructing a filtered difference
from that same 70 mm gather at roughly 16 px spacing still gave 30.72 MAE.
These tests share the same voxel lighting and feedback. They establish a
failure of this combination, without isolating how much bias comes from
geometry, lighting, feedback or different portal transport in Cycles.
All six instrumented beauty frames matched the originals byte for byte.
The extra 12,386,304 diagnostic rays per captured frame are outside the
runtime budget.

### What should we reconstruct?

Take one **raw** 256-sample Cycles pixel per anchor from one seed. Score
against the other seed's dense panel smoothed at σ = 2 half-size texels.
Swap the seeds. At each pitch use all four combinations of zero and
half-pitch offsets, retaining both panel boundaries. Filter on the coarse
grid with a Gaussian of σ = 2 **anchor intervals** and reflected borders,
then interpolate bilinearly. Compare filtering the measured light with
filtering the measured light minus Kin's current final GI and adding the
result to Kin. Both use identical anchors. The last row samples an already
smoothed dense Cycles image to separate interpolation limits from noise.

| Input and reconstruction | Wall MAE | Contrast RMS | Patch error | Bottom 28 px MAE, right |
| --- | ---: | ---: | ---: | ---: |
| Current filtered GI | 18.70 | 3.62 | 6.38 | 22.37 |
| Raw light, 16 px, interpolation only | 15.81 | 11.64 | 6.92 | 19.61 |
| Raw light, 16 px, filtered | 7.16 | 5.72 | 14.15 | 18.86 |
| Difference, 16 px, filtered | **5.51** | **3.26** | **3.62** | **10.62** |
| Difference, 24 px, filtered | 6.16 | 3.27 | 4.64 | 12.31 |
| Dense reference sampled every 16 px, interpolation only | 3.82 | 2.33 | 0.75 | 5.14 |

The 16 px difference improved MAE and contrast RMS in all 16 comparisons
and patch error in 15. These are correlated replays of two frames.
The two smoothed Cycles seeds themselves differ by 4.35 MAE and 2.30
contrast RMS. The 16 px grid uses 841–870 samples over the two masks,
each supplied by a path tracer. This tests reconstruction on planar
surfaces. It says nothing yet about attainable real-time sample accuracy,
history lag or frame cost. Keep the 24 px case as a lower-density control.
Local capture scripts and measurements are in `out/runs/gi-rethink/`
(`gather.py`, `analysis.py`, `replay.py`, `voxel_replay.py`, `results.csv`
and `replay.csv`). The reference arrays are in `out/runs/gi-north-spatial/`.

## Triangle gather on the north wall

**Decision, 16 December 2026.** Continue to the sparse reconstruction
experiment. The high-sample gather clears all four numerical north-wall
thresholds in each frame and seed with two ray sequences. The proposed
16 px correction filter loses most of the patch improvement. Keep the
live renderer unchanged.

### Measuring the signal

At Kin `5e1bf15f` and gallery `ecb0053`, a diagnostic Vulkan dispatch
reused the hybrid reflection acceleration structure, triangle attributes,
material maps, portals and world probe bindings. Run after normal GI on
the same frames, panels and directions as the voxel trial above. Use
geometric normals for the cosine and shadow origin, the GI directional
metal response for sunlight, shadow rays to the sun and lamps, the GI sky
level on misses and probe feedback at the hit. Count one-sided backs as
black. Record the source sums and a sample instance, primitive, signed
distance and luminance per anchor. Keep the result outside the render.

The following rows use 4,096 rays per anchor and bilinear interpolation
at about 8 px spacing. Only the 70 mm rows share both ray origins and
directions across representations. The 2 mm start is a fixed offset for
this flat wall. There were no hits within 1 mm or unresolved paths in
either triangle sequence at that offset.

| Estimate | Wall MAE | Left MAE | Right MAE | Contrast RMS | Patch error | Right edge bias | Bottom 28 px MAE, right |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Current filtered GI | 18.70 | 16.16 | 21.22 | 3.62 | 6.38 | +21.20 | 22.37 |
| Triangles, 70 mm | 13.76 | 14.11 | 13.42 | 2.99 | 2.34 | +6.79 | 25.47 |
| Triangles, 2 mm | **10.10** | 11.14 | 9.06 | **2.28** | **0.99** | **+4.50** | **10.18** |
| Triangles, 2 mm, second sequence | 9.83 | 10.81 | 8.85 | 2.29 | 1.60 | +4.11 | 9.96 |

At 70 mm the comparable black-back voxel estimate gave 22.29 MAE and
6.07 contrast RMS. The triangle path changes hit lighting as well as
visibility. The comparison cannot assign the gain to geometry alone.
Moving the triangles' ray origin closer also matters, especially at the
bottom of the right panel.

### Which surface supplied the light?

The first triangle trial gave **47.55 MAE**. The reflection material
defaults to clamping. Applying the floor's world XZ coordinates with
that sampler extended the texture border across several metres.
The [voxel path](../engine/src/renderer/gpu/gpu_gi3d.cpp) repeats the
stand-in. Wrapping the floor UV into its four-metre square before reading
the same maps fixed the diagnostic. This was an error in the trial.
It does not explain the original renderer's wall error.

For a direct check, render the white receiver in Cycles at 512 samples
per pixel with only the sun, one bounce and no direct lighting on the
receiver. With zero bounces this gave zero. Use light linking to illuminate
only the floor or only the shaft of column 2, seed 0. Average the two
frames. The numbers below are signed differences from those isolated
first-bounce references. The earlier [source study](rendering_quality.md#sources-of-the-north-wall-brightness-error)
also included later bounces.

| First-bounce sun | Right panel | Right edge | Patch | Patch contrast |
| --- | ---: | ---: | ---: | ---: |
| Floor with clamped UV | −61.59 | −61.55 | −75.40 | −12.09 |
| Floor with repeated UV | +3.76 | +2.81 | +9.14 | +0.54 |
| Shaft, either trial | −0.65 | −1.17 | −4.93 | −0.37 |

For the full corrected gather, compare with two-seed Cycles controls for
one-bounce sun and directly visible sky and emission. Subtract both
controls from the full reference to estimate the remainder. At the right
edge, first-bounce sun contributes +3.86 error, visible sky and emission
+2.04, and lamps plus remaining transport −1.40. At the patch these
contributions are +3.95, +3.03 and −9.59. Some errors still cancel.

### What survives at lower density?

Subsample the 2 mm gather at roughly 16 px, retaining both borders
(812 anchors across both panels). Compare interpolated light with the
filtered difference from current GI. Use the same fixed grid in each
row. For each lower count, take four disjoint subsets starting at
stratified sets 0, 16, 32 and 48 in the first sequence. Average metrics
over subsets, frames and reference seeds. The subset replay uses half
precision for the stored sums of 64 rays. At 4,096 rays the maximum
change in an anchor from rounding was below 0.06.

| Rays per anchor | Reconstruction | Wall MAE | Contrast RMS | Patch error | Bottom 28 px MAE, right |
| ---: | --- | ---: | ---: | ---: | ---: |
| 4,096 | Interpolation only | 10.01 | 2.77 | 0.34 | 10.51 |
| 4,096 | Difference, σ = 1 | 10.13 | 2.52 | 2.80 | 12.79 |
| 4,096 | Difference, σ = 2 | 10.28 | 2.95 | 5.15 | 14.10 |
| 256 | Interpolation only | 14.63 | 8.03 | 3.88 | 14.72 |
| 256 | Difference, σ = 1 | 11.09 | 4.16 | 1.31 | 14.14 |
| 256 | Difference, σ = 2 | 10.76 | 3.12 | 4.14 | 15.37 |
| 64 | Difference, σ = 2 | 11.87 | 3.79 | 4.67 | 19.37 |

The wide filter leaves the baseline's local contrast in place even after
the sampled light has converged. At 64 rays, it still leaves more
contrast error than current GI. The apparently better patch score at
256 than 4,096 varies with the chosen subsets. Treat it as a noisy
estimate. Next compare a narrower filter as confidence grows with
unfiltered light and fixed widths, across grid phases and held-out views.
Measure how quickly a bounded number of new paths can reach that
confidence. Even 64 rays on just these panels require 51,968 primary
rays before shadow or portal queries.

### Checks and limits

- The GPU control returned exactly 1 for a constant sky, 0 for an
  absorbing wall and 0.75 for one quarter of paths absorbed. The first
  lane at every anchor provided 2,294 triangle hits across both frames.
  Reconstructing the points independently from the exported meshes gave
  a maximum triangle discrepancy below 0.004 mm and no side mismatch.
  These records cover one angular stratum. Both runs' ordinary output
  matched the original frames byte for byte.
- This is a partial scene test. The 55-instance hybrid scene lacks the
  non-shadow-casting orb mesh and the planar mirror surface. The orb
  lamp remains active. Portals use Kin links, which the Cycles snapshot
  does not reproduce. The scene has no explicit area emitters. The
  diagnostic identified the projected floor from its captured instance.
  A live implementation must carry projection and wrapping with the
  material and verify GI scene coverage, including emissive geometry.
- No live reconstruction, displayed correction, motion or timing was
  tested. The diagnostic uses 12,386,304 primary rays per full estimate
  per frame. The inactive path and other scenes remain unchanged.
  Local evidence under `out/runs/gi-receiver-triangles/` includes the
  signed error maps in `north.png` and an offline `replay.zip` with
  inputs, capture sources and analysis. Extract it and run
  `python3 replay.py` with NumPy and SciPy to regenerate the tables.

## Adaptive filtering at a fixed query budget

**Decision, 16 December 2026.** Keep the existing renderer. Narrowing the
filter as samples accumulate helped the patch. Narrowing too far brought
back visible-scale noise. The best compromise below cleared all four
numerical thresholds in only **29 of 64** comparisons on frames 180 and
360, even with 256 frames of uninterrupted reuse.

### What fits in a frame?

On Kin `719d3eff` and gallery `ecb0053`, divide each original 8 × 8 set
into four batches of 16 rays. Each batch takes one randomly assigned
child from each 4 × 4 stratum. Count every ray query including shadows
and portal segments. The three frozen frames averaged 2.20–2.38 queries
per ray. At 13,072 available queries that would allow about 343–372
complete batches per frame on average. A single batch reached 63 queries.

Compare the same directions with three actual world fields. Keep
817 × 80 as the reference. Try 817 × 64 or 653 × 80 to pay for the
receiver rays. The latter reserves 48 additional slots which we leave
unused. Allow the two masks 2,596 queries per simulated frame, their
share by screen area. Shuffle anchors, finish each sweep before the
next and defer the last batch if its recorded cost would exceed the
limit. This assumes perfect knowledge of batch costs. Real scheduling,
invalidation and GPU time remain open.

Sweep all four grid phases at 16 px and nine at 24 px, retaining both
borders. Use four disjoint ray sequences and two Cycles seeds per frame.
At each of 16, 32, 64, 128 and 256 simulated frames, score the same
samples as full light, filtered full light or a filtered signed difference.
The two pitches averaged 337 and 687 rays per anchor respectively by
frame 256. The baseline uses the stored half-float surface light here.
Its MAE differs slightly from the earlier measurement before storage.
The 80-ray control reproduced both original images byte for byte.

### Where to stop narrowing

Blend filtered differences linearly between Gaussian widths 0.5, 1, 2
and 3 in anchor intervals. For the count rule use σ = 24 / √N with N
accumulated rays, clamped to this range. For the noise rule divide the
estimated relative standard error by 0.015 × √(4π), then clamp. This
approximates a 1.5% noise target for a continuous Gaussian under independent
sampling. Smooth both the variance of the mean and the light at σ = 1
before taking the ratio. Neither rule sees the reference.

| World probes × rays | Receiver at 16 px, 256 simulated frames | Wall MAE | Contrast RMS | Patch error | Absolute edge bias | Bottom 28 px MAE, right |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| 817 × 80 | Current, no gather | 18.58 | 3.62 | 6.38 | 21.06 | 22.26 |
| 817 × 64 | No gather | 18.39 | 4.46 | 8.53 | 20.43 | 35.09 |
| 653 × 80 | No gather | 18.54 | 3.98 | 6.56 | 23.87 | 22.95 |
| 817 × 64 | Count | 11.07 | 3.77 | 3.87 | 4.68 | 15.18 |
| 653 × 80 | Fixed σ = 2 | 10.40 | 3.32 | 5.36 | 4.18 | 14.10 |
| 653 × 80 | Noise | 10.54 | 4.01 | 3.19 | 3.68 | 13.64 |
| 653 × 80 | Count | 10.44 | 3.72 | 3.58 | 3.76 | 13.68 |
| 653 × 80 | Count with minimum width 1.5 | **10.39** | **3.52** | **4.04** | **3.85** | **13.76** |

With 653 × 80, the count rule moved from 3.58 contrast RMS at 128
frames to 3.72 at 256 even as patch error fell from 5.21 to 3.58.
At 24 px it ended at 3.63 and 4.59. Averaging the four 16 px outputs
before scoring gave 2.97 pooled contrast RMS at 256. Variation about
that mean contributed 2.26 RMS in quadrature. This diagnostic costs
four sequences. It suggests reducing sample noise before spending more
work on filter weights.

The last row is an **exploratory** follow-up after inspecting the results.
It limits the blend to the midpoint between widths 1 and 2. It changes
only the 256-frame checkpoint. Left and right MAE were 11.55 and 9.25.
Absolute edge bias passed in all 64 cases, contrast RMS in 44 and patch
error in 40. These comparisons share frames and reference images.
Frame 300, a separate lamp position reserved for checking the original
rules, gave 10.60 MAE, 3.43 contrast RMS and 3.76 patch error with the
limit. It was already visible when choosing that limit.

Refreshing 653 probes lengthens a sweep from 55 to 69 frames, so test
moving lights and newly exposed surfaces before considering that trade.
No live filter, motion, additional camera or frame-time claim follows
from this static replay. The offline inputs, capture sources and tables
are in `out/runs/gi-receiver-triangles/budget.zip`. Run `python3 replay.py`
and `python3 limit.py` from the extracted directory with NumPy and SciPy.

## Progressive sampling on the north wall

**Decision, 16 December 2026.** Keep the stratified control and the 4 × 4
sampler for the next reconstruction test. The latter reduced variation
across sequences by 16% but increased absolute patch error by 23% at the
last checkpoint. Neither is ready for the live renderer.

On Kin `b602794d` and gallery `ecb0053`, change only the directions in
the triangle gather. Compare the stratified control with a scrambled
Sobol sequence per anchor. For the coordinated variants, anchors in a
tile share a scramble and use different digital shifts. For aligned
groups of 16, 64, 256 or 1,024 samples, each anchor covers a square grid
in squared radius and azimuth once. A complete tile on the regular grid
also covers a finer grid once when pooled. This guarantee does not
extend to partial sweeps or arbitrary windows. Every anchor still traces
its own rays from the wall.

Keep 653 × 80 world updates, the 2,596-query limit per simulated frame,
and the count rule with minimum width 1.5. At 16 px and 256 simulated
frames, each row covers frames 180 and 360, four grid phases, four
sequences and two reference seeds. Spread is the RMS variation of
reconstructed contrast about the four-sequence mean. Passes require all
four north-wall thresholds against the corresponding current renderer.

| Directions | Wall MAE | Contrast RMS | Spread | Patch error | Absolute edge bias | Passes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Stratified | 10.39 | 3.52 | 1.89 | 4.04 | 3.85 | 29/64 |
| Independent Sobol | 9.78 | 3.34 | 1.59 | 5.79 | 3.01 | 8/64 |
| Coordinated 2 × 2 | 9.86 | 3.34 | 1.64 | 5.05 | 3.25 | 24/64 |
| Coordinated 4 × 4 | 9.71 | 3.29 | 1.59 | 4.98 | 3.41 | 25/64 |

At 64 and 128 simulated frames the 4 × 4 sampler passed 10 and 24
cases, compared with 3 and 18 for the control. That lead disappeared
by 256. At 24 px the final pass counts were 9/144 and 18/144. At the
other lamp position (frame 300, 16 px), contrast RMS fell from 3.43 to
3.21 while patch error rose from 3.76 to 4.84. These cases share inputs.
They measure sensitivity to the sampling choices, not independent trials.

### Does the patch survive reconstruction?

Remove the query limit for this diagnostic. Pool all four sequences for
4,096 rays per anchor. Hold the 4 × 4 samples and 16 px grids fixed on
frames 180 and 360, then change how the light reaches the output pixels.

| Reconstruction | Wall MAE | Contrast RMS | Patch error |
| --- | ---: | ---: | ---: |
| Interpolate measured light | 9.17 | 2.44 | 1.49 |
| Add the interpolated signed correction to the world estimate | 9.40 | 2.61 | 1.99 |
| Smooth that correction equally at widths 1 and 2 before interpolation | 9.64 | 2.81 | 4.91 |

The smoothed result was too dark relative to its surroundings by 4.91.
The stratified control showed the same loss, from 2.09 to 4.88 absolute
patch error. Even with many samples, smoothing the correction removes
part of the local contrast change. This does not explain the remaining
error in the measured light itself.

The GPU coordinates of 3,870,720 batch leaders matched the CPU sequence
check at 16 bits per coordinate. Repeating frame 180 reproduced the
readback byte for byte. The control reproduced the earlier light sums
and query counts, with all 1,668 matched scores agreeing within 1e-12.
These are frozen views with offline scheduling. GPU time and motion
remain untested. The local archive
`out/runs/gi-receiver-triangles/sequences.zip` contains the capture
sources and a CPU replay. Run `python3 replay.py` from the extracted
directory with NumPy and SciPy.

## Restoring detail from two ray sets

**Decision, 16 December 2026.** Leave the live renderer unchanged.
Agreement between two noisy estimates recovers some of the missing
contrast in the dark patch. The added detail varies too much between
runs, especially early in the history.

Reuse the preceding GPU captures on Kin `b5ed74dd`. Alternate two
independently randomized sequences in blocks of 16 simulated frames,
keeping the 2,596-query limit in each frame. At 16 frames only one set
is available. Compare the split at 32, 64, 128 and 256 frames. At each
checkpoint combine both sets by ray count. The broad correction uses
the previous count rule with minimum width 1.5. The narrow one uses
width 1. Define detail as narrow minus broad.

Compute details `a` and `b` separately from the two sets, using the
same widths based on their combined count. Test two ways to decide
what to add to the broad correction. Neither uses the reference.

- **Sign agreement** keeps the smaller magnitude with the common sign,
  or zero when signs differ.
- **Local power** multiplies the combined detail by
  `max(0, 1 - G((a-b)²) / G((a+b)²))`, with zero weight for a zero
  denominator. The Gaussian `G` has width 2 within each panel. The
  difference estimates noise in the sum, assuming independent errors.

### Results with the same rays

Use the 4 × 4 Sobol sampler, 16 px spacing and 256 simulated frames.
Each row uses the same 337 rays per anchor on average. Frames 180 and
360, four grid phases, two reference seeds and all six pairings of four
sequences give 96 correlated comparisons. Estimate spread from the RMS
contrast difference between disjoint pairs divided by √2, across the
three partitions. The previous table used a different spread estimator.

| Correction | Wall MAE | Contrast RMS | Spread | Patch error | Absolute edge bias | Passes |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Broad | 10.18 | 3.32 | 1.95 | 4.53 | 3.86 | 49/96 |
| Sign agreement | 10.22 | 3.57 | 2.53 | 3.91 | 3.68 | 32/96 |
| Local power | 10.18 | 3.48 | 2.36 | 3.98 | 3.72 | 46/96 |
| Narrow | 10.29 | 3.85 | 2.99 | 3.62 | 3.53 | 9/96 |

Splitting itself changes the inputs. The unsplit broad control gave
9.71 MAE, 3.29 contrast RMS and 4.98 patch error. On the split samples,
local power reduced patch error by 12% while increasing spread by 21%.
At 32, 64 and 128 frames it passed 0, 0 and 5 cases against 6, 13 and
29 for broad. With stratified rays at 256 it passed 23/96 against 48/96.
On frame 300 with Sobol it passed 33/48 against 32/48. At 24 px on
frames 180 and 360 the gain was larger (55/216 against 23/216), but
mean patch error was still 5.26 and spread grew from 0.97 to 1.35.

### Is the weight or the detail too noisy?

Hold the 16 px broad correction fixed. The following diagnostics spend
additional rays outside the budget. Computing weights from the unused
pair and applying them to the original detail gave 52/96 passes. Keeping
the original weights and measuring just the detail with 4,096 stratified
rays per anchor gave 56/96. Adding all of that better sampled detail
gave **67/96**, 3.16 contrast RMS and 3.60 patch error. At 64 frames the
same substitution improved the broad result from 13/96 to 71/96.
This suggests the detail measurement itself needs less noise. Even the
extra samples leave failures, and these frozen views cannot establish
temporal stability or GPU cost.

The CPU replay checked all 3,120 unsplit scores against the previous
study, query parity across the four reconstructions and 1,728 shared
diagnostic controls. Extract the local archive
`out/runs/gi-receiver-triangles/detail.zip` and run `python3 replay.py`
with NumPy and SciPy to regenerate the tables.

## Sharing ray directions between receivers

**Decision, 16 December 2026.** Keep the coordinated 4 × 4 Sobol control
for research. Giving nearby receivers identical directions reduces noise
in their differences, but the error they share survives spatial averaging.
The live renderer stays unchanged.

On Kin `b08547b9` and gallery `ecb0053`, change only the scramble shared by
receivers on each north panel. Trace from every receiver as before. Use the
same sequence inside 32 px or 64 px tiles or across an entire panel. The
coordinated control assigns different directions within a tile.

Before filtering, with exactly 256 rays per anchor, RMS variation of the
16 px neighbor differences was 21.69 for independent scrambles and 16.01
with panel sharing. Variation of the panel mean rose from 0.25 to 2.83.
Within 32 px tiles the differences varied by 15.95, but across tile
boundaries by 22.44. The apparent benefit depends on which pairs are read.

### Does the variation survive filtering?

Return to the 2,596-query limit, the broad filter and 16 px pitch. Average
frames 180 and 360, four grid phases, four sequences and both Cycles seeds
at 256 simulated frames. Each sampler averaged about 337 rays per anchor.
Broad variation measures how much the 117 px average fluctuates across
sequences after removing the mean of each panel, pooled as an RMS.

| Directions | Wall MAE | Contrast RMS | Broad variation | Patch error | Passes |
| --- | ---: | ---: | ---: | ---: | ---: |
| Coordinated 4 × 4 | 9.71 | 3.29 | 1.38 | 4.98 | 25/64 |
| Independent | 9.78 | 3.34 | 1.60 | 5.79 | 8/64 |
| Shared over 32 px | 10.47 | 3.84 | 2.30 | 4.80 | 15/64 |
| Shared over 64 px | 10.35 | 4.05 | 2.86 | 5.65 | 2/64 |
| Shared across the panel | 10.63 | 4.33 | 3.55 | 5.38 | 0/64 |

The marked patch was too dark relative to its surroundings in all 320
comparisons. The wider blotches varied with the sequence. Panel sharing
also increased broad variation at 64 frames (2.82 to 6.69), at 24 px
after 256 frames (1.14 to 1.91) and on frame 300 at 16 px (1.56 to 3.32).
These comparisons share samples. The panel experiment has just four
scrambles per panel. This measures sensitivity to sampling in frozen views.

Try spending half the budget on coordinated broad light and half on the
difference between narrow and broad. At 16 px, panel sharing for just that
difference reduced patch error from 3.67 to 3.03 versus independent
directions. Contrast RMS worsened from 3.97 to 4.34, with 1/64 passes.

GPU readback matched the CPU direction check for 3,870,720 batch leaders
and the earlier stratified control sums and query counts exactly. The CPU
replay reproduced 3,120 earlier score rows within 1e-10. See
`out/runs/gi-receiver-triangles/neighbors.png` and `neighbors.zip`.
Run `python3 replay.py` with NumPy and SciPy in the extracted directory
and `python3 maps.py` with Matplotlib for the heatmaps.

## North wall control in Kin, Unreal and Godot

**16 December 2026.** On a common static subset of the Atrium, Kin had
the smallest whole-wall errors at both sun directions. Godot had the
smallest error in the average contrast of the marked patch. That average
hides differences between pixels inside the square.

### Common scene and measurement

Render the same 39 boxes in each engine and in Blender 5.2.2 Cycles.
Take the Atrium floor, three walls, ledges, cornice, columns, frame and
pool rim transforms from gallery `ecb0053`. Use rectangular shafts and
solid side walls. Omit the sky, lamps, portals, mirror surface, water,
props and characters. Set the north wall to diffuse white and the other
surfaces to rough neutral grey (linear albedo 0.50289). The white wall
also participates in bounces here. The full Atrium study above uses a
camera-only white receiver. **The two sets of scores are separate.**

Use the original 1280 × 720 north view, 55° vertical field of view and
wall masks. Keep the sun elevation and aim just away from the receiver,
then repeat from the opposite side. The two directions toward the sun
are (±0.8328472, 0.5531467, −0.0198594). Use a white sun of strength
2.3 in Kin and Godot and 2.3π in Cycles and Unreal. The wall receives
only indirect light. Do not fit exposure or subtract a measured bias.

| Renderer | Capture settings |
| --- | --- |
| Kin `b08547b9` | Existing voxel GI, 817 probes × 80 rays, 12.5 cm cells, Atrium filter radius 1.8, GI intensity set to 1. Read the half-resolution surface light directly. |
| Unreal 5.8.4 | Vulkan SM6, software Lumen, GI scalability 3. Persistent SceneCapture2D with Lumen enabled explicitly, surface cache scale 1, manual exposure and linear HDR scene color. The higher-quality run sets scene detail and lighting quality to 2 and final gather quality to 4. |
| Godot 4.7.2 | Forward+, linear HDR viewport, Lambert material, SDFGI with four cascades. Stock uses the default 20 cm cells, occlusion off and default light bake mode. Also test a static sun with occlusion on at 20 and 12.5 cm. |
| Cycles | Diffuse materials, eight diffuse bounces, 640 × 360, 512 samples per pixel, seeds 0 and 37, no denoising. |

Average 2 × 2 pixels of Unreal and Godot linear light to Kin's sampling
grid. Apply the earlier σ = 2 texel Gaussian to each reference panel
separately. Report luminance of irradiance divided by π and multiplied
by 1,000. Use the same 29 and 117 px contrast windows, 44 × 44 px patch
and 48 px right edge. Average the four measurements from the two sun
directions and two reference seeds at frame 360.

### Errors against Cycles

| Renderer | Wall MAE | Contrast RMS | Patch error | Patch pixel MAE | Absolute edge bias |
| --- | ---: | ---: | ---: | ---: | ---: |
| Kin | 7.82 | 4.88 | 2.92 | 3.94 | 8.47 |
| Unreal Lumen | 17.06 | 6.50 | 5.66 | 5.96 | 35.44 |
| Unreal Lumen, higher quality | 16.38 | 5.94 | 4.33 | 4.77 | 35.05 |
| Godot SDFGI, stock | 46.37 | 8.75 | 0.89 | 4.58 | 49.46 |
| Godot SDFGI, static sun and occlusion, 20 cm | 44.31 | 10.19 | 6.35 | 6.70 | 48.89 |
| Godot SDFGI, static sun and occlusion, 12.5 cm | 75.68 | 9.95 | 1.35 | 4.42 | 75.81 |
| Difference between smoothed Cycles seeds | 1.42 | 0.71 | 0.16 | 0.57 | 0.17 |

Patch error takes the absolute value **after** averaging signed contrast
error over the square. Patch pixel MAE takes it **before** averaging.
With the sun from the east, stock Godot scored 0.04 and 2.74 respectively.
For Kin the scores were 0.13 and 0.90. With the sun from the west, Godot
had the lower patch pixel MAE (6.43 against 6.97). Both directions matter.
The prominent vertical band of contrast error switched sides in Kin
and Lumen when the sun moved. Broad light error, measured as RMS of the
117 px mean error after removing each panel's mean, was 4.26 in Kin,
13.01 in Lumen and 35.80 in stock Godot. This is a spatial error against
Cycles. The earlier sampling experiments measured variation across runs.

### Calibration and limits

Unshadowed front lighting at 0.25 and 0.75 gave 0.24988 and 0.74951
in Unreal scene color and the requested values in Godot. Their GI-off
controls were black throughout both masks. A zero-bounce Cycles check
found five nonzero pixels in the final column of 46,209 sampled pixels
with the sun from the west. Removing a one-texel border from every
panel before scoring gave 7.72, 16.80 and 46.15 wall MAE for Kin,
Lumen and stock Godot. The whole-wall order also held at 180 and 300
frames. Each engine has its own material response, shadow implementation
and update cadence. Kin's scene export reports a 0.53° sun angle, while
Cycles and Lumen use a zero angle. Equal frame counts do not equalize GPU time. This
control cannot rank general engine quality or predict the error of the
moving, textured Atrium.

See `out/runs/gi-receiver-triangles/contenders.png` and `contenders.zip`
locally. Run `python3 scores.py` with NumPy and SciPy in the extracted
directory, then `python3 maps.py` with Matplotlib for signed contrast and
brightness maps. The archive includes the linear measurements, calibration
controls, individual scores and capture sources.

## Tracking the north wall through camera motion

**16 December 2026.** Kin had the lowest mean lighting error in motion.
Higher-quality Lumen had the lowest local contrast error. Godot SDFGI
held its lighting nearly fixed, including its large spatial errors.
Kin had the largest single jump. Keep the trial changes out of the
renderer until they preserve spatial accuracy on later frames.

### Measuring the same points

Use the [static 39-box control](#north-wall-control-in-kin-unreal-and-godot),
the same two sun directions and the same two Cycles seeds. The wall is
diffuse and the lighting is fixed. A point on it should keep the same
brightness as the camera moves. Keep the camera parallel to the wall,
7.4 m away. Start at the centre on frame 360, move 34.24 cm right,
68.48 cm left and return to the centre on frame 424. Each step moves
the image of the wall exactly two pixels at 1280 × 720, or one texel
on the comparison grid. Follow the projected positions without resampling.
Run a separate fixed camera over the same frame numbers.

At the extremes, the columns hide up to three outer texels. Trim eight
texels on every side of each panel before filtering or scoring. Check
projected box bounds at all 33 camera positions. At both turns and at
the centre, check the Unreal and Godot masks under uniform front light.
This keeps 36,337 points per frame. Trimming twelve texels instead kept
the order of the four renderers on wall MAE, contrast RMS and step RMS.
Use these masks for the whole sequence, including the stationary control.
This changes the contrast windows near the edges compared with the
earlier untrimmed scores.

Use the same linear units as above. For spatial errors, average the
individual frame and reference scores. For **step RMS**, take the RMS
of the brightness change at each point over all 64 steps. **Peak** is
the largest single step's wall RMS. **Temporal SD** is the RMS deviation
from each point's own mean over the sequence. Average each measurement
over both directions except peak, which takes the worse direction.

| Renderer | Wall MAE | Contrast RMS | Still step RMS | Moving step RMS | Peak | Moving temporal SD |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Kin | 8.05 | 5.48 | 0.593 | 0.745 | 3.440 | 1.584 |
| Unreal Lumen | 17.78 | 5.70 | 0.604 | 0.943 | 1.777 | 2.754 |
| Unreal Lumen, higher quality | 17.31 | 5.08 | 0.401 | 0.856 | 1.480 | 2.679 |
| Godot SDFGI, stock | 44.61 | 9.07 | 0.009 | 0.007 | 0.039 | 0.015 |

### Two sources of instability in Kin

1. **Probe updates.** The biggest steps on both stationary and moving
   views occur on frames 363 and 418. A full pass over 44,928 probes
   at 817 per frame takes about 55 frames. The regular update loop visits
   neighbouring probes together. Test spreading visits over the room
   by rotating the order of the Z slots within each X,Y column by
   `(19*x + 11*y) % countZ`. Every column still visits every slot once
   per pass. Initial placement, pending updates and the 80 rays per
   probe stay the same. This also changes which ray rotation a probe
   receives. Its effect on spatial error can vary between sweeps.
2. **Filter samples near silhouettes.** Subtract the stationary field
   from the moving one at each point and frame. Before the surface pass,
   the step RMS of this difference was below 0.002 in both directions.
   After that pass it was 0.443 and 0.481. The strongest changes follow
   the edges of the columns. For filter radii above eight texels, try
   reducing an accepted sample's weight as the silhouette approaches it.
   Count how many of the next three texels along its spoke have depth
   within 4% of its depth. Multiply its weight by `(1 + count) / 4`.
   Only the already accepted sample contributes light. The paired step
   RMS fell to 0.234 and 0.253. This depth heuristic needs checks on
   oblique surfaces and thin objects before wider use.

### Does it hold on later frames?

Start a fresh run, hold the camera still until frame 470, then traverse
the same path three times through frame 662. These are later probe
updates on the same scene. Consecutive sweeps share a boundary frame.
All four runs use 65,360 rays per frame.

| Kin, 193 frames | Wall MAE | Contrast RMS | Patch pixel MAE | Step RMS | Peak | Temporal SD |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Current | 8.76 | 5.43 | 5.33 | 0.676 | 3.680 | 2.616 |
| Fade filter samples | 8.79 | 5.45 | 5.30 | 0.567 | 3.695 | 2.552 |
| Spread probe updates | 9.05 | 5.47 | 5.57 | 0.573 | 1.402 | 2.290 |
| Both | 9.08 | 5.48 | 5.49 | 0.460 | 1.239 | 2.230 |

Combining the changes reduced peak and step RMS in each sweep in both
directions. Wall MAE improved from 8.05 to 7.46 on frames 360–424, but
the later result depended on the sun. With western light it went from
9.76 to 9.40. With eastern light it went from 7.76 to 8.77. A smoother
sequence can still carry the wrong amount of light.

### Cost and reproducibility

Time the west-lit path separately at 1280 × 720 on the RTX 4080 Laptop GPU.
Keep three full cycles (192 samples) per run without per-frame image
readback. Kin's Vulkan timestamp device reproduced all 65 west-lit
measurements exactly with screen-space reflections. Two baseline runs
gave 0.814 and 0.836 ms median for the view. Four alternating pairs
(ABBA then BAAB) gave 0.855 ms for the current renderer and 0.865 ms
for both changes, taking the median of run medians. The paired changes
ranged from −0.9% to +5.3%. Median p95 was 0.905 and 0.906 ms. The GPU
reported thermal throttling. This leaves cost parity unresolved.

The other engines' counters have different scopes. Godot reported
0.509 and 0.585 ms for the viewport. In Unreal, disable realtime
rendering of the editor viewport and retain the persistent capture.
The GPU frame counter still includes Slate. The two Lumen runs reported
11.19 and 10.11 ms at median graphics clocks of 450 and 555 MHz. The
higher quality runs reported 4.52 and 4.61 ms at 1,665 and 1,575 MHz.
Those clock changes confound even the within-engine comparison.
**Equal GPU cost across engines remains unverified.** These are short
linear-light controls. They do not measure displayed flicker, a camera
cut, moving lights or the full Atrium.

See `out/runs/gi-receiver-triangles/motion.png` and `motion.zip` locally.
Extract the archive and run `python3 verify.py`, `python3 score_motion.py`,
`python3 crosscheck.py` and `python3 report.py` with NumPy and SciPy.
`python3 times.py` summarizes the GPU runs and `python3 heat.py` draws
the maps with Matplotlib. The single-frame scoring code agreed on 252
spot checks, including the turns and the return to centre.

## Matching ray rotations across probe schedules

**16 December 2026.** Keep Kin's current schedule for now. Spreading
updates and fading filter samples while preserving each probe's rays
reduced the largest jump by 69% and step RMS by 29%. Wall error against
Cycles still rose 2.1%. The matched sequence is a useful control for
testing why that difference remains.

### What changes when a probe moves to another frame?

Kin rotates the rays once per batch. Changing a probe's update frame
also changes its directions. On the fixed 52 × 18 × 48 grid this changed
the rotation assigned to 484,799 of 495,926 regular visits through frame
662. To isolate update order, keep the first 44,928 priority visits
intact, including revisits. For each later visit, reconstruct its batch
in the original order. With zero-based visit number `v`, probe slot `i`
and `N = 44,928`, the original visit is `q = floor(v / N) * N + i`.
Use `ray_rotation(817 * floor(q / 817) + salt)` in both trace and update.
The per-slot azimuth stays the same.

The test stores a 16-bit slot and a 16-bit rotation index in each batch
entry and appends the distinct 3 × 3 matrices to the same buffer.
This only covers one fixed level. The room-wide spread moves a visit by
up to 54 frames and adds a median 2,016 bytes per regular batch (peak
3,744). Also try rotating by `(3*x + 5*y) % 8` inside each group of eight
Z layers. That changes the permutation and limits displacement to nine
frames, with a median 360 extra bytes (peak 684).

Check all 540,854 recorded visits per schedule, including the last
partial sweep. Both matched schedules assigned the original rotation
to every regular visit. With the original order, loading rotations
through the table reproduced all 130 tracked frames across both sun
directions exactly. Repeating the current and spread-only controls also
reproduced all 193 west-lit frames for each.

### Accuracy and stability at the same ray count

Repeat [the moving camera test](#tracking-the-north-wall-through-camera-motion)
on frames 470–662 with 817 probes × 80 rays per frame. Use three sequences
by adding 0, 2³² or 2³³ to the rotation input from startup. Average the
six sequence and sun combinations. Step p95 is the mean of their 95th
percentiles of single-step wall RMS. Peak takes the worst of all six.
All trials except current Kin include the three depth checks near
silhouettes. The previous trial uses the actual frame's rotation.

| Kin, 193 frames | Wall MAE | Contrast RMS | Patch pixel MAE | Step RMS | Step p95 | Peak | Temporal SD |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| Current | 8.908 | 5.434 | 5.482 | 0.664 | 0.927 | 4.835 | 2.691 |
| Previous trial | 9.416 | 5.498 | 5.403 | 0.478 | 0.808 | 1.635 | 2.534 |
| Spread across room, matched rays | 9.092 | 5.450 | 5.448 | 0.473 | 0.762 | 1.478 | 2.416 |
| Groups of eight, matched rays | 9.003 | 5.455 | 5.439 | 0.482 | 1.111 | 1.867 | 2.602 |

Matching the rays recovered 64% of the previous trial's excess wall
MAE on average. It improved MAE in four of six cases over that trial.
Against current Kin the room-wide version improved step RMS, p95 and
peak in all 18 paired camera traversals. Wall MAE and contrast RMS rose
in all six full sequences. Groups of eight brought wall MAE closer to
current Kin but raised step p95 in every case.

To isolate the effect of ray choice, turn off the fade and use the
original sequence. Compare the reordered field directly with current
Kin just after each full probe sweep (frames 495, 550, 605 and 660).
Across both sun directions the mean RMS difference fell from 4.608 to
0.369 with matched rays. This measures agreement with Kin. The Cycles
errors are in the table above. Next, hold the light sampled for secondary
bounces fixed during a sweep to separate feedback from the effect of
updating different probes at different times.

### GPU cost and replay

Time the same west-lit 1280 × 720 view as before. Thermal throttling
affected both the initial run and a repeat with cooling breaks. In the
repeat, two preliminary runs of current Kin gave medians of 0.809 and
0.820 ms. Run the four modes in table order and then in reverse, taking
192 samples per run. The medians of run medians were 0.818, 0.870, 0.855
and 0.860 ms respectively. Both matched room-wide runs were slower than
their paired baselines (+3.1%, +6.0%). Cost parity remains unverified.

See `out/runs/gi-receiver-triangles/rotation.png` and `rotation.zip` locally.
Extract the archive and follow its README to check visits, recompute the
scores, repeat 180 single-frame cross-checks and redraw the chart. The
archive includes the capture changes and both sets of GPU logs.

## Probe age and bounce feedback

**16 December 2026.** Which probes have refreshed explains most of the
difference between schedules on the static north wall. With live bounce
lighting, delaying the change in order until the grid had warmed up
recovered 72% of the previous trial's excess wall MAE. The gain shrank
on later traversals. Keep the current renderer while testing how long
that gain lasts.

### Hold the input to probe rays fixed

Repeat the [matched-ray experiment](#matching-ray-rotations-across-probe-schedules)
with two update orders and two sources of light. Use the same 36,337 wall
points, six sun and ray combinations, frames 470–662 and 65,360 rays per
frame. Keep the current surface filter in all four cases.

Start every run in the current order. At frame 440, after lighting the
voxels and before tracing probes, copy both front and back radiance
volumes. For the frozen runs only, bind those copies to the probe trace
through frame 662. Keep voxel lighting and the surface filter's local
lookups live. The first 761 visits of frame 440 finish the eighth sweep.
Switch to the room-wide spread for the remaining 56 visits and onward
in the two reordered runs. Each probe retains its original ray sequence.
All six live sequential runs reproduced the earlier filtered captures
exactly.

At each tracked point subtract the sequential result from the spread
result. Do this separately for live and frozen light. Subtract the two
signed differences before taking the RMS to measure how much changing
the bounce input affects the comparison. Pool all points, frames and
cases for each RMS. These are differences between schedules. The table
below them measures accuracy against Cycles.

| Difference between schedules | Before filtering | After filtering |
| --- | ---: | ---: |
| Live input | 3.564 | 1.585 |
| Frozen input | 3.565 | 1.583 |
| Live difference minus frozen difference | 0.178 | 0.159 |

With frozen input the mean filtered difference was 2.211 RMS near the
middle of a sweep and 0.144 just after it ended. The largest differences
clustered near the floor and outer edges. At all 24 sweep boundaries
(frames 495, 550, 605 and 660 in six cases), irradiance and distance
hashes matched across frozen schedules for probes with equal visit
counts. With live input the irradiance hashes differed at every boundary.

Each boundary frame already contains 63–84 visits from the next sweep.
For the original ray sequence and both suns, keep the first 84 slots
in their original positions by swapping their destinations within each
column. Now both frozen schedules have refreshed the same probes. All
36,337 tracked points matched exactly before filtering at all eight
boundaries. After filtering the mean difference was 0.011 RMS, with
local voxel lighting still live.

### What the schedule costs in accuracy

Use the [same score definitions](#tracking-the-north-wall-through-camera-motion)
as before. Add the silhouette fade to the live spread run and compare
with the previous trial, which started spreading immediately after
initial placement. The frozen rows are diagnostic. They stop later
changes in voxel lighting from reaching probe rays.

| Kin, 193 frames | Wall MAE | Contrast RMS | Patch pixel MAE | Step RMS | Step p95 | Peak |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Current | 8.908 | 5.434 | 5.482 | 0.664 | 0.927 | 4.835 |
| Spread after warmup | 8.927 | 5.431 | 5.482 | 0.593 | 0.967 | 1.575 |
| Frozen, sequential | 8.801 | 5.437 | 5.482 | 0.663 | 0.927 | 4.807 |
| Frozen, spread after warmup | 8.772 | 5.436 | 5.478 | 0.594 | 0.968 | 1.553 |
| Spread after warmup with fade | 8.960 | 5.453 | 5.438 | 0.473 | 0.762 | 1.491 |
| Previous spread with fade | 9.092 | 5.450 | 5.448 | 0.473 | 0.762 | 1.478 |

Spreading updates changed wall MAE by +0.019 with live input and
−0.028 with frozen input. The difference of +0.047 had the same sign
in all six cases. Feedback consistently raised the relative MAE of the
spread schedule even though most pointwise differences survived the freeze.

With live lighting, the fade added 0.033 MAE and brought step p95 below
current Kin in every case. Starting the spread earlier added another
0.132 MAE. Delaying it left wall MAE 0.58% above current Kin and reduced
the peak jump by 69%. Step RMS, p95 and peak improved on all 18 paired
traversals. Contrast RMS still rose in all six full sequences.

The delayed start's advantage over the previous trial fell from 0.169
to 0.134 to 0.094 MAE over the three traversals. Extend the live runs
past the influence of the shared warmup before choosing a schedule.
This static test cannot establish responsiveness to changing light.
The extra copies and readbacks serve the diagnostic only. This run
does not establish GPU cost.

The local `out/runs/gi-receiver-triangles/freeze.png` shows the spatial
differences and the sweep cycle. The accompanying `freeze.zip` contains
capture sources, readback hashes, tracked measurements and the replay
commands in its README. The earlier scoring code agreed on 152 spot checks.

## How long the warmup advantage lasts

**16 December 2026.** The start time had no measurable effect on the
last three camera traversals. Both spread schedules produced exactly
the same filtered wall samples. Against current Kin, the combined
spread and fade still reduced the largest jump by 70% in that window,
with 0.17% higher mean absolute error against Cycles.

### Same rays, two start times

Repeat the [live runs](#probe-age-and-bounce-feedback) without freezing
or copying radiance. Compare current Kin with two trials using the same
matched rays and silhouette fade. Start spreading updates after one
probe sweep in the early trial and after eight in the delayed trial.
Keep the Atrium's 0.6 history limit and 65,360 rays per frame. Use three
ray sequences, two sun directions and the same two Cycles references.

Continue the 64-step camera path without resetting probe history.
Capture traversals 1–24 (frames 470–2006), keep rendering for another
20 traversals, then capture 45–47 (3286–3478). Count each shared boundary
frame once within a window. Skip the gap when measuring steps. The first
193 frames matched the earlier captures exactly in all 18 runs.

| Camera traversals | Early minus delayed wall MAE | RMS between schedules | Unequal samples |
| --- | ---: | ---: | ---: |
| 1–3 | 0.132107 | 0.272746 | 36,499,510 |
| 4–6 | 0.047995 | 0.118849 | 17,809,550 |
| 10–12 | 0.005790 | 0.040368 | 2,157,557 |
| 22–24 | 0.000047 | 0.002353 | 21,038 |
| 45–47 | 0 | 0 | 0 |

Each row covers 42,078,246 point comparisons. Verify equality on the
stored half-precision values at all 36,337 tracked points, including
both panels. The last window starts about 52 probe sweeps after the
delayed switch. The gap prevents locating the exact frame of agreement.
This tests the visible wall under static lighting. It does not show
that every probe in the scene has converged.

### Does the reduction in jumps persist?

Use the [moving-camera scores](#tracking-the-north-wall-through-camera-motion).
For each window average the six cases except for peak, which takes the
largest single jump. Compute each case's step p95 over the whole window.

| Traversals | Mode | Wall MAE | Contrast RMS | Patch pixel MAE | Step RMS | Step p95 | Peak |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 1–24 | Current | 9.840 | 5.387 | 5.385 | 0.646 | 0.928 | 5.693 |
| 1–24 | Early spread and fade | 9.896 | 5.406 | 5.345 | 0.470 | 0.772 | 1.627 |
| 1–24 | Delayed spread and fade | 9.870 | 5.407 | 5.344 | 0.470 | 0.773 | 1.631 |
| 45–47 | Current | 9.922 | 5.372 | 5.614 | 0.612 | 0.897 | 4.498 |
| 45–47 | Either spread and fade | 9.939 | 5.395 | 5.549 | 0.460 | 0.756 | 1.365 |

The delayed version reduced step RMS and peak in all 162 paired
traversals and step p95 in 149. In the last window the marked patch
improved in all six cases while whole-wall contrast error rose in all
six. The start delay helps during warmup. Changing the start time alone
cannot remedy the persistent spatial error in this scene.

### Cost and replay

Time the west-lit view separately on the RTX 4080 Laptop GPU at
1280 × 720, with SSR and no per-frame readbacks. Compare current (A)
and delayed (B) in order ABBA then BAAB, using 192 native GPU view
timestamps per run on frames 470–661. Sleep 9.5 ms on the host per frame
to limit heating. Median view times across run medians were 3.859 and
3.876 ms (+0.45%). The four paired changes ranged from −2.46% to +2.83%.
None of the 346 telemetry readings in the measured intervals indicated
thermal throttling. The GPU ran at low clocks, with run medians of
525–570 MHz graphics and 810 MHz memory. These paced measurements leave
full-speed cost unresolved.

Keep the current renderer. The next useful check is how quickly light
and shadow recover after a light moves or an occluder leaves the wall.
The local `out/runs/gi-receiver-triangles/steady.png` plots the nine
windows. Follow the README in `steady.zip` to replay the tables, graph,
162 individual frame checks and GPU timings. It includes the complete
tracked fields for the last window, plus frame scores, selected samples
and capture scripts for the longer run.

## Proposed renderer

### 1. Keep the world estimate independent

Let `B(x)` be the final linear RGB indirect light from
[gi_surface](../engine/shaders/gi_surface.comp.glsl) at a half-resolution
receiver. It already includes GI intensity, existing history, surface
reconstruction and ledge correction. Keep the current clipmaps, probe
schedule, visibility, feedback and material inputs for the first comparison.
The world estimate serves every offscreen bounce and is the complete
fallback. Never feed the visible correction back into the world field.
Otherwise moving the camera would change the room's stored light.

### 2. Measure the same quantity along a better path

Use the depth and geometric normal from the prepass. Select a real point
on a continuous opaque surface in each scheduled tile. Skip ambiguous
depth footprints, sky, unsupported materials and incomplete GI coverage.
Start at the receiver with a scale-aware geometric error bound. Reject a
numerical self-hit without skipping another face of the same mesh.

Trace cosine-weighted directions about the receiver normal. For this PDF
the mean incident radiance directly estimates irradiance divided by π.
Give valid black paths their full weight. A true miss sees the same sky
as the probe path. Incomplete geometry, exhausted work or an unresolved
portal is a failed estimate. Never turn it into sky or silently normalize
over only the bright survivors. Reject the affected batch and use `B`.

At the first triangle, evaluate the actual side, UV, material, sun visibility
and direct lighting at the intersection. Use world probes at the hit for
subsequent diffuse bounces. Match the current emitter exclusion, including
the exception after a portal, directionality of metal, lamp ranges and
linked beams. Do not copy fog, screen color, camera specular or direct
lighting at the receiver into this estimate. Apply receiver intensity
once. Call the result `S`. Test with a uniform sky and a black absorber
before using the gallery.

Start with a frozen, complete triangle scene. For the live experiment,
reuse compatible geometry and hit routines from the
[reflection queries](../experimental/vulkan_native_access/reflection.comp.glsl)
and [lighting](../experimental/vulkan_native_access/reflection_lighting.inc.glsl).
Check that recording, masks, material revisions, cutouts, poses and
apertures match the GI scene before sharing. A hybrid reflection scene
can omit geometry that matters to GI. Kin's existing native **probe**
gather excludes linked rooms and several Atrium material and light types.
Enabling that flag cannot implement this experiment. Keep the voxel field
active. If the required geometry is absent or only available later in the
frame, use the baseline. Do not build a second scene just for this pass.

### 3. Reconstruct the signed correction

Start with a fixed tile grid and one anchor per tile. Preserve the anchor's
actual world position through reprojection. Compute the difference against
the **current** baseline at that same point in the same units.

```text
delta[i] = S[i] - B(anchor[i])
weight[i] = surface_match[i] * spatial_weight[i] * confidence[i]
correction = sum(weight[i] * delta[i]) / sum(weight[i])
result = max(0, B(x) + support(x) * correction)
```

For zero support or weight, return `B(x)` exactly. Support in [0, 1]
depends on valid spatial coverage, age and uncertainty. Normalization
alone would let one weak tap replace the whole estimate. Keep negative
differences through filtering. Use common RGB weights. Matching surfaces
must agree in position, plane and normal along the path between them.
Reject silhouette, portal, thin-wall and disocclusion crossings. Never
extend domain coverage. Bound the gather in world and screen space.

In [gi_resolve](../engine/src/renderer/gpu/gpu_gi3d.cpp), finish the current
surface pass first. Compute anchor differences from that immutable output.
In the prototype write corrected RGB and original depth to a separate
half-size target before [GTAO](../engine/src/renderer/gpu/gpu_lighting3d.cpp).
No neighbor reads from a target being written. Leave raw history, slope,
coverage and contact channels intact for the RGB isolation test. Compare
flat and normal-mapped walls with AO on and off. A corrected flat receiver
does not validate the directional slope or contact occlusion. Reject a
candidate that double-darkens contacts or distorts normal-map response.
Only remove the old ledge estimate in a later controlled comparison that
recomputes both sides of the subtraction and the corresponding AO input.

### 4. Reuse samples without preserving yesterday's error

Store the independent estimate, sample moments, world point, normal,
age and revision per anchor. Recompute the difference each frame.
A cached difference would keep compensating for an old probe estimate
after the probes converge. Reproject only within the same view and
surface. Expire changed visibility, material, pose or light paths.
Reset on a camera cut, resize, incompatible GI change or portal edit.
Use the existing separate lamp response as the reference for moving lights.
If a change cannot be localized safely, drop confidence. Track how much
time the feature actually spends falling back.

Give newly exposed and uncertain surfaces first access to a bounded
queue, then refresh older samples in rotation. Keep independent sample
sequences across anchors and visits. Do not select solely on local
brightness variation. The right edge shows that a smooth estimate can
still carry a large bias. Keep sparse exploratory coverage on quiet surfaces.
Borrowed views keep the lender's world lighting and their own histories.
Start with the main view only.

## Paying for the work

- **Inactive path.** Preserve the current code path and shaders for GI off,
  baked-only, unsupported and nonparticipating views. Require zero added
  resources, dispatches, scene builds and pipeline warm-up there. No global
  increase in grid density, resolution or rays.
- **First live budget trial.** Atrium schedules 817 × 80 = 65,360 world
  rays per regular frame. Compare that with 817 × 64 = 52,288, leaving
  13,072 candidate segment slots. At two queries per sample this buys at
  most 408 anchors × 16 samples. Linked segments, shadow tests and extra
  lights consume that allowance too. Prebudget complete paths or reduce
  the batch. Report actual queries, sleeping probes and costs separately.
  Protect initial visits and scrolling first. Measure a 64-ray world-only
  control to expose lost feedback quality. Equal scheduled slots do not
  imply equal work.
- **Convergence risk.** At 720p, a full 16 px grid has 3,600 tiles.
  At 408 anchors per frame a sweep takes nine frames. Accumulating 256
  samples everywhere would take about 142 frames even before invalidation.
  The replay used Cycles paths, which can do more work per sample. Treat
  sparse reuse and rapid recovery as conditions for feasibility. Fall
  back during motion if the estimate cannot converge fast enough.
- **Memory.** A separate RGBA16F half-size result costs 1.76 MiB at 720p
  and 7.03 MiB at 1440p. Two 64-byte records per 16 px tile would add
  0.44 and 1.76 MiB respectively. These are design estimates. Count queue,
  filtering, descriptors and any acceleration structure changes as well.
  Use fixed capacity and fence-safe lifetime. No per-frame CPU readback.

## Order of work and rejection criteria

1. **Validate the signal.** At high sample count on frozen frames, compare
   receiver triangles with the voxel control, using identical origins
   and directions where valid. Record primitive, side, distance and
   source lighting for each anchor. Compare direct sun alone at the
   hit, then sky, lamps, emission and feedback. If a truly surface-based
   gather still misses the wall gradient, isolate hit shading and later
   bounces before spending time on a denoiser.
2. **Test reconstruction at the budget.** Compare full light, the signed
   difference and the unmodified renderer at 16 and 24 px, using the same
   samples. Sweep grid phase and ray sequence, withhold additional camera
   positions and lighting states from tuning. Keep the fixed baseline
   and reduced world-only control in every run.
3. **Test movement and generality.** Add validated reuse only after the
   static signal wins. Run north and west, portal shutters and crossings,
   the moving orb and character, thin and thick rooms, Cornell emitters,
   Sponza, and Bistro day, night and street motion. Match lamp ranges
   and use unfolded portal controls where possible. Label unmatched
   transport separately. Extend the existing GI resolve, hit, history,
   reconstruction, area-light and portal tests, including fallback identity.
4. **Decide on deployment.** Use the proposed acceptance thresholds
   below. Keep the current path if gains require scene-specific tuning,
   another full geometry build, or sustained added frame cost. Consider a
   portable triangle refinement path only after the signal proves useful.

| Gate | Proposed requirement |
| --- | --- |
| North wall | At least 30% lower linear MAE and absolute patch contrast error, halve absolute right-edge bias and improve whole-wall contrast RMS. Check both panels, bottom strip and displayed images separately. |
| Other scenes | No repeatable regression beyond reference and baseline variation in local or full-frame quality, light leaks, flicker, ghosting, startup or response to light changes. Require zero new history leaks through a shutter or cut. |
| Time | Run paired A/A then alternating A/B on identical hardware at 720p and 1440p. Target parity. Reject a repeatable increase above 2% in median or 5% in p95 whole-frame time on any covered workload. If noise masks those limits, leave the result open. Report cold start, first appearance, crossings, CPU, GPU and p99 separately. |
| Cost control | Verify the inactive path is identical. Record added bytes, allocations and all GI phases including query preparation and reconstruction. Keep timed runs separate from instrumented captures per the [validation guide](rendering_validation.md#scene-quality-timing-and-memory-evaluation). |

The frozen north-wall result supports keeping the world field intact.
Before changing the filter again, separate the signed error that persists
at the patch from the variance of the sampled correction by light source.
Check which sources need better integration across the wall.
