# 3D rendering quality — Bistro, 12 December 2026

**Sun shadow width was the first target.** The fixed filter left the shadow across the cobbles darker and
sharper than in Cycles. Doubling each map's side helped the chairs but hurt the cobbles.
[Q1](#q1-sun-shadows) compares three approaches to softening distant shadows while keeping contacts crisp.
[Q2](#q2-indirect-light) checks where probe rays hit, how their light is averaged and how it changes over time.
[Q3](#q3-reflections) measures how reflections change when the camera loses or regains sight of an object.
[Q4](#q4-materials) follows backlighting through the material import and checks sharpening during a pan.
[Q5](#q5-linked-portals) compares a linked portal with a direct view of the same room as the eye crosses.
[Q5.1](#q51-point-and-spot-lights-through-one-link) checks local lamps against the same path unfolded into one room.
[Q5.2](#q52-lamp-light-in-gi-and-volumetric-fog) follows that light into a diffuse bounce and the air.
[Q5.3](#q53-portal-edges-and-moving-doors) checks the aperture, shared shadow maps and a closing door.
[Q5.4](#q54-narrow-openings-and-two-doors) checks slit lighting and independent doors across GI levels.
[Q5.5](#q55-moving-portals-and-subpixel-lighting) follows moving lamps and openings and measures flicker and residual light.
[Q5.6](#q56-diagonal-beams-and-colour-changes) checks thin blockers during a pan and overlapping lamps in fog.
[Q5.7](#q57-tiny-openings-and-overlapping-beams) tests tilted walls and a shutter behind one of two portals.
[Q5.8](#q58-overlapping-lamps-in-fog) measures the shutter response when both beams light the same colour channel.
[Q5.9](#q59-moving-blockers-and-grazing-angles) follows a moving strip across a tilted wall and measures CPU work for large caster sets.
[Q5.10](#q510-moving-cameras-and-oblique-blockers) measures flicker during camera motion and changes in opening size.
[Q5.11](#q511-moving-lamps-in-fog) follows a weaker lamp leaving and returning to a steady beam.
[Q5.12](#q512-partial-beam-movement) measures lag when a moving lamp still lights the same patch of fog.
[Q5.13](#q513-turning-and-crossing-lamps-in-fog) tracks a spot turning in place and two lamps crossing behind one opening.
[Q5.14](#q514-steady-shadows-as-a-doorway-opens) checks whether a fixed shadow changes as the opening grows taller.
[Q5.15](#q515-sampling-long-slits) measures the cost of long slits and tracks both dimensions changing together.
[Q5.16](#q516-rolling-slits-and-turning-lamps) checks rolling openings, moving strips and slow reversals in fog.
[Q6](#q6-hardware-ray-query-gi) compares hardware and voxel tracing at two probe grid sizes on a static Bistro street.
[Q6.1](#q61-moving-textured-cutouts) checks hardware GI as the camera crosses a grid boundary and a lit cutout moves.
[Q6.2](#q62-textured-bistro) compares imported materials, cutouts and emissive maps in three Bistro views.
[Q6.3](#q63-native-memory-and-cpu-cost) measures the cost of sizing the native buffers and indexing meshes.
[Q6.4](#q64-gpu-memory-for-probe-hits) measures the effect of keeping hit data in video memory.
[Q6.5](#q65-distant-cutouts) checks when probe rays can skip distant foliage.
[Q6.6](#q66-filtered-cutouts-and-frame-timing) measures filtering and slow frames during camera motion.
[Q6.7](#q67-voxel-block-updates) measures the cost of updating voxel blocks as the camera moves.
[Q6.8](#q68-frame-pacing-and-sustained-street-slowdowns) compares paced and uncapped street sweeps.
[Q6.9](#q69-bistro-gi-in-motion) checks both directions of the sweep against Cycles at 36 camera positions.
[Q6.10](#q610-probe-coverage-on-the-street) measures why the far façade goes dark and compares four probe grids.
[Q6.11](#q611-outer-grid-motion-and-sunlight-changes) follows the camera across grid boundaries and measures how long old light persists.
[Q6.12](#q612-adaptive-sunlight-history) shortens probe history after sudden changes in sunlight and checks recovery noise.
[Q6.13](#q613-moving-sun-and-repeated-lighting-changes) tests sun motion, repeated switches and full-strength emissive materials.
[Q6.14](#q614-separate-sunlight-history) measures the effect of keeping emission and sky history stable as sunlight changes.
[Q6.15](#q615-changing-emission) measures lamp switches under steady sunlight.
[Q6.16](#q616-independent-lamp-groups) switches two groups independently with ambient light.
[Q6.17](#q617-dimming-and-tinting-lamps) measures continuous fades and colour changes.
[Q6.18](#q618-voxel-reuse-during-lamp-animation) checks voxel rebuilds and frame times during the same fades.
[Q6.19](#q619-a-1080p-walk-with-taa-and-animated-lamps) repeats the comparison with camera motion and TAA at 1920×1080.
[Q6.20](#q620-voxel-grid-crossings) measures the voxel passes when the moving grid crosses a block boundary.
[Q6.21](#q621-preparing-voxel-coverage-before-a-crossing) spreads predictable crossings over two frames.
[Q6.22](#q622-reusing-triangle-selections) measures how much CPU time a second search for the same triangles costs.
[Q6.23](#q623-reusing-static-draws-during-lamp-fades) checks the cost of extracting the GI scene on every frame.
[Q6.24](#q624-cpu-cost-of-native-ray-preparation) profiles CPU draw submission and reduces the cost of native ray preparation.
[Q6.25](#q625-hardware-ray-traced-reflections) tests offscreen reflections and measures the cost of sharing the native GI scene.
[Q6.26](#q626-glossy-reflections-through-the-atrium-portal) compares rough and polished surfaces in the portal gallery and measures the cost on Bistro.
[Q6.27](#q627-adaptive-sampling-for-glossy-reflections) measures how many rays rough surfaces can share without dimming the reflection.
[Q6.28](#q628-hybrid-reflections-in-the-authored-atrium) tests the original portal scene with its material graphs, lighting, fog and character.
[Q6.29](#q629-when-the-pool-returns-to-view) measures the cost of bringing the pool back into view through the portal.
[Q6.30](#q630-first-appearance-of-the-pool) measures the first appearance with fresh GI volumes.
[Q6.31](#q631-sharing-ray-traced-geometry-across-cameras) measures the cost of building the same ray-traced geometry for several cameras.
[Q6.32](#q632-reflection-rays-through-portals) checks which room a reflected ray sees through an opening.
[Q6.33](#q633-hardware-reflections-with-borrowed-gi) checks the linked cameras when the main view supplies their diffuse lighting.
[Q6.34](#q634-lighting-at-reflection-hits) checks direct and indirect lighting on the surfaces seen by hardware rays.
[Q6.35](#q635-materials-at-reflection-hits) compares reflected material finishes on spheres and in the Atrium.
[Q6.36](#q636-material-graphs-in-reflections) checks graph outputs against stock materials and replays the portals.
[Q6.37](#q637-environment-lighting-at-reflection-hits) compares reflected metals with a direct raster view under HDR light.
[Q6.38](#q638-local-probes-at-reflection-hits) checks local captures on polished surfaces and through portals.
[Q6.39](#q639-a-second-reflection-through-a-portal) compares a second specular bounce with a direct view into the exit room.
[Q6.40](#q640-occlusion-and-clear-coat-in-reflections) compares coated paint and occluded copper with a direct view.
[Q6.41](#q641-area-lights-at-reflection-hits) compares the lighting from three emitting polygons in a mirror and a direct view.

## What was measured

Kin `f53462b8` was built in Release and captured on an RTX 4080 Laptop GPU with SDL_GPU Vulkan under Xvfb.
The [Bistro adapter](../tools/eval/kineval/adapters.py) used the external game and baked scene, the Normal
preset, four 2048² sun cascades reaching 100 m, AO, probe GI, TAA with sharpening 1 and mip bias −1.
Contact shadows and screen-space reflections (SSR) were off. These are the game's choices for this run.

The other images come from the November 5 Bistro archive. All views are 3408 × 2130, with vertical
FOV 75°, fixed requested ISO, fog and bloom disabled and saturation 1.17 applied by the scorer.
The engines keep their own tone curves and settling procedures. Kin captured frame 600. Godot labels
its settled shot as frame 600. Camera arguments, dimensions, exposure requests, archived hashes and
display-transformed image bytes were checked against the capture manifests and saved scoring inputs.
There was no crop, resize, alignment or exposure fit in the full-image scores.

- **Unreal 5.8.4 Shipping** uses the archive's default profile with [Lumen GI and reflections](https://dev.epicgames.com/documentation/unreal-engine/lumen-global-illumination-and-reflections-in-unreal-engine),
  virtual shadow maps and TSR at 100%. The profile named `ue-matched` disables dynamic GI and reflections,
  uses cascaded shadows and TAA, and appears only as a control. Several settings change together.
- **Godot 4.4.1** uses the original game's Normal preset. Its level data requests
  [SDFGI](https://docs.godotengine.org/en/4.4/tutorials/3d/global_illumination/using_sdfgi.html) and SSAO,
  with SSR and SSIL off. The archive records the preset, not every effective feature. The provider maps
  `dusk` to the game's dawn slot. That image is unusually bright, so it is shown separately.
- **Blender 5.2.2 Cycles** uses the exported scene, a 0.53° sun, two independent 1,024-sample
  renders without denoising and the Bistro display transform. The [evaluation metrics](../tools/eval/kineval/metrics.py)
  use seed 0 as the reference. Comparing seed 1 with seed 0 estimates reference noise.

## Still images

Lower FLIP means a closer perceptual match. SSIM measures structural similarity, where higher is better.
MAE is the mean absolute difference per RGB channel on a 0–255 scale. Bias is the signed mean difference.
The first four views have the same weight. They cover three camera positions, with two sun positions at
the café. The incomplete two-seed walk, night lighting, motion stability and throughput are outside these results.

| FLIP by view | Kin | Unreal default | Godot | Unreal control | Cycles seed 1 |
|---|---:|---:|---:|---:|---:|
| Café | 0.1750 | 0.1938 | 0.2948 | 0.4443 | 0.0211 |
| Street | 0.1789 | 0.1782 | 0.2595 | 0.4160 | 0.0192 |
| Terrace | 0.1275 | 0.1246 | 0.3684 | 0.4628 | 0.0166 |
| Noon | 0.1473 | 0.1503 | 0.2446 | 0.3906 | 0.0194 |
| Dusk (separate) | 0.1401 | 0.1417 | 0.6304 | 0.5079 | 0.0169 |

| Four-view mean | FLIP ↓ | SSIM ↑ | MAE ↓ | Bias |
|---|---:|---:|---:|---:|
| Kin | 0.1572 | 0.8297 | 9.02 | -2.39 |
| Unreal default | 0.1617 | 0.8253 | 9.30 | -7.23 |
| Godot Normal | 0.2918 | 0.6320 | 18.30 | 9.39 |
| Unreal control | 0.4284 | 0.6111 | 32.76 | 30.60 |
| Cycles seed 1 | 0.0191 | 0.9615 | 1.48 | 0.00 |

Kin and Unreal are close on this set. Kin has lower FLIP at the café and noon, Unreal on the street and
terrace. The gap between their means is smaller than the variation across cameras. Different exposure
transforms, materials and GI make these scene comparisons unsuitable for ranking engines. Godot's dusk
bias alone is +51.94 levels. Check the original's effective light and exposure before using that view
to tune anything.

## Changing one setting at the café

A temporary build of the game adapter changed one setting at a time after the scene was populated.
It linked the same Kin libraries. Frames 216 and 984 used the original settings. Each intervening
setting ran for 128 frames, an integer number of TAA jitter cycles. The separate GI-off control used
the stock adapter at frame 216 without `--gi`. The table shows RGB MAE against Cycles seed 0.

| Setting | Frame | Whole | Cobblestones | Chairs | Scooter mirror | Balcony | Doorway |
|---|---:|---:|---:|---:|---:|---:|---:|
| Original capture | 600 | 9.78 | 19.30 | 9.68 | 13.74 | 17.98 | 3.74 |
| Original, early | 216 | 9.95 | 19.40 | 9.73 | 13.86 | 17.97 | 3.72 |
| TAA sharpening off | 344 | 9.48 | 18.86 | 9.23 | 13.83 | 17.89 | 3.73 |
| 4096² cascades | 472 | 9.75 | 23.48 | 8.76 | 13.36 | 13.71 | 3.68 |
| Contact shadows on | 600 | 9.73 | 19.31 | 9.93 | 13.66 | 19.29 | 3.71 |
| SSR on | 728 | 9.82 | 19.57 | 9.68 | 13.74 | 17.92 | 3.72 |
| AO off | 856 | 10.66 | 19.36 | 9.30 | 13.81 | 20.53 | 3.85 |
| Original, restored | 984 | 9.74 | 19.35 | 9.68 | 13.75 | 17.98 | 3.73 |
| GI off | 216 | 30.76 | 21.51 | 23.69 | 40.46 | 36.68 | 37.55 |

The original settings drifted by 0.21 levels in whole-image MAE. Small changes within that range
are inconclusive in this single sequence. Removing GI changes how the environment lights shadowed
surfaces. The doorway brightens markedly. Enabling SSR ran one trace pass but left the mirror error
unchanged to two decimals. The Unreal mirror error was 9.36. Turning down sharpening merits a moving
test. A still match can improve by losing detail.

Crop rectangles in pixels use `(left, top, width, height)` from the top left. The road is
`(887,1820,590,300)`, chairs `(608,1216,490,300)`, mirror `(2210,1120,88,84)`, balcony
`(1390,75,220,526)` and doorway `(1620,954,192,218)`. Blender's `cycles_truth.py --probe` identified
wet cobblestones at (1020,1980), yellow concrete at (1500,540) and the main door at (1725,1120).
These are diagnostic regions selected after inspection. Each contains several surfaces.

## Q1 sun shadows

Set `scene.lights.sun_shadow_angle = 0.53f` for the same angular diameter as the Cycles sun.
The [native shader](../engine/shaders/kin_shadows.inc.glsl) estimates blocker distance using the
existing reverse-depth comparison sampler. A higher reference rejects blockers close to the receiver.
Four probes per distance band cover both sides of an edge. On a hit, the filter uses a stationary
16-point disk with radius proportional to distance times the tangent of half the angle. A miss keeps
the 3 × 3 kernel. Both axes use the scale of the selected orthographic projection. Each cascade does
its own search before blending. Zero degrees keeps the original filter and remains the default.

### Choosing the filter

The temporary Bistro adapter changed settings every 128 frames after frame 216. Here are the café
errors against Cycles at 0.53°. All three prototypes used the same disk. The first comparison
search used three distance bands. The other two sampled 12 raw depths and averaged the blocker
separations. The compute version reconstructed the receiver from prepass depth and normals and
wrote full-resolution R8 visibility. The raw-depth experiments borrowed the contact shadow binding
with screen-space contact shadows and cloud shadows off.

| Filter | Frame | Whole | Cobblestones | Chairs |
|---|---:|---:|---:|---:|
| Fixed control | 216 | 9.95 | 19.40 | 9.73 |
| Comparison search | 344 | 9.27 | 7.45 | 9.89 |
| Raw depth in fragment shader | 472 | 9.21 | 7.48 | 9.86 |
| Raw depth in compute | 344 | 9.23 | 7.50 | 9.87 |
| Four bands with fixed contacts | 344 | 9.15 | 7.43 | 9.65 |
| Fixed control after four bands | 472 | 9.80 | 19.27 | 9.68 |

The cobblestone improvement is large compared with the control drift. The small differences between
the first three approaches do not establish a quality advantage for raw depth. The four-band revision
keeps chair error near the control and needs no new texture, shadow pass or sampler. Widening the
three-band version to 1° increased the road error to 11.08. The comparison search quantizes widths,
can miss thin blockers and stops at 9.5 texels. See also [Unreal's discussion of contact hardening
and single-layer shadow maps](https://dev.epicgames.com/documentation/en-us/unreal-engine/virtual-shadow-maps-in-unreal-engine).

### Width and movement

The [GPU test](../tests/render3d_tests.cpp) moves the caster up and across under a 45° sun,
keeping its projected edge stationary. On the flat receiver at 160 × 120 with a 2048² map, the
number of pixels between 10% and 90% of the displayed brightness transition was as follows.

| Caster height (m) | 0.7 | 2 | 4 | 6 | 8 |
|---|---:|---:|---:|---:|---:|
| Fixed | 3 | 3 | 3 | 3 | 3 |
| 0.53° | 3 | 3 | 7 | 10 | 14 |

Moving the orthographic camera in 15 steps through the third to fourth cascade blend kept the
4 m shadow's width between 6 and 8 pixels. The largest change at a pixel along the scanline
fell from 36 to 12 in summed 8-bit RGB. This checks one stationary edge, with TAA off.

### Matched stills

The final adapter set `scene.lights.sun_shadow_angle` to 0.53 immediately before rendering
every frame and captured frame 600. All other settings and references match the first study.
The table gives FLIP against Cycles seed 0. Most of the gain comes from the café, where
cobblestone MAE fell from 19.30 to 7.42 and chair MAE changed from 9.68 to 9.64.
The small change on the chairs is within the earlier control drift.

| View | Kin fixed | Kin 0.53° | Unreal default | Godot Normal |
|---|---:|---:|---:|---:|
| Café | 0.1750 | 0.1661 | 0.1938 | 0.2948 |
| Street | 0.1789 | 0.1779 | 0.1782 | 0.2595 |
| Terrace | 0.1275 | 0.1280 | 0.1246 | 0.3684 |
| Noon | 0.1473 | 0.1476 | 0.1503 | 0.2446 |
| Mean | 0.1572 | 0.1549 | 0.1617 | 0.2918 |

Across the four views, Kin's SSIM went from 0.8297 to 0.8322 and RGB MAE from 9.02
to 8.83. Terrace and noon were slightly worse on both metrics. Local evidence is under
`out/runs/renderer-q1/`. The comparison viewer in `index.html` reads the new images in
`final/` and the original images in `../renderer-quality-179/images/`.

### GPU cost

Temporary Vulkan timestamps bracketed the render and compute passes in the 8,000-box
`kin_render3d_bench` four-cascade scene. These are medians for this synthetic scene on the
RTX 4080 Laptop GPU. They exclude presentation and CPU submission. The Bistro captures above
measure image quality separately.

At 1080p the initial comparison and raw-depth fragment filters took 0.34 and 0.36 ms in the
colour pass, respectively. Their shared prototype took 0.32 ms with the filters off.
The compute version took 0.48 ms including its prepass, dispatch and colour pass, versus
0.29 ms with it off. A prepass already paid for by AO or TAA would reduce the difference.
The four-band prototype increased even the disabled colour pass from the original 0.23 ms
to 0.33 ms. The final implementation therefore compiles the search only in the extended
lighting shaders. Scenes using those shaders already can still pay some cost at zero degrees.

The final run alternated three settings in 20-frame blocks. A sun shadow strength of 0.9999
selected the extended shader for the fixed-filter control. The other two cases used strength 1.
Each resolution ran for 400 frames. We discarded the first 80 frames, the first six frames
of each block and the last frame. The table shows median colour pass GPU time in milliseconds.

| Resolution | Basic fixed | Extended fixed | Extended 0.53° | Added on extended | Added from basic |
|---|---:|---:|---:|---:|---:|
| 1280 × 720 | 0.148 | 0.261 | 0.297 | 0.036 | 0.149 |
| 1920 × 1080 | 0.186 | 0.379 | 0.420 | 0.041 | 0.234 |
| 2560 × 1440 | 0.380 | 0.790 | 0.872 | 0.082 | 0.493 |

Most of the cost for a simple scene is switching shaders. Compare columns within a row.
The laptop changed clocks between runs. In a hotter run the 1440p filtered pass reached
a median of 3.40 ms. The table uses the repeat after an idle interval. The same four depth
passes were within 0.003 ms across the three settings at each resolution in this repeat.
These observations support keeping the feature opt-in.

## Q2 indirect light

Two changes to [probe GI](rendering_3d.md#global-illumination) work together. Q2.1 excludes local
one-sided back hits from the cosine-weighted irradiance average. These hits still count toward
visibility and probe classification. Q2.2 checks the existing eight subcells before accepting a
front or double-sided hit too. A probe can see past an empty corner of an occupied voxel. Both
changes use the existing textures, pass order and ray budget. The other trials below remain experiments.

### Q2.0 lighting controls

The café pilot used the Q1 adapter at 800 × 500, frame 216, ISO 450. For each light separately,
Cycles rendered two seeds at 96 samples each. We averaged linear passes before the display transform.
For the sky we multiplied diffuse colour by the sum of direct and indirect diffuse. For the sun we
used indirect diffuse alone. The first-bounce approximation limited Cycles to one diffuse bounce
and disabled probe feedback into Kin's lit voxels. Glossy paths can still differ.

Kin's diagnostic fragment shaders returned the indirect diffuse term with material and ambient
occlusion. A fixed mask of 299,722 pixels used the sun reference to exclude very dark, bright and
strongly non-diffuse surfaces, then eroded the boundary by one pixel. Bias is Kin minus Cycles.
All values here are displayed RGB levels. Disabling AO affects only the Kin control.

| Contribution | Cycles mean | Q1 bias | Q1 bias without AO | Q2 bias | Q1 MAE | Q2 MAE |
|---|---:|---:|---:|---:|---:|---:|
| Sky | 22.34 | +1.91 | +4.21 | +4.08 | 6.06 | 6.07 |
| Bounced sun | 10.88 | −2.24 | −0.99 | −2.20 | 4.42 | 4.35 |
| First sun bounce | 8.97 | −1.32 | — | −1.26 | 3.80 | 3.75 |

The sky was already too bright on average and Q2 increased that bias. Bounced sunlight remained
too dim. Raising all probe intensities would aggravate the sky error. Keeping AO reduced the sky
MAE from 7.34 to 6.06 on Q1. Individual Cycles seeds differed by 2.95 to 3.64 levels of MAE on
these passes, so the small changes in the last two columns need the full-image check below.

### Q2.1 through Q2.5 at the same ray budget

Each row changes one thing from Q1 (`f99e63d7`) unless explicitly combined. The full-colour
pilot reference is the linear sum of the sky and sun combined passes. Repeating Q1 reproduced
its pixels. The Bistro captures reported 76,800 probes, 2,048 updates at 128 rays each and
363,885,696 bytes of feature textures with AO. The screen-space trial sampled three existing
volumes and used a larger uniform block.

The movement test used two 4 m rooms, a ceiling panel lighting the left room through probes
and a double-sided partition. The 160 × 120 orthographic view used two 64³ windows, 0.15 m
cells, probe spacing of eight cells, 256 updates of 192 rays and 0.88 hysteresis. We removed
the wall at frame 110, restored it at 180, dimmed the emitter tenfold at 265 and moved the
camera across window boundaries from 380 through 519. The table uses 7 × 7 green-channel
averages on the floor. Leak is the dark side 0.65 m from the wall over frames 80–109. Close
is the frames until the dark room centre fell below 20 after closing. Step is the largest
frame-to-frame change at the lit room centre during the camera move.

| Trial | Café MAE ↓ | Leak ↓ | Close ↓ | Step ↓ | Room GPU µs |
|---|---:|---:|---:|---:|---:|
| Q1 | 9.578 | 1.41 | 74 | 2.71 | 132.8 |
| Q2.1 valid ray weights | 9.456 | 1.41 | 74 | 2.49 | 138.6 |
| Q2.2 subcell coverage | 9.180 | 1.50 | 74 | 2.55 | 133.7 |
| **Q2.1 + Q2.2** | **9.029** | 1.50 | 74 | 2.61 | 140.0 |
| Q2.3 shorter normal offset and fourth-power visibility | 9.607 | 1.81 | 68 | 2.61 | 132.6 |
| Q2.3 relocation step of 0.15 spacing | 9.657 | 1.22 | 74 | 2.20 | 134.5 |
| Q2.4 changed probes first, adaptive history | 9.545 | 1.41 | >84 | 2.10 | 133.0 |
| Q2.5 local screen-space gather | 9.577 | 1.41 | 74 | 2.71 | 143.6 |

The combined change kept the dark centre black before opening. The lit centre fell from
154.82 to 149.51 with a temporal standard deviation of 0.32 versus 0.29. The fixture measures
separation and recovery. It has no reference for absolute brightness. The production
[ray and probe tests](../tests/render3d_gi_tests.cpp) also cover black front hits, all-back
history, distance moments, partial coverage, a thin blocker and wrapped and coarser windows.

Q2.4 reserved up to a third of the batch for changed probes after new ones and reduced history
on changes in geometry or radiance. Opening crossed 20 in two frames versus seven. Dimming
crossed 100 in 67 frames versus 78, but after closing the dark centre still read 21.16 at
frame 264 versus 17.57. Priority alone took 81 frames to drop below 20. Q2.5 blended up to
35% nearby visible voxel radiance into the half-resolution resolve, testing 12 depth and
normal samples. Its small change in café error did not justify the added cost.

### GPU cost and matched images

The table times the prototypes. Each figure is the median sum of Vulkan timestamps for voxel
lighting, trace, probe update, resolve and surface reconstruction. Two runs in opposite orders
used frames 24–109 without readback. This excludes initial placement, edits, CPU scheduling
and presentation. All room variants reported 25,337,472 bytes in `feature_bytes`. These are
feature targets, a subset of GPU memory. Laptop clock changes limit timing precision.

The four full-size captures used the combined change with a loop that skipped back hits.
The final shader assigns zero weight instead. In a separate comparison the probe update pass
fell from 35.0 to 30.2 µs and the 800 × 500 café image was byte-identical.
Four interleaved runs per version using the final shader binaries measured 111.4 µs for Q1
and 107.0 µs for Q2 across the same five passes. The middle halves of the samples overlapped
(100–123 and 94–114 µs). This supports comparable cost in the room. Bistro frame time
was outside this measurement.

Frame 600 at 3408 × 2130 uses the same Q1 sun, exposure and archived references throughout.
Lower FLIP is better. The last two columns reuse the original comparison.

| View | Kin Q1 | Kin Q2 | Unreal default | Godot Normal |
|---|---:|---:|---:|---:|
| Café | 0.1661 | 0.1509 | 0.1938 | 0.2948 |
| Street | 0.1779 | 0.1699 | 0.1782 | 0.2595 |
| Terrace | 0.1280 | 0.1194 | 0.1246 | 0.3684 |
| Noon | 0.1476 | 0.1420 | 0.1503 | 0.2446 |
| Mean | 0.1549 | 0.1455 | 0.1617 | 0.2918 |

Across these four views, SSIM rose from 0.8322 to 0.8383, MAE fell from 8.83 to 8.37 and
bias changed from −2.20 to −0.74. At the café, arch MAE fell from 11.85 to 10.90 and chair
MAE from 9.64 to 8.85. The doorway rose from 3.74 to 3.85 and the ivy from 17.98 to 18.29.
Local captures, logs, scripts and the split viewer (`index.html`) are in
`out/runs/renderer-q2/`. The viewer also reads the Q1 and original comparison directories.

### Q2.6 hardware ray queries

The separate Vulkan experiment on `fix/gi-native-lighting` (`0728ee6d`) compares its own
voxel gather with triangle ray queries. Both retain voxel placement and the probe field.
This tests the benefit of triangle hits in a bounded room. It cannot establish the gain over
the current Kin shaders or the cost on a Bistro-sized scene.

The existing `kin_vulkan_access_probe --gi-room` ran both isolation cameras with thin and
thick walls at 320 × 240, 360 frames, 1,728 updates of 64 rays, spacing four, phase one,
emission only, no sun map and fixed scheduling. The camera and scene exports matched the
inputs to two 256-sample CPU Cycles renders per lit room. The floor mask excludes a
three-pixel boundary. Lit error is RGB MAE against the mean of the two displayed references.
Dark is the mean displayed luma in the closed companion room. GPU times are medians for
the lit camera from source frame 96 onward.

| Walls and gather | Lit MAE ↓ | Dark ↓ | Gather ms | View ms |
|---|---:|---:|---:|---:|
| Thin, voxels | 15.90 | 0.009 | 0.087 | 0.276 |
| Thin, triangles | 7.57 | 0.039 | 0.096 | 0.244 |
| Thick, voxels | 13.93 | 0 | 0.087 | 0.268 |
| Thick, triangles | 7.91 | 0 | 0.066 | 0.213 |

Both rooms showed lower lit-side error with triangles. The two Cycles seeds differed by
5.59 and 5.72 levels respectively. The native path allocated an extra 32 MiB for ray queries.
It also skips voxel lighting, so a shorter view time can coincide with a slower gather.
These results support testing triangle hits on a larger scene before considering integration.

## Q3 reflections

The [screen-space reflection](rendering_3d.md#screen-space-reflections) trace finds a hit in
the current frame but reads colour from the previous one. When a blocker moved away, the newly
visible surface could reflect the blocker's old colour for one frame.

The first fix checked one depth at the projected hit. It removed the flash but also lost
one edge of a reflected box. The final version keeps the nearest surface depth in the spare
half of the blue channel's word at the first colour pyramid level. It checks the four
neighbouring depths with bilinear weights against the hit depth in the previous camera.
This also applies to a distance borrowed from the roughness filter's rings. A wider fade
at the previous picture's edges (13% of each dimension, up from 8%) lets probes take over
earlier. The current trace retains its 8% fade. SSR remains opt-in.

### Visibility and motion

The [GPU test](../tests/render3d_reflection_probe_tests.cpp) uses a red box, a mirror floor
and a green box probe. A blue blocker hides the box from the camera while leaving the path
from the floor to the box clear. The test removes the blocker after both a reset and an
established history. It also checks the probe and environment with the box above the screen.

For measurements we sampled a 3 × 3 patch following the mirrored centre of the red box's
front face at 160 × 120, HDR, one sample, TAA off. With the blocker gone, a polished floor
showed RGB 8/8/229 for one frame on `4b0bfec1`. Q3 showed the probe's 8/207/8 instead.
Both returned to 228/8/8 on the next frame. Without a local probe or panorama, Q3 fell
back to the ambient 59/59/59. A non-parallax probe retained its own reflection throughout.

In the movement trial the box rose from 0.50 to 2.18 m and returned over 61 frames.
Step is the largest change in any channel between consecutive patch means. The last row
is a control above the default maximum roughness of 0.8.

| Roughness | Blue at reveal before | Blue at reveal Q3 | Step before | Step Q3 |
|---|---:|---:|---:|---:|
| 0 | 229 | 8 | 142.3 | 126.7 |
| 0.20 | 229 | 8 | 93.1 | 88.7 |
| 0.40 | 228.3 | 8 | 96.6 | 89.2 |
| 0.65 | 202.1 | 8 | 83.6 | 60.0 |
| 0.85 | 8 | 8 | 0 | 0 |

Moving the camera sideways by 1.8 m and back over 31 frames kept the polished reflection
red throughout. The worst step across all five roughnesses in that move was 18.6 both
times. Large colour differences between the fallback and reflected object still produce
visible transitions. Depth alone cannot detect a change of colour at the same distance.

### GPU cost

In four interleaved runs per version, the 1280 × 720 floor and box at roughness 0.32
took a median of 0.331 ms before and 0.347 ms after. The middle halves of the samples
were 0.305–0.354 and 0.327–0.357 ms respectively. The pyramid pass chain rose from
0.034 to 0.037 ms. Vulkan timestamps covered the pre-pass, trace, colour and six pyramid
levels for frames 40–179, excluding presentation and CPU submission. The new check reads
the existing pre-pass depth and uses the same buffer size and pass count.

### Bistro mirror and wet ground

The café uses Q2 lighting at 3408 × 2130. The table gives RGB MAE against Cycles seed 0.
Paint is a 96 × 100 crop starting at (2080, 1290) inside the scooter crop. The wet ground
uses the original cobble region. All crops include some neighbouring surfaces.

| Profile | Whole | Mirror | Scooter | Paint | Wet ground |
|---|---:|---:|---:|---:|---:|
| Kin, SSR off | 8.44 | 13.36 | 13.65 | 26.54 | 7.15 |
| Kin, previous SSR | 8.41 | 13.37 | 13.59 | 25.98 | 7.27 |
| Kin, Q3 SSR | 8.38 | 13.37 | 13.59 | 26.15 | 7.21 |
| Wide probe only | 8.70 | 11.98 | 13.77 | 26.72 | 7.48 |
| Tight probe only | 8.43 | 11.98 | 13.60 | 26.52 | 7.15 |
| Tight probe and Q3 SSR | 8.36 | 11.99 | 13.54 | 26.13 | 7.23 |
| Unreal default | 11.45 | 9.36 | 14.34 | 15.54 | 30.34 |
| Godot Normal | 18.29 | 20.50 | 23.39 | 33.34 | 18.64 |

Both SSR captures and the off control used frame 600. Each trial then used a single
128²-per-face probe with diffuse disabled at frame 728 and both effects at 856.
Returning to the original settings at 984 gave whole-image MAE 8.42. Treat small
differences between frames cautiously. SSR alone barely changed the mirror. Q3 reduced
wet-ground error slightly relative to the old SSR, while paint error increased.

The probe captured at (−2.45, 1.42, −0.50) with the view's GI. The wide box had half
extents (4, 2.8, 5) and 1 m blending. For the tight box we used the Cycles hit at pixel
(2254, 1162) as its centre, (−2.83, 1.27, −0.83), half extents (0.32, 0.25, 0.30) and
0.10 m blending. Both used parallax half extents (8, 6, 10). The tight box kept the
mirror improvement while avoiding most of the wide box's effect on the street.
These placements belong to the comparison. The engine does not place probes automatically.

The local comparison viewer at `out/runs/renderer-q3/index.html` shows the four crops
and measured colours as the blocker moves. It is generated alongside the captures.

## Q4 materials

**Keep the author's backlight colour and the base texture.** With `kin_import_material godot --graphs`,
lit Standard and ORM materials now keep their backlight tint and optional texture. VisualShader imports
also read the Backlight output. Both use the [existing surface lighting](rendering_3d.md#surface-shaders).
The plain material import still reports the unsupported property. Stock shaders and defaults are unchanged.

### Isolating the material

I ran the [material lineup](rendering_3d.md#comparing-with-the-source-engines-the-material-lineup) on
Godot 4.7.2 Forward+ and Kin, with the same meshes, one sun and no GI. Godot initially imported
`checker.png` without mipmaps. Generating them reduced TexTint's mean absolute RGB error from
3.21 to 0.18 levels. The four unlit quads then agreed within one level per channel. The lit spheres
averaged 3.04 levels apart for plain plastic, 3.21 for gold, 3.02 for the normal map and 1.87 for
the emissive rim. This separates texture filtering from differences in the lighting models.

For backlighting, I replaced the spheres with quads and moved the sun directly behind them.
I used a grey 0.5 sRGB backlight on white, red, black and grey 0.5 surfaces. A second row used
VisualShader port 18 with the equivalent linear value 0.21404. The two rows agreed within one
level in Kin. At the four centres, Godot gave grey 127, red 127, black and grey 60. Kin gave
grey 140, red 162, black and grey 67. Kin's forward scattering lobe varies with the view angle.
Matching the material inputs still leaves a visible difference in transmitted light.

With white albedo and a black tint, a backlight texture containing (0.5, 0.1, 0) produced
(187, 88, 0) in Godot. Adding a grey 0.5 tint gave (219, 152, 127). This confirms that the
map contributes linear RGB and the colour needs sRGB decoding. The importer adds them before
multiplying by albedo. Eight standard materials, four with maps and four without, used two
shared graphs in one output folder.

### Backlighting and texture controls at the café

Seven original materials enable backlighting, including the red awning and ivy. Bistro uses its
own glTF bake and restores emission and additive blend in the external port. Its Cycles exporter
also restores backlighting. The port bypasses Kin's Godot importer, so the following comparison
used a temporary surface shader on those seven materials. The external game is unchanged.

Each row changes one setting from the Q2 café at 3408 × 2130, with SSR off. Values are mean
absolute RGB differences from Cycles seed 0 in display levels. The zero tint row runs the
same surface shader with transmission disabled. The two archived real-time engines use their
own lighting and materials.

| Profile | Frame | Whole | Awning | Ivy | Scooter | Chalkboard |
|---|---:|---:|---:|---:|---:|---:|
| Kin original | 600 | 8.44 | 13.08 | 18.29 | 13.65 | 10.00 |
| Zero tint | 728 | 8.44 | 13.05 | 18.37 | 13.64 | 9.99 |
| Source tint × base | 856 | 8.43 | 12.86 | 18.34 | 13.56 | 9.97 |
| Tint alone | 984 | 9.09 | 10.77 | 22.23 | 14.73 | 9.92 |
| Normal maps off | 1112 | 9.19 | 15.96 | 18.64 | 14.22 | 10.04 |
| Specular AA off | 1240 | 8.35 | 12.69 | 18.34 | 13.40 | 9.85 |
| Sharpening off | 1368 | 7.99 | 12.74 | 18.24 | 13.25 | 9.41 |
| Sharpening 0.5 | 1496 | 8.22 | 12.87 | 18.28 | 13.47 | 9.69 |
| Unreal 5.8.4 | archive | 11.45 | 10.79 | 16.29 | 14.34 | 8.52 |
| Godot 4.4.1 | archive | 18.29 | 16.46 | 32.05 | 23.39 | 19.09 |

The source mapping helped the awning slightly. The change across the whole image is too small
to separate from temporal variation. Dropping the base colour brightened foliage enough to
outweigh the awning gain. Removing normal maps raised the cobble error from 7.15 to 10.90.
The scooter body already uses its packed roughness and metallic map. In a separate run, fixing
only its roughness at 0.73 raised paint error to 28.03 at frame 408. The original map gave
26.48 and 26.55 at frames 280 and 536. Keep both maps.

### GPU cost

I timed the same seven materials with just `s.backlight = s.base_color * kin_surface_param(0).xyz`
in a shared surface shader. At 3408 × 2130 the original used 787 draws and this version used 788.
Two runs alternated four-frame groups in opposite orders (ABBA and BAAB) without capture readbacks.
Vulkan timestamps covered frames 32–143 of each run, 112 frames per version. Both versions saw
the same distribution of pass counts. Alternating every frame had tied each version to a different
phase of GI updates within a run.

The sum of colour pass times inside `Renderer3D::render` had a median of 8.95 ms originally and
8.94 ms with backlighting. For each four-frame group I subtracted the original mean from the
backlit mean. The median difference was +0.15 ms, with the middle half spanning −0.92 to +1.19 ms.
The runs disagree on the sign. Timing noise prevents a reliable estimate of the extra GPU cost.

### Sharpening in motion

I panned 1.08° in 24 steps of 0.045° at each resolution. I mapped each frame back to the
first camera by its rotation with cubic interpolation, then averaged absolute luma changes
between successive frames. The edge measure averages absolute luma differences between
neighbouring rows of the chalkboard. It helps distinguish softening from steadier detail.
Interpolation, moving highlights and history all contribute to the motion numbers.

| Resolution | Sharpness | Menu change | Paint change | Menu edge |
|---|---:|---:|---:|---:|
| 3408 × 2130 | 1 | 2.37 | 2.60 | 6.78 |
| 3408 × 2130 | 0.5 | 2.11 | 2.40 | 6.49 |
| 3408 × 2130 | 0 | 1.72 | 2.09 | 5.89 |
| 800 × 500 | 1 | 3.97 | 5.48 | 12.29 |
| 800 × 500 | 0.5 | 3.57 | 5.18 | 11.86 |
| 800 × 500 | 0 | 3.00 | 4.81 | 10.98 |

At this camera 0.5 is a useful compromise for the port. Turning sharpening off improved
still scores and stability but reduced menu edge contrast by 13% at full resolution.
Keep specular AA independent of that choice.
The [small moving sphere](#independent-gpu-checks) exposes glints the café pan misses.
The local viewer at `out/runs/renderer-q4/index.html` compares the crops, pan and lineup.

## Q5 linked portals

The exit picture used to flash to the fallback colour when the camera reached the plane.
At a slant, the sides of the box carrying the picture were visible outside the opening.
[PlanarViews3D](rendering_3d.md#mirrors-and-portals-on-entities) now draws a flat aperture
for ordinary views. For the short interval when a perspective eye leads its traveller through
the opening, it draws the full exit picture on the inside of a box extending 25 cm behind
the plane. Only the first portal level gets this exception.

Bistro has no portals. These comparisons use Kin before Q5 (`4e540a2f`) and the updated
renderer on the same GPU. The [planar tests](../tests/render3d_planar_tests.cpp) place a
2 × 2 m entry at the origin facing +Z and the exit 20 m away facing +X. The reference
renders the exit camera directly with the same clip plane, one sample, HDR and exposure 0.6.
For each 160 × 120 capture, a ray through each pixel centre determines the aperture mask.
The rim spans two pixels on each side. Errors are mean absolute RGB differences in 8-bit levels.

| Camera and region | Before | Q5 |
|---|---:|---:|
| Straight on, 5 m away, interior and rim | 0 | 0 |
| Oblique (x = 2.8 m, z = 3 m), lit pixels outside | 236 | 0 |
| Same view, rim error | 12.60 | 0 |
| Same view, interior error | 0 | 0 |
| Off-centre (x = −0.62 m, z = 2 m), interior error | 0.26 | 0.26 |
| At the plane, full image error | 77.51 | 0 |
| 5 cm behind, full image error | 77.51 | 0 |
| 22 cm behind, full image error | 78.32 | 0 |

The off-centre view still differs along the target silhouette. The red object behind the exit
stays clipped and a red object in front of the entry occludes the picture. With TAA on, the
centre stays at RGB 1/203/9 through the plane and on the first frame after `portal_step`.
After four frames out of view, the retained picture now resets its history once on return.
The mirror and refracting water still show the green target from both camera positions.

### One-link lamp reference

The direct sun and indirect light checks below already test blockers on both segments.
For a local light, place a lamp 2 m in front of the exit and a white wall 2 m in front
of the entry. Map the lamp and its blocker into the wall's room. Ordinary local shadows
through a physical 2 × 2 m frame give a reference with a 4 m path at the centre and a
4 m wide footprint. The independent prediction uses the two ray segments, range falloff,
the spot cone when applicable and the wall's incidence cosine.

| Light | Centre measured / predicted | 1.5 m off axis | 2.5 m off axis | Centre with either blocker |
|---|---:|---:|---:|---:|
| Point | 193 / 193 | 175 / 173 | 0 / 0 | 0 |
| Spot, 8° inner and 32° outer | 193 / 193 | 115 / 112 | 0 / 0 | 0 |

Before Q5.1, the centre stayed black for both real lamps in the other room. The unfolded
room provides a reference for the linked pictures below.

### Portal GPU cost

At 960 × 720, sum the Vulkan pass timestamps for the portal and main views, without
readbacks or presentation. Each pose used the old surface, the new one twice and the
old one again. After eight warm-up groups, 48 groups gave 96 renders per version.
The last column is the median of the differences between the two means in each group.

| Camera | Before median | Q5 median | Paired change |
|---|---:|---:|---:|
| Fixed oblique | 0.217 ms | 0.200 ms | −0.016 ms |
| Moving in front | 0.238 ms | 0.215 ms | −0.023 ms |
| 5 cm behind | 0.202 ms | 0.379 ms | +0.176 ms |

The extra work at the threshold restores the missing full exit view. These timings apply
to the small fixture. Set `KIN_PLANAR_CAPTURE_DIR` when running `kin-render3d-planar` to
save the test pictures. The local comparison is at `out/runs/renderer-q5/index.html`.

## Q5.1 point and spot lights through one link

The [planar suite](../tests/render3d_planar_tests.cpp) now runs the same test with the
lamp in the other room, a 90° turn and no physical frame. With the sun, GI and ambient
light off, both lamps give **193** at the centre, **0** with either segment blocked
and **0** outside the opening. At 1.5 m off axis the point gives 175 and the spot 115.
All six reference images match the original Q5 captures byte for byte.

| Lamp | Clear path | Source blocker | Receiver blocker |
|---|---:|---:|---:|
| Point | 0.683 | 0.809 | 0.754 |
| Spot | 0.197 | 0.385 | 0.239 |

These are mean absolute RGB differences from the corresponding unfolded image over
160 × 120 pixels, in 8-bit levels. The analytic opening has a sharper boundary than the
filtered shadow of the reference frame. Excluding two pixels at the rim, every clear
interior pixel agrees. Blocker edges also differ because the two maps have different
projections. No lit pixels fell outside the projected rectangle.

The tests also narrow only the exit, shorten the range below 4 m, put a second opening
on each segment and move the lamp 80 cm sideways and back while sharing the shadow
atlas with two ordinary spots. Moving the opening beyond an ordinary lamp restores
its straight path. The grid and fixed loops both show the transported light.

### Cost per linked lamp

| Setting | Point | Spot |
|---|---:|---:|
| Shadows off | +43 µs | +41 µs |
| Cached shadows | +59 µs | +57 µs |
| Moving lamp, both passes rebuilt | +72 µs | +68 µs |

The paired control disables the link and leaves the lamp, wall and two blockers in
place. The lamp itself is outside the camera view. The camera sees the wall and no
portal picture. This isolates the cost of adding a visible light path in this fixture.
After a GPU warm-up run, each comparison used eight warm-up groups and 48 measured
groups of four renders (off, on, on, off), without readback. The numbers are the
median paired differences in summed Vulkan pass times at 960 × 720 on the RTX 4080
Laptop GPU. A shadowed path uses one 256 × 256 map. In the moving case the lamp
travels up to 60 cm to either side and caching is disabled.

The local viewer at `out/runs/renderer-q51/index.html` compares the linked pictures,
unfolded references and differences. See the [rendering guide](rendering_3d.md#mirrors-and-portals-on-entities)
for the light and shadow budgets.

## Q5.2 lamp light in GI and volumetric fog

The [planar test](../tests/render3d_planar_tests.cpp) places a lamp 2 m beyond a 90° turn.
In the reference, the lamp sits at its unfolded position 2 m behind the entry. For GI the
camera sees a panel facing away from both lamp positions. A white wall behind the camera
lights the panel indirectly. For fog the camera looks into black air against a black backdrop.
Both scenes have the sun and ambient light off.

| Scene | Centre RGB, linked and unfolded | Mean absolute RGB error | Peak error |
|---|---:|---:|---:|
| GI, point | 103 / 195 / 60 | 0.967 | 8 |
| GI, spot | 54 / 107 / 29 | 0 | 0 |
| Fog, point | 57 / 145 / 21 | 0 | 0 |
| Fog, spot | 57 / 145 / 21 | 0 | 0 |

Errors cover all 160 × 120 pixels in 8-bit levels. Each GI capture uses a fresh view,
64 frames, 25 cm voxels and 128 rays per probe. Splitting the voxel shadow ray at its
actual crossing keeps its normal offset consistent with the unfolded lamp. Aiming that
offset ray back at the original crossing had raised the point light's centre green
from 195 to 209. Filling the visible spot list with 16 short-range lamps left both
GI pictures unchanged.

Blocking either segment, placing a second portal before the lamp or disabling the link
brought the centre to black in all four cases. Narrowing just the exit from 2 m to 15 cm
lowered GI centre green to 18 for both lamps. Fog kept its bright centre while green
60 pixels to the right fell from 151 to 58
for the point and from 144 to 58 for the spot. Fog uses 4-pixel tiles, 48 slices over
3 m and no temporal history. The 18 earlier portal captures matched Q5.1 byte for byte.
Open `out/runs/renderer-q52/index.html` locally to compare the captures and differences.

### Cost with GI or fog active

| Scene | Point, all passes | Spot, all passes | Point, compute only | Spot, compute only |
|---|---:|---:|---:|---:|
| GI, fixed | +30 µs | +25 µs | +5 µs | +6 µs |
| GI, moving | +29 µs | +27 µs | +4 µs | +5 µs |
| Fog, cached shadows | +18 µs | +18 µs | +14 µs | +14 µs |
| Fog, moving and redrawn | +30 µs | +28 µs | +14 µs | +14 µs |

These are median paired changes when enabling the link at 960 × 720 on the RTX 4080
Laptop GPU. The all-pass columns include direct lighting and shadow work. The compute
columns sum all compute passes in the same renders, including probe traversal in the GI
scene. The control keeps the effect running with the same settings. In fog a second,
dim point light keeps the volume active on both sides of the comparison. The timed fog
uses 8-pixel tiles and one 256 × 256 projected map. GI uses voxel occlusion with shadow
maps off. Moving lamps travel up to 60 cm sideways.

Each pair uses separate views for linked and unlinked histories. After a warm-up run,
eight warm-up groups precede 24 measured groups of four renders (off, on, on, off).
Vulkan timestamps cover GPU passes without readbacks. These small Kin scenes measure
one light path. Bistro has no equivalent portal for a cross-engine comparison.

## Q5.3 portal edges and moving doors

The [one-link reference](#one-link-lamp-reference) shows how the frame of a real opening filters
light at its edges. Q5.3 fades the projected light inward over three shadow texels at the default
softness. This needs no extra texture reads. Mean absolute RGB errors over the 160 × 120 images
fell in all six cases, measured in 8-bit levels against the unfolded room.

| Lamp | Clear, Q5.2 → Q5.3 | Source blocker | Receiver blocker |
|---|---:|---:|---:|
| Point | 0.683 → 0.052 | 0.809 → 0.178 | 0.754 → 0.123 |
| Spot | 0.197 → 0.059 | 0.385 → 0.247 | 0.239 → 0.101 |

Neither clear image lit any pixels outside the rectangle. Every pixel more than two pixels
inside matched Q5.2. At the last lit pixel halfway up the right edge, point-light red fell
from 162 to 122, close to the reference's 118. Doubling `shadow_softness` lowered it to 70.

### Sharing the last map

One ordinary spot kept its map while two projected point lights competed for the second.
For 12 frames the green lamp alternated between 2% weaker and 2% stronger than the red one.
The map changed hands 11 times in Q5.2 and zero times in Q5.3. The 1.5× preference for the
current holder still let green take over when it became 60% stronger. Across 18 frames
including the return to a near tie, local shadow draws fell from 27 to 5. The planar test
also fills all 16 visible entries, reorders the named lamps and cuts the budget to one map.

### Closing and reopening the door

In the Q5.2 rooms a black door on the lamp side moved across the beam after 80 open frames.
It stayed shut for 128 frames and reopened for 56. The table counts frames until mean green
in the central 7 × 7 pixels first fell below 20 out of 255 or recovered above 90% of the
last 24 open frames' mean. Each run kept the same view throughout. Fog used history 0.9.

| Effect | Frames to darken, Q5.2 → Q5.3 | Frames to recover, Q5.2 → Q5.3 |
|---|---:|---:|
| Fog, either lamp | 25 → 2 | 17 → 4 |
| GI, point | >128 → 23 | >56 → 6 |
| GI, spot | >128 → 19 | >56 → 6 |

Fog reacts to a large change in scattered light inside the shadowed beam. GI caps nearby
probes' irradiance history at 0.6 after geometry changes near either opening. The window
allows three lighting sweeps and eight probe updates at the average batch rate. The change
adds no rays or passes. Repeating the [moving partition](#q21-through-q25-at-the-same-ray-budget)
without portals reproduced all four sampled values across all 520 frames.

With the Q5.2 timing setup and a point light at 960 × 720, enabling the link added a median
27 µs with GI and 21 µs with fog when the door was fixed open. Moving the door raised those
costs to 29 µs and 32 µs. Each number covers all GPU passes over 24 paired groups on the
RTX 4080 Laptop GPU. These compare linked and unlinked Q5.3 renders. Open
`out/runs/renderer-q53/index.html` locally for edge crops, response curves and map ownership.

## Q5.4 narrow openings and two doors

The square shadow projection used to fit the longer side of the opening. On a 2 cm × 2 m
slit tilted 70°, the fade consumed the entire beam. At 256² the centre measured 86 against
193 in the unfolded room. Fitting the two axes separately restored 193 for both lamp types
without increasing the map size. The normal offset uses the smaller texel to keep shadow
lookups inside the map. The larger texel still sets the depth bias.

| Shadow map | Mean RGB error, Q5.3 | Q5.4 | Improved / tied / worse |
|---|---:|---:|---:|
| 64² | 8.254 | 1.410 | 24 / 0 / 0 |
| 256² | 3.734 | 0.929 | 24 / 0 / 0 |
| 1024² | 1.447 | 0.896 | 12 / 10 / 2 |

Each row averages 24 images equally. The [one-link setup](#one-link-lamp-reference) used
point and spot lamps, widths of 2, 5, 15 and 100 cm and tilts of 0°, 45° and 70°. The lamp
image stayed fixed. The orthographic camera zoomed in for the narrower openings. The
reference used ordinary 4096² shadows through a 1 mm thick physical frame. Mean absolute
RGB error covers the part of the 160 × 120 wall in front of the entry plane. The rest can
see the unfolded lamp directly. At 1024² the 1 m opening at 70° increased error by 0.082
and 0.073 levels for point and spot. No linked image lit a pixel outside the opening
predicted by intersecting the receiver ray with the entry plane.

### Independent doors

Two spot lamps face exits 5 m apart. Only one beam lights the wall that bounces onto the
measured panel. After 128 warm-up frames the other door shuts for 96 frames. It reopens as
the first shuts for 128 frames, then both stay open for 64. We sampled mean green in the
central 7 × 7 pixels. The largest deviation while the other door was shut, measured against
a run with it open, fell from 2.57 to 0.081 levels across the six cases. Testing changed
geometry against both beam segments avoids shortening history just because the other door
is within lamp range.

| GI levels | Probes per frame | Frames to fall below 20, Q5.3 → Q5.4 | Frames to regain 90%, Q5.3 → Q5.4 |
|---:|---:|---:|---:|
| 1 | 128 | >128 → 67 | >64 → 3 |
| 2 | 128 | >128 → 75 | >64 → 43 |
| 3 | 128 | >128 → 57 | >64 → 30 |
| 1 | 512 | 73 → 49 | 41 → 25 |
| 2 | 512 | 55 → 25 | 29 → 11 |
| 3 | 512 | 48 → 44 | 26 → 22 |

The thresholds use the first crossing after each move and the 96-frame mean before the
first door shut. The update phase matters, especially at 128 probes per frame. Compare
within rows. For one, two and three levels the requested window sides were 128, 64 and
48 cells respectively, with 32 cells of height, 25 cm base cells and 128 rays per probe.
Each level now uses its share of the probe budget to estimate the interval between visits.
After allowing for voxel updates and two bounces, eight, four or two faster updates retain
under 2% of the previous irradiance. No extra rays or passes are scheduled.

### GPU cost and checks

Using the Q5.2 timing procedure at 960 × 720, enabling both links with two GI levels and
512 probe updates added a median 27 µs with a fixed door and 29 µs in motion. Fog through
a 5 cm opening added 14 and 18 µs respectively. Q5.3 measured 28, 30, 15 and 19 µs in
the same order. The middle halves of all paired timing distributions overlapped. These
measurements show no clear change in GPU cost. All 79 earlier planar captures matched,
as did the four samples in every frame of the 520-frame partition run without portals.
Open `out/runs/renderer-q54/index.html` locally for the 72 comparisons and door traces.

## Q5.5 moving portals and subpixel lighting

The [quarter-turn rooms](../tests/render3d_planar_tests.cpp) expose two different problems.
When a projected lamp disappeared, the old beam could linger in fog and diffuse bounce.
When a narrow beam moved between pixel centres, it could disappear even with nothing in its way.
Open `out/runs/renderer-q55/index.html` locally to move the beam and compare the history traces.

### Moving and removing light

With the geometry fixed, we disabled the link, shifted the entry 6 m, shifted the exit 6 m
or moved the lamp into the receiving room beyond the patch's range. Each run started with
80 lit frames, kept the change for 112 frames and restored the original scene for 64.
The four changes gave the same first crossing times for each row below. We measured mean
green in the central 7 × 7 pixels at 160 × 120. Recovery uses the final 24 lit frames before
the change as its reference.

| Effect | Frames to fall below 20/255, Q5.4 → Q5.5 | Frames to regain 90%, Q5.4 → Q5.5 |
|---|---:|---:|
| Fog, either lamp | 25 → 1 | 4 → 4 |
| Diffuse bounce, point | >112 → 23 | 60 → 6 |
| Diffuse bounce, spot | >112 → 19 | 62 → 6 |

Each view remembers where linked lamps lit the scene. Fog rejects stale scattered light on
a large drop within the old range. A dim fill kept fog running with history 0.9, 4-pixel tiles
and 48 slices over 3 m. GI temporarily reduces irradiance history near both the old and new
entry. The single 96 × 32 × 96 window used 25 cm cells, up to 2,048 probe updates per frame
and 128 rays per probe. The change adds no passes or rays.

For direct light we also walked each lamp through the plane in 12 positions from 2 m behind
to 50 cm in front, including the plane and 2 mm on either side. Centre red and red 20 pixels
off centre matched the unfolded room exactly in all 48 comparisons in both versions.

### A beam moving by one pixel

The mesh shader estimates how much of a pixel sees the opening when the shadow filter spans
less than half a pixel. Moving the shadow lookup into that overlap keeps a source blocker
effective even when the pixel centre misses the opening. The estimate treats the two axes
independently. The test used horizontal and vertical slits, point and spot lamps, a 256² map
and 33 positions spaced 1/32 pixel apart. Each measurement sums ten wall pixels after decoding
red to linear light and divides by one fully lit pixel (red 193).

| Projected width | Equivalent lit pixels, Q5.4 | Q5.5 | Largest step, Q5.5 |
|---:|---:|---:|---:|
| 0.4 px | 0–1 | 0.397–0.404 | 0.006 |
| 0.8 px | 0–1 | 0.796–0.804 | 0.008 |
| 1 px | 0–1 | 0.994–1.005 | 0.009 |
| 1.6 px | 1–2 | 1.589–1.608 | 0.014 |
| 4 px | 3–4 | 3.973–4.005 | 0.027 |

All 660 blocked measurements stayed black. The 79 existing planar captures matched Q5.4
byte for byte. All four samples matched in every frame of the 520-frame partition test
without portals.

### Cost of enabling one spot lamp through a link

The [paired GPU procedure](#cost-with-gi-or-fog-active) measured the median cost of enabling
the link within each version at 960 × 720 on the RTX 4080 Laptop GPU. These totals include
all GPU passes. The fixed entry was 2 m square. In motion, direct light used a 0.8-pixel
beam and the other two scenes moved the square entry up to 2 m sideways. Fog used 8-pixel
tiles. GI kept the probe settings above.

| Scene | Fixed, Q5.4 → Q5.5 | Moving, Q5.4 → Q5.5 |
|---|---:|---:|
| Direct | +59 → +62 µs | +44 → +46 µs |
| Fog | +23 → +23 µs | +25 → +24 µs |
| GI | +23 → +22 µs | +25 → +29 µs |

Direct lighting cost about 2–3 µs more in these scenes. The middle halves of the paired
measurements overlapped for fog and GI. Moving GI had the widest spread, 22–30 µs in Q5.4
and 25–38 µs in Q5.5. Bistro has no matching scene for a cross-engine comparison.

## Q5.6 diagonal beams and colour changes

### A thin blocker at the rim

In the [quarter-turn room](../tests/render3d_planar_tests.cpp), the centre of a 0.8-pixel
beam at 45° covered 81% of a pixel. Q5.5 measured 56% because it treated the whole projected
pixel as equally wide. Q5.6 integrates the two triangular corners and measures 81%.
It also spreads the existing nine shadow samples over the visible part of a pixel when
the shadow map resolves finer detail. Samples near the corners carry less weight.

| Blocked width | Relative error, Q5.5 → Q5.6 | Largest pixel error | Largest step during the pan |
|---|---:|---:|---:|
| None | 9.48% → 0.30% | 0.248 → 0.012 | 0.073 → 0.093 |
| Quarter | 17.43% → 1.91% | 0.469 → 0.081 | 1.000 → 0.215 |
| Half | 24.30% → 2.47% | 0.489 → 0.084 | 1.000 → 0.215 |

The camera moved across the beam in 16 steps of 1/16 pixel. We sampled an 8 × 8 crop at
all 17 positions for point and spot lamps, angles of 15°, 30°, 45° and 75°, and widths
of 0.4, 0.8, 1.6 and 4 pixels at 160 × 120. A 1 mm thick strip halfway from the lamp to
the opening blocked one edge. The reference measures the unobstructed area of each pixel,
ignoring strip thickness. We decoded red to linear light and divided by one fully lit pixel
as in Q5.5. Relative error sums absolute differences and divides by total reference light.
The last two columns use units of one fully lit pixel. The clear edge changes faster near
the centre because a diagonal pixel is widest there.

Including the 0° and 90° controls, all 816 fully blocked crops stayed black. Giving each
tap equal area reduced the largest step with a half blocker to 0.116, but leaked up to
3/255 red under full occlusion and took longer. The weighted grid still has visible steps
when a thin strip passes between taps. Coverage near two intersecting edges remains approximate.

### Swapping colours under another beam

The Q5.5 fog filter compared total brightness. A swap between red and green could leave
both colours in the air for many frames. The new filter compares the three channels
separately. The following times measure the first frame to complete 90% of the change in
mean green or red over the central 7 × 7 pixels. Both lamp types gave the same times.

| Lighting change | Red falls, Q5.5 → Q5.6 | Green rises, Q5.5 → Q5.6 |
|---|---:|---:|
| Red to green, alone or with steady blue | 27 → 1 | 17 → 1 |
| Quarter power with steady blue | 21 → 1 | 21 → 1 |
| Swap red and green at a 2:1 ratio | 25 → 1 | 21 → 1 |

Each run used 64 warm-up frames, 56 frames after the swap and 40 after reversing it.
We used the last 24 warm-up frames for the reference levels. With 90% fog history and
4-pixel tiles, the steady beam from the other lamp stayed at blue 145/255 throughout.
Both beams passed through the same opening. Contributions to the same channel still
share history. The eight diffuse bounce sequences matched Q5.5 at every sampled frame.

The [Q5.5 motion checks](#moving-and-removing-light) retained their GI traces and fog
darkening times. Fog recovered in one frame instead of four after moving the entry for
either lamp or the exit for the point lamp. The other five cases still took four frames.
All 1,320 earlier horizontal and vertical slit samples matched.

### GPU cost during a pan and a colour swap

The [paired GPU procedure](#cost-with-gi-or-fog-active) measured the median cost of enabling
the link, including all passes, at 960 × 720 on the RTX 4080 Laptop GPU. These Kin scenes
used cached 256² maps. Fog used 8-pixel tiles. The overlapping spot and point lights
shared a link, with the spot changing colour each group.

| Scene | Q5.5 | Q5.6 |
|---|---:|---:|
| Spot, fixed 2 m square opening | +62.7 µs | +66.8 µs |
| Spot, pan across a 45° beam 0.8 pixels wide with a quarter blocked | +41.3 µs | +44.4 µs |
| Fog, steady spot | +23.2 µs | +23.4 µs |
| Fog, colour swap under a blue point light | +38.4 µs | +40.3 µs |

The middle halves of the paired timings overlapped for both fog cases. All 79 previous planar captures matched
byte for byte. Open `out/runs/renderer-q56/index.html` locally for the crops, geometric
reference and colour histories. Bistro has no equivalent scene for a cross-engine comparison.

## Q5.7 tiny openings and overlapping beams

### A small square on a tilted wall

Two edges of the opening can cut the same pixel. Multiplying their separate coverage
estimates counts the corners incorrectly. Q5.7 measures the intersection of the opening
and the projected pixel when both edges need filtering. It keeps the cheaper single-edge
calculation along a straight edge.

On a tilted wall, the shadow lookup also needs the depth of the wall at each sample.
Comparing every tap against the pixel centre made the wall shadow itself. At 60° only
54% of the expected light reached the wall through an unobstructed opening. Q5.7 uses
the slope of reciprocal depth to adjust the existing nine comparisons.
The table shows relative error against the geometric reference.

| Wall tilt | Clear, Q5.6 → Q5.7 | Half blocked, Q5.6 → Q5.7 |
|---|---:|---:|
| 0° | 2.31% → 0.38% | 6.77% → 5.54% |
| 35° | 45.42% → 0.52% | 49.28% → 5.72% |
| 60° | 46.72% → 0.76% | 50.92% → 5.76% |

In the [quarter-turn room](../tests/render3d_planar_tests.cpp), the camera moved one
pixel horizontally and half a pixel vertically over nine positions at 160 × 120. Point
and spot lamps with 256² maps projected beams of 0.4 × 0.4, 0.8 × 0.8, 1.6 × 0.8 and 2 × 2 pixels
at 0°, 25° and 45°. The reference clips each wall pixel against the beam planes. For
half coverage it clips one side at the centre, ignoring the 1 mm blocker thickness.
We normalised each linear red value in the 8 × 8 crop against the corresponding
pixel of the fully lit unfolded room. Relative error sums absolute differences and
divides by total reference light.

For a 0.8 × 80 pixel slit at 60°, the half-blocked error fell from 9.62% to 2.83%.
When only a sliver of a pixel sees the opening, the shader shifts the lookup inward
to keep the shadow filter inside the rim. All 810 fully blocked crops, including the
slits, stayed black. Partial blockers still fell between taps. The largest error in a
single pixel with half the opening blocked was 0.159 of a fully lit pixel.

### A shutter behind one of two portals

Two spots in separate rooms light the same patch through different openings. After
64 warm-up frames, a shutter blocks the red spot for 56 frames, then opens for 40.
With a steady blue spot in the other room, the largest change in mean blue over the
central 7 × 7 pixels, measured against a run with the shutter open, fell from
**4.96 to 0.04 levels out of 255** in the diffuse bounce. Direct light and fog had
zero difference in blue in both versions.

Previously, a moving blocker shortened the irradiance history of all three channels
near the opening. Q5.7 shortens it only for channels carried by the affected beams.
The red bounce still fell from 94 to 4 after 24 blocked frames. The test used one
25 cm GI level, 2,048 probe updates per frame and 128 rays per update. A lamp or
link change can remove a colour, so those changes still shorten all three histories.

Two red spots still share history. With 90% fog history the red level took 20 frames
to complete 90% of the drop with two red spots, compared with two frames for red
and blue. We used the last 24 warm-up and last 12 blocked frames for the two levels.

### Cost of the small opening filter and GI history

The [paired GPU procedure](#cost-with-gi-or-fog-active) measured the extra time for
all passes when enabling the links at 960 × 720 on the RTX 4080 Laptop GPU. We ran
the builds in Q5.7, Q5.6, Q5.6, Q5.7 order and took the median over 48 groups per
build. The direct cases used one cached 256² spot map. The two GI cases used voxel
shadows and kept GI active in the control.

| Scene | Q5.6 | Q5.7 |
|---|---:|---:|
| Spot, fixed 2 m square opening | +86.4 µs | +104.9 µs |
| Spot, pan across a 0.8 × 0.8 pixel beam at 45° | +55.2 µs | +59.5 µs |
| Two linked spots, GI, fixed | +62.3 µs | +70.9 µs |
| Two linked spots, GI, moving shutter | +64.8 µs | +70.9 µs |

The largest increase was on the wide opening, even with the early return for
resolved edges. A shortcut for a single link saved about 5 µs there but duplicated
the aperture test and gave no consistent gain during the pan. We kept the shared
test. The middle halves of the GI timings overlapped. GPU clocks varied across
runs, so compare the paired builds here separately from earlier sessions.

All 79 planar captures and 2,560 colour history samples from Q5.6 matched exactly.
Across the 3,264 earlier slit crops, red changed by at most two levels out of 255
and all fully blocked crops remained black. Open `out/runs/renderer-q57/index.html`
locally to compare the wall crops, reference and time traces. These are Kin tests.
Bistro has no equivalent scene for a cross-engine comparison.

## Q5.8 overlapping lamps in fog

When two red spots lit the same air, closing a shutter on one took 20 frames to
remove 90% of its light. Reopening it took 16 frames to recover. The steady spot
reduced the relative change in the sum, so the filter kept blending in old light.
**Both transitions took one frame in Q5.8.**

With multiple projected lamps and fog history enabled, each view remembers the
shadow fingerprints of the receiver and source passes for each projected map.
On a change, the shader checks the beam before the shadow lookup, so it can also
find cells now in shadow. It drops the old light in the affected channels when the
smaller value is at most 80% of the larger one. For smaller changes it smoothly
restores the usual history weight. Unchanged maps keep the previous filter.

### Response and flicker

We repeated the [two-portal shutter test](#a-shutter-behind-one-of-two-portals)
at 160 × 120 with 256² maps, 90% fog history and 48 slices over 3 m in 4-pixel tiles.
Each pair of numbers gives frames to dim and recover, measured at 90% of the
change in mean red over the central 7 × 7 pixels.

| Shuttered lamp relative to steady lamp | Q5.7 spots, cached | Q5.7 points, uncached | Q5.8 both cases |
|---|---:|---:|---:|
| ¼ power | 22 / 22 | 22 / 22 | 1 / 1 |
| ½ power | 23 / 21 | 23 / 20 | 1 / 1 |
| Equal power | 20 / 16 | 20 / 16 | 1 / 1 |
| Double power | 16 / 7 | 16 / 7 | 1 / 1 |

Simply making the filter more sensitive wherever two beams shared a channel also
worked at equal power. But a stationary shutter covering half the beam exposed
more flicker. Over the last 120 of 160 frames, the mean frame-to-frame RMS change
in red across the image rose from 0.134 to 0.236 levels out of 255 for spots and
from 0.222 to 0.321 for points. Q5.8 retained the original readings. With blue as
the steady lamp, every blue sample matched Q5.7.

### Cost and limits

The [paired GPU procedure](#cost-with-gi-or-fog-active) measured the additional time
for two links with two red spots at 960 × 720, 8-pixel fog tiles and 256² maps on
the RTX 4080 Laptop GPU. Each build ran twice, reversing the order for the second
pair, for 48 timing groups per case. With cached shadows the median changed from
55.3 to 55.1 µs with the shutter fixed and 56.9 to 58.8 µs with it moving. The
middle halves overlapped in both cases. Uncached timings suffered frequent stalls
under concurrent GPU load and were inconclusive.

No extra GPU pass or texture is needed. The GPU timings exclude CPU work to
fingerprint shadow casters, including when map caching is off. A map that cannot
be fingerprinted can trigger the faster response every frame. Lamps still share
one history per colour channel.

We also tested two conservative bounds on projected pixel size to skip detailed
surface filtering on wide openings. Neither consistently improved both the wide
opening and the narrow beam during a pan. The Q5.7 surface shader is unchanged.
All 79 planar captures and 2,560 earlier colour history samples matched exactly.
Open `out/runs/renderer-q58/index.html` locally for the three filters and shutter
traces. These controlled Kin rooms have no equivalent in the Bistro comparison.

## Q5.9 moving blockers and grazing angles

A thin strip crossing a diagonal opening could change the total light by **21.45%
of the open beam in one frame**. Geometry predicted at most 2.40%. The most
heavily weighted shadow sample could switch all at once as the strip passed it.
Q5.9 reduces the largest jump to **10.83%**. It uses a staggered 4 × 4 grid
only when both visible intervals exceed the normal shadow filter width.
Ordinary lamps and slits with only one undersampled axis keep nine comparisons.

### A strip across a corner

The [quarter-turn room](../tests/render3d_planar_tests.cpp) used point and spot
lamps with 256² maps at 160 × 120. A 1 mm thick strip halfway from the lamp to the
opening swept from clear to clear in 65 positions. It covered a quarter of the
width when inside the beam. We tested square beams 0.8 and 2 pixels wide, rolled
by 0°, 25° and 45°, on four wall slopes. That gives 3,120 frames.

For each pixel we divided linear red by the corresponding value on the fully lit
wall in the unfolded room. The reference clips the projected pixel to the opening
and subtracts the strip, ignoring its thickness. Each frame's error is the sum of
absolute differences over the 6 × 6 crop divided by the reference light in that
crop. The mean gives each frame equal weight.

| Shadow sampling | Mean error | Worst frame | Largest change in total light |
|---|---:|---:|---:|
| Q5.8, nine weighted samples | 5.50% | 24.68% | 21.45% |
| Nine samples spaced by covered area | 4.55% | 18.27% | 10.84% |
| Q5.9, up to 16 weighted samples | 3.87% | 13.19% | 10.83% |
| 25 weighted samples on every spread grid | 3.63% | 13.23% | 7.49% |

Spacing by area increased error on half-blocked long slits from 2.75% to 4.64%
in the [earlier pan](#q57-tiny-openings-and-overlapping-beams). Q5.9 kept the
2.75% result and all 810 fully blocked crops stayed black. The larger 25-sample
grid reduced the average error by another 0.24 percentage points. We kept the
smaller grid to limit the extra lookups. At 80° the mean error fell from 5.86%
to 4.42%. The remaining steps can still be visible.

The [paired GPU procedure](#cost-with-gi-or-fog-active) measured the additional
time for the link at 960 × 720 with a spot lamp and a cached 256² map on the
RTX 4080 Laptop GPU. Over 48 timing groups per shader, the median rose from
46.1 to 48.7 µs during a pan across a 0.8-pixel diamond. It changed from 81.5 to
80.9 µs for a fixed 2 m opening, where the middle halves overlapped.

### A moving shutter in fog

In the [two-portal room](#q58-overlapping-lamps-in-fog), a shutter on the red
spot moved 35 cm either side of centre, first with a 64-frame period and then
with a 16-frame period. For the last 32 frames it moved just 5 mm either way.
The other spot added red and blue. With 90% history, mean red over the central
7 × 7 pixels differed from the history-off run by 0.15, 0.19 and 1.02 levels
out of 255 on average, respectively. The largest difference was 3.04 levels.
The history-off run samples the volume differently, so this measures agreement
between the two modes. Mean blue varied by less than 0.13 levels.

### CPU time for portal shadows

Q5.8 read the fixed transforms again to detect changes in fog, even when the
renderer had saved the caster selection. Q5.9 saves a fingerprint of that
selection's rigid opaque rows. It still checks the moving batch each frame.
The first streamed frames use the same grouping so that warming the cache
doesn't disturb the lighting. Shadow map reuse still checks exact inputs.

The table gives median CPU time in µs inside `build_local_shadows` for the
portal passes only. A Release build on a Core i9-13900HX rendered the same two
spots and one moving shutter with 32 fixed boxes per draw, LOD off and 90% fog
history. Each version ran twice in reverse order, with 16 warm-up and 72 timed
frames per run. These measurements exclude GPU drawing and readback.

| Extra fixed casters | Map cache off, Q5.8 → Q5.9 | Map cache on, Q5.8 → Q5.9 |
|---:|---:|---:|
| 0 | 5.3 → 5.6 | 5.1 → 5.6 |
| 1,024 | 30.8 → 8.3 | 34.6 → 8.3 |
| 4,096 | 135.2 → 9.4 | 115.8 → 8.9 |
| 16,384 | 472.5 → 21.7 | 547.3 → 21.1 |

The gain depends on [retaining the selection](rendering_3d.md#scenes).
With 16,384 fixed casters and map caching off, the two Q5.8 medians were
474 and 472 µs. With caching on they varied from 472 to 842 µs.
We repeated the 16,384-caster test four times per version on the same four
performance cores with map caching off. The pooled median fell from 476 to
22 µs with retention. For streamed draws, the middle halves overlapped with
both a moving and a stationary shutter. We saw no consistent gain there.

All 1,664 shutter samples, including warm-up, matched Q5.8 in mean red and blue,
frame difference and the full-frame red/blue checksum. Switching selection reuse
on and off during motion gave the same results. All 79 planar captures and the
1,920 earlier shutter samples matched. Open `out/runs/renderer-q59/index.html`
locally to step through the sweep and compare the fog and CPU measurements.
These rooms have no equivalent in the archived Bistro comparison.

## Q5.10 moving cameras and oblique blockers

A strip tilted by 14° lined up with several samples in the Q5.9 grid. When the
camera and strip moved together, the light on the wall jumped by **26.57 percentage
points** of the open beam in one frame. Q5.10 reduced the largest jump in that
test to **13.45 points** across all angles. A second problem appeared when the
opening grew taller. Switching grids changed the brightness even with a stationary
camera and blocker.

The [surface filter](../engine/shaders/kin_shadows.inc.glsl) now swaps the inner
and outer offsets of a staggered 5 × 5 grid to break up straight rows. The
3 × 3 grid still handles ordinary lamps and slits that need extra sampling along
only one axis. When the second axis needs more samples, the filter gradually
applies the corner weights and blends the two grids. Moving the sample positions
between grids instead left a jump of 8.35 points in the stationary scene.

### Changes between frames

We repeated the [strip test](#a-strip-across-a-corner) with a spot lamp, wall
slopes of 0° and 75°, opening rolls of 0° and 45°, and eight strip angles from
−45° to 75°. The camera moved one pixel horizontally and half a pixel vertically.
Each motion used 64 sequences of 65 frames. The last row uses 36 more sequences
with a fixed strip at nine offsets. Only the opening height changes, leaving the
geometric reference constant inside the crop.

| Motion | Largest step, Q5.9 | Reordered 4 × 4 with blending | Q5.10 | Mean pixel error, Q5.9 → Q5.10 |
|---|---:|---:|---:|---:|
| Strip only | 32.29 | 19.70 | 11.28 | 4.08% → 3.46% |
| Camera only | 13.36 | 11.03 | 7.89 | 5.99% → 5.35% |
| Camera and strip | 26.57 | 17.56 | 13.45 | 3.92% → 3.31% |
| Opening height only | 8.29 | 1.33 | 1.22 | 3.19% → 3.42% |

Steps measure the absolute change in total light as percentage points of the
unobstructed beam. Pixel error uses the same per-frame geometric comparison as
Q5.9. Over the whole height sweep the largest brightness range remained about
8.4 points. Blending spreads the change over more frames. It can still leave
a bias when the two grids disagree.

A separate point-light check used a 60° wall, a 0.8-pixel beam rolled by 25°
and 18 strip angles from −85° to 85°. The largest step across all three motions
fell from 22.32 to 14.08 points. For camera motion alone the mean error rose
from 7.52% to 7.74%. On the original 3,120-frame Q5.9 sweep the mean error fell
from 3.87% to 3.61%, while the worst frame rose from 13.19% to 14.50%.
All 810 fully blocked crops remained black.

### GPU cost of the transition

We chose the 5 × 5 grid for the smaller jumps with oblique blockers. The cost
peaks in the transition, where the shader performs 34 shadow comparisons.
The [paired GPU procedure](#cost-with-gi-or-fog-active) measured the additional
time for the link on the RTX 4080 Laptop GPU at 960 × 720, with a spot lamp,
a cached 256² map and 48 groups per shader. The last two pans hold the opening
near the switch to exercise both grids.

| Scene | Median GPU time, Q5.9 → Q5.10 |
|---|---:|
| Fixed 2 m opening | 81.9 → 82.0 µs |
| Pan across a 0.8-pixel diamond | 49.5 → 51.8 µs |
| Pan across a tall slit near the switch | 50.0 → 56.3 µs |
| Pan across a square near the switch | 50.2 → 55.6 µs |

The built shader matched the 5 × 5 trial across all 14,950 spot-light captures,
including the unfolded views. All 79 saved planar images matched Q5.9.
Open `out/runs/renderer-q510/index.html` locally to inspect individual frames,
both candidate grids and the geometric reference. These controlled Kin rooms
have no equivalent in the archived Bistro comparison.

## Q5.11 moving lamps in fog

When a quarter-power red spot moved out of an opening, the fog took **23 frames**
to lose 90% of that lamp's contribution. The second lamp still supplied red,
so the drop looked small to the fog filter. Without a shadow map the light
also took 22 frames to return. **Both changes took one frame in Q5.11.**

We repeated the [two-lamp test](#q58-overlapping-lamps-in-fog) with red from
both lamps and blue from the steady lamp alone. After 48 warm-up frames the
red lamp moved 10 m up for 56 frames, then returned for 56 frames. Times below
count frames to reach 90% of the change in mean red over the central 7 × 7
pixels, using the last 16 frames before each move for the two reference levels.
Spots used cached 256² maps and points used uncached 256² maps. We also ran both
without maps.

| Moving lamp power | Q5.10 spot, dim / recover | Q5.10 point, dim / recover | Q5.10 spot without maps | Q5.10 point without maps | Q5.11 all four |
|---|---:|---:|---:|---:|---:|
| ¼ | 23 / 1 | 22 / 1 | 23 / 22 | 22 / 22 | 1 / 1 |
| ½ | 19 / 1 | 20 / 1 | 19 / 21 | 20 / 20 | 1 / 1 |
| Equal | 1 / 1 | 1 / 1 | 1 / 15 | 1 / 14 | 1 / 1 |
| Double | 1 / 1 | 1 / 1 | 1 / 7 | 1 / 7 | 1 / 1 |

### Keeping the second beam steady

Each view matches projected lamps by their light parameters and link poses,
independently of their order and shadow slots. A new image gets the faster
response inside its beam. An unmatched old image goes at the end of the fog
light buffer for one frame, outside the list used to light the air. It can only
shorten history where light fell within its range, in channels it supplied.
The [regression](../tests/render3d_planar_tests.cpp) also covers two lamps
behind the same opening.

We tried the faster response across all channels in the old range first.
It cleared the trail but made a steady blue beam flicker. With an equal-power
red lamp sweeping 1.9 m up and back every 32 frames, we measured the mean
frame-to-frame RMS change in blue over the full 160 × 120 image for 112 frames.

| Lamp | Q5.10 | All channels | Q5.11 | Both stationary, Q5.11 |
|---|---:|---:|---:|---:|
| Spot | 0.151 | 0.204 | 0.133 | 0.132 |
| Point | 0.268 | 0.286 | 0.208 | 0.210 |
| Spot without maps | 0.155 | 0.207 | 0.132 | 0.138 |
| Point without maps | 0.326 | 0.339 | 0.240 | 0.262 |

Values are levels out of 255. We also moved the camera sideways by ±10 cm
during the spot sweep. Compared with the same motion with history off, mean
absolute error in central red fell from 2.31 levels in Q5.10 to 1.95 in Q5.11.
The history-off run samples cell centres and gives a reference for the timing
of the light change.

The old range bounds the whole lamp, including cells outside the old opening.
Overlapping contributions to one channel still share its history. Moving an
equal-power point light up just 1.8 m left part of its beam visible. With maps
it still took 6 frames to dim and 2 to recover. Without maps this improved
from 15 / 17 to 6 / 3.

### Streamed geometry and cost

The mapped runs included 256 opaque boxes near the edge of the source beam.
Streaming the geometry brought the retained instance count from 257 to
zero. The central samples, full-frame red and blue checksums and RMS changes
matched across all 2,240 frames. All 79 planar captures, 1,920 shutter samples
and 1,280 fog colour-switch samples matched the earlier runs.

We timed the [extra GPU work for the two links](#cost-with-gi-or-fog-active)
at 960 × 720 with 8-pixel fog tiles, a half-power moving spot and a steady
spot on the RTX 4080 Laptop GPU. The first run's unlinked control varied
from 135 to 934 µs. We repeated all four cases with an extra warm-up run
per build. These are medians over 48 groups per build, reversing the build
order halfway through. Each group renders the linked view twice.

| Scene | Q5.10 | Q5.11 |
|---|---:|---:|
| Fixed lamps, cached maps | 41.56 µs | 44.25 µs |
| Continuous sweep, cached maps | 46.27 µs | 47.70 µs |
| Lamp leaves or returns each group, streamed geometry and cached maps | 36.02 µs | 36.26 µs |
| Lamp leaves or returns each group, retained geometry without maps | 24.68 µs | 26.85 µs |

All four medians rose, with overlapping middle halves in every case. The
timings exclude CPU work to match up to 16 projected lamps per view. No
extra pass, texture or shadow map is needed.

Open `out/runs/renderer-q511/index.html` locally to compare the three filters.
These controlled Kin rooms have no equivalent in the archived Bistro comparison.

## Q5.12 partial beam movement

Moving a point light up 1.8 m left both lamps shining into the centre of the
[two-portal room](#q511-moving-lamps-in-fog). The fog took six frames to dim
and two to recover. **Both changes took one frame in Q5.12.** At 1.2 m the
change was smaller and harder to distinguish from noise. It took 20 and 27
frames before the change, also one frame each afterwards.

We used the same 90% response measure over the central 7 × 7 pixels, with
48 warm-up frames, 56 frames at the raised position and 56 back at the start.
The [regression](../tests/render3d_planar_tests.cpp) compares the first frame
with a settled view and checks the steady lamp's blue channel independently.

| Point lamp rise | Q5.11 with maps | Q5.12 with maps | Q5.11 without maps | Q5.12 without maps |
|---|---:|---:|---:|---:|
| 0.8 m | 9 / 20 | 1 / 1 | 9 / 20 | 1 / 1 |
| 1.2 m | 20 / 27 | 1 / 1 | 20 / 27 | 1 / 1 |
| 1.5 m | 24 / 25 | 1 / 1 | 31 / 25 | 5 / 1 |
| 1.8 m | 6 / 2 | 1 / 1 | 6 / 3 | 1 / 1 |
| 1.8 m, quarter power | 15 / 16 | 1 / 1 | 15 / 16 | 1 / 1 |

Pairs give frames to dim and recover. Without maps the 1.5 m move took five
frames to cross the 90% threshold. Red fell from 165 to 157.94 in the first
frame and settled at 157 on a 0–255 scale.

### Movement and sampling noise

Q5.11 discarded lighting history in a changed beam when the dimmer sample
was at most 80% of the brighter one. Raising this ratio to 98% for every
change amplified sampling noise. When the red lamp moved just 5 mm up and
back, mean frame-to-frame RMS change in red rose from 0.279 to 0.421 for a
spot and from 0.478 to 0.516 for a point. Q5.12 kept the original readings.

The view measures the distance from each changed projected lamp to the nearest
previous image. It smoothly raises the ratio from 80% to 98% as the distance
grows from 0.1% to 0.5% of the lamp radius per render, or 7 to 35 mm for
these lamps. The higher ratio applies only inside the new beam, in its colour
channels, when an old image also changed or disappeared. Shadow changes alone
and light lost outside the beam keep the earlier filter. A nearby second image
can make the renderer underestimate movement.

For each of 320 lamp and camera positions we held the scene still for 48
frames and averaged the next 16 to make a reference. We then measured mean
absolute red error across the 160 × 120 image during uninterrupted sweeps
of 1.8 m up and back. The two camera pans moved ±10 cm sideways. Points
used uncached 256² maps and spots used cached 256² maps.

| Sweep | Q5.11 | Q5.12 |
|---|---:|---:|
| Point, 32 frames | 1.707 | 0.220 |
| Spot, 32 frames | 1.791 | 0.204 |
| Point, 96 frames | 1.189 | 0.228 |
| Spot, 96 frames | 1.796 | 0.177 |
| Point, 32 frames with pan | 1.574 | 0.235 |
| Spot, 32 frames with pan | 1.707 | 0.208 |

Giving each sweep equal weight, mean error fell from **1.63 to 0.21 levels**.
The worst frame fell from 3.66 to 0.68. All 79 planar captures and 1,920
shutter samples matched the previous runs. Streaming the geometry matched
the retained run across 2,560 frames. Open `out/runs/renderer-q512/index.html`
locally to inspect the traces and switch between moves and sweeps.

### GPU cost of partial movement

We repeated the [paired GPU test](#streamed-geometry-and-cost) with equal-power
lamps on the RTX 4080 Laptop GPU. These medians measure the extra time for the
two links at 960 × 720, with 8-pixel fog tiles and 48 groups per build. The
moving point rose or returned by 1.8 m each group.

| Scene | Q5.11 | Q5.12 |
|---|---:|---:|
| Fixed spots, cached maps | 39.09 µs | 40.85 µs |
| Sweeping spot, cached maps | 42.69 µs | 45.61 µs |
| Moving point, streamed geometry and cached maps | 55.10 µs | 53.72 µs |
| Moving point, retained geometry without maps | 30.98 µs | 33.75 µs |

The middle halves overlapped in all four cases. The timings exclude CPU work
to find the nearest of at most 16 previous images for each unmatched lamp.

## Q5.13 turning and crossing lamps in fog

Turning a red spot 9° under a steady magenta beam left the fog too bright.
It took 17 frames to dim and 29 to recover. Two point lights exchanging
places behind the same opening took 13 frames each way. **Both moves now
take one frame each way** with 256² shadow maps or with maps off.

In both cases the nearest previous lamp was at the new position. Q5.13
uses the [source and link](rendering_3d.md#mirrors-and-portals) already tracked
for shadows to measure each lamp's own movement. A spot also moves its
beam axis when it turns. At the lamp's radius, a turn of about 0.057° to
0.29° per render spans the same response range as the 0.1% to 0.5%
translation in Q5.12. The larger movement sets the response inside the
new beam. The fog shader and the response outside the beam are unchanged.

The [Q5.12 test](#q512-partial-beam-movement) measures frames to reach 90%
of the change in mean red over the central 7 × 7 pixels, first dimming and
then recovering. Times agreed with maps on and off.

| Move | Q5.12 | Q5.13 |
|---|---:|---:|
| Spot turns 7° | 20 / 27 | 1 / 1 |
| Spot turns 9° | 17 / 29 | 1 / 1 |
| Spot turns 10° at quarter power | 20 / 24 | 1 / 1 |
| Spots exchange heights 15 cm apart | 9 / 7 | 1 / 1 |
| Points exchange heights 50 cm apart | 13 / 13 | 1 / 1 |

The steady blue channel matched throughout the turns. Small sweeps of
0.02° and 0.1° over 16 frames kept the same frame-to-frame RMS change
in red, 0.207 and 0.209 levels respectively. The
[planar test](../tests/render3d_planar_tests.cpp) also reverses point light
submission order during the exchange. In a separate 640-frame run without
maps, alternating the submission order with stable IDs preserved all centre
readings. Two frames had different red image hashes.

### Continuous turns and crossings

For each of 256 poses we let the fog settle for 48 frames and averaged
the next 16. The table gives mean absolute red error across the 160 × 120
image against those references. The spot turned from 5° to 16° and back.
The crossing lamps passed twice per cycle, each moving ±60 cm for spots
or ±85 cm for points. The two camera pans moved ±10 cm sideways.

| Sweep | Q5.12 | Q5.13 |
|---|---:|---:|
| Turning spot, 32 frames | 2.420 | 0.216 |
| Turning spot, 96 frames | 1.959 | 0.405 |
| Crossing spots, 32 frames | 0.304 | 0.218 |
| Crossing points, 32 frames | 0.370 | 0.292 |
| Turning spot, 32 frames with pan | 2.285 | 0.217 |
| Crossing spots, 32 frames with pan | 0.312 | 0.227 |

Weighting each sweep equally, mean error fell from **1.275 to 0.263 levels**
on a 0–255 scale. The worst frame fell from 3.66 to 1.69. The largest
remaining error came just before the slow spot reversed direction. All 79
planar captures, 1,920 shutter samples and 2,560 translation samples matched
Q5.12. Open `out/runs/renderer-q513/index.html` locally to inspect the traces.

### GPU cost of tracking turns and crossings

We repeated the [paired GPU test](#streamed-geometry-and-cost) at 960 × 720
on the RTX 4080 Laptop GPU with 8-pixel fog tiles and cached 256² maps.
These are median costs of enabling the two links over 48 groups per build.

| Scene | Q5.12 | Q5.13 |
|---|---:|---:|
| Fixed spots | 44.55 µs | 42.18 µs |
| Turning spot | 44.52 µs | 40.23 µs |
| Crossing spots | 52.14 µs | 48.42 µs |
| Crossing points | 40.79 µs | 40.22 µs |

The middle halves overlapped in all four cases. Times with links disabled
also fell, so these runs do not establish a speedup. GPU timings exclude
the CPU work to match up to 16 projected lamps per view.

## Q5.14 steady shadows as a doorway opens

The moving ends of a slit stayed outside the 6 × 6 crop. The camera, strip
and wall stayed still. Yet light in the crop varied by **8.43 percentage
points** of the unobstructed beam as the opening grew taller. Q5.14 reduced
that range to **0.32 points**. The largest change between consecutive frames
fell from 1.22 to 0.13 points.

In [Q5.10](#q510-moving-cameras-and-oblique-blockers) the shorter interval
in shadow texels controlled the grid. As the opening grew taller, fewer
texels covered the height of a pixel. Switching grids redistributed samples
across the width of the slit too. Using the wider interval kept those samples
in place. On a diagonal slit, changing the weight of a row still changed
how much light the staggered samples picked up along the other axis.

The [surface shader](../engine/shaders/kin_shadows.inc.glsl) now fades in
each axis's corner weights over the larger of one filter spacing and a third
of the widest spread. Spread is the extra spacing a 3 × 3 grid would need
to cover that axis. This keeps the weights stable when the two intervals
differ greatly.

### Height sweeps

We repeated the 36 spot sequences from Q5.10 and added 75 point sequences
with opening rolls of 15°, 30°, 60°, 75° and 90°, beam widths of 0.6, 1.3
and 2.8 pixels, and five strip offsets. Each sequence used 65 heights.
The table gives the largest brightness range across any sequence and mean
[pixel error](#a-strip-across-a-corner) against the fixed geometric reference.

| Filter | Spot range | Spot error | Point range | Point error |
|---|---:|---:|---:|---:|
| Q5.13 | 8.43 pts | 3.42% | 9.39 pts | 3.27% |
| Wider interval selects the grid | 3.12 pts | 1.68% | 2.39 pts | 1.44% |
| Q5.14, including corner weights | 0.32 pts | 1.52% | 0.32 pts | 1.35% |

The [planar test](../tests/render3d_planar_tests.cpp) checks the light in
the centre throughout the sweep for upright and diagonal slits. Open
`out/runs/renderer-q514/index.html` locally to inspect all 111 sequences.

In the [earlier pan](#q57-tiny-openings-and-overlapping-beams) the error on
half-blocked long slits fell from 2.75% to 1.08%. All 810 fully blocked
crops stayed black. The largest steps in the three Q5.10 spot motions
were unchanged. Mean error rose slightly for the camera pan (5.35% to
5.36%) and for the moving camera and strip (3.31% to 3.32%). All 79
planar captures matched Q5.13.

### GPU cost of sampling across a slit

The [paired test](#gpu-cost-of-the-transition) measured the extra GPU time
for one link at 960 × 720 with a cached 256² spot map on the RTX 4080 Laptop
GPU. The first run used 48 groups per shader. We repeated three cases with
96 groups each, alternating shaders within each scene to reduce the effect
of clock changes. Values are medians.

| Scene | First run, Q5.13 → Q5.14 | Repeat, Q5.13 → Q5.14 |
|---|---:|---:|
| Fixed 2 m opening | 73.66 → 77.36 µs | 74.40 → 74.11 µs |
| Pan across a 0.8-pixel diamond | 46.64 → 47.80 µs | — |
| Pan across a slit near the former switch | 54.25 → 50.62 µs | 47.44 → 46.66 µs |
| Pan across a square near the switch | 50.56 → 53.24 µs | — |
| Pan across a 2 m tall slit | 47.02 → 60.26 µs | 50.30 → 52.30 µs |

For the tall slit the wider interval calls for 25 shadow comparisons
where the previous filter used nine. The median rose in both runs, but
the middle halves overlapped in the repeat. Near the former switch the
same grid can replace a blend that needed 34 comparisons. Ordinary
lamps retain their nine comparisons.

## Q5.15 sampling long slits

For long slits the [surface filter](rendering_3d.md#mirrors-and-portals)
can use three parallel lines of eight staggered samples. The 24 comparisons have
equal weight and distinct positions along the long axis. This saves one
comparison and the work of calculating and normalizing 25 corner weights.
The [shader](../engine/shaders/kin_shadows.inc.glsl) keeps the weighted grid
for projected pixels with appreciable corner tapers.

The [height sweeps](#height-sweeps) kept the same maximum brightness range
of **0.32 percentage points** for both lamp kinds. Mean pixel error fell
from 1.52% to 1.51% for spots and from 1.35% to 1.29% for points.
On the earlier half-blocked long slits it rose from 1.08% to 1.23%.
An early version let a bilinear sample cross the edge of a fully blocked slit.
Requiring space for at least one texel per sample kept all 810 blocked
crops black. The previous [moving blocker tests](#q510-moving-cameras-and-oblique-blockers)
and all 79 planar captures matched Q5.14.

### Changing both opening dimensions

We widened the beam from 0.6 to 2.2 pixels around a fixed 0.2-pixel strip.
The height grew, shrank or grew during a one-pixel camera pan. Each motion
used two wall slopes (0° and 65°), four opening rolls (0°, 25°, 45° and
90°), five strip offsets and 65 frames. The point and spot lamps gave
identical readings in these 120 sequences.

Widening the opening changes the amount of light that should reach the wall.
Step error measures how far the frame-to-frame change in total light deviates
from the [geometric reference](#a-strip-across-a-corner), in percentage
points of the open beam. The last column gives the largest such error
across each set of 40 sequences. The maxima agreed across builds, though
individual traces differ.

| Height in pixels | Q5.14 mean pixel error | Q5.15 mean pixel error | Largest step error |
|---|---:|---:|---:|
| 16 to 52 | 1.31% | 1.43% | 5.69 pts |
| 12 to 2 | 1.55% | 1.60% | 5.69 pts |
| 1 to 3 with camera pan | 2.19% | 2.19% | 6.05 pts |

On the flat wall with rolls of 0° and 45°, a 4 × 4 trial and an 8 × 2 trial
raised the largest step error during growth from 3.99 to 6.26 and 5.92
points respectively. The 8 × 3 filter limited it to 4.30 points.
The [regression test](../tests/render3d_planar_tests.cpp) checks the lit
width as both dimensions grow and looks for leaks when the strip covers
the entire slit. Open `out/runs/renderer-q515/index.html` locally for the
traces and the corresponding 6 × 6 crops.

### GPU cost of the 8 × 3 filter

We repeated the [paired test](#gpu-cost-of-sampling-across-a-slit) on the
RTX 4080 Laptop GPU at 960 × 720 with a cached 256² spot map. Each entry
is the median extra GPU time for one link over 96 groups. We alternated
the shader order across four runs of 24 groups and discarded a warm-up run.

| Scene | Q5.14 | Q5.15 |
|---|---:|---:|
| Pan across a 2 m tall slit | 60.34 µs | 49.39 µs |
| Pan across a slit near the former switch | 51.49 µs | 46.62 µs |
| Fixed 2 m opening | 80.85 µs | 72.50 µs |
| Pan across a 0.8-pixel diamond | 51.47 µs | 50.97 µs |
| Pan across a square near the switch | 53.98 µs | 53.58 µs |

The tall slit cost **18% less**. The middle half of the measurements
fell from 59.32–62.55 µs to 48.50–50.78 µs. The diamond and moving
square showed little change, with overlapping ranges.

Loop structure mattered on this GPU. A separate 24-sample loop brought
the tall slit down to 53.99 µs but increased the fixed opening to 88.27 µs
and the diamond to 56.93 µs. Sharing the loop with the ordinary 3 × 3
filter avoided both slowdowns and preserved the sample order.

## Q5.16 rolling slits and turning lamps

### Rolling a slit past the filter change

With a fixed strip across a slowly rolling opening, the total light could jump
by **3.51 percentage points** in one frame. The opening had barely moved, but
its shadow had switched from 24 equally weighted samples to a different grid
of 25. The [surface filter](../engine/shaders/kin_shadows.inc.glsl) now blends
the results as the wider corner taper grows from half a shadow texel to three.
Only that transition uses both grids. The worst step fell to **0.56 points**.

We rolled a 0.8 × 52 pixel slit around 0° and 90° on the flat and 65° walls,
using the [five strip offsets and geometric reference](#changing-both-opening-dimensions).
In the moving cases the 0.2-pixel strip travelled 0.32 pixels across the beam.
Each row covers 20 sequences of 65 frames. Point and spot results agreed.
The step columns give the largest error in frame-to-frame light change as a
share of the open beam. The pixel columns give mean absolute pixel error.

| Roll and strip motion | Q5.15 step | Q5.16 step | Q5.15 pixel | Q5.16 pixel |
|---|---:|---:|---:|---:|
| 1°, fixed | 3.51 pts | 0.56 pts | 1.95% | 1.58% |
| 1°, moving | 4.55 pts | 4.23 pts | 1.89% | 1.56% |
| 6°, moving | 4.90 pts | 4.27 pts | 1.78% | 1.72% |

Thin moving blockers can still pass between samples. On the earlier sweeps
where both dimensions grew, mean pixel error rose from 1.43% to 1.44%.
The largest step fell from 5.69 to 5.26 points. All 810 completely blocked
crops stayed black. The original height and moving-strip checks matched
Q5.15 across 23,530 readings.

### Reversing a spotlight in fog

The [96-frame turn](#continuous-turns-and-crossings) slowed enough near
its reversal that the fog kept too much old light. For a turning spotlight
the [fog pass](../engine/src/renderer/gpu/gpu_atmosphere3d.cpp) now shortens
history starting at about 0.019° per render and reaches full response near
0.095°. Translation and point lights retain their previous thresholds.

We repeated the 5° to 16° turn in both directions. Each reference pose
settled for 48 frames before averaging the next 16. The values below are
absolute errors in red on a 0–255 scale, averaged across the image.

| Cycle | Q5.15 mean | Q5.16 mean | Q5.15 worst frame | Q5.16 worst frame |
|---|---:|---:|---:|---:|
| 32 frames | 0.216 | 0.204 | 0.486 | 0.384 |
| 96 frames | 0.405 | 0.204 | 1.685 | 0.445 |

A stationary lamp at 10° had an RMS frame-to-frame change of 0.117 levels.
The small 0.02° and 0.1° sweeps measured 0.208 and 0.211. All three
matched Q5.15. A fivefold increase in sensitivity also reduced the slow
turn's error but raised the 0.1° sweep to 0.213. We kept the threefold
increase. The [planar tests](../tests/render3d_planar_tests.cpp) check
the reversal with maps on and off and roll the slit with both a fixed
and a moving strip. Open `out/runs/renderer-q516/index.html` locally
for the 60 roll sequences and both spotlight traces.

### Cost of the rolling transition

The [paired GPU test](#gpu-cost-of-sampling-across-a-slit) used 96 groups per
shader on the RTX 4080 Laptop GPU. During a pan with a ±0.4° roll, the
median cost of one link rose from 65.33 to 67.81 µs. The middle halves
overlapped (59.22–67.81 and 56.52–70.76 µs). The earlier 48-group trial
also showed a small increase, from 62.54 to 64.51 µs. With no roll the
tall slit measured 48.11 and 49.47 µs. The fixed 2 m opening measured
69.95 and 70.90 µs. The transition can take 49 comparisons per pixel.

## Q6 hardware ray-query GI

**Check probe coverage first.** On this street, widening the grid from 24 to 48 m
reduced mean absolute RGB error in Kin Q5.16 from 33.16 to 13.64 at 64 rays per
probe. On the experimental branch, hardware queries improved on voxel tracing
at both widths. The 48 m grid with 32 hardware rays came within 0.15 levels of
64 hardware rays. Keep this path experimental until it has a moving test.

### What changed in the experiment

On 13 December 2026 the Vulkan experiment at `0728ee6d` ran both paths on the
RTX 4080 Laptop GPU. Ray queries replaced the voxel light gather, including the
separate GI sun map. Placement, history and resolve still used Kin's probe
system. Both paths drew direct shadows with the same four cached 2048² raster
cascades. Each hardware run checked that queries stayed active without fallback.
Kin Q5.16 at `1ededc3f` provides a separate baseline. Other renderer changes
between revisions also affect GI, so compare the two paths within `0728ee6d`
to isolate the effect of switching the gather.

The fixture uses one million nearby opaque Bistro triangles in four static
meshes, one neutral material, a black environment and a single sun. The view
is fixed at 640 × 400. Each frame updates 1,024 of 9,216 probes with 0.9 history
weight. A single 96 × 64 × 96 grid uses 0.25 or 0.5 m cells. Widening the grid
also doubles probe spacing from 1 to 2 m. The distant facade gets more light
while fine occluders have less spatial resolution.

### Error against Cycles and GPU cost

The reference averages two 256-sample Cycles renders in linear light before
tone mapping. The seeds differ by 5.55 RGB levels. Both give the same ordering
of the two tracing paths at each setting. Scores use the last of 360 frames
without image alignment. Lower RGB error and FLIP are better.

| Grid width | Rays per probe | Gather | RGB error / 255 | FLIP | SSIM ↑ | Gather µs | View ms |
|---|---:|---|---:|---:|---:|---:|---:|
| 24 m | 32 | Voxel | 31.10 | 0.375 | 0.527 | 107.5 | 1.597 |
| 24 m | 32 | Hardware | 27.87 | 0.342 | 0.564 | 118.2 | 1.425 |
| 24 m | 64 | Voxel | 31.69 | 0.383 | 0.522 | 110.8 | 1.486 |
| 24 m | 64 | Hardware | 28.57 | 0.353 | 0.562 | 170.7 | 1.506 |
| 48 m | 32 | Voxel | 17.01 | 0.245 | 0.662 | 108.5 | 1.570 |
| 48 m | 32 | Hardware | 12.46 | 0.172 | 0.681 | 101.5 | 1.593 |
| 48 m | 64 | Voxel | 16.21 | 0.232 | 0.662 | 104.3 | 1.444 |
| 48 m | 64 | Hardware | 12.31 | 0.170 | 0.682 | 142.0 | 1.677 |

With 32 rays and 48 m coverage, hardware queries reduced RGB error by 27%.
The street crop improved from 15.28 to 4.84 levels and the right wall from
11.73 to 9.14. The distant building still had 19.33 levels of error. In Q5.16
the 48 m voxel grid scored 14.40 at 32 rays and 13.64 at 64 rays.

Timings are medians of three interleaved runs per setting, each using the
median of 256 GPU timestamps for frames 96–351. Readback happened after the
loop. GPU clocks varied considerably. At 48 m and 32 rays the two view times
differed by 0.023 ms, too little to establish a speed advantage here.

Building four bottom-level acceleration structures and one top-level structure
once took a median 19.2 ms at that setting. None rebuilt during timing. The
default 32 MiB native arena ran 100,000 triangles but exhausted its budget at
one million. At one million, 144 MiB still failed and 160 MiB was the smallest
tested reservation that passed. The renderer reported 405.6 MiB of GPU payload
against 309.7 MiB for voxels. These counts include the reservation and exclude
driver overhead.

The next comparison should move through a grid boundary with textured,
alpha-tested geometry and track flicker, coverage and rebuild cost. The local
comparison is in `out/runs/renderer-q6/index.html`. The adjacent
`measurements.zip` contains the harness, settings, captures and raw timings.

## Q6.1 moving textured cutouts

**Shorten history near the moving light.** In this experiment, doing so cut
settling time from 119 to 56 frames at the same ray budget. It also raised
the largest frame-to-frame change after stopping from 0.69 to 1.53 RGB
levels. Fixed history still gave the steadiest image.

The Q6 Vulkan prototype rejects textured and masked materials. This test
extended a private build of `0728ee6d` for one two-sided, emissive quad.
An 8 × 8 nearest-filtered RGBA texture and six UVs share the existing
per-recording upload buffer. Only the cutout instance requires candidate
checks. Both the primary probe ray and its sun visibility ray reject hits
below 0.5 alpha. The accepted hit uses the linearised texel for diffuse
colour and emission. With the texture unregistered, all 456 captured
frames of the fallback matched ordinary voxel GI pixel for pixel.

The 384 × 240 view uses Q6's million triangles, 48 m grid and 1,024 probe
updates of 32 rays. The camera travels 1.6 m and back in frames 256–351.
The sign then slides 3.6 m in frames 384–431. Cycles uses coloured faces
for the opaque texels and open space for the holes. RGB error averages
eight poses against two 256-sample renders per pose, averaged in linear
light. Forcing the sign solid for ray queries raised error from 14.34 to
15.56, ignoring it raised error to 16.78, and using grey raised it to 14.82.
The visible raster material stayed the same in these controls.

| Gather and history weight | RGB error ↓ | Frames to settle ↓ | Mean step ↓ | Worst step ↓ |
|---|---:|---:|---:|---:|
| Voxel, fixed 0.9 | 21.19 | 218 | 0.141 | 1.16 |
| Hardware, fixed 0.9 | 14.34 | 119 | 0.098 | 0.69 |
| Hardware, global 0.5 | 14.77 | 110 | 0.288 | 3.33 |
| Hardware, global 0.7 | 14.50 | 65 | 0.186 | 2.00 |
| Hardware, local 0.7 | 14.37 | 56 | 0.138 | 1.53 |
| Hardware, local 0.7 for light only | 14.37 | 56 | 0.138 | 1.53 |

Settling counts from frame 431 until full-image mean absolute difference
stays under one RGB level through frame 695. Each path uses a fixed 0.9
control with the sign at its destination throughout. Steps measure mean
absolute RGB change between consecutive frames over the first 64 frames
after stopping. They include recovery and noise. The local trial follows
the last 27 frames of sign travel. It uses a sphere around the midpoint
with radius 5 m plus half the distance travelled. The weight returns to
0.9 between half and full radius. Both reduced weights stay in effect
for 18 frames after the slide and return to 0.9 over the next 18.

### Cost of motion

On the RTX 4080 Laptop GPU the two camera crossings at frames 287 and 320
each rebuilt 96 voxel blocks and no acceleration structures. Across 48
matched outward and return poses, the mean image difference was 1.64 RGB
levels for voxels and 1.41 for hardware. The moving sign required one
top-level build each frame, with all five mesh structures reused.

Three interleaved runs per path without readback gave median slide times
of 3.19 ms for voxels and 3.02 ms for fixed hardware GI. The hardware
gather took 91 µs and the top-level build 79 µs. Raster sun shadows took
1.63 ms. In a separate interleaved comparison fixed and local hardware
history took 2.80 and 2.82 ms. Clock variation limits speed comparisons.

Open `out/runs/renderer-q6/motion.html` locally for the views, traces and
downloadable experiment. The trial uses a known rigid emitter and one
registered texture. General material import, filtering, deformation and
automatic detection of changed lights remain open.

## Q6.2 textured Bistro

**Hardware queries reduced mean RGB error by 28% across the three views.**
The largest visual change was in the shaded street. The purple spill on the
paving diminished, though the hardware result was still too dark under the
awnings. The camera also returned to a more consistent image.

The implementation is on `experiment/renderer3d-ray-materials` at `b249abc7`
in the native Vulkan experiment. It uses Kin's asset loader and raster texture
samplers, interpolates UVs and vertex normals, and estimates a mip level from
the ray footprint. Both primary and sun rays can pass through holes in an
alpha-tested surface. Direct sun shadows still use four raster cascades.
The benchmark checks native admission on every frame.

| View | Voxel RGB ↓ | Hardware RGB ↓ | Voxel FLIP ↓ | Hardware FLIP ↓ | Voxel return Δ ↓ | Hardware return Δ ↓ |
|---|---:|---:|---:|---:|---:|---:|
| Café | 14.85 | 10.04 | 0.181 | 0.124 | 1.19 | 0.38 |
| Street | 15.19 | 11.01 | 0.196 | 0.143 | 1.30 | 0.39 |
| Terrace | 9.36 | 7.28 | 0.134 | 0.105 | 1.06 | 0.61 |
| Mean | 13.13 | 9.44 | 0.170 | 0.124 | 1.18 | 0.46 |

RGB is the full-image mean absolute difference from Cycles in 0–255 levels.
With GI disabled it averaged 14.00. The two 128-sample Cycles seeds differed
by 2.77–3.15 levels. Both individually favoured hardware queries in each view.
The reference averages the seeds before tone mapping. Shadows, raster material
response and antialiasing also affect the scores. Among pixels with all three
channels at or below 5 in the GI-off control, hardware GI undershot Cycles by
3.77 levels on average, while voxels overshot by 2.41.

The daytime workload submits 3,078,481 triangles in 1,030 draws with 107
distinct base or emissive textures, 103 masked draws and 96 emissive-map draws.
The cameras share a 512 × 320 view. Kin and Cycles use a black environment,
one sun and a 0.02 multiplier on baked emission. Both omit additive and blended
surfaces. The 48 m grid updates 1,024 of 9,216 probes per frame with 32 rays
each and 0.9 history. For each shot the camera moves 1.6 m and back after
256 stationary frames. Return Δ compares 12 matching pairs per shot from
separate readback runs. It includes history and sampling noise. The still
images use frame 383, after 32 more stationary frames.

### Textured scene cost and limits

| Whole-view measurements | Voxel | Hardware |
|---|---:|---:|
| Stationary GPU median, ms (range of run medians) | 11.93 (10.71–11.95) | 13.07 (9.49–13.14) |
| Moving GPU median, ms (range of run medians) | 19.38 (15.13–19.38) | 20.21 (15.74–20.33) |
| Stationary CPU render call, ms | 2.01 | 3.65 |
| Moving CPU render call, ms | 2.52 | 4.21 |
| Largest sampled Kin GPU allocation total, MiB | 1,324 | 2,795 |

These are medians of three interleaved runs per path on the RTX 4080 Laptop
GPU. Each run pools frames 128–255 and 256–351 separately across all shots.
The timing windows exclude capture readbacks. Final images matched exactly
between repeats and the separate motion captures for each path. A concurrent
GPU workload kept the GPU busy and sampled clocks ranged from 210 to 675 MHz.
The higher hardware medians warrant an idle-GPU retest before drawing a
speed conclusion. The CPU measurement covers elapsed time inside the render call
and can include waiting.

The first frame built 960 mesh acceleration structures and one scene structure.
All were reused through camera motion. The native run requests a 1,536 MiB
arena per view, included in the allocation total above. Kin tracks buffers,
textures and transfers. Driver overhead and actual residency can differ.
The default stays at 32 MiB for small scenes. CPU copies of UVs
and normals add 60 bytes per retained static triangle on mapped-capable devices.
The hardware path shares the existing texture images and allows 128 distinct
texture/sampler pairs. Unsupported scenes fall back to voxel GI.

The prototype still approximates metals as diffuse for bounce lighting.
Normal, roughness and occlusion maps affect raster shading. Deforming meshes,
blended surfaces, local lights and environment maps remain outside the native
profile. The local comparison and raw measurements are in
`out/runs/renderer-q62/index.html` and `measurements.zip` in the native worktree.

## Q6.3 native memory and CPU cost

**The same Bistro frames used 983 MiB less native memory.** Median CPU
render time fell 41% at rest and 29% during the sweep. GPU time changed
little. The 81 hardware captures, including all matched camera positions,
were byte-identical to Q6.2. The [Q6.2 image scores](#q62-textured-bistro)
still apply.

| Bistro path | Native MiB | Tracked peak MiB | CPU still / moving, ms | GPU still / moving, ms |
|---|---:|---:|---:|---:|
| Q6.2 hardware | 1,536 | 2,795 | 4.40 / 4.57 | 2.28 / 3.15 |
| Size buffers from scene | 553 | 1,812 | 4.60 / 5.19 | 2.29 / 3.11 |
| Also index meshes | 553 | 1,812 | 2.58 / 3.24 | 2.28 / 3.12 |
| Voxel control | 0 | 1,324 | 1.89 / 2.30 | 1.26 / 1.95 |

The implementation is on `experiment/renderer3d-ray-cost`. With the same
1,536 MiB ceiling as Q6.2, `611f1587` sizes two buffers from unique geometry,
hit attributes, queued snapshots and Vulkan build requirements. Large probe
scenes use exact triangle counts and leave bounded spare space. The native
allocation fell 64% and the largest sampled Kin allocation total fell 35%.
The total includes the native buffers. CPU geometry copies and GPU driver
overhead are separate. The default 32 MiB pool and camera shadows keep their
previous policy. A later scene that outgrows the fitted buffers can fall back
to voxels for a frame while Kin retires the cache.

At `19fb7f49` a persistent mesh lookup replaces repeated scans of the mesh
list. Each instance and its material share the lookup result. Moving the
camera still required no additional builds after the first frame's 960 mesh
structures and one scene structure. In separate Linux instruction profiles,
samples inside `prepare_scene` fell from 4,865 to 189 at the same sampling
period. These counts cover that function alone.

### Measurement conditions

On 14 December 2026 the RTX 4080 Laptop GPU and Core i9-13900HX ran six
interleaved rounds. One-second GPU process samples showed no competing
compute process in rounds 1, 5 and 6. The table uses only those complete
rounds. Each path used the same set of CPU performance cores. Other CPU
work and thermal clock changes remained possible. The Q6.2 row here is a
fresh run of `b249abc7` alongside the new builds.

Each cell takes the median of three run medians over the same Q6.2 shots
and frame windows. CPU time measures the elapsed render call. Within each
round the combined changes reduced CPU time by 19–59% at rest and 11–54%
in motion. GPU differences went both ways, from −2.8% to +2.2% at rest
and −1.6% to +5.3% in motion. Voxel GI remains cheaper on this workload.

The Vulkan integration test and four GI tests passed. The native worktree's
`out/runs/renderer-q63/measurements.zip` contains the CSVs, profiles, checks,
capture hashes and analysis scripts, including runs excluded for contention.

## Q6.4 GPU memory for probe hits

**Hardware gathering took 25% less GPU time both at rest and in motion.**
The full GPU view took 13% less time at rest and 10% less in motion.
All 81 captures matched Q6.3 byte for byte. The
[Q6.2 quality comparison](#q62-textured-bistro) still applies.
Voxel gathering remains faster on these views.

| Bistro path | Gather still / moving, ms | Full view still / moving, ms | Sampled GPU memory, MiB |
|---|---:|---:|---:|
| Q6.3 hardware | 1.241 / 1.273 | 2.313 / 3.128 | 1,794 |
| Q6.4 hardware | 0.927 / 0.951 | 2.008 / 2.829 | 2,048 |
| Voxel control | 0.084 / 0.085 | 1.262 / 1.948 | 1,500 |

On this RTX 4080 Laptop GPU, the first available coherent CPU mapping put
geometry in system memory. The GPU reads positions, UVs and normals for
masked candidates and surface shading every frame. In `fbcac205` on
`experiment/renderer3d-ray-gather`, probe budgets over 32 MiB reserve
acceleration structures and scratch space first. The input buffer then
prefers CPU-writable video memory. It can still use coherent system memory
if the local type is unavailable or runs out of space. The default pool,
camera shadows, shader code and ray schedule are unchanged.

Both hardware builds allocated 553 MiB in the two native buffers and
peaked at 1,812 MiB tracked by Kin. The last column is the median of
per-run peaks sampled once a second by `nvidia-smi` for the whole process.
It includes other GPU resources and can miss brief peaks.

### Measuring the change

The final comparison used three interleaved rounds on 14 December 2026,
including fresh Q6.3 runs at `19fb7f49`. Each timing is the median of the
three run medians over the [same views and frame windows](#q62-textured-bistro).
The full view includes the gather. Each update scheduled 32,768 rays.
Each hardware run built 960 mesh structures and one scene structure on
the first frame and reused them throughout. One-second samples showed
no competing compute process. GPU clocks and CPU load varied. Median
CPU render time changed from 2.49 to 2.50 ms at rest and from 3.02 to
3.08 ms in motion. The paired CPU changes went both ways.

Earlier trials grouped rays by direction, checked opaque blockers first
or cached texture dimensions. None gave a consistent improvement across
both camera conditions. Forcing all hits opaque greatly reduced gather
time but filled holes in cutouts. That diagnostic points to alpha testing
as the next cost to investigate.

The native Vulkan test passed on NVIDIA and lavapipe. Four GI tests passed
on NVIDIA. The native worktree's
`out/runs/renderer-q64/measurements.zip` contains both sets of timings,
GPU samples, scripts, checks and final captures.

## Q6.5 distant cutouts

**Hardware gathering took 58% less GPU time at rest and 59% less in motion.**
The full GPU view took 30% less time at rest and 21% less in motion at
the median. All 81 captures matched Q6.4 byte for byte, including the
paired camera positions. The [Q6.2 scores](#q62-textured-bistro) still apply.

| Bistro path | Gather still / moving, ms | Full view still / moving, ms | Moving view p95, ms |
|---|---:|---:|---:|
| Q6.4 hardware | 0.768 / 0.850 | 1.718 / 2.505 | 3.144 |
| Q6.5 hardware | 0.324 / 0.349 | 1.199 / 1.986 | 5.131 |
| Voxel control | 0.072 / 0.084 | 1.132 / 1.844 | 2.766 |

### Why the cypresses cost so much

On Q6.4 a primary ray tested up to 481 masked candidates and a sun ray
up to 300. Dense cypress meshes accounted for most of the longest rays.
When the ray footprint covers a large patch of foliage, the texture
sampler reads a coarse mip where the whole patch may already be below
the alpha cutoff. Limiting the number of layers changed all three views.

In `5a6ec398` on `experiment/renderer3d-ray-cutouts`, Kin checks whether
every texel in the last two mips of a square power-of-two BC3 texture falls
below the cutoff. It bounds the corresponding distance from triangle UVs,
instance scale, material tiling and the ray budget. A first query checks all
surfaces up to that distance. On a miss, the second checks the full range
while excluding only the proven transparent group. Nearby leaves still
block light and opaque geometry behind the cutouts remains visible.

The optimization requires a complete mip chain. Other formats keep their
normal alpha tests. Unsupported sampling, anisotropy and nonzero texture
LOD bias disable the split. No new GPU buffers were required. Both native
paths used 553 MiB and scheduled 32,768 ray slots per update.

### Timing and verification

On 14 December 2026 the RTX 4080 Laptop GPU ran five interleaved rounds
using the [Q6.2 views and frame windows](#q62-textured-bistro). The table
reports the median of five run medians or five run percentiles. The
full view includes gather. Q6.4 was rerun alongside Q6.5. One-second
process samples showed no competing GPU compute job.

**The slowest moving frames remain a concern.** The full-view p95
increased from 3.14 to 5.13 ms. Three of five Q6.5 runs and one voxel
run had a stretch of slow frames on the street. The extra two rounds
sampled GPU clocks every 100 ms. In one slow Q6.5 run the clock fell from
1,455 MHz to 510 MHz during the street shot. Sun, geometry and main
pass times rose together. The measurements do not establish the cause.
Gather alone improved at p95 from 1.29 to 0.91 ms in motion. CPU medians
changed from 1.81 to 1.82 ms at rest and from 2.29 to 2.24 ms in motion.

The native Vulkan test passed on NVIDIA and lavapipe. Four GI tests passed
on NVIDIA. The 2D backend passed a syntax check with the experiment disabled.
The native worktree's `out/runs/renderer-q65/measurements.zip` contains
the timing CSVs, diagnostic counts, captures, comparison scripts and checks.

## Q6.6 filtered cutouts and frame timing

**Median GPU gather time fell 36% at rest and 39% in motion.**
The full view took 18% less GPU time at rest and 19% less in motion.
The remaining gap to voxel GI was 0.115 ms at rest and 0.100 ms in
motion. All 81 [Bistro captures](#q62-textured-bistro) matched Q6.5
byte for byte. The full view includes the gather.

| Bistro path | Gather still / moving, ms | Full view still / moving, ms | Moving view p95, ms |
|---|---:|---:|---:|
| Q6.5 hardware | 0.344 / 0.328 | 1.343 / 1.995 | 3.090 |
| Q6.6 hardware | 0.220 / 0.202 | 1.106 / 1.619 | 2.329 |
| Voxel control | 0.064 / 0.069 | 0.991 / 1.518 | 2.078 |

### How much foliage can a ray skip?

On Q6.5, the longest primary and sun rays encountered 168 and 177
cutout candidates in the near query. In the second query the maxima
were 30 and 29. Reducing the overlap between queries made little
difference in a shader trial. Kin keeps that overlap.

In `4e91f680` on `experiment/renderer3d-ray-stability`, the CPU also
checks the 4 × 4 BC3 mip. For linear mip filtering it calculates how much
of this level can still mix with the 2 × 2 level before a leaf can pass
the alpha test. Nearest mip filtering switches halfway between levels.
Both paths keep the two-code alpha allowance, 12.5% distance margin
and [Q6.5 fallback rules](#q65-distant-cutouts). The ray budget remains
32,768 slots per update. Native storage remains 553 MiB.

### What happens on the street?

The moving view p95 improved in four of five rounds. **The cost of
updating GI blocks still shows up in individual frames.** Each hardware
version had 11 of 1,440 moving frames above 4.5 ms. All 11 coincided with
96 blocks updating together, ten of them on the street. Q6.6 spent
a median 4.77 ms on the 20 moving views with block updates, including
just 0.14 ms in gather. Profiling those updates separately is the next
step.

The sustained [Q6.5 slowdown](#q65-distant-cutouts) did not recur on
either hardware version in these rounds. It did recur in one voxel run.
There, 39 street frames with no block updates exceeded 4.5 ms. The GPU
clock fell from 1,710 to 1,050 MHz. Sun, geometry and main pass times rose
together. The power cap flag was active during both fast and slow frames.

Clocks also differed between hardware runs. Excluding block updates,
the median sampled street clock in motion was 1,080 MHz for Q6.5 and
1,260 MHz for Q6.6. Some of the full-view gain may reflect that difference.
To check, we paired frames by round, camera position, frame number and
equal sampled clock. For the 437 moving pairs, 428 of them in the café,
the median saving was 0.077 ms in gather and 0.063 ms in the full view.
Telemetry sampled every 50 ms only approximates the clock during a frame.

### Reproducing the comparison

On 14 December 2026 the RTX 4080 Laptop GPU ran five interleaved rounds
using the Q6.2 cameras and frame windows. The table reports medians of
run medians and run p95s. The Q6.5 baseline includes the same timing
columns as Q6.6 (`49b43cd5`). All paths used the same CPU affinity.
Other work occupied sibling threads, so compare within this table.
One-second samples found no competing GPU compute job.

The Vulkan test passed on NVIDIA and lavapipe, including nearest versus
linear coverage and the last texel of a 4 × 4 BC3 block. Four GI tests
passed on NVIDIA. The 2D backend passed a syntax check with the experiment
disabled. The native worktree's `out/runs/renderer-q66/measurements.zip`
contains the CSVs, captures, scripts, checks and telemetry.

## Q6.7 voxel block updates

**Rebuilding a 96-block slab cost 28% less GPU time in a repeated
crossing test.** Both hardware and voxel GI use the same distance field
to position probes. Even a hardware ray query view pays to rebuild that
field when the camera moves into a new slab.

### Measuring the two passes

The [Q6.6 camera sweep](#q66-filtered-cutouts-and-frame-timing) updates
blocks on just four of 288 moving frames per run. A separate diagnostic
alternated the camera between the two ends of the 1.6 m sweep every
frame in the café and on the street. Every measured frame updated
96 blocks. Three paired runs used the same executable with either set
of shaders, measuring the middle 64 of 96 frames in each view.

| GPU time, ms | Q6.6 | Q6.7 |
|---|---:|---:|
| Clear, voxel coverage and materials | 2.101 | 1.540 |
| Distance field | 0.379 | 0.236 |
| Combined, measured per frame | 2.479 | 1.773 |
| Full view | 4.347 | 3.733 |
| Full view p95 | 4.812 | 4.012 |
| Main shading pass | 0.545 | 0.550 |

The table shows medians of the three run medians or run p95s. The diagnostic
reused the two acceleration structure timing slots after the initial
build. All 384 measured frames per version had zero acceleration builds.

In `ffa1c066` on `experiment/renderer3d-ray-blocks`, up to four wide
triangles share a workgroup. One wide triangle can still use all 64
threads. The material pass relies on the winning triangle recorded during
coverage, saving a second overlap test. Jump flooding uses window-local
scratch indices and skips the margin in the final round. The stored
textures still wrap at the window edges.

### Normal Bistro sweep

In five interleaved rounds, **19 of 20 block-update frames were faster
on each path** when paired by round and source frame. The median paired
saving was 0.94 ms for hardware and 1.32 ms for voxel GI. Both paths went
from 15 to 9 such frames above 4.5 ms.

| Bistro path | Update frames, ms | All motion, ms | Motion p95, ms |
|---|---:|---:|---:|
| Q6.6 hardware | 5.466 | 1.990 | 2.543 |
| Q6.7 hardware | 4.399 | 1.958 | 2.949 |
| Q6.6 voxel | 6.938 | 1.958 | 3.127 |
| Q6.7 voxel | 4.454 | 1.881 | 3.016 |

All times measure the full GPU view. The first column takes the median
of frames 287, 320, 640 and 735 in each run, then the median across runs.
The other columns use the same method for the median and p95 of all
288 moving frames. The paired savings above use individual frame
differences.

**Hardware p95 rose across the whole sweep.** Even excluding the four
updates, it went from 2.54 to 2.90 ms. The two changed shaders run only
when blocks update. Other passes varied substantially on the street,
including long runs of slow frames on both versions. The laptop reported
thermal and power limits during the comparison. The repeated crossings
give a clearer estimate of the shader savings than the whole sweep.

The RTX 4080 Laptop GPU ran the tests on 14 December 2026. All paths
scheduled 32,768 ray slots per update. Native storage stayed at 553 MiB.
One-second samples found no competing GPU compute job.

### Validation

The 81 hardware captures and 81 voxel captures each matched their own
Q6.6 references byte for byte. The renderer GI tests now compare scrolling
one 96-block slab in both directions with fresh builds, checking distance,
albedo, normals and emission. All 16 renderer GI cases and the four GI
suites passed on NVIDIA. The scrolling test and native Vulkan test passed
on both NVIDIA and lavapipe.

The native worktree's `out/runs/renderer-q67/measurements.zip` contains
the normal runs, repeated crossings, GPU telemetry, image comparisons,
analysis scripts and test results.

## Q6.8 frame pacing and sustained street slowdowns

**The Q6.7 hardware p95 increase did not repeat.** Across five interleaved
rounds, the full moving view took 3.80 ms at p95 on both versions uncapped.
At the same 240 fps limit the difference was 0.07 ms in Q6.7's favor.
The [Q6.7 block-update improvement](#q67-voxel-block-updates) held in both
comparisons.

| Path | Limit, fps | Motion p95, ms | Block updates, ms | Street GPU, ms | Street frame spacing, ms |
|---|---:|---:|---:|---:|---:|
| Q6.6 hardware | None | 3.798 | 4.803 | 3.405 | 3.390 |
| Q6.7 hardware | None | 3.801 | 4.049 | 3.499 | 3.496 |
| Q6.6 hardware | 240 | 2.041 | 4.031 | 1.899 | 4.280 |
| Q6.7 hardware | 240 | 1.975 | 3.163 | 1.831 | 4.277 |
| Q6.7 voxel | None | 2.385 | 3.871 | 2.246 | 2.241 |
| Q6.7 voxel | 240 | 1.919 | 3.642 | 1.806 | 4.295 |

Each column reports the median of five run statistics. Motion p95 includes
all 288 moving frames per run. Block updates are median full-view GPU times
for the four 96-block updates. The street columns use the 94 frames between
the two updates. GPU time measures the full view. Frame spacing measures
the interval between CPU render starts, including presentation and waiting.

### What the cap changed

Q6.7 hardware used less GPU time per street view with pacing, but frames
started farther apart. The cap trades throughput for a steadier load. It
is a benchmark control. Games keep their existing frame pacing.

In the standard street window, the GPU reported a power cap in every
nearby uncapped sample and in none of the paced samples. Sun, geometry,
gather and main shading all took longer uncapped. The reported power
state and clock rates are
approximate. The runs do not establish which device limit caused an
individual slow frame. In the 111 paired paced street frames with equal
memory clocks and core clocks within 3%, the median GPU time difference
between shader versions was 0.008 ms. Those pairs came from two rounds.

### Repeating the street motion

A separate Q6.7 diagnostic repeated the same street sweep eight times
after the usual warm-up. Two uncapped runs spent 3.49–3.56 ms per view
on the first sweep and 3.81–3.83 ms on the second at the median. On
sweeps three through eight those medians settled at 2.17–2.39 ms.
All 16 street frames above 4.5 ms outside block updates occurred on
the first two sweeps. Both paced runs stayed near 1.8 ms, even when
the power cap flag became active on later sweeps.

The pattern suggests recent load matters. Camera position alone did
not predict the slowdown. The long 5–6 ms stretches in the earlier, hotter
Q6.7 runs did not recur here. For future comparisons, keep the first
sweep and the sustained motion results separate and report both
uncapped throughput and paced GPU times.

### Reproducing the measurements

On 14 December 2026 the RTX 4080 Laptop GPU ran 30 timed processes with
the same cameras, CPU affinity and 32,768 ray slots per update. The two
hardware builds differed only in the three Q6.7 shaders. We sampled GPU
telemetry every 25 ms and compute processes every second. No competing
compute process appeared. Clock, power and cooling settings were unchanged.

The optional Bistro benchmark in `94db8c01` on
`experiment/renderer3d-ray-pacing` accepts `--fps 240`. Omit the option for
uncapped measurements. Run `--track` separately. All 90 final captures and
81 tracking images matched the Q6.7 reference hashes. The native worktree's
`out/runs/renderer-q68/measurements.zip` contains the results, scripts,
telemetry, image checks and repeated-sweep diagnostic.

## Q6.9 Bistro GI in motion

**Hardware GI cut mean RGB error by 30% and FLIP by 28% across the sweep.**
It scored better than voxel GI on both measures in all 72 views. When the
camera returned to the same position, the image changed 61% less on average.
Both paths used the [Q6.2 settings](#q62-textured-bistro) and 32,768 rays
per update. In the [Q6.8 timing runs](#q68-frame-pacing-and-sustained-street-slowdowns),
the 95th percentile GPU time during motion was 3.801 ms with hardware GI
and 2.385 ms with voxels uncapped. At the 240 fps limit the gap narrowed
to 0.056 ms.

| View | GI off RGB | Voxel RGB | Hardware RGB | Voxel FLIP | Hardware FLIP | Voxel return Δ | Hardware return Δ |
|---|---:|---:|---:|---:|---:|---:|---:|
| Café | 14.44 | 15.04 | 9.84 | 0.179 | 0.121 | 1.19 | 0.38 |
| Street | 13.02 | 14.41 | 9.65 | 0.186 | 0.129 | 1.30 | 0.39 |
| Terrace | 16.68 | 12.53 | 9.82 | 0.171 | 0.133 | 1.06 | 0.61 |
| Mean | 14.71 | 14.00 | 9.77 | 0.179 | 0.128 | 1.18 | 0.46 |

RGB is the full-frame mean absolute error against Cycles in 0–255 levels.
Each shot averages frames `i` and `606 - i` for `i = 255, 259, …, 299`.
Return Δ compares the two Kin images in each pair. It includes probe history
and sampling noise. The GI-off images were byte-identical in all 36 pairs.
Cycles used two 128-sample seeds per position, averaged in linear light
before tone mapping. The seeds differed by 2.77–3.37 levels. Either seed
alone gave the same RGB ranking of hardware and voxel GI in every view.

### Where the error changed

Pixels with all GI-off channels at or below 5 covered 79% of the image
and accounted for 97% of the reduction in total absolute error. That set
includes the black sky. For a closer look at shaded surfaces, we required
a whole 5 × 5 neighbourhood to pass the same test and both Cycles seeds
to average 8–64 across RGB at the centre. This retained 24% of pixels.
Mean error there fell from 14.87 to 9.82, but hardware GI averaged 5.47
levels too dark. The street alone was 9.84 levels too dark in this subset.

The following crops use the settled image at frame 383, separate from the
sweep averages. Coordinates are x, y, width and height from the top left.

| Crop | Rectangle | Voxel RGB error | Hardware RGB error |
|---|---|---:|---:|
| Street paving in shade | 270, 228, 116, 82 | 21.82 | 1.60 |
| Street far façade | 266, 65, 56, 108 | 26.59 | 27.41 |
| Street hedge | 431, 238, 77, 79 | 25.91 | 25.52 |
| Terrace awning | 110, 48, 145, 54 | 5.36 | 2.64 |
| Terrace flowers | 356, 234, 105, 66 | 20.87 | 16.63 |

Hardware GI removed most of the purple spill on the road. Both paths
left the far façade nearly black. Its mean level was 28.63 in Cycles,
2.62 with voxels and 1.41 with hardware queries. Check probe coverage and
visibility on that wall before changing overall intensity. The hedge still
differs substantially from Cycles. Both Kin paths share raster shadows,
material shading and sampling, which also contribute to the error.

In the native worktree, `5121b567` on `experiment/renderer3d-ray-quality`
extends `off --track` to the full 384 frames per shot. Without tracking,
the GI-off run still takes 16 frames. All 162 hardware and voxel captures
matched the earlier runs byte for byte. Open `out/runs/renderer-q69/index.html`
to inspect the pairs and crops. The adjacent `measurements.zip` contains
the captures, linear references, scores and reproduction scripts.

## Q6.10 probe coverage on the street

**Use a second level for the hardware GI quality comparison.** Keeping the
48 m grid and adding a 96 m outer grid cut mean RGB error by 11.8% and FLIP
by 10.7% across the [Q6.9 sweep](#q69-bistro-gi-in-motion). Both improved
in all 72 views. The two levels share the original 32,768 rays per frame
and used 37.6 MiB more tracked GPU memory. Renderer defaults are unchanged.

### Why the far façade went dark

The [street crop](#where-the-error-changed) sits near the positive X edge
of the grid. The median surface was 20.03 m along X from the camera.
In the original grid, the probe lookup starts fading at 14 m in that
direction and reaches zero at 20 m. This leaves room for the grid to
scroll without a visible jump. The environment supplying the rest of the
light is black in this test.

A diagnostic build recorded the probe weights before the main pass at
frame 383. Of 1,511 half-resolution samples with a surface in the crop,
71.87% had a lookup inside the stored grid. After the edge fade, mean
coverage was only 10.69%. Probe readiness and visibility confidence left
that mean unchanged. With two levels, final coverage reached 99.98%.
The near wall went from 79.99% to 100%. These are blend weights.
Visibility still affects how much light each neighbour contributes.

| Hardware grid | Far coverage | Far mean | Far RGB error | Sweep RGB error | FLIP | Return Δ |
|---|---:|---:|---:|---:|---:|---:|
| Base, 48 m | 10.69% | 1.41 | 27.41 | 9.77 | 0.128 | 0.46 |
| Coarse, 72 m | 99.91% | 27.90 | 7.60 | 8.88 | 0.117 | 0.59 |
| Wide, 64 m | 91.79% | 25.41 | 9.10 | 9.14 | 0.120 | 0.37 |
| Two levels, 48 and 96 m | 99.98% | 28.42 | 7.81 | 8.62 | 0.114 | 0.41 |

Cycles averaged 28.63 levels on the far façade. The coarse grid kept
9,216 probes but increased spacing from 2 to 3 m. It helped the wall
and hurt the terrace. The wide grid kept 2 m spacing and had the best
repeatability. The two-level grid kept the same near spacing with 4 m
between outer probes. Its mean error on the shaded subset fell from
9.82 to 6.40. The street hedge barely changed, from 25.52 to 25.44.

**Keep the voxel comparison separate.** A two-level voxel control raised
the far wall to 44.77 levels and increased full-sweep RGB error from
14.00 to 14.17. Hardware GI still scored better on RGB and FLIP in all
72 views when both paths used two levels.

### Cost at the same ray budget

| Hardware grid | Cap, fps | GPU still, ms | Motion median, ms | Motion p95, ms | Frame spacing, ms | Peak MiB |
|---|---:|---:|---:|---:|---:|---:|
| Base | 240 | 1.096 | 1.602 | 2.168 | 4.298 | 1,812.3 |
| Coarse | 240 | 1.063 | 1.703 | 1.971 | 4.288 | 1,812.4 |
| Wide | 240 | 1.041 | 1.560 | 2.171 | 4.283 | 1,841.3 |
| Two levels | 240 | 1.075 | 1.592 | 2.157 | 4.245 | 1,850.0 |
| Base | None | 1.071 | 1.898 | 4.058 | 2.361 | 1,812.3 |
| Two levels | None | 1.087 | 1.814 | 4.178 | 2.263 | 1,850.0 |

Each row reports medians of three interleaved runs on the RTX 4080 Laptop
GPU. Full-view GPU timings use frames 128–255 and 256–351 of each shot,
including all block updates. Frame spacing measures render starts in
motion. Peak memory is Kin's tracked GPU payload. Clocks varied and the
GPU reported power limits in every uncapped run. The p95 ranges overlap
at both rates, so these runs establish no speed advantage. This short
sweep never scrolled the outer grid. Check longer travel and changes
in lighting before choosing a game preset.

The native benchmark at `5e3d749a` on `experiment/renderer3d-ray-coverage`
accepts `--grid base|coarse|wide|two-level`. Omit it for the original
grid. Run `--track` separately from timing. All 324 tracking images
matched the corresponding experiments byte for byte. The native worktree's
`out/runs/renderer-q610/index.html` compares the images, crops and coverage
maps. The adjacent `measurements.zip` contains the data and scripts.

## Q6.11 outer grid motion and sunlight changes

**The second level kept the distant wall lit but responded slowly when
the sun changed.** Across the shaded surfaces, the two-level setup took
480 frames to complete 90% of the change after dimming and 512 after
brightening. The [single grid](#q610-probe-coverage-on-the-street)
took 192 and 224. Keep the two-level setup as a static lighting reference.
For changing light, test a temporary reduction in irradiance history and
check how much noise it adds once the light stops changing.

### Returning to the same street positions

The street camera moved 12 m along X and back in 5 cm steps. Both hardware
GI configurations updated 1,024 probes per frame with 32 rays each. The
inner window scrolled six times and the outer window four times. Each
move rebuilt 96 voxel blocks. Both runs reused all 960 mesh acceleration
structures and the scene structure throughout travel and lighting changes.

| Grid | Mean return Δ | Worst return Δ | Inner step / nearby | Outer step / nearby |
|---|---:|---:|---:|---:|
| 48 m | 0.83 | 1.14 | 1.74 / 1.74 | 1.82 / 1.80 |
| 48 and 96 m | 0.81 | 1.04 | 2.36 / 2.36 | 2.39 / 2.41 |

Return Δ compares 24 matching positions at 0.5 m intervals, in mean
absolute RGB levels. All GI-off pairs matched exactly. For each step,
we subtracted the matching GI-off image from each GI image before
measuring the difference across consecutive frames. This includes
parallax and shading changes. The single grid serves as a control at
the four positions where only the two-level run moved its outer window.

The two-level run showed no clear jump at the outer crossings. Each
step was within 2% of the mean of the two steps on either side. The
95th percentile of mean changes in 16 × 16 pixel tiles was within 3%.
This checks the sampled crossings on this street. It can miss flicker
on small objects. The inner crossings at the start and end use only
the two adjacent moving steps.

### Dimming the sun and restoring it

After returning to the starting pose, the camera stayed still. The sun
dropped to 10% at frame 1280 and returned to full strength at frame 2560.
Each grid also ran the same path under constant full and constant dim sun.
GI-off lighting switched immediately. All step images captured before
dimming matched their constant bright controls.

| Region | One level, dim / restore | Two levels, dim / restore |
|---|---:|---:|
| Whole image | 80 / 64 | 208 / 192 |
| Shaded surfaces | 192 / 224 | 480 / 512 |
| Near façade | 192 / 224 | 400 / 432 |
| Far façade | 176 / 224 | 592 / 592 |

Each entry is the first frame offset where mean absolute RGB error
against the new constant-light control fell to 10% of the difference
between controls and stayed below that threshold at all later samples
in the hold. Offset zero is the first frame with the new sun. We
sampled the first 16 frames, then every 16 frames and the last frame
of each 1,280-frame hold. At 60 renders per second, 480–512 frames
would take 8.0–8.5 seconds.

The [Q6.9 shaded subset](#where-the-error-changed) contained 35,672
pixels at this pose. The two façade crops retained only pixels with
all GI-off channels at or below 5. The single grid's far wall barely
reacted at all, changing just 1.08 levels against 26–27 for two levels.
Its shorter settling time there reflects a much smaller signal.

With 90% history, a mature probe keeps about 10% of its old value after
22 updates. The single grid refreshes each probe every nine frames.
After new probes have been serviced, two levels divide the same budget
roughly 2 to 1, stretching that interval to about 13.5 and 27 frames.
This accounts for much of the delay on the distant wall.

### What a scroll costs

| Grid | Cap, fps | Motion median | Motion p95 | Inner | Outer | Near outer | Frame spacing |
|---|---:|---:|---:|---:|---:|---:|---:|
| 48 m | 240 | 1.529 | 2.089 | 3.615 | 1.631 | 1.417 | 4.233 |
| 48 and 96 m | 240 | 1.519 | 1.924 | 3.620 | 2.280 | 1.393 | 4.231 |
| 48 m | None | 1.549 | 2.063 | 3.720 | 1.615 | 1.391 | 3.962 |
| 48 and 96 m | None | 1.565 | 2.110 | 3.803 | 2.260 | 1.400 | 3.601 |

Times are milliseconds for the full GPU view during frames 384–863,
except frame spacing, which measures CPU render starts. Inner and outer
are the median times at the six inner and four outer crossing positions.
Near outer pools two frames on either side of each outer crossing.
Four updates among 480 moving frames can be invisible in p95.

On the RTX 4080 Laptop GPU, another compute process appeared during
three of the first four motion windows. The table uses medians of the
next three interleaved rounds. The other process returned intermittently
during six of those twelve windows. In the one round with no observed
overlap during motion, two levels took 2.28 ms at outer crossings versus
1.39 ms nearby at the cap, and 2.26 versus 1.40 ms uncapped. The extra
work at crossings is clear. Clock and load variation prevent a reliable
overall speed ranking.

In the native worktree, `1694ed0a` on `experiment/renderer3d-ray-response`
adds `--response step|bright|dim` to `kin_vulkan_scene_bench --gi-bistro`.
Use `--grid base` or `--grid two-level`. Capture with `--track` and time
separately. Open `out/runs/renderer-q611/index.html` for the street views
and interactive light curves. The adjacent `measurements.zip` contains
the controls, raw timings, analysis and checks.

## Q6.12 adaptive sunlight history

On the [Q6.11 street](#q611-outer-grid-motion-and-sunlight-changes), two
levels of probes now reached 90% of the change in shaded areas in **32
frames after dimming and 80 after brightening**, down from 480 and 512.
At 60 renders per second that is about 0.53 and 1.33 seconds. The cost
in image quality was a short burst of variation when the sun returned.
Keep this option off by default while evaluating other lighting setups.

### Keeping visibility stable

With native ray queries, `probes.native_adaptive_history` temporarily
reduces the weight of old irradiance. A change in one linear sun RGB
channel must exceed 10% of the larger peak channel in the two renders.
For the 100% to 10% switch and its reverse, mature probes initially
retain 10% of their old lighting. Each level returns to the benchmark's
90% ceiling over nine sweeps of its round-robin slots. New probes still
go first. Probe age and distance moments keep their usual update rules.
The option works independently of `native_adaptive_updates`, which was
off in these measurements.

| Region | One level, fixed | One level, adaptive | Two levels, fixed | Two levels, adaptive |
|---|---:|---:|---:|---:|
| Whole image | 80 / 64 | 3 / 1 | 208 / 192 | 12 / 32 |
| Shaded surfaces | 192 / 224 | 11 / 64 | 480 / 512 | 32 / 80 |
| Near façade | 192 / 224 | 12 / 80 | 400 / 432 | 32 / 80 |
| Far façade | 176 / 224 | 11 / 64 | 592 / 592 | 48 / 80 |

Entries give the first sampled frame offset for dimming / brightening
at which the RGB error stayed within 10% of the bright-to-dim change
for the rest of the hold. The reference is the same frame and grid
under constant destination lighting. Samples after the first 16 frames
are up to 16 frames apart. The single grid still misses most of the
far wall's indirect light, with only 1.08 levels of change. Shorter
history cannot correct that coverage loss.

### Variation during recovery

For each channel of each of the 35,672 shaded pixels, sum absolute
changes between samples, subtract the absolute change from first to
last, then divide by the number of intervals. This gives zero for a
steady rise or fall. The table averages this measure in encoded RGB
levels per 16-frame interval after restoring full sun on two levels.

| Frame offsets | Fixed | Adaptive | Held bright |
|---|---:|---:|---:|
| 32–160 | 0.029 | 0.716 | 0.371 |
| 80–256 | 0.080 | 0.410 | 0.349 |
| 256–512 | 0.299 | 0.369 | 0.372 |
| 1024–1264 | 0.366 | 0.370 | 0.370 |

Fixed history is still catching up in the first two intervals. The
adaptive result briefly fluctuates about twice as much as the held
bright control. Late in each hold, the mean absolute change between
16-frame samples was 0.070 levels when dim and 0.478 when bright,
within 0.001 of each held control. The sampling can miss faster flicker.
The same build with history adaptation off reproduced every one of
Q6.11's 319 two-level step images exactly. With it on, all 319 two-level
constant-dim images and all 127 pre-step images on each grid matched.

### Cost and scope

Both grids still scheduled 1,024 probes × 32 rays per render. Peak
reported GPU payload stayed at 1,812.37 MiB for one level and
1,850.02 MiB for two. The change adds one four-float update uniform
and a small amount of per-view CPU state. The benchmark counts scheduled
ray slots. It does not instrument the actual number of intersections.

| Two levels | Fixed median / p95 | Adaptive median / p95 |
|---|---:|---:|
| 240 fps cap | 1.418 / 1.703 ms | 1.444 / 1.767 ms |
| Uncapped | 1.293 / 1.547 ms | 1.315 / 1.642 ms |

These are full GPU view times on the RTX 4080 Laptop GPU. Each run
combines the first 256 renders of each switch without capture readbacks.
The table takes medians across three interleaved rounds per setting
using the same binary. One interrupted timed run was repeated in full.
No other compute process was sampled during the measured windows.
The medians rose by 0.022–0.026 ms and p95 also rose. The differences
are small relative to run-to-run variation, and the GPU reached its
power limit in every uncapped run. These figures cannot isolate the
cost of the history calculation.

This tests two isolated intensity steps with a stationary camera and
one sun. Changing only its direction, slowly fading it or changing only
emission does not trigger this response. The whole volume shares the
trigger, including surfaces lit chiefly by emission. Check local
variation under mixed lighting and repeated changes before broadening
the default.

In the native worktree, `98d71674` on `experiment/renderer3d-ray-history`
adds `--adaptive-history` to `kin_vulkan_scene_bench --gi-bistro` in
`rt` mode. Repeat the Q6.11 command with `--response step` with and
without that flag. Open `out/runs/renderer-q612/index.html` to compare
the two-level images and curves. The adjacent `measurements.zip` contains
the new captures, checks and timings. It reuses Q6.11's archived controls.

## Q6.13 moving sun and repeated lighting changes

The Q6.13 version of `probes.native_adaptive_history` worked well for
moving sunlight on the daytime Bistro street. Where steady emission
dominates, see [Q6.14](#q614-separate-sunlight-history).
The moving sun settled about three times faster in one direction
and 2.4 times faster on the way back. Bright signs and lamps exposed a
limit of applying the same history weight to every light source.

### Following the sun

The sun travelled between two directions over 128 frames, stopped, then
retraced its path in another 128 frames. The camera stayed still. The
test retained 9,597 [shaded pixels](#where-the-error-changed) that were
also dark with GI off at the opposite endpoint. It measures recovery
**after** each sweep against a run held at the destination direction.

| Direction | Q6.12 frames to 90% | Q6.13 frames to 90% | Error left at +64 frames, Q6.12 / Q6.13 |
|---|---:|---:|---:|
| Westward | 400 | 128 | 54.9% / 15.0% |
| Return | 384 | 160 | 52.1% / 16.6% |

As in [Q6.12](#q612-adaptive-sunlight-history), the threshold must hold
at all later samples. Offset zero is the frame after the last direction
change. The chart samples every 16 frames and the end of each hold.
It does not establish accuracy during the moving shadow itself.

The new trigger compares the normalized direction to its value when
history last changed. Turns accumulate until they exceed about 5.7°.
That limits old irradiance to 50% on the next sweep of each grid.
The probe scheduler, age and visibility history are unchanged.

### Response and variation

The first trial returned to normal history more quickly after the first
three probe visits. That reduced [variation](#variation-during-recovery)
after brightening, but one repeated switch needed 112 frames. The chosen
version also applies a smoothstep curve to the initial colour change.
A 90% change retains 2.8% of the old irradiance on the first visit.

| Daytime street | Q6.12 | First trial | Q6.13 |
|---|---:|---:|---:|
| Isolated dim / restore, frames to 90% | 32 / 80 | 32 / 80 | 14 / 80 |
| Variation after restoring light, offsets 32–160 | 0.716 | 0.583 | 0.621 |
| Five dimmings, frames to 90% | 32–48 | 32 | 16–32 |
| Five restorations, frames to 90% | 64–80 | 64–112 | 64–80 |
| Variation after restoring light, offsets 32–112 | 0.628 | 0.517 | 0.539 |

The repeated test switched between 10% and full sun every 128 frames.
For each interval, compare offsets 0 through 112 every 16 frames with
the corresponding held control. The variation rows measure reversals
of per-channel movement in encoded levels per 16 frames, averaged over
35,672 shaded pixels. Q6.13 reduced these by 13% for the isolated
restoration and 14% over five restorations. The held-bright values
were 0.371 and 0.284. Both transitions still fluctuated more than the control.

### Strong emission

Repeating the five cycles with the original baked emission instead of
the daytime 0.02 scale left 20,712 shaded pixels strongly affected by
emission. They stayed dark with GI off and gained at least eight mean
RGB levels in the full-emission dim control relative to the daytime
dim control. Selection used 20 matched frames from the controls.

| History | Mean error while dim / bright | Variation while dim / bright |
|---|---:|---:|
| Fixed | 13.88 / 9.71 | 1.03 / 0.55 |
| Q6.12 adaptive | 14.59 / 15.61 | 2.15 / 1.45 |
| Q6.13 adaptive | 15.29 / 16.03 | 1.73 / 1.15 |

Mean absolute RGB error uses the eight samples per interval. Variation
uses offsets 32–112. None of the three reached the 90% threshold in
these intervals. Q6.13 reduced reversals compared with Q6.12, but the
error grew. Fixed history gave the lowest error and variation. Short
history lets bright, infrequently sampled emitters change a probe's
answer even when only the sun changed. Test separate accumulation of
sunlight and steady emission before making this a default.

### GPU cost

Both versions scheduled 32,768 ray slots per render across two levels.
The sweep runs peaked at 1,850.02 MiB of reported GPU payload in both
versions. On the RTX 4080 Laptop GPU the median full view during motion
went from 4.446 to 4.463 ms. During the first 256 renders of each hold
it went from 1.197 to 1.205 ms. The shadow cache hit on 510 of 512
held frames and none of the 256 moving frames in every run.

These are medians of three interleaved uncapped runs per version without
tracking readbacks. All six hit the GPU power limit. Run-to-run variation
exceeded the measured differences. The main cost observed here was
moving the sun, with little evidence of a separate history cost.

On `experiment/renderer3d-ray-transitions` in the native worktree,
`14b73ce8` adds `--response pulse|sweep|west` and `--baked-emission`
to the street benchmark. `0dd89827` updates the opt-in history. Open
`out/runs/renderer-q613/index.html` to compare frames, cycles and
curves. The adjacent `measurements.zip` includes the controls, trial
patch, timings, checks and analysis scripts.

## Q6.14 separate sunlight history

Use `probes.native_adaptive_history` when sunlight changes around
steady lamps and signs. On the [same 20,712 shaded pixels](#strong-emission),
the new version reached 90% recovery in **all ten switches**. With the
shared history in Q6.13, none reached that threshold before the next
switch. The option remains off by default.

### Mixed illumination

Each native lighting ray supplies combined radiance and the contribution
from emission, sky light and their diffuse bounces. Both estimates use
the same hit, material and visibility. Store the second estimate with
the usual history in another 8 × 8 tile. During a response, subtract
it from combined light in both the current sample and the previous
history, apply the shorter history to sunlight, then add the normally
filtered contribution back. Surface shading still reads a single tile.

| Five cycles with full emission | Fixed | Q6.13 | Q6.14 |
|---|---:|---:|---:|
| Mean error, dim / bright | 13.88 / 9.71 | 15.29 / 16.03 | 4.23 / 5.43 |
| Variation, dim / bright | 1.03 / 0.55 | 1.73 / 1.15 | 0.94 / 0.89 |
| Error remaining at +112 frames | 46.54% / 31.26% | 50.32% / 44.52% | 2.76% / 6.95% |
| Frames to 90%, dim / bright | Unreached | Unreached | 16–32 / 64–96 |

The mean absolute RGB error fell by 72% on dimming and 66% on
restoration relative to Q6.13. The [variation measure](#variation-during-recovery)
fell by 45% and 23%. After restoration the image still fluctuated
more than fixed history (0.89 versus 0.55). The held-bright control
measured 0.67. The experiment keeps emission steady throughout.
For changes to the emitters themselves, see [Q6.15](#q615-changing-emission).

### Daytime controls

On the daytime street, both versions took 14 frames to dim and 80
to brighten after isolated switches. Over five cycles, both took
16–32 frames to dim and 64–80 to brighten. The moving sun took 128
frames to settle westward and 160 on return in both versions.

Each transition run matched its own held-bright control byte for byte
over the 127 camera travel samples before the sun changed. Across builds,
individual channels differed by at most one encoded level, with mean
absolute error below 0.001. Each build therefore uses its own held
controls. These tests measure temporal response against steady lighting.
They do not measure physical accuracy or faster flicker between captures.

### Cost and reproducibility

The two grids held 18,432 probes. The extra RGBA16F tiles cost **9 MiB**
and the second answer per lighting slot cost **0.5 MiB**. During the sweeps,
peak reported GPU payload went from 1,850.02 to 1,859.52 MiB. All 32,768 lighting slots
were preserved. The extra work consists of feedback texture reads,
buffer writes and filtering. It adds no rays.

On the RTX 4080 Laptop GPU the median full view went from 1.222 to
1.231 ms during the first 256 frames of each hold. During the two
128-frame sweeps it went from 2.641 to 4.343 ms. These are medians
of three interleaved uncapped runs per build without tracking readbacks.

**The timing comparison is inconclusive.** All six runs hit the power
limit. Other GPU compute processes appeared in all three Q6.13 runs
and one Q6.14 run. Even the sun shadow pass, which was unchanged,
ranged from 1.03 to 2.15 ms across the six moving medians. A dedicated
GPU run is needed to isolate the cost of the second history.

The native change is `330084b7` on
`experiment/renderer3d-ray-split-history`, based on `0dd89827`.
Open `out/runs/renderer-q614/index.html` in that worktree to compare
frames and curves. The adjacent `measurements.zip` contains the new
captures, controls, timings and analysis scripts. The scripts read
the prior captures and masks from the Q6.13 archive.

## Q6.15 changing emission

On the Bistro street, indirect light reached 90% of the change in
**13 frames after switch-off and 32 after switch-on**, down from
640 and 576 with Q6.14. The test switched all 96 emitting draws
together under steady sunlight, with black ambient light. The result
applies to a previously lit group returning at its original strength.

### Keeping a lamp estimate while the lamps are off

The first trial used the [sunlight recovery curve](#following-the-sun)
independently for emission and sky light. It removed old light quickly,
but the probes rarely sampled small, bright emitters. Throwing away the
previous estimate on every switch increased the error on restoration.

Q6.15 keeps sampling the previous group while it is off. As probes
update, only sunlight goes into the visible tile. The second tile keeps
the estimated emission and its bounces. When the same group returns,
probes can add its contribution back on their next visit. This uses
the existing rays and both Q6.14 tiles. A change to the material
snapshot or geometry invalidates the hidden estimate.

With ambient lighting, a partial switch or a cold start, the renderer
uses the independent filter. Large emission changes shorten history for
the whole non-solar tile, including steady neighbouring lamps and sky
light. These cases do not have the same rapid restoration guarantee.
The option remains disabled by default.

### Lighting response on the street

The isolated switch held each state for 1,280 frames. The repeated test
alternated every 128 frames for five cycles. Both use the same
[20,712 shaded pixels](#strong-emission) as Q6.14. Each sample compares
the image with a run held at its destination lighting. Recovery requires
all later samples in the interval to remain within 10% of the difference
between controls.

| Metric, off / on | Q6.14 | Filter only | Q6.15 |
|---|---:|---:|---:|
| Isolated switch, frames to 90% | 640 / 576 | 14 / 560 | 13 / 32 |
| Repeated switches reaching 90%, out of five | 0 / 0 | 5 / 0 | 5 / 5 |
| Repeated switches, mean absolute RGB error | 8.37 / 7.13 | 2.00 / 13.40 | 2.03 / 2.24 |
| Error remaining at +112 frames | 40.53% / 35.95% | 1.37% / 66.42% | 0.06% / 0.07% |

All ten repeated switches reached the threshold at the first or second
16-frame sample. Mean error uses offsets 0 through 112 every 16 frames.
[Variation](#variation-during-recovery) over offsets 32–112 matched
the respective held controls to three decimals at 0.273 / 0.672.
Both held controls and the previous sun-switch test with steady lamps
matched Q6.14 byte for byte across 319 captures each.

### GPU cost of lamp switching

Both versions peaked at 1,859.52 MiB of reported GPU payload and
scheduled 32,768 lighting slots per frame. Zeroing emission changed voxel
emitter membership. Both versions rebuilt 185 blocks at each switch
and 47 two frames later, with no extra acceleration structure builds.

| RTX 4080 Laptop GPU, full view | Q6.14 | Q6.15 |
|---|---:|---:|
| Median with lamps off | 1.330 ms | 1.301 ms |
| Median with lamps on | 1.406 ms | 1.360 ms |
| Median over the first 32 frames after each switch | 1.120 ms | 1.159 ms |
| 95th percentile over those frames | 8.931 ms | 10.315 ms |

These are medians across three interleaved uncapped runs per version,
without tracking readbacks. Each steady interval covers 1,024 frames
starting 128 frames after the switch. All six runs hit the power limit
and shared the GPU with other processes. The higher transition spikes
warrant a dedicated timing run. The data cannot isolate a speedup or
regression from the history change.

On `experiment/renderer3d-ray-emission-history`, `b7259818` adds the
benchmark to Q6.14 and `0348f285` implements the response. Open
`out/runs/renderer-q615/index.html` in the native worktree to compare
the cycles. The adjacent `measurements.zip` contains the captures,
measurements, trial patch and reproduction scripts.

## Q6.16 independent lamp groups

On the Bistro street, **all ten switches reached 90% recovery within
16–32 frames**. Q6.15 reached that threshold once. Both direct swaps
between the two groups recovered by the first 16-frame sample. Mean
absolute RGB error fell by 87% across the ten transitions.

### Keeping other lights steady

The [Q6.15](#q615-changing-emission) fast path needed all the lamps
to go dark together under black ambient light. With a partial switch,
the filter discarded much of the estimate for the lamps left on.
Sparse samples of a bright emitter could make the image drift further
from the destination even after the switch.

Q6.16 lets the caller label two groups before the first switch.
Set `Material3D::native_emission_group` to `Material3D::EmissionGroup::A`
or `B` with native adaptive history enabled. The native gather estimates
each group's direct emission and bounces separately using the same rays.
Switch every emitter in the group between its original strength and
zero. The displayed light changes on each probe's next visit. The
hidden group continues to accumulate while the other group, untagged
lamps, sky and sun keep contributing.

The tags are optional. A cold lamp has no earlier estimate to restore.
Changing only part of a tagged group, editing its strength or replacing
the material snapshot invalidates reuse. Changing between tagged and
untagged layouts restarts the volume.

### Response under ambient light

The street test splits 96 emitting draws into two groups of 48 in
alternating submission order. Sunlight stays fixed and ambient RGB is
`(0.04, 0.05, 0.06)` in linear space. Starting with both groups on,
the active groups change every 128 frames from frame 1280 through 2432.
Each version has four matching controls held for the full run.

| Active groups after switch | B | Both | A | Both | B | Neither | A | B | A | Both |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| Q6.15 frames to 90% | — | — | — | — | — | 32 | — | — | — | — |
| Q6.16 frames to 90% | 16 | 32 | 32 | 16 | 16 | 32 | 32 | 16 | 16 | 32 |

Use the [strong emission region](#strong-emission) of 20,712 shaded
pixels and the destination control at the same frame. Sample every 16
frames from offset 0 to 112. Recovery requires every subsequent sample
in the interval to stay within 10% of the difference between controls.
A dash means no such sample. The same recovery times held across all
35,672 shaded pixels.

| Mean across the ten switches | Q6.15 | Q6.16 |
|---|---:|---:|
| Absolute RGB error, 8-bit levels | 7.973 | 1.063 |
| Error remaining at +32 frames | 144.22% | 0.19% |
| Error remaining at +112 frames | 86.72% | 0.15% |
| [Variation](#variation-during-recovery) over offsets 32–112 | 0.720 | 0.537 |
| Held destination variation | 0.537 | 0.537 |

Across all 319 captures of each held control, the two versions differed
by at most one 8-bit channel value. The untagged whole-street lamp
and sunlight cycles matched Q6.15 byte for byte in all 638 captures.
The controls measure temporal response to lighting changes, with no
independent reference for physical accuracy.

### Cost of the two groups

Two extra 8×8 RGBA16F tiles for each of 18,432 probes cost 18 MiB.
Two extra answers for each of 32,768 scheduled lighting slots cost
1 MiB. Peak reported GPU payload rose from 1,859.52 to 1,878.52 MiB.
The ray budget and voxel rebuild schedule stayed the same. Each run
built 960 bottom-level acceleration structures and one top-level
structure.

| RTX 4080 Laptop GPU | Q6.15 | Q6.16 |
|---|---:|---:|
| Gather, offsets 64–127 | 0.246 ms | 0.273 ms |
| Full view, offsets 64–127 | 1.381 ms | 1.405 ms |
| Full view, both on after the sequence | 1.441 ms | 1.488 ms |
| Full view, offsets 0–31 | 1.393 ms | 1.408 ms |
| Full view 95th percentile, offsets 0–31 | 11.740 ms | 11.650 ms |

Each cell is the median of three interleaved uncapped runs without
tracking readbacks. The final steady window covers frames 2688–3711.
The GPU was shared throughout and hit its power limit in one run per
version. The small differences in whole-view time need an isolated
measurement before drawing a conclusion about cost.

See `4b664e6d` on `experiment/renderer3d-ray-emission-groups`. Open
`out/runs/renderer-q616/index.html` in the native worktree to compare
the captures. The adjacent `measurements.zip` contains the response
images, all capture hashes, timings, checks and reproduction scripts.
Apply its `benchmark.patch` to `0348f285` for the Q6.15 baseline.

## Q6.17 dimming and tinting lamps

On the Bistro street, **mean absolute RGB error dropped from 2.945 to
0.006** across five fades. All 41 sampled frames matched the Q6.17
held lighting controls to within one 8-bit value per channel. All ten
[Q6.16 switches](#q616-independent-lamp-groups) reached 90% recovery
on the first rendered frame, down from 16–32 frames.

### Applying colour at the surface

The [two groups](#keeping-other-lights-steady) already have independent
estimates of indirect light. Diffuse transport in the native gather is
linear per colour channel until saturation. Multiplying the red channel
of every emitter in a group by half also halves the red light it
contributes after bouncing.

Q6.17 keeps gathering the original light. Surface shading adds the
two groups using their current RGB multipliers. This works even for
probes skipped by the adaptive scheduler. When the multipliers change,
the renderer drops the previous resolved GI for that frame so temporal
filtering cannot bring back the old colour. The probe histories remain
intact.

Keep the material tags fixed and apply a common multiplier per channel
within each group. A cold channel cannot supply light it has never
sampled. Non-proportional edits or changes to geometry, maps or other
material inputs require a new reference. Retiring a scaled reference
discards the previous estimates of both groups until probes refresh.

### Five fades on the street

The benchmark uses the same 96 emitting draws, ambient light and steady
sunlight as Q6.16. Over 128 frames, group A dims to 12.5% and group B
moves from unit RGB multipliers to `(0.25, 0.5, 1.5)`. The next 128
frames reverse the fade. Five cycles span frames 1280–2560.

Every 32 frames, compare the image with a run held at the matching
point on the ramp. Each renderer has five controls. Error is measured
in 8-bit channels over the same [20,712 shaded pixels](#strong-emission).
The relative error divides by the difference between the two held
endpoints at the same frame.

| Metric | Q6.16 | Q6.17 |
|---|---:|---:|
| Mean absolute RGB error | 2.945 | 0.006 |
| Worst sampled frame, mean absolute error | 7.474 | 0.010 |
| Mean error relative to a full fade | 33.58% | 0.068% |
| Mean error across all 35,672 shaded pixels | 2.076 | 0.005 |
| Largest channel error anywhere in the 41 images | 83 | 1 |

Using the Q6.16 controls for both renderers gives Q6.17 a mean error
of 0.013. The two versions' held images differ by more than one level
at eight of 33,587,200 pixel samples, with a maximum difference of 14.
These controls measure response to animation. They provide no independent
reference for physical accuracy.

The ten abrupt switches had a mean error of 0.011 against the Q6.16
controls, down from 1.063. Every sample stayed within 0.42% of the
change. The untagged lamp and sunlight tests differed from Q6.16 at
106 pixel samples across 638 images. Every changed channel differed
by one level.

### Cost of animated emission

The grouped surface lookup reads three irradiance tiles per direction,
up from one. Both renderers peaked at 1,878.52 MiB of reported GPU
payload and scheduled 32,768 lighting slots per frame. Neither rebuilt
the acceleration structures during the animation. Both rebuilt 56,674
voxel blocks across 482 frames including the final deferred update.

| RTX 4080 Laptop GPU, frames 1281–2560 | Q6.16 | Q6.17 |
|---|---:|---:|
| Median gather | 0.281 ms | 0.278 ms |
| Median full view | 1.593 ms | 1.610 ms |
| Median full view without voxel rebuilds | 1.474 ms | 1.494 ms |
| Full view 95th percentile | 13.872 ms | 13.870 ms |

These are medians across three interleaved uncapped runs per version
without tracking readbacks. All six reported thermal throttling.
The median graphics clock during each fade sequence was 1,290 MHz.
In the final steady window the medians ranged from 285 to 705 MHz,
making that window unsuitable for comparing cost. The observed 0.017 ms
increase during fades is specific to this 512×320 run on a throttled
GPU. Higher resolutions need a separate measurement.

See `ae4ec108` on `experiment/renderer3d-ray-emission-animation`.
Open `out/runs/renderer-q617/index.html` in the native worktree to
compare all 41 samples. The adjacent `measurements.zip` contains
the measured images, capture hashes, timings, tests and analysis
scripts. Apply its `benchmark.patch` to `4b664e6d` for the baseline.

## Q6.18 voxel reuse during lamp animation

**The five fades went from 56,674 extra voxel blocks to zero.** All
319 sampled PNGs matched Q6.17 byte for byte. The change removed the
periodic cost of voxelization while the lights were changing colour.

Q6.17 already applied the two groups' gains at the surface. Its voxel
cache still treated a lamp's tint as a change to the material it had
to rasterize. A tagged draw with independent emission now keeps the
map sample in the voxel and supplies the current linear RGB times
strength in the emitter buffer. Separate slots let two lamps start
identical and then diverge. The emission and radiance debug views
and CPU readback use the same gains. A fill light forced a switch
to voxel GI in the proof. The first fallback frame and the return
to native GI both preserved the two lamps' colours.

The draw list must stay stable. An unnumbered emitter still bakes
its colour. Fully switching a lamp off changes which triangle gets
priority in a shared voxel, so that edit still rebuilds blocks.
Half-precision rounding of mapped emission occurs before applying
the tint, which can slightly change voxel readback.

### Images and block updates

The [Q6.17 sequence](#q617-dimming-and-tinting-lamps) ran again
at 512×320 with the same two-level grid, 96 lamps and 32,768 rays
per frame. Each of the four 3,840-frame runs matched all 319 stored
Q6.17 image hashes. The table excludes the 2,304 blocks of initial
construction and 960 from camera scrolling in each run.

| Blocks from frame 1280 through the final hold | Q6.17 | Q6.18 |
|---|---:|---:|
| Two groups fading and changing colour | 56,674 | 0 |
| Two groups switching fully off and on | 1,800 | 1,800 |
| Untagged lamps switching | 2,320 | 2,320 |
| Sunlight changing | 0 | 0 |

The wider emitter entries added 3 KiB of reported GPU payload here.
Each slot now uses 16 bytes, up from four, including in ordinary GI.
The fourth component keeps the scalar strength for exact area lights.
Both versions built 960 bottom-level acceleration structures and
one top-level structure, all before the animation.

### Frame times during the fades

Three interleaved uncapped runs per version used GPU timestamps
without tracking readbacks. Each number below is the median across
the three runs of the indicated statistic for frames 1281–2560.
The two frame subsets use the Q6.17 schedule for both renderers.
The final deferred rebuild at frame 2562 is included in the block
total and falls outside this timing interval.

| RTX 4080 Laptop GPU | Q6.17 | Q6.18 |
|---|---:|---:|
| Full view, 95th percentile | 10.220 ms | 2.186 ms |
| Full view, mean | 4.252 ms | 1.714 ms |
| Full view, median | 1.223 ms | 1.682 ms |
| Median on 481 frames that rebuilt blocks in Q6.17 | 9.559 ms | 1.677 ms |
| Median on the other 799 frames | 1.064 ms | 1.684 ms |
| Median probe gather | 0.196 ms | 0.297 ms |
| Median graphics clock | 1,920 MHz | 1,110 MHz |

The 95th percentile fell by 79% while the median increased by 38%.
The runs shared the machine with other jobs and two baseline runs
reported thermal throttling. The graphics clocks differed substantially,
so these timings cannot establish a change in steady-state cost.

To isolate the periodic spikes, compare each of 478 isolated rebuild
frames with the mean of its two immediate neighbours. The first two
rebuilds were consecutive and the last frame lacked a neighbour in
the window. The median extra time was 8.485 ms in Q6.17 and −0.005 ms
in Q6.18. Each of the three Q6.18 runs was within 0.01 ms of zero.

See `ed859c30` on `experiment/renderer3d-ray-voxel-invalidation`.
Open `out/runs/renderer-q618/index.html` in the native worktree to
inspect individual frames. The adjacent `measurements.zip` contains
timings, capture hashes, final images, test logs and analysis scripts.

## Q6.19 a 1080p walk with TAA and animated lamps

**Q6.18 removed 20,370 voxel block updates during the walk.**
Its 960 remaining updates were the same ten 96-block camera scrolls
as with steady lighting. All 134 sampled PNGs matched Q6.17 byte
for byte during the animated run. All 134 steady-lamp controls
matched too.

### Moving and changing the light together

[Q6.18](#q618-voxel-reuse-during-lamp-animation) measured lamp edits
while the camera stood still. Here the camera travelled 12 m along
the Bistro street and back with default temporal anti-aliasing at
1920×1080. The street had 3,078,481 triangles, four 2048² sun cascades,
two probe levels and a budget of 32,768 rays per frame. The native
gather used adaptive history. This was the restricted native GI
scene with a black sky, opaque and masked surfaces and 96 emitting
draws.

The view warmed for 384 frames. The camera took 480 steps of 5 cm
on frames 384–863. Two [Q6.17 fades](#q617-dimming-and-tinting-lamps)
started with the walk and ended at frame 895. A further 128 frames
held the original light. The benchmark checked TAA dispatches every
frame and allowed a history reset only at frame zero. The fading and
steady captures agreed before the walk and differed at both peaks,
frames 511 and 767. Comparing the same light across revisions tests
parity. Measuring ghosting would require an independent reference.

Against the steady-lamp control, mean absolute differences across
all 8-bit RGB channels were 3.87 levels at frame 511 and 5.28 at
767. At frame 1023 the difference was 0.0046 levels. Just four of
2,073,600 pixels differed by more than eight levels in any channel.
These are differences between lighting conditions within Q6.18.

| Voxel blocks with fading lamps | Q6.17 | Q6.18 |
|---|---:|---:|
| Initial construction | 2,304 | 2,304 |
| Ten frames with grid crossings | 1,721 | 960 |
| Other moving frames | 19,609 | 0 |
| Last 32 fade frames after the walk | 1,412 | 0 |
| Final hold | 194 | 0 |
| Total | 25,240 | 3,264 |

Peak reported GPU payload rose by 3 KiB to 2,031.21 MiB. Both
versions built 960 bottom-level acceleration structures and one
top-level structure before the walk. Neither rebuilt them on the
move. No moving frame reused the raster sun shadows.

### Cost on the moving camera

Six interleaved uncapped runs omitted tracking readbacks. GPU times
use source frame numbers. The table gives the median of three runs
per version for the 480 moving frames. Both columns use identical
frame sets, including the 175 frames that only Q6.17 rebuilt and
the 295 that neither version rebuilt.

| RTX 4080 Laptop GPU | Q6.17 | Q6.18 |
|---|---:|---:|
| Full view, 95th percentile | 14.821 ms | 6.051 ms |
| Full view, mean | 7.533 ms | 4.960 ms |
| Full view, median | 4.108 ms | 4.857 ms |
| Median on 175 lamp-only rebuild frames | 13.647 ms | 4.845 ms |
| Median on 295 frames with no rebuild | 3.743 ms | 4.856 ms |
| Median on ten grid crossings | 9.593 ms | 6.925 ms |
| Median probe gather | 0.231 ms | 0.298 ms |
| Median render call on the CPU | 3.433 ms | 2.922 ms |
| Median graphics clock | 1,455 MHz | 1,050 MHz |

The 95th percentile fell by 59% and the mean by 34%. Q6.17 exceeded
16.67 ms on four, four and five moving frames. Q6.18 stayed below
that GPU duration in all three runs. These are GPU view times only.

The median increased by 18%. The laptop ran at lower graphics clocks
with Q6.18. All six runs hit a power limit during the walk, with no
sampled thermal slowdown. The results leave steady-state performance
at matched clocks open. To check for periodic stalls within each run,
we compared 171 isolated lamp rebuild frames with the average of their
two neighbours. The median difference fell from 9.741 ms to −0.024 ms.
The smaller spikes at grid crossings remain.

See `a3609c00` on `experiment/renderer3d-ray-walk-1080p`. The benchmark
adds `--walk-1080p` for `groups-fade` and `groups-on`. Without it,
the original 3,840-frame fade matched Q6.18's block schedule and final
512×320 image. The native worktree's `out/runs/renderer-q619/index.html`
compares frame times and shows both peak tints beside their controls.
The adjacent `measurements.zip` contains the benchmark patch for
`ae4ec108`, timings, capture hashes, selected images and analysis scripts.

## Q6.20 voxel grid crossings

**The extra time at a crossing fell in all three pairs of runs.
The full view took longer overall.** This comparison uses fresh
timings of both builds on a shared RTX 4080 Laptop GPU. Every run
hit a thermal limit and overlapped other compute work. The
[Q6.19 walk](#q619-a-1080p-walk-with-taa-and-animated-lamps) ran
under different conditions.

### Moving through the grid

Both versions rebuilt the same 96 blocks at each of ten crossings
during the 480 moving frames. All 134 sampled PNGs with animated
lamps and all 134 steady controls matched byte for byte. The ray
budget stayed at 32,768 and native storage stayed at 553 MiB.

| 1080p walk, GPU ms | Q6.19 | Q6.20 |
|---|---:|---:|
| Extra time at crossings | 6.362 | 6.214 |
| Full view at crossings | 22.807 | 24.694 |
| Full view without a rebuild | 16.475 | 18.785 |
| Full view over all motion | 16.499 | 18.803 |
| Full view p95 over all motion | 19.856 | 26.243 |

For each crossing, subtract the mean time of the two neighbouring
frames. The first and last crossings include one stationary neighbour
each. Median overhead went from 9.31 to 7.46 ms, 6.09 to 5.73 ms and
6.36 to 6.21 ms in successive pairs. The table takes the median of
the three run medians or p95s per version. Runs alternated in pairs
with the order reversed for the middle pair. Capture runs were separate.

Even the 470 moving frames without a rebuild slowed by 14%. Neither
changed pass runs on those frames. Median GPU clocks differed by
75 MHz and competing work varied during the walk. These runs leave
the effect on whole-frame time at matched load open.

### Repeating the crossings

We reused the [Q6.7 diagnostic](#q67-voxel-block-updates)
at 512×320 with one level. The camera moves 1.6 m back and forth
in the café and on the street. Every measured frame updates 96
blocks. Separate runs gave mixed results. The median combined time
fell from 6.229 to 6.125 ms, but the heavier café crossing rose
from 7.117 to 8.032 ms. Even the unchanged main shading pass took
22% longer with Q6.20.

To bring the samples closer together in time, a second diagnostic
switched between both sets of shaders in the same process. Each
visit covers both camera positions. In each group of four visits
the outer two used one version and the middle two used the other.
Two of four runs reversed that order. The middle 64 of 96 frames
in each view gave **256 measured frames per version** with no
acceleration structure builds.

| GPU time, pooled median in ms | Q6.19 | Q6.20 |
|---|---:|---:|
| Clear, coverage and materials | 9.805 | 6.063 |
| Distance field | 0.724 | 0.503 |
| Combined per frame | 11.716 | 7.858 |
| Main shading | 2.996 | 3.025 |
| Full view | 25.550 | 21.399 |

**Combined time fell by 33%** when alternating shaders. It fell
in all four runs and at both positions in each view, including
a 14% drop at the heavier café crossing. The combined row sums the
passes on each frame before taking the median. Under shared GPU
load, these timings include time lost to other jobs. The repeated
crossings exaggerate how often this work runs during normal play.

### Shader changes and validation

The old voxelizer assigned one thread per triangle, then queued
wide triangles in shared memory and loaded them again. Four teams
of 16 threads now handle four triangles at once. Each team walks
its triangle's columns in strides of 16. The CPU still culls runs
of 64 triangles. The ownership, cutout and shading tests are unchanged.

Each step of the distance flood writes a smaller margin. With jumps
of 8, 4, 2, 1 and 1 voxels, the remaining jumps can carry a seed
at most 8, 4, 2, 1 and 0 voxels respectively along each axis.
The first step also wraps just three texture coordinates per axis
and combines them for the 27 samples.

On the repeated café and street crossings, all four readbacks
matched Q6.19 byte for byte across albedo, normal, emission and
distance. The scroll regression also compared intersecting X and Z
slabs on a 96 × 64 × 96 grid against a fresh build on NVIDIA and
lavapipe. The native Vulkan checks passed on both. All 16 stock GI
tests and four focused GI suites passed on NVIDIA.

See `f91b427d` on `experiment/renderer3d-ray-grid-crossings`.
The native worktree's `out/runs/renderer-q620/index.html` lets you
inspect each crossing. The adjacent `measurements.zip` contains
the timings, image and voxel hashes, selected captures, test logs
and analysis scripts.

## Q6.21 preparing voxel coverage before a crossing

**The busiest frame spent 36% less GPU time rebuilding voxels**
in the repeated crossing test. Total GPU time for the same voxel
work rose 3%. The aim is to spread out the cost as the camera moves.

### What can safely run early

On an unchanged frame the renderer extrapolates two camera steps
when the last step was at most one base cell. If that would bring
in a single slab, it selects the owning triangles and records which
directions their faces point. The view already has two scratch
buffers for these results. The old slab is still visible.

At the actual crossing, Kin clears and writes the surface textures,
then updates distances, lighting and probes. It uses the prepared
coverage only if all window origins and the ordered voxel inputs
still match. A different crossing, edits or pending changes cause
a normal rebuild. The benchmark CSV separates coverage prepared
early (`prepared`), visible blocks (`blocks`) and the subset of
visible blocks that used prepared owners (`reused`).

### Repeated café and street crossings

The 512×320 single-level diagnostic moves in 10 cm steps. Each
eight-frame segment crosses one boundary on frame five. With
preparation enabled, coverage runs on frame three. The diagnostic
alternates preparation on and off every round trip, reversing the
order in two of four runs. GPU timestamps isolate the voxel passes.
Each mode contributed 96 crossings.

| Median per eight-frame segment, ms | Off | On |
|---|---:|---:|
| Peak voxel work on one frame | 1.610 | 1.026 |
| Total voxel work | 1.610 | 1.659 |
| Peak full GPU view | 3.926 | 3.343 |
| Mean full GPU view | 2.518 | 2.540 |
| CPU render time on frames three and five combined | 7.383 | 7.611 |

Peak voxel work fell in each run, by 37–40%. The pooled comparison
above takes the median across all approaches. Splitting the work
requires a second visit to the scene and a second clear dispatch.
A reversal can waste a preparation.

### The two-level 1080p walk

Both lighting modes on the [Q6.19 route](#q619-a-1080p-walk-with-taa-and-animated-lamps)
rebuilt the same ten 96-block slabs. Seven crossings used prepared
coverage. Motion started with an immediate crossing at 384. The
outer slabs at 424 and 584 had no candidate triangles. The CPU
checked those empty slabs on both leading frames and skipped GPU
preparation. The turnaround left one unused prediction at 622,
covering 11,625 candidate triangles.

| GPU time, ms | Q6.20 | Q6.21 |
|---|---:|---:|
| Peak across the crossing and two leading frames | 8.063 | 7.458 |
| Peak above the local baseline | 2.237 | 1.153 |
| Three-frame sum above the local baseline | 2.714 | 2.156 |
| Median over all motion | 5.493 | 5.636 |
| Mean over all motion | 6.031 | 6.769 |
| p95 over all motion | 8.630 | 11.369 |

The first three rows compare the same seven events where Q6.21
reused coverage. For each event, use the median of the five frames
immediately before the three-frame window as a local baseline.
The sum subtracts that baseline from each of the three frames.
Whole-walk statistics include all 480 moving frames. Each row
reports the median of three run statistics per build, alternating
builds in pairs and reversing the middle pair.

**The whole walk showed no consistent speedup.** Other compute
work shared the RTX 4080 Laptop GPU on every run. The first Q6.21
run hit a thermal limit and had a 20.50 ms median even on frames
with no grid work. The next two gave 5.61 and 4.37 ms on those
same frames. Peak time above the local baseline improved in two of
three pairs. The repeated test gives a clearer estimate of the
change in voxel work.

All 134 animated-lamp captures and 134 steady controls matched
Q6.20 byte for byte. The ray budget stayed at 32,768 and measured
native storage stayed at 553 MiB. All eight comparisons of the raw
voxel fields matched with preparation on and off, covering both
directions and both views before and at the crossing.

The scroll regression checks a hit, a wrong prediction and a new
pillar in a prepared slab against fresh builds. It passed on NVIDIA
and lavapipe, as did the Vulkan access checks. All 16 stock GI tests
and four focused GI suites passed on NVIDIA.

See `1a1fe198` on `experiment/renderer3d-ray-slab-prefetch`.
The native worktree's `out/runs/renderer-q621/index.html` marks
preparations and crossings. The adjacent `measurements.zip` contains
the frame data, image and voxel hashes, selected captures, test logs
and diagnostic scripts.

## Q6.22 reusing triangle selections

**The moving grid needed 11 geometry searches instead of 22.**
Selection took 46% less CPU time across a preparation and crossing
in the repeated test. On the 1080p walk the two full render calls
together still took about 6.71 ms.

### What the view keeps

[Q6.21](#q621-preparing-voxel-coverage-before-a-crossing) keeps the
GPU coverage of one predicted slab. The CPU used to find the same
instances and triangle runs again when the camera crossed. The view
now keeps the instance indices, ordered jobs and packed work list.
It checks the window origins, ordered voxel inputs and draw grouping
before reuse. A change to roughness can split a draw even when every
voxel input is identical. In that case Kin selects the work again.
On a hit it still reads the current materials and joint offsets and
uploads the records, since another view can use the upload buffers
between frames.

On the [1080p route](#q619-a-1080p-walk-with-taa-and-animated-lamps)
seven crossings reused triangle runs. The empty slabs at 424 and
584 each needed one search instead of three. Both crossings still
cleared the old surfaces and updated distances. The initial step
at 384 had no prediction and the turn at 622 left one unused.
The largest selection held 23,096 bytes of CPU vector capacity on
this route. Measured native GPU storage stayed at 553 MiB.

### Repeated café and street crossings

Both modes in the 512×320 diagnostic prepare GPU coverage on frame
three of each eight-frame approach and use it on frame five. Every
round trip switches between searching again and keeping the CPU
selection. Two of four runs reverse the order. The table gives
medians over 96 approaches per mode.

| CPU work | Search again | Reuse |
|---|---:|---:|
| Selection at preparation, µs | 66.99 | 68.22 |
| Selection at crossing, µs | 64.66 | 3.38 |
| Selection on both frames, µs | 132.63 | 71.30 |
| Full render call at preparation, ms | 2.702 | 2.685 |
| Full render call at crossing, ms | 2.824 | 2.757 |
| Both render calls, ms | 5.568 | 5.436 |

Selection includes checking the draw indices and making the current
instance records. It excludes scene hashing, sorting, uploads and
dispatch. Combined times sum each pair before taking the median.
Selection on both frames fell by 45–50% in individual runs. The
full calls include diagnostic logging and varied more, with one
run 0.5% slower and three 2–4% faster.

### Two-level walk at 1920×1080

Three uncapped runs per build alternated in pairs, reversing the
middle pair. Each row gives the median of the three run statistics.
The first three rows cover the same seven predicted crossings.

| Median time, ms | Q6.21 | Q6.22 |
|---|---:|---:|
| CPU render call at preparation | 3.212 | 3.382 |
| CPU render call at crossing | 3.483 | 3.325 |
| Both CPU render calls | 6.711 | 6.707 |
| Empty crossing and two preceding CPU calls | 8.828 | 9.091 |
| CPU render call across all 480 moving frames | 2.950 | 2.982 |
| GPU view across all 480 moving frames | 5.275 | 5.143 |

There was **no consistent whole-walk speedup**. The second pair
shared the RTX 4080 Laptop GPU with other compute work, as did the
third baseline run. All six runs hit a power limit. The isolated
selection saving affects only a few frames of the walk.

All 134 animated-lamp captures and 134 steady controls matched
Q6.21 byte for byte. Each frame retained 32,768 ray slots. All
eight pairs of raw voxel fields matched before and at the crossing
in both directions. The scroll regression now compares a split
draw and an empty wrapped slab against fresh builds. It passed on
NVIDIA and lavapipe, as did the Vulkan access checks. All 16 stock
GI tests and four focused GI suites passed on NVIDIA.

See `a84b377a` on `experiment/renderer3d-ray-slab-selection`.
The native worktree's `out/runs/renderer-q622/index.html` shows
the CPU time at each frame and the lamp comparison. The adjacent
`measurements.zip` contains the timings, search traces, image
and voxel hashes, selected captures, test logs and scripts.

## Q6.23 reusing static draws during lamp fades

**Kin reused 932 of 1,028 draws on every frame after startup.**
The other 96 draws are the lamps. Draw extraction took 39.9%
less CPU time during motion on the [1080p Bistro walk](#q619-a-1080p-walk-with-taa-and-animated-lamps).

### What stays the same when a lamp changes

Each material edit advances the scene revision. A fade edits every
lamp each frame. Previously the renderer hashed all the materials,
transforms and tints and recomputed every instance's bounds to learn
that the voxel inputs were unchanged.

Each draw now records the scene revision when it was submitted,
extended or given a new material. A view can reuse the previous
hashes and boxes of a static draw when the scene identity, draw
revision, GI settings and both maps' versions and scale modes match.
The view still takes the instances and bindings from this submission.
It updates each range's start when an earlier draw enters or leaves.

The full check handles partial ranges, emitters, skinned or dynamic
meshes, surface shaders, render targets, shared batches and scenes
with exposed instance spans. The extra CPU storage on this walk was
65,840 bytes per view for the two vectors, plus eight bytes per draw
in the scene. The native GPU allocation remained 553 MiB.

### Render times at 1920×1080

| Time | Q6.22 | Q6.23 |
|---|---:|---:|
| Extraction during motion, µs | 189.4 | 113.8 |
| Extraction before motion, µs | 190.0 | 114.6 |
| Extraction after motion, µs | 188.9 | 122.6 |
| CPU render call during motion, ms | 3.057 | 2.857 |
| CPU render call during motion, 95th percentile, ms | 3.861 | 3.454 |
| CPU render call without a crossing or preparation, ms | 3.045 | 2.848 |
| CPU render call before motion, ms | 2.615 | 2.492 |
| CPU render call after motion, ms | 2.766 | 2.460 |
| GPU view during motion, ms | 4.679 | 4.708 |

The extraction profiles time the draw loop and its setup separately
from the later comparison, grid update and GPU uploads. We ran each
build twice, switching the order for the second pair. The timings
for full render calls come from six separate runs without diagnostic
logging or tracking readbacks. Each row gives the median of per-run
statistics. Within each run we used the median unless marked otherwise.
Motion covers frames 384–863, with stationary windows at 256–383
and 928–991. The render call excludes the game's material edits.

The median CPU render call during motion fell by **6.5%**. The
three paired reductions were 4.3%, 8.1% and 4.2%. The profiles
measure extraction directly. Timing the whole call adds other
renderer work and scheduling noise, so the two savings need not
be equal. There was no consistent GPU improvement. Other compute
work shared the RTX 4080 Laptop GPU on three of the six production
runs and all six reached a power limit.

### Validation

All 134 animated-lamp images and 134 steady controls matched Q6.22
byte for byte with TAA enabled. Shadow-cache decisions, all ten grid
crossings, eight preparations and seven uses of prepared coverage
matched. Each frame retained 32,768 ray slots.

The edit regression compared all four voxel fields against fresh
builds after draw removal and restoration, merging, partial culling,
texture writes, pose edits, shared batch changes and unannounced
instance writes. It passed on NVIDIA and lavapipe, as did the Vulkan
access checks. The 16 stock GI tests, four GI suites, CPU draw tests,
direct cache, geometry and prepared-scene lifetime checks passed.
The foreign-device case ran on lavapipe.

See `898c9772` on `experiment/renderer3d-ray-scene-extraction`.
The native worktree's `out/runs/renderer-q623/index.html` switches
between full CPU render times and draw extraction. Its adjacent
`measurements.zip` contains the frame data, profiles, test logs,
image hashes, selected captures and replay scripts.

## Q6.24 CPU cost of native ray preparation

On the [1080p Bistro walk](#q619-a-1080p-walk-with-taa-and-animated-lamps),
Kin spent **28.4% less** CPU time preparing the native ray scene.
The same 960 mesh acceleration structures and one top-level
structure served the entire walk. No rebuilds occurred during motion.

### What changed

The renderer used to check every draw twice per frame. It now
checks the scene before allocating native resources and lets
`prepare_probes` validate each frame on an existing scene.
Changing a material or light can still switch that frame to voxel GI
before the renderer plans sun shadows.

The current draw keeps its mesh alive. Validation and geometry
collection now borrow the mesh and the cache retains its weak
reference. Probe materials use the renderer's existing table to
convert the six colour channels of each material and instance tint
from sRGB. Standalone calls without a renderer keep the direct
conversion.

### CPU profile during motion

| CPU time, µs | Q6.23 | Q6.24 |
|---|---:|---:|
| Native ray preparation | 430.7 | 308.5 |
| Scene validation | 75.5 | 35.1 |
| Geometry preparation | 157.2 | 149.9 |
| Material packing | 173.8 | 102.2 |
| Culling and instance upload | 694.1 | 701.4 |
| Matching instances for TAA | 311.6 | 316.6 |
| Frame graph recording | 1498.1 | 1462.6 |
| Main pass | 552.2 | 542.2 |
| Sun shadow pass | 476.8 | 471.6 |
| Depth prepass | 226.3 | 223.7 |

The table shows medians across two diagnostic runs per build,
reversing the run order for the second pair. The rows overlap.
Native preparation includes validation, geometry and material packing.
Culling and upload includes matching instances for temporal
anti-aliasing. Graph recording includes the three draw passes
shown and other work such as GI. These times measure CPU work.
GPU timestamps measure device execution separately.

Material packing saved 71.6 µs and validation saved 40.4 µs. The
main and sun shadow passes took the most CPU time of the individual
graph passes. Matching instances across frames cost about as much
as preparing the native ray scene after this change.

### Full render calls and GPU views

| Time, ms | Q6.23 | Q6.24 |
|---|---:|---:|
| CPU render call during motion | 2.803 | 2.700 |
| CPU render call during motion, 95th percentile | 3.322 | 3.232 |
| CPU render call without a crossing or preparation | 2.797 | 2.693 |
| CPU render call before motion | 2.424 | 2.309 |
| CPU render call after motion | 2.439 | 2.314 |
| GPU view during motion | 4.610 | 4.624 |
| GPU view during motion, 95th percentile | 5.734 | 5.838 |

We timed six pairs without diagnostic logging or tracking readbacks.
The first three pairs gave inconsistent changes in the CPU 95th
percentile, so we added three more and kept all twelve runs. Each
build went first three times. Each row gives the median of the
per-run statistic, using the median within a run unless labelled.
Motion covers frames 384–863. Stationary windows cover 256–383
and 928–991. The render call excludes the game's lamp edits.

Median CPU render time fell **3.7%**. Five pairs improved by
1.0–9.9% and one slowed by 3.0%. The CPU 95th percentile fell
2.7% overall but varied from 26.0% faster to 22.3% slower by pair.

The GPU view took 0.3% longer at the median and 1.8% longer at
the 95th percentile. We saw no GPU speedup. All twelve runs hit
a power limit on the RTX 4080 Laptop GPU. Four runs shared it with
other compute jobs, including three on Q6.24. The impact on frame
time in a GPU-bound game remains uncertain.

### Validation

Each of the 134 sampled images with animated lamps and 134 with
steady lamps matched Q6.23 byte for byte with TAA enabled. The
shadow-cache decisions, ten grid crossings, eight early preparations
and seven uses of prepared coverage matched. Native allocation
remained 553 MiB and the ray budget stayed at 32,768 slots per frame.

The live-view regression turned shadow reception off on a material
and then restored it. Both the voxel fallback and the return to
native probes matched fresh views. The Vulkan access suite passed
on NVIDIA and lavapipe. The four GI suites and 16 stock GPU GI tests
passed on NVIDIA.

See `18d3f346` on `experiment/renderer3d-ray-cpu-profile`.
The native worktree's `out/runs/renderer-q624/index.html` compares
individual frames. Its adjacent `measurements.zip` contains the
data, temporary profiling script, image hashes, selected captures,
test logs and replay instructions.

## Q6.25 Hardware ray-traced reflections

A polished wall can now reflect a sculpture that stands entirely behind
the camera. In the 1280×720 mirror test, [screen-space reflections](#q3-reflections)
(SSR) leave the environment visible there. Vulkan ray queries show the
lit rings, columns and tiled floor. A separate automated test checks a
lamp on the first frame after a resize. It also moves the lamp out of
the reflection, changes its colour, switches it off and checks both
texels of a masked material.

Enable `scene.ssr.enabled` and `scene.ssr.native_ray_query` in a native
Vulkan build with ray queries enabled on the device. The path is opt-in.
It traces one mirror bounce from the depth and normal prepass. A hit
receives emission, ambient light and shadowed sunlight. A miss leaves
probes or the environment visible. Explicit planar reflections still
take precedence. Unsupported scenes, including those with local lights
or transparent surfaces, keep SSR where available.

### Cost on the Bistro walk

| Time in motion, ms | SSR | Ray queries | Change |
|---|---:|---:|---:|
| GPU view, median | 8.070 | 8.461 | +0.391 |
| GPU view, 95th percentile | 10.107 | 10.903 | +0.796 |
| CPU render call, median | 2.922 | 2.898 | −0.024 |

We ran the [1080p walk](#q619-a-1080p-walk-with-taa-and-animated-lamps)
on the RTX 4080 Laptop GPU with TAA, 96 animated lamps and native GI
in both modes. Each row gives the median of the two per-run statistics
over frames 384–863 of 1,024. Ray queries went first in one pair and
second in the other. The median GPU cost of the whole view rose by
0.55 ms and 0.24 ms respectively. GPU clocks and background load
varied between runs. The CPU changes went in opposite directions.

Both modes built 960 mesh acceleration structures and one top-level
structure once per walk. Reflections reused the GI scene, including
on the initial frame. The native arena peaked at 553 MiB in both
modes. These times exclude the initial build and do not estimate the
cost of adding a ray scene to a game without native GI.

### Image quality and checks

The two final captures within each mode matched byte for byte. The
first filter duplicated bright lamps into clusters on the cobbles.
The new filter reads a pyramid of reflected colours and weights
samples by receiver depth. It removed those clusters, though small
highlights can stay too sharp near misses. The hit shader omits
indirect diffuse light and further reflections. It uses the prepass
normal for the ray direction, so normal maps can lose detail.

The Vulkan access suite passed on NVIDIA and lavapipe, including
resize, TAA, device and memory fallback, and sharing with GI. The
four GI suites, 16 stock GPU GI tests, planar and reflection-probe
tests passed on NVIDIA.

See `504fe974` on `experiment/renderer3d-ray-reflections`. The native
worktree's `out/runs/renderer-ray-reflections/index.html` compares the
mirror, street and pavement. Its adjacent `measurements.zip` contains
the captures, frame data, test logs and reproduction instructions.

## Q6.26 Glossy reflections through the Atrium portal

Through the west opening, the blue ring stays sharp in the wall mirror
while the floor softens reflections of the columns. Raising the mirror
roughness from its authored 0.045 to 0.11 also softens the ring and
distant arch. The new mode samples one visible GGX microfacet normal per
pixel and filters the result across nearby pixels and previous frames.
Surfaces at or below 0.06 roughness keep a sharp mirror ray.

Enable `scene.ssr.native_glossy` with TAA and the
[native reflection settings](#q625-hardware-ray-traced-reflections).
Each portal camera needs a separate view. Call `view.reset_history()`
on a cut. Without TAA the renderer keeps the deterministic mirror path
when available.

### What the Atrium test covers

The original gallery ran with its material graphs, lighting, fog,
character and 4× MSAA. The main view fell back to SSR as expected.
For the hardware test we used the gallery camera, both linked poses and
the 58 rigid models with their scene transforms. We used stock materials,
an opaque pool, sun and ambient light, and omitted the character. The
destination camera rendered a single-sample 960×540 picture with TAA.
The parent showed it through the portal using the planar window shader.
Only the destination view traced rays. Rays stop at the first hit and
do not travel through further links.

Each 168-frame pass held the camera still, stepped sideways and back,
cut to the pool on frame 112 and switched off both emissive trims on
frame 144. The table shows mean absolute RGB change between consecutive
frames on a 0–255 scale. We used frames 36–47 for the floor and mirror,
and 136–143 for the pool. Fresh GGX kept TAA and the spatial filter but
invalidated reflection history each frame.

| Region | Q6.25 mirror | Fresh GGX | Filtered GGX |
|---|---:|---:|---:|
| Floor | 0.018 | 0.190 | 0.033 |
| Wall mirror | 0.096 | 0.115 | 0.095 |
| Pool | 0.096 | 0.588 | 0.185 |

Temporal filtering reduced frame-to-frame variation by 82.5% on the
floor and 68.6% on the pool. Both still vary more than the deterministic
mirror. These figures measure stability with a stationary camera.

The pool exposed a trail when the portal went dark. On the first frame
after switch-off, the reflected strips retained 92.7% of the colour
change relative to their final four-frame mean. Resetting that view's
reflection history when an emitter switches on or off reduced the
residual to 4.2%. The first fresh frame is noisier. Continuous fades
keep history and can still lag.

### Cost of glossy reflections on Bistro

| Time in motion, ms | Q6.25 mirror | Glossy | Change |
|---|---:|---:|---:|
| GPU view, median | 10.053 | 14.090 | +4.037 |
| GPU view, 95th percentile | 12.677 | 16.769 | +4.092 |
| CPU render call, median | 3.180 | 3.160 | −0.020 |

We repeated the [1080p walk](#q619-a-1080p-walk-with-taa-and-animated-lamps)
on the RTX 4080 Laptop GPU with native GI, 96 animated lamps and TAA.
Each value is the median of two run statistics over frames 384–863 of
1,024. The first pair ran mirror then glossy and added 2.87 ms to the
median GPU time. Reversing the order added 5.20 ms. Clocks and background
load varied. The glossy runs exceeded 16.67 ms on 8 and 100 of the 480
moving frames respectively. Both mirror runs stayed below that threshold.

The guide and two histories added 71.2 MiB per 1080p view. All runs
shared the 553 MiB native GI arena and built the 960 mesh structures and
one top-level structure once. Final captures matched byte for byte within
each mode. The mirror capture differed from the archived Q6.25 image at
87 of 2,073,600 pixels. On glossy cobbles some small lamp highlights
disappear. Keep this mode opt-in given the cost and remaining noise.

The Vulkan access suite passed on NVIDIA and lavapipe, including the
new spread, cut, resize, emitter and fallback checks. The four GI suites,
16 stock GPU GI tests, planar, reflection-probe and GPU TAA checks passed
on NVIDIA.

See `ded26922` on `experiment/renderer3d-glossy-reflections`. Open the
native worktree's `out/runs/renderer-q626/index.html` for the interactive
comparisons. The adjacent `measurements.zip` contains the scene harness,
captures, scripts, timing data, logs and replay instructions.

## Q6.27 Adaptive sampling for glossy reflections

The [glossy path](#q626-glossy-reflections-through-the-atrium-portal)
now rotates the sampled positions in each 2×2 block. With valid history,
a uniform block traces four rays below 0.18 roughness, two on a diagonal
from 0.18 to below 0.32 and one from 0.32 up to the reflection cutoff.
Each skipped pixel checks the selected corner's depth, normal and
roughness. An absent or incompatible corner forces a local sample.
Sharp mirrors and the first frame after a reset keep full sampling.
The filter still resolves every pixel. A skipped pixel has zero weight,
so it cannot dim the image by registering a miss.

### Bistro at 1920×1080

| Whole view, ms | Filtered mirror | Full GGX | Adaptive GGX |
|---|---:|---:|---:|
| GPU median | 8.53 | 10.49 | 9.10 |
| GPU 95th percentile | 10.67 | 13.32 | 10.91 |

We ran the same RTX 4080 Laptop GPU walk with TAA, 96 animated lamps
and native GI. Each entry gives the median of two per-run statistics
over frames 384–863 of 1,024. Full and adaptive GGX used identical
GPU allocations, including 71.2 MiB per view above the mirror path.
Final captures matched byte for byte within each mode.

The separate walks saved 1.39 ms on the median GPU view time. The
pairwise savings were 0.07 and 2.71 ms. Median GPU clocks ranged from
930 to 1,335 MHz and background CPU load varied widely.

To isolate the sampling change, two extra walks alternated the rate
inside the new shader, keeping history active. Each adjacent pair
contained one full and one adaptive frame. Reversing the pattern for
the second walk covered every moving camera position at both rates.
Adaptive sampling was faster in 479 of 480 pairs. Median savings were
2.77 and 2.81 ms respectively, or **2.80 ms across all pairs**.
The alternating shader exists only in the measurement harness.

### Image checks

We replayed the 168-frame Atrium portal test with the same rigid models
and stock materials. Only the destination view traced rays. The original
authored gallery still uses SSR. Mean absolute frame-to-frame change on
the 0–255 RGB scale increased slightly with adaptive sampling.

| Stationary region | Full GGX | Adaptive GGX |
|---|---:|---:|
| Floor | 0.033 | 0.039 |
| Wall mirror | 0.095 | 0.096 |
| Pool | 0.185 | 0.200 |

The camera cut matched the full-rate capture exactly. After the trim
switched off, the pool retained 4.9% of the colour change on the first
frame compared with 4.2% previously. Bistro's final street image
differed by 0.35 levels on average. Small highlights can change much
more. At least one channel differed by over ten levels in 0.76% of
pixels, with a peak of 138 near the awning.

The Vulkan access suite passed on NVIDIA and lavapipe. It checks sharp
mirror coverage and the brightness of a broad reflection over multiple
rotations on an odd-sized view. The four GI suites, planar and reflection
probe checks passed on NVIDIA.

See `7f0e48d3` on `experiment/renderer3d-adaptive-glossy`. The native
worktree's `out/runs/renderer-q627/index.html` compares the gallery,
pool and street, including a zoom on the largest difference. The
adjacent `measurements.zip` contains the captures, raw data, tests,
scripts and instructions for both timing methods.

## Q6.28 Hybrid reflections in the authored Atrium

The [Q6.26 replay](#q626-glossy-reflections-through-the-atrium-portal)
needed a simplified scene for hardware reflections. The same opt-in
now works on the original gallery with its 4× MSAA, fog, three point
lights, GI and skinned character. The raster passes keep every draw.
The main view's ray scene held 59 rigid instances. Of these, 56 used
the existing GI material stand-ins. We rebuilt all eight cooked graphs
with the current shader includes before comparing images.

The screen trace supplies visible detail from the previous picture.
Hardware queries cover missing or unreliable hits, including on the
first frame. They see the rigid scene with sun, ambient light, emission
and distance fog. They cannot see an offscreen skinned character or
travel through a portal. Each linked view renders its own reflection.
Hybrid views use roughness-filtered mirror rays. The adaptive GGX path
remains available for compatible single-sample stock scenes.

The native pixel checks cover an offscreen lamp, a surface overriding
the lamp's emission with GI disabled, an unlit box visible only to SSR,
a camera cut and a rejected native allocation. The fallback comparison
warms two views with matching histories before comparing all pixels.
The Vulkan suite passed on the RTX 4080 Laptop GPU and lavapipe.
All seven GI suites, planar views and reflection probes passed on NVIDIA.

### Looking through the west portal

The gallery kept the view through the opening, the ring in the mirror
and the checkerboard. Changes were easiest to see on the cyan trim,
the right column and the mirror surround. At frame 15 the floor inside
the opening differed from SSR by 1.48 RGB levels on average, the mirror
region by 6.04 and the adjacent plain wall by zero. These differences
measure the effect of switching modes. There is no reference render
for scoring accuracy.

| Frame | Mean absolute RGB difference (0–255) | Pixels with any channel changing by more than 10 |
|---|---:|---:|
| 0, no history | 3.13 | 10.62% |
| 15, stationary | 0.87 | 3.34% |
| 35, moving | 0.92 | 3.22% |
| 60, moving | 0.79 | 3.62% |
| 85, moving | 1.06 | 5.86% |
| 97, moving | 1.11 | 6.46% |

### Timing the whole scene

At 960×540 we repeated a camera move in blocks of 112 frames, cycling
through SSR, hybrid, hybrid and SSR. Each block began with 16 still
frames. After a full warm-up cycle, six moves per mode contributed
576 frames each. The replay rendered two or four linked views per
frame. The GPU timer covers the main view. The wall clock covers
simulation, collection, all views and present, including driver stalls.
These intervals overlap. Image readback ran in separate processes.

| Milliseconds, median / p95 | SSR | Hybrid |
|---|---:|---:|
| Main view on GPU | 1.72 / 3.68 | 1.99 / 5.10 |
| Whole frame through present | 13.50 / 22.80 | 14.21 / 30.56 |
| Main render call on CPU | 0.79 / 1.46 | 0.92 / 1.69 |

The main view used a 32 MiB native arena. Five mesh acceleration
structures stayed cached while the instance structure rebuilt each
frame. The machine was under load. One hybrid move had a 4.01 ms
median GPU time while the other five were between 1.95 and 2.00 ms.
Treat the difference as a workload measurement.

The largest recurring cost was a hitch when linked views increased
from two to four. It happened on all 12 measured moves in both modes.
Those frames took 141–353 ms through present, with a median of 259 ms.
Their median main-view GPU time was 1.68 ms. Profile view preparation
and resource creation at frame 69 of each block next. The timings
alone cannot identify the cause.

The earlier short run also stalled for 4.46 s on frame 71. The longer
run stalled for 4.79 s on frame 344 during warm-up. Both were SSR
frames. Neither stall repeated on each move. The table excludes the
warm-up cycle and retains all 12 recurring hitches.

The native worktree's `out/runs/renderer-q628/index.html` compares
seven matched frames. The adjacent `measurements.zip` contains the
replay, timings, checks and captures.

## Q6.29 When the pool returns to view

The two extra views at frame 69 of each Atrium move were the pool's
reflection and refraction through the west portal. The portal retained
its own view. Kin discarded the pool's pair as soon as it left the
opening. On the first measured appearance, creating the two views took
0.20 ms. Recording their GI scene passes took 125 and 48 ms.

The [Q6.28 replay](#q628-hybrid-reflections-in-the-authored-atrium)
calls `PlanarViews3D::render` without `lit_by`. Each view builds
independent GI volumes. Normal `SceneSession3D` rendering passes its
main view as `lit_by` and avoids those rebuilds. The large hitch was
specific to the independent lighting path.

The renderer now retains one recently hidden nested entry for up
to 120 renders while both surfaces and the portal level still exist.
This covers the 77 hidden frames on the replay. A return resets
screen history, reuses the targets and updates the existing GI.
The first appearance still needs new resources. A longer absence or
another nested surface displacing the entry can incur that cost again.

### Frame time on return

A 3,152-frame replay compared both policies in one process on the
RTX 4080 Laptop GPU at 960×540 with independent GI. The benchmark
changed only whether to keep the pool when it disappeared. It took
no screenshots. After four warm-up moves, each policy had 12 returns
at frame 69, six with SSR and six with hybrid reflections.

| Time in ms, median (range) | Discard on exit | Retain for a short gap |
|---|---:|---:|
| CPU time rendering linked views | 179.37 (98.79–300.53) | 9.54 (3.43–48.80) |
| Whole frame through present | 188.61 (105.00–313.23) | 19.43 (9.56–72.90) |

Away from that transition, median moving frame times were 12.43
and 11.98 ms. The machine was under load and returns could still
miss a 16.67 ms frame budget. In a separate run of the production
renderer the first appearance took 122.10 ms through present and
the 12 returns after warm-up took 10.28–127.63 ms.

### Cost while the pool is hidden

| Lighting | Extra active GPU resource payload | Allocations on return, before → after |
|---|---:|---:|
| Shared with the main view | 3.57 MiB | 28 → 0 |
| Independent, SSR | 234.18 MiB | 73 → 13 |
| Independent, hybrid reflections | 298.18 MiB | 77 → 13–17 |

These are Kin's tracked resources across the linked render calls in
four matched passes. The payload is a descriptor-based estimate.
It excludes pooled textures and cannot measure driver residency.
The independent path still resizes the enclosing portal as it grows.
In the shared path, the three returns took 3.53–7.70 ms of CPU time
for all linked views before the change and 1.75–2.49 ms after it.

### Image checks

In four separate capture passes, 21 of 24 frames matched pixel for
pixel, including every disappearance and the frames immediately
before, on and after the return. The three differences were confined
to the pool 16 frames after it returned with independent GI. The
largest mean absolute RGB difference was 0.010 on a 0–255 scale.
The largest single-channel difference was 29. The planar regression
checks target reuse, the reflected image and release on entity
removal or expiry.

The native worktree's `out/runs/renderer-q629/measurements.zip`
contains the replay harness, timings, checks and matched captures.

## Q6.30 First appearance of the pool

The [Q6.29 cache](#q629-when-the-pool-returns-to-view) helps on
short absences. A fresh reflection and refraction still built two GI
volumes in the Atrium replay. Cutting the voxel count from 1,802,240
to 495,616 per picture left about 47 ms of CPU work in each GI scene
pass. Switching to probe-only emission removed most of that time.

The exact area-light pass paired triangles on a 2,304-triangle
emissive mesh. It took 80–177 ms per view in a separate trace and
found 2,208 pieces. The budget was 64. Since one light can cover at
most two triangles, Kin can stop at the 129th nondegenerate triangle.
The mesh still lights the scene through the probes. Exact emitters
that fit keep their shading, and raising the budget retries the count.

### Fresh pool views

Two 1,808-frame runs replayed the same 960×540 camera move on the
RTX 4080 Laptop GPU. The benchmark dropped the hidden pair on every
exit to force a fresh build at frame 69. The rest of the scene and
the driver were warm. After four warm-up moves each run had six SSR
and six hybrid appearances. No screenshots were taken during timing.

| Median time in ms | Q6.29 | Q6.30 |
|---|---:|---:|
| Linked views on CPU | 115.87 | 14.37 |
| Whole frame through present | 123.31 | 20.62 |
| Whole frame with SSR | 123.10 | 15.26 |
| Whole frame with hybrid reflections | 124.63 | 25.24 |
| Other frames in motion | 7.29 | 7.62 |

Fresh appearances took 114.57–134.91 ms before and 12.51–43.95 ms
after. The hybrid path still exceeded 16.67 ms on every fresh build.
These are separate runs under concurrent load. They measure the cost
of adding the pool to an active scene. Application startup and shader
compilation are outside the comparison.

### Memory and image checks

The main view, portal, mirror and both pool pictures use identical
fixed GI grids. Sharing the two temporary buffers saved 13.75 MiB
per additional view, 55 MiB across all five. The pool accounts for
27.5 MiB of that saving. These are tracked GPU resource payloads.
Each pool picture still had 1,802,240 voxels and 28,160 probes.
The native reflection path stayed active in both pictures on all
six hybrid appearances. Normal sessions using `lit_by` already avoid
allocating independent GI volumes for these views.

With the production cache enabled, all 24 matched RGB captures were
pixel-identical. The 55 MiB saving persisted while the pool was
hidden. The native worktree's `out/runs/renderer-q630/measurements.zip`
contains the replay, traces, tests and captures.

## Q6.31 Sharing ray-traced geometry across cameras

The Atrium's pool reflection and refraction each built the same five
bottom-level acceleration structures (BLAS) as the mirror. All three
used the same 58 mesh instances. The portal had 57 and the main view
had 59. Sharing the mirror's build removes ten mesh builds when the
pool appears and two top-level acceleration structure (TLAS) builds
per frame while it stays visible.

The [native reflection path](../experimental/vulkan_native_access/README.md#native-ray-reflections)
checks each camera's rigid meshes and validates the packed instances
before reusing a TLAS. Each dispatch still gets its own camera and
materials. A GPU test records a green lamp, a red lamp and a moved
red lamp before submitting the frame. The three views build two
meshes once and two distinct instance lists. The test also queues
ten views to cover a full arena and checks a one-byte budget.

### Memory and images across the five cameras

The 960×540 Atrium replay on the RTX 4080 Laptop GPU still used
independent GI for each camera. At this stage views borrowing GI through
`lit_by` still fell back to SSR. With hybrid reflections active,
the five cameras used three 32 MiB reflection arenas instead of five.
Tracked GPU payload at pool entry fell from 877.76 to 813.76 MiB.
The 64 MiB saving persisted while the production cache kept the
hidden views alive. Each camera still traced its own reflections.

All 24 main-view RGB captures matched Q6.30 with the production
cache enabled. A separate run compared 20 linked pictures with
sharing disabled and enabled in the same build. The mirror, pool
reflection, refraction and portal were all pixel-identical.

### Frame time when the pool appears

Two separate 1,808-frame runs measured a median of 24.20 ms on
Q6.30 and 22.72 ms on Q6.31 for a fresh hybrid appearance. The
unchanged SSR control also shifted from 16.00 to 17.53 ms under
concurrent load. To isolate sharing, a single process repeated the
112-frame move 28 times with the pool cache disabled. Each group of
four moves used private, shared, shared, then private arenas. The
first frame of each move used SSR to release the previous arenas.
The remaining frames used hybrid reflections without readbacks.

After four warm-up moves, the 12 adjacent pairs gave these medians.
Whole-frame time includes the scene step through present.

| Median time in ms | Private arenas | Shared arenas |
|---|---:|---:|
| Linked views on CPU at entry | 14.42 | 6.48 |
| Whole frame at entry | 20.69 | 12.97 |
| Following frames with the pool visible | 8.29 | 8.09 |

Sharing saved a median of 7.96 ms within pairs. All 12 shared
entries finished below 16.67 ms in this run and none of the private
entries did. The separate runs exceeded that budget even with
sharing. The main gain is on first appearance.

The native worktree's `out/runs/renderer-q631/measurements.zip`
contains the replay scripts, timing logs, captures and test results.

## Q6.32 Reflection rays through portals

The [native reflection path](../experimental/vulkan_native_access/README.md#native-ray-reflections)
now follows the closest opening in front of a reflected ray. Each
crossing transforms its position and direction. Up to four crossings
share the distance budget. Screen-space detail can still appear in
front of the opening. The linked hit uses the same rigid meshes,
material maps, emission and direct lighting as other hardware hits.
The planar camera still supplies the portal picture itself.

### Checking which room the ray sees

In the Vulkan test a mirror sees a red lamp behind the eye. A portal
between them redirects the reflection to a green lamp at a right angle.
A blue blocker at the exit hides the green lamp. A shorter range,
reversed opening, smaller exit, two successive crossings and a cycle
exercise the path limits. In a separate hybrid test a screen-only
red box disappears when the opening moves in front of it and returns
when the opening moves behind it.

The Atrium change is subtle. Look along the bottom of the reflected
portal at frame 181. Against Q6.31, all 12 SSR-only main views matched
pixel for pixel. All 12 hybrid main views and 13 of 20 linked pictures
changed. On average, 191 of 518,400 pixels per hybrid main view changed
by more than ten levels in any RGB channel. The lamp test provides a
clearer check of the ray path than the full Atrium image.

### Cost of following the links

The 960×540 replay on the RTX 4080 Laptop GPU alternated crossings
off, on, on, off in the same build. Only the reflection shader's link
count changed between modes. The first frame of each 112-frame move
reset the native arenas via SSR. After four warm-up moves, the final
96 frames of each complete move gave 576 moving samples per mode.
There were no image readbacks during timing.

| Time in ms | Off median | On median | Off p95 | On p95 |
|---|---:|---:|---:|---:|
| Main view on GPU | 1.46 | 1.48 | 2.93 | 2.85 |
| Scene step through present | 7.13 | 7.32 | 14.18 | 13.53 |

The direction of the timing difference varied across the six pairs.
Median tracked GPU payload was 812.03 MiB in both modes. These results
cover the Atrium's two links and this camera path. They do not measure
a scene filled with repeated crossings.

Open `out/runs/renderer-q632/atrium.html` in the native worktree for
the side-by-side captures. The same directory's `measurements.zip`
includes the viewer, raw images, replay scripts, timings and test logs.

## Q6.33 Hardware reflections with borrowed GI

The Atrium's usual `SceneSession3D` path lends the main camera's GI
to its linked views. These views often draw a small picture into a
larger texture to avoid resizing it every frame. At frame 181 the
portal used 320×512 pixels of a 384×540 target. The two pool pictures
each used 64×128 pixels of a 192×128 target.

The [native reflection path](../experimental/vulkan_native_access/README.md#native-ray-reflections)
now dispatches over the active picture and reprojects screen hits
using the previous picture's dimensions. Each camera still gets its
own reflection inputs. A Vulkan test shrinks and grows a portal,
checks the offscreen lamp and a screen-only box, then forces a native
allocation failure to check SSR fallback. Another test switches a
lamp on after the lender renders. The borrower sees the new emission.

### Atrium with shared lighting

The comparison used the 960×540 Atrium on the RTX 4080 Laptop GPU.
Both modes borrowed GI. The main view used hybrid reflections during
measurement. Only the linked cameras switched between the SSR fallback
and hybrid reflections. Each group of four moves ran SSR, hybrid,
hybrid, SSR. Each move began with one SSR frame to reset native arenas.
After four warm-up moves the last 96 frames of each complete move
gave 576 moving samples per mode. Timing excluded image readbacks.

| Time in ms | SSR median | Hybrid median | SSR p95 | Hybrid p95 |
|---|---:|---:|---:|---:|
| Recording linked views on CPU | 0.66 | 0.79 | 1.12 | 1.41 |
| Scene step through present | 6.31 | 6.44 | 10.74 | 10.95 |
| Through present with all four linked views | 6.50 | 6.72 | 10.98 | 12.18 |

Across the 1,808-frame run all 2,336 linked renders requesting hybrid
reflections used them, including 1,448 partial pictures. No linked view
built its own voxels or probes. The mirror and pool cameras shared one
32 MiB reflection arena. The portal needed another for its different
meshes. With all four linked views visible, median tracked GPU payload
rose from 343.90 to 407.90 MiB. The view cache can retain an arena
after the pool leaves the picture.

Against Q6.32 all 12 SSR-only main captures matched pixel for pixel.
All 12 hybrid main captures and 20 linked pictures changed. The
comparison uses only the rendered region of each texture. Open
`out/runs/renderer-q633/atrium.html` in the native worktree to inspect
the floor through the portal, the mirror and both pool pictures.
`measurements.zip` beside it contains the captures, scripts, timings
and GPU test logs.

## Q6.34 Lighting at reflection hits

A mirror can see a wall behind the camera. The light on that wall
can also be outside the camera's light grid. The [reflection shader](../experimental/vulkan_native_access/README.md#native-ray-reflections)
now checks up to 32 scene lamps at the final hit, including after a
portal crossing. It also evaluates the fill light and samples diffuse
GI there. Probe coverage replaces the corresponding share of ambient
light. A linked camera can use the main camera's field.

The Vulkan mirror test puts a point light and a spot behind the eye.
It checks the radius and cone, a shadow caster between the point and
the wall, another beyond the point, and the fill light alone. A second
setup gives only the lender a green sky. The reflected wall picks up
green light even with a black borrower sky and goes dark at zero probe
intensity.

### Atrium hit lighting comparison

On the RTX 4080 Laptop GPU the change was subtle at 960×540. In
frame 197 the dark tiles near the right wall lose some blue light.
In frame 181 the floor in the linked portal view gets warmer. Across
12 hybrid main captures, 1.13% of pixels changed by more than ten
8-bit values in any RGB channel. All 20 linked pictures changed in
their active regions. All 12 SSR-only main captures matched Q6.33
exactly. These differences measure the extent of the change. The
mirror test checks the lighting against known inputs.

For timing, the same process switched all cameras between the Q6.33
and Q6.34 shaders in old, new, new, old order. Both shaders used the
new parameter layout and CPU preparation. The 1,808-frame replay
used the Q6.33 warm-up and sampling rules, with 576 moving samples
per shader and no image readbacks.

| Time in ms | Q6.33 median | Q6.34 median | Q6.33 p95 | Q6.34 p95 |
|---|---:|---:|---:|---:|
| Main view on GPU | 1.35 | 1.52 | 2.65 | 2.88 |
| Scene step through present | 6.45 | 6.40 | 10.86 | 10.03 |
| Through present with four linked views | 6.67 | 6.65 | 10.52 | 9.64 |

Main view GPU time increased in each of six paired moves, with a
median increase of 0.17 ms. The frame time differences varied in
sign. All 4,702 linked renders requesting hybrid reflections used
them, including 2,867 partial pictures. Median tracked GPU payload
stayed at 407.90 MiB.

Open `out/runs/renderer-q634/atrium.html` in the native worktree to
compare the main view, mirror, portal and pool. Hold the space bar
to compare a detail in place. The adjacent `measurements.zip` includes
captures, timing data, scripts and GPU test logs.

## Q6.35 Materials at reflection hits

The [native reflection path](../experimental/vulkan_native_access/README.md#native-ray-reflections)
now uses the stock GGX shader for direct lighting at the hit. Reflected
highlights pick up the material's roughness, metallic tint and tangent-space
normal detail. Smooth triangles interpolate normals even with no texture on
devices retaining hit attributes. Probe lookups approximate indirect diffuse
and specular light. The path still traces one reflection bounce.

### What changes in the picture

Open `out/runs/renderer-q635/atrium.html` in the native worktree. Six
spheres sit behind the eye, visible only in the mirror. They have the same
base colour. In Q6.34 the rows look alike. In Q6.35 the dielectric above
keeps pale highlights, while the metal below tints them orange. Roughness
rises from 0.29 at left to 0.72 in the middle. At right a normal map breaks
up the highlight without changing the outline.

The Vulkan test checks the tint and peak response, linear map channels,
mirrored and degenerate UVs, normal strength and smooth shading with and
without a map. It also checks a normal map on shared GI geometry and
glossy history after an offscreen material edit.

The difference in the 960×540 Atrium is small. At frame 181, 56 of 59
main-view instances used graph stand-ins. They carry base colour, emission
and scalar metallic and roughness factors. They lack the normal detail
and finish computed inside each graph. Across 12 hybrid main pictures,
43 of 6,220,800 pixels changed by more than ten 8-bit values in any RGB
channel. All six initial SSR controls matched Q6.34 exactly. After two
hybrid moves, five of six SSR pictures matched exactly. The last row
of frame 405 had ten differing pixels, by at most eight values. Earlier
replays also showed small differences near the bottom edge at varying
frames. The cause remains unresolved.

### Atrium material timing

The RTX 4080 Laptop GPU replay switched between the Q6.34 and Q6.35
shaders within one process. Both used the same updated CPU preparation
and descriptor bindings. The 1,808-frame comparison followed the Q6.34
sampling rules, with 576 moving samples per shader and no readbacks.

| Time in ms | Q6.34 median | Q6.35 median | Q6.34 p95 | Q6.35 p95 |
|---|---:|---:|---:|---:|
| Main view on GPU | 1.54 | 1.65 | 2.96 | 2.96 |
| Scene step through present | 6.69 | 6.69 | 11.75 | 12.46 |
| Through present with four linked views | 6.96 | 7.02 | 12.65 | 12.86 |

The difference between the overall GPU medians was 0.10 ms before
rounding. Five of six paired moves took longer on the GPU, with a
median paired increase of 0.08 ms. Concurrent CPU workloads and the
variation between moves make the wall-time tail inconclusive.
All 4,702 linked renders requesting hybrid reflections used them.
Median tracked payload stayed at 407.90 MiB. Additional smooth
vertex data uses space inside the fixed ray arena.

The adjacent `measurements.zip` contains both sets of images, the
viewer, replay scripts, timing tables and focused test logs.

## Q6.36 Material graphs in reflections

Hardware reflection hits now read the roughness, metallic and normal
outputs of eligible opaque graphs and surface shaders. The renderer
adds one mipmapped 64×64 texture to the existing GI stand-in on demand.
The [native path](../experimental/vulkan_native_access/README.md#native-ray-reflections)
keeps scalar shading if this extra map cannot fit. The Vulkan test
covers a full map table, a GI bake reused at a later time, parameter
changes, mirrored UVs and both tangent axes on a rotated back face.

### Comparing a graph with stock materials

Open `out/runs/renderer-q636/atrium.html` in the native worktree.
Six spheres behind the camera share an orange base colour. Only the
graph specifies the finish. It makes the lower row metallic, increases
roughness from 0.29 to 0.72 in the middle column and adds ripples at
right. **Stock reference** shows the same mirror with these values
and the original 256×256 normal map supplied directly to stock materials.

Mean absolute error per 8-bit RGB channel across six 95-pixel-radius
discs inside the spheres fell from 29.23 to 0.70. The four constant
finishes matched the reference to within one code value. The two
rippled spheres averaged 2.06, with local errors up to 120 around
sharp highlights. The bake smooths fine normal detail.

### Atrium portal replay

In the 960×540 replay, 56 of 59 main-view ray instances used stand-ins.
The clearest change is the bright curved highlight on the left side of
the turquoise portal frame in **Portal trim** at frame 197. Across 12
hybrid main images, 10,464 of 6,220,800 pixels changed by more than ten
values in any channel versus Q6.35. The six linked portal images had
125 such pixels across 935,424 active pixels. These counts measure the
extent of the change. The sphere test measures accuracy.

Nine of twelve SSR-only frames matched Q6.35 exactly. Frames 103,
405 and 439 differed at 41 pixels in total, all on the bottom row,
by at most 12 values. A control replay retained the new cache while
using Q6.35 shading. It also showed small edge differences, including
ten pixels on the last row of frame 405. The cause remains unresolved.
Comparing Q6.36 against this control instead gave 10,460 hybrid main
pixels over the same threshold.

### Atrium performance

The RTX 4080 Laptop GPU replay alternated Q6.35 and Q6.36 in one
process over 1,808 frames without readbacks. Each mode contributed
576 moving samples after warmup. Both retained the new cache. The
comparison measures steady shading and map binding, excluding the
first bake. All 4,702 linked renders requesting hybrid reflections
used them, including 2,867 with partial viewports.

| Time in ms | Q6.35 median | Q6.36 median | Q6.35 p95 | Q6.36 p95 |
|---|---:|---:|---:|---:|
| Main view on GPU | 1.56 | 1.58 | 2.90 | 2.95 |
| Scene step through present | 6.62 | 6.72 | 11.85 | 11.43 |
| Through present with four linked views | 6.98 | 6.95 | 12.74 | 11.92 |

Three of six paired moves were faster on the GPU and three slower.
The separate capture runs showed 0.42 MiB more tracked texture data
after enabling reflections, equivalent to ten additional maps. The
adjacent `measurements.zip` contains captures, comparison scripts,
timing tables and focused test logs.

## Q6.37 Environment lighting at reflection hits

The [native reflection path](../experimental/vulkan_native_access/README.md#native-ray-reflections)
now uses the same filtered environment and procedural sky as the main
light pass. This restores the shape and colour of light sources on
polished metal. GI probes attenuate the sky in enclosed spaces. The
Vulkan test covers rotation, intensity, roughness, diffuse irradiance,
smooth normals, a rotated portal and a dark borrowed GI field.

### Direct view and mirror

Open `out/runs/renderer-q637/atrium.html` in the native worktree.
The mirror sees six spheres behind the camera under a 512×256 HDR
panorama. The warm and cool panels are in the panorama. Direct lights
are off. **Raster reference** places the camera at the mirror's virtual
eye, removes the mirror and reverses the image columns to align the
two views. The comparison measures consistency with Kin's raster
lighting over six discs of radius 95 pixels, excluding silhouettes.

| Mean absolute RGB error, 0–255 | Q6.36 | Environment only | With curve filtering |
|---|---:|---:|---:|
| Polished, roughness 0.09 | 34.61 | 3.14 | 0.48 |
| Satin, roughness 0.34 | 27.41 | 0.08 | 0.08 |
| Rough, roughness 0.72 | 20.60 | 0.05 | 0.05 |
| All 170,070 pixels | 27.54 | 1.09 | 0.20 |

With roughness alone the polished spheres showed sharper panel edges
than the direct view. The ray shader now estimates the change in smooth
vertex normals across a pixel from the hit triangle. This sets a minimum
blur for the environment lookup. The largest remaining channel difference
inside the discs was 22. The estimate omits normal-map derivatives and
the receiver's curvature.

### Atrium under procedural sky light

The visible change is small in this room. The 960×540 main view used
56 stand-ins among 59 ray instances. Across 12 hybrid pictures, 157
of 6,220,800 pixels changed by more than ten values in any RGB channel.
On the six linked portal pictures, 18 of 935,424 active pixels crossed
that threshold. A separate control kept the new bindings and used the
Q6.36 shader. Comparing against that control identified exactly the same
157 main-view pixels.

All six initial SSR-only frames matched Q6.36. After the hybrid moves,
frames 405 and 439 differed at 25 pixels in total on the bottom row,
by at most 12 values. The control reproduced edge variation, including
two pool pixels with a difference of 45. The cause remains unresolved.

### Environment lighting cost

The RTX 4080 Laptop GPU replay alternated Q6.36 and Q6.37 shaders in
one process over 1,808 frames without readbacks. Both used the same
updated descriptor bindings. Each shader contributed 576 moving
samples after warmup. All 4,702 linked views requesting hybrid
reflections used them, including 2,867 partial viewports.

| Time in ms | Q6.36 median | Q6.37 median | Q6.36 p95 | Q6.37 p95 |
|---|---:|---:|---:|---:|
| Main view on GPU | 1.63 | 1.68 | 3.00 | 3.00 |
| Scene step through present | 6.36 | 6.39 | 9.29 | 11.31 |
| Through present with four linked views | 6.68 | 6.67 | 9.05 | 12.14 |

Five of six paired moves took longer on the GPU with a median paired
increase of 0.05 ms. A second 1,808-frame run measured a median paired
increase of 0.02 ms. The higher frame-time p95 did not repeat. It went
from 11.71 to 11.65 ms on the second run. Both timing runs were separate
from image capture. Tracked texture and buffer usage stayed at 408.31 MiB.
The environment textures already existed for raster lighting.
The adjacent `measurements.zip` contains the interactive viewer, reference
images, control replay, scripts, timing tables and test logs.

## Q6.38 Local probes at reflection hits

A polished object seen in a mirror now reflects the room around the
object. The [native reflection path](../experimental/vulkan_native_access/README.md#native-ray-reflections)
samples [local reflection probes](rendering_3d.md#reflection-probes)
at the final hit, including through a rotated portal. It uses the raster
pass's filtered captures and box projection. The 16 slots go to visible
probes first. An offscreen room can still fall back to GI or sky lighting
when the visible probes fill the array. This remains a single ray bounce,
so moving objects appear in the local lighting only when a capture updates.

### Mirror and direct reference

Open `out/runs/renderer-q638/atrium.html` in the native worktree.
The mirror sees six spheres inside a box behind the camera. Its probe
captures a room with warm and cool panels at 128 pixels per face.
The mirror sits outside that box. The test view has no global panorama
or direct lights. **Raster reference** removes the mirror, places the
camera at its virtual eye and reverses the image columns. The error
measures agreement with Kin's direct view inside six 95-pixel-radius
discs, excluding silhouettes.

| Mean absolute RGB error, 0–255 | Q6.37 | Q6.38 |
|---|---:|---:|
| Polished, roughness 0.09 | 37.05 | 0.52 |
| Satin, roughness 0.34 | 28.34 | 0.08 |
| Rough, roughness 0.72 | 21.39 | 0.04 |
| All 170,070 pixels | 28.93 | 0.21 |

The largest remaining channel difference was 23 on polished metal.
Across the six discs, at least 95% of pixels agreed within one value in every
channel.

### Atrium with live captures

The replay now runs `ReflectionProbes3D::update` before the linked
views, as `SceneSession3D::render` does. Earlier replays collected
the world and drew the cameras separately, skipping that step. Both
sides of this comparison include the room probe and the chrome sphere's
live capture, which updates two faces per frame. The main view lends
its GI to the captures and the linked views.

All 588 linked views requesting hybrid reflections used both probes.
Of the 6,220,800 pixels in 12 hybrid main pictures, 9,215 changed by
more than ten values in any RGB channel. The six linked portal
pictures had 190 such pixels out of 935,424. Use **Show RGB differences**
to see where the changes fall. The largest changes in the main view
are around the distant mirror frame and floor. Of 12 screen-space
controls, ten were identical. The other two differed at 18 pixels on
the bottom row in total, by at most eight values.

The Vulkan test compares a direct view and a mirror, then checks the
exit room of a rotated portal. It covers diffuse and specular light,
parallax, priority and falloff, cache reuse, a full probe array and
glossy history after an intensity edit.

### Cost of local probe sampling

The RTX 4080 Laptop GPU replay alternated hit shaders in one process
over 1,808 frames at 960×540 without readbacks. Both used the same
capture updates, CPU probe selection and texture bindings. The Q6.37
shader read its environment from layer zero. This measures the cost
of sampling local probes at hits. It excludes any difference in the
cost of preparing offscreen captures. Each shader contributed 576
moving frames after warmup. All 4,702 linked views requesting hardware
reflections used them, including 2,867 partial viewports.

| Time in ms | Q6.37 median | Q6.38 median | Q6.37 p95 | Q6.38 p95 |
|---|---:|---:|---:|---:|
| Main view on GPU | 1.55 | 1.63 | 2.84 | 2.88 |
| Scene step through present | 7.55 | 7.20 | 14.05 | 13.84 |
| Through present with four linked views | 7.89 | 7.48 | 14.50 | 14.54 |

The main view took longer on the GPU in all six paired moves, with
a median paired increase of 0.09 ms. Whole-frame timings varied by
several milliseconds between moves, making the apparent improvement
inconclusive. Tracked GPU resources stayed at 412.01 MiB in both
modes. The adjacent `measurements.zip` contains the viewer, captures,
replay scripts, timing tables and test logs.

## Q6.39 A second reflection through a portal

Enable `scene.ssr.native_second_bounce` with
[native ray reflections](rendering_3d.md#experimental-vulkan-ray-reflections)
when a mirror needs to show current geometry in another polished
surface. The renderer reuses the same scene, textures and output
buffer. Both bounces share the ray distance and four portal crossings.
A smooth hit can continue, a rough hit keeps its filtered lighting,
and a failed second query preserves the first hit. The
[Vulkan test](../experimental/vulkan_native_access/stock_proof.cpp)
checks these cases, mapped roughness, emission, fog, portal traversal
and glossy history after switching the option.

### Two mirrors and a rotated link

Open `out/runs/renderer-q639/atrium.html` in the native worktree.
The camera faces a mirror at z = 0. Behind the camera, a second mirror
tilted 45° sends the ray along +X to a portal. Its exit faces +Z in
another room. **Direct reference** places the eye at (18, 0, −18),
the virtual camera obtained by following both reflections and the
portal transform. Only the opening's interior should match.

The comparison covers 102,600 pixels including the rails and sphere
silhouettes. The reference measures agreement with Kin's rasterizer.

| Error in 8-bit RGB | One bounce | Two bounces |
|---|---:|---:|
| Mean absolute channel error | 35.67 | 1.81 |
| 95th percentile of each pixel's largest error | 121 | 9 |
| Largest channel error | 186 | 202 |

Two bounces restore the exit room and reduce mean error by 94.9%.
The largest errors are still visible along thin bright edges. Use
**Zoom to detail** and **Show RGB differences** to inspect them.

### Atrium with one and two bounces

Keep the option off for this camera move. In 12 hybrid main pictures,
only 92 of 6,220,800 pixels changed by more than ten values in any
channel. In six linked portal pictures, 20 of 935,424 active pixels
crossed that threshold. Ten of twelve screen-space control pictures
matched exactly. The other two differed at 30 bottom-row pixels in
total by at most 12 values. Comparing the one-bounce run with Q6.38
also showed small variations at viewport edges.

The RTX 4080 Laptop GPU replay alternated one and two bounces in
the same build at 960×540. Each group of four moves ran with the
option off, on, on and off. The 1,808-frame run used no readbacks
and yielded 576 moving samples per mode after warmup. All 4,702
linked views requesting hybrid reflections used them, including
2,867 partial viewports.

| Time in ms | One median | Two median | One p95 | Two p95 |
|---|---:|---:|---:|---:|
| Main view on GPU | 2.26 | 2.44 | 4.06 | 4.09 |
| Scene step through present | 10.96 | 10.63 | 15.12 | 14.85 |
| Through present with four linked views | 11.06 | 11.35 | 15.70 | 15.31 |

Five of six paired moves took longer on the GPU with the extra bounce.
The median paired increase was 0.14 ms. Heavy concurrent CPU load
made whole-frame times variable, so the lower overall frame median
is inconclusive. Tracked GPU resources stayed at 412.01 MiB in both
modes. The viewer, captures, scripts, timing tables and test logs are
in `out/runs/renderer-q639/measurements.zip`.

## Q6.40 Occlusion and clear coat in reflections

[Hardware reflection hits](rendering_3d.md#experimental-vulkan-ray-reflections)
now read stock occlusion maps and the occlusion, clear coat and coat
roughness outputs of opaque surface stand-ins. Occlusion darkens the
indirect light while preserving direct light and emission. Each layer
filters its own highlights. When both layers qualify for a second
bounce they share a single ray. The [Vulkan tests](../experimental/vulkan_native_access/stock_proof.cpp)
compare reflected lighting with raster lighting and check packed ORM,
GI geometry reuse, glossy history and the fallback on a second miss.

### Direct view through the mirror plane

Open `out/runs/renderer-q640/atrium.html` in the native worktree.
The mirror sees six spheres behind the camera illuminated by a local
probe. **Raster reference** places the eye behind the mirror and
reverses the picture horizontally. The red paint has coat roughness
0.06, 0.22 and 0.44 from left to right. The copper has a linear
occlusion map value of 32/255 at strengths 1.0, 0.7 and 0.4.
Each measurement uses a 95-pixel radius inside the silhouette.

| Mean absolute RGB error, 0–255 | Q6.39 | Q6.40 |
|---|---:|---:|
| Coated paint | 11.036 | 0.076 |
| Occluded copper | 29.009 | 0.062 |
| All 170,070 interior pixels | 20.022 | 0.069 |

The old shader missed the highlights on the paint and lit the copper
at full strength. With both inputs present, 95% of the sampled pixels
differed from the direct view by at most one level in every channel.
The maximum difference was seven. These samples isolate the two
material properties under a fixed light.

With the same six spheres at 960×540, median GPU time for the whole
view rose from 0.396 to 0.410 ms. The 95th percentile rose from 0.402
to 0.415 ms. All six pairs of timing blocks showed an increase, with
a median difference of 0.014 ms across the pairs. The run measured
336 frames per shader after warmup, without readbacks.

### Atrium control and cost

The eight Atrium graphs author neither effect. Two 464-frame replays
kept the original materials, portal cameras, borrowed GI and one
reflection bounce. All 588 requested linked views per replay used
hybrid reflections, including 364 partial views. Of 44 image pairs,
37 matched exactly. The other seven differed at 74 pixels in all,
each on the bottom or right edge of the active view. The largest
channel change was 12. Similar differences appeared in the SSR-only
control and in repeats of the previous shader.

On the RTX 4080 Laptop GPU the 960×540 replay alternated the two hit
shaders in one process. Both used the new material bindings. The
Q6.39 shader masked off the new occlusion index. The 1,808 frames
included six pairs of matched moves after warmup, with 576 moving
frames per shader and no image readbacks. All 4,702 requested linked
views used hybrid reflections.

| Time in ms | Q6.39 median | Q6.40 median | Q6.39 p95 | Q6.40 p95 |
|---|---:|---:|---:|---:|
| Main view on GPU | 1.71 | 1.72 | 3.04 | 3.08 |
| Scene step through present | 6.86 | 6.91 | 11.17 | 11.79 |
| Through present with four linked views | 7.10 | 7.20 | 10.33 | 12.47 |

The paired GPU differences varied in both directions, with a median
of −0.01 ms. The frame through present took 0.08 ms longer by paired
median. Both shaders used 412.22 MiB of tracked resources. Relative
to the Q6.39 replay, ten extra mipmapped textures added 0.21 MiB.
Each distinct reflection stand-in costs another 21,844 bytes of texels
and one optional texture slot. The two shaders share this cost in
the comparison, which excludes initial baking.

The viewer, raw data, test logs and scripts are in
`out/runs/renderer-q640/measurements.zip`.

## Q6.41 Area lights at reflection hits

With `GiEmitters3D::Exact`, the probes leave out the direct light
of the selected emitters. This left reflected surfaces dark in a
room lit by panels. [Hardware reflection hits](rendering_3d.md#experimental-vulkan-ray-reflections)
now read the same emitter records and linearly transformed cosine
tables that light the main view. The ray shader uses the polygon's
clipped form factor and estimates visibility with four weighted
shadow rays. The main view integrates shadowed intervals along lines
across the emitter. Thin blockers and moving shadow edges can differ.

### Three lights behind the camera

Open `out/runs/renderer-q641/atrium.html` in the native worktree.
Two rectangular panels and a triangle light six spheres behind
the camera. A black occlusion map removes indirect light on the
spheres, so the previous reflection is nearly black. The highlights
on polished copper show all three shapes. Roughness increases from
0.14 to 0.36 to 0.68 across each row. **Raster reference** compares
the new reflection with the view from the mirror's virtual eye,
reversed horizontally to match its orientation.

| Mean absolute RGB error, 0–255 | Q6.40 | Q6.41 |
|---|---:|---:|
| Dielectric | 101.555 | 0.351 |
| Copper | 36.677 | 0.154 |
| All 170,070 interior pixels | 69.116 | 0.252 |

Within 95 pixels of each sphere's projected centre, 95% of the
pixels matched within one level per channel. The largest difference
was 14. This measures a controlled scene with all indirect light
suppressed on the samples.

The [Vulkan test](../experimental/vulkan_native_access/stock_proof.cpp)
also moved a blocker across a white panel. The centre of the diffuse
wall measured 133, 88 and 0 in the red channel with the panel open,
half covered and fully covered. Its reflection measured 129, 93 and 0.
The test checks the back of a one-sided emitter, two-sided emission,
changing strength, a metallic highlight, a linked exit, borrowed
probes and a switch to probe-only emission.

### Atrium portal replay

The original Atrium is a control for views without exact emitters.
In each 464-frame replay, all 588 requested linked views used hybrid
reflections, including 364 views that used only part of their texture.
We compared the active pixels of 24 main images and 20 linked images.
Of those 44 pairs, 39 matched exactly. The other five differed at
94 pixels in total, all on the bottom row or rightmost column. The
largest channel difference was 8 out of 255. The screen-space-only
control also differed at the edge, as did two captures using the
Q6.40 hit shader.

### GPU cost

We alternated the Q6.40 and Q6.41 hit shaders in one process on an
RTX 4080 Laptop GPU at 960×540. Both used the same updated buffer
bindings. Timings cover whole views without image readbacks. We ran
each comparison twice because the laptop was under load, first with
normal scheduling and then on the performance cores of the i9-13900HX.

With the three lights and six spheres, the median GPU time rose
from **0.70 to 1.46 ms** on the performance cores. The median
difference across six paired blocks was +0.77 ms, compared with
+0.78 ms with normal scheduling. Each run measured 336 views per
shader. The 95th percentiles were high in both runs, around 17–18 ms
before and 21 ms after. The cost depends on how many polygons face
each hit and how much of the screen is reflective.

The Atrium timing run covered 1,808 frames with 576 moving samples
per shader after warmup. All 4,702 requested linked views used hybrid
reflections. With normal scheduling, the median frame through present
rose from 8.79 to 12.63 ms, but scene collection alone went from 5.43
to 8.91 ms before rendering. Restricting the replay to performance
cores yielded these results.

| Atrium time in ms | Q6.40 median | Q6.41 median | Q6.40 p95 | Q6.41 p95 |
|---|---:|---:|---:|---:|
| Scene collection | 4.77 | 4.80 | 5.96 | 5.94 |
| Main view on GPU | 1.72 | 1.75 | 3.14 | 3.07 |
| Scene step through present | 7.58 | 7.60 | 9.92 | 9.73 |

Both shaders used 412.22 MiB of tracked resources in the Atrium.
The [viewer](#three-lights-behind-the-camera), scripts, captures,
test logs and both timing runs are in
`out/runs/renderer-q641/measurements.zip`.

## Q6.42 Point and spot lights through portals in reflections

A wall lit through a portal used to lose that light in a mirror.
A lamp directly behind the opening could also shine straight through
it in the reflection. The [hardware reflection shader](rendering_3d.md#experimental-vulkan-ray-reflections)
now checks the same finite path as the main view. It uses spare
entries in the 32-lamp list for the images of point and spot lights
through one link. Shadowed images test both sides of the opening.

### A quarter turn and two side openings

The [Vulkan test](../experimental/vulkan_native_access/stock_proof.cpp)
places a white wall behind the camera. A lamp shines around a corner
through two linked openings. The centre of the wall measured **163**
in the red channel in three views. We looked directly at the wall,
looked at its reflection, then removed the link and put the physical
lamp at the position of its image. Both lamp types gave the same
result. Blockers on either side cut the reflected light to below 8.
The test also covers a second opening, a narrower exit, a rotated
spot cone, range, shadow reach and a full lamp list.

Open `out/runs/renderer-q642/atrium.html` in the native worktree.
A warm spot and a cool point light shine through opposite openings
onto six spheres behind the camera. **Raster reference** compares the
mirror with a direct view from the reflected eye, reversed horizontally.
The measurements cover 170,070 pixels inside the silhouettes.

| Mean absolute RGB error, 0–255 | Q6.41 | Q6.42 |
|---|---:|---:|
| Dielectric | 122.573 | 0.247 |
| Copper | 49.066 | 0.196 |
| All six spheres | 85.819 | 0.221 |

With the new shader, 98.5% of the pixels matched within one level
per channel. The largest error was 157. All 149 pixels with an error
above 64 were at high-contrast edges, where the direct image changed
by more than 64 levels within a 5×5 neighbourhood. The raster pass
filters the aperture and shadow map. The ray test has a hard boundary.

### Atrium and timing

The original Atrium has a cyan point light beside each portal.
Each 464-frame replay used hybrid reflections on all 588 requested
linked views. The effect is small in this room. Across twelve hybrid
main images, the mean absolute channel change was 0.0024 out of 255.
One pixel on the bottom row changed by more than ten levels.
The screen-space control and a repeat of Q6.41 also showed small
changes along the bottom edge. The viewer magnifies Atrium differences
48 times and clips unused parts of each linked texture.

The timing runs alternate both paths in one process on the RTX 4080
Laptop GPU at 960×540 with the CPU restricted to the performance
cores. There are no image readbacks. With both lamps casting shadows
on the spheres, median GPU time for the whole view rose from 0.719
to 0.879 ms. The median of the six paired differences was +0.161 ms
over 336 measured views per shader.

The 1,808-frame Atrium run used hybrid reflections on all 4,702
requested linked views. After warmup, each path contributed 576
moving frames. Both used 412.22 MiB of tracked resources.

| Atrium time in ms | Q6.41 median | Q6.42 median | Q6.41 p95 | Q6.42 p95 |
|---|---:|---:|---:|---:|
| Main view on GPU | 2.95 | 2.95 | 7.83 | 7.59 |
| Scene step through present | 10.23 | 10.00 | 12.81 | 12.03 |

The laptop was under load. Differences between paired GPU medians
ranged from −0.46 to +0.42 ms. This run shows no consistent timing
change in the Atrium. Compare the two paths within this run, since
machine load differed from the Q6.41 measurements.

The viewer, raw images, timing data, scripts and test logs are in
`out/runs/renderer-q642/measurements.zip`.

## Q6.43 Sunlight through portals in reflections

A reflected surface can now receive direct sunlight through one
portal even if the ordinary sun faces its back. At each hit the
[reflection shader](rendering_3d.md#experimental-vulkan-ray-reflections)
rotates the sun direction through the link and uses the same solar
disc for highlights on the base material and its clear coat. The
nearest opening cuts the straight ray. Geometry on either side of
the link can shadow the redirected beam.

### A backlit wall and two side openings

The [Vulkan test](../experimental/vulkan_native_access/stock_proof.cpp)
lights a wall through a quarter turn. The centre of the wall measured
196 in the red channel in the main view, in the mirror and with the
sun turned directly toward the wall without portals. A blocker on
either segment brought the reflection down to 1. Half shadow strength
gave 143. The test also checks the smaller opening, geometry behind
the openings, another intervening portal, the shared shadow distance
and switching between real-time and baked sunlight.

Open `out/runs/renderer-q643/atrium.html` in the native worktree.
Two side openings redirect the same sun onto six spheres behind
the camera. **Raster reference** compares the mirror with a direct
view from the reflected eye. That camera clips the mirror out of
its picture while keeping it in the shadow passes. Removing the
mirror from the scene had erased two real shadows.

| Mean absolute RGB error, 0–255 | Q6.42 | Q6.43 |
|---|---:|---:|
| Dielectric | 109.427 | 0.217 |
| Copper | 51.233 | 0.118 |
| All 170,070 interior pixels | 80.330 | 0.167 |

With Q6.43, 97.5% of the pixels matched within one level per channel.
The largest difference was 116. All 12 pixels with differences above
64 were at edges where the direct image varied by more than 64 levels
within a 5×5 neighbourhood. The raster pass filters the shadow map
while the reflected surface has hard ray shadows.

### Atrium and timing

The original Atrium used hybrid reflections in all 588 requested
linked views in each 464-frame replay, including 364 partial views.
The mirror and pool images matched exactly. The six portal cameras
changed by at most eight levels per channel. Across twelve hybrid
main images, the mean absolute change was 0.021 out of 255. Only
102 of 6,220,800 pixels changed by more than ten levels. The viewer's
**Portal edge** crop shows the change on the trim. Repeating Q6.42
also showed a few differences along viewport edges.

On an RTX 4080 Laptop GPU at 960×540 the two openings raised median
GPU time for the whole sphere view from 1.048 to 1.231 ms. All six
pairs of timing blocks showed an increase, with a median difference
of +0.164 ms. Each shader ran for 336 measured views. The timing runs
alternated shaders in one process on the performance cores of the
i9-13900HX and used no image readbacks.

The 1,808-frame Atrium run used hybrid reflections on all 4,702
requested linked views. Each shader contributed 576 moving frames
after warmup. Both used 412.22 MiB of tracked resources.

| Atrium time in ms | Q6.42 median | Q6.43 median | Q6.42 p95 | Q6.43 p95 |
|---|---:|---:|---:|---:|
| Main view on GPU | 2.09 | 2.13 | 3.87 | 3.75 |
| Scene step through present | 12.34 | 12.52 | 17.91 | 15.88 |

Other work on the laptop affected these timings. The six paired GPU
differences ranged from −0.08 to +0.34 ms, with a median of +0.023 ms.
This variation makes the small change in the Atrium inconclusive.
The viewer, raw images, timing data, scripts and test logs are in
`out/runs/renderer-q643/measurements.zip`.

## Q7 Hybrid reflections and linked sunlight

In the RTX 4080 Laptop Vulkan tests, the mirror sees an emissive
skinned plane behind the camera. Two instances share one source mesh.
Swapping their joint palettes switches the reflected colour without
building either mesh again. Changing one pose moves its silhouette
out of the mirror and builds one new BLAS. The CPU poses retained
level-zero triangles, so this check establishes correctness and reuse.
It does not measure crowd throughput.

The mixed-scene test uses a skinned receiver at roughness 0.19, fog,
a local light, reflection intensity 0.45 and TAA on a view configured
for four samples. The glossy filter retains history for four frames.
A camera cut after moving the lamp clears both histories. Switching on
the sky starts a new glossy history. Separate graph tests compare the
dielectric highlight, coat and normal against a direct view.

A temporary build of gallery Atrium enabled TAA and
`scene.ssr.native_glossy` on camera 3 in hybrid mode. The first run
never reused glossy history. A changing planar picture and scrolling
pool normals caused view-wide resets. After excluding those updates,
the live probe still reset history every third frame as it published
a new panorama. Filtering the new panorama while keeping history
between partial updates brought reuse to all 22 frames following
the two initial camera resets. The renderer reported 56 ray instances
and 52 material stand-ins on those frames. One pipeline was created
on the first frame and none on the next 23. Individual pixels can
still reject available history. A separate GPU test
confirms that a full recapture or a change to the probe's intensity
still clears history.

The planar test sends sunlight through two links. The receiver reads
RGB (196, 184, 172) for both the one-link and two-link cases. Placing
a blocker on any of the three segments gives black. The second opening's
existing map covers the middle and far segments. The first segment
needs one more map. Each pair uses two spare entries after the physical
openings in the eight-entry frame block.

At a hardware hit, two-link sunlight agrees with the direct raster view.
Point and spot lights use the complete unfolded distance and cone. The
tests compare against the equivalent physical lamp and put blockers on
both sides of the second opening. Main-view point and spot lighting
still crosses one link.

### Atrium startup

The Vulkan warm-up batches missing mesh pipelines across at most four
threads. The render thread deduplicates requests and publishes the
results. Across 13 warm-up configurations the first render created
2–29 graphics pipelines without warm-up and zero with warm-up. The SSR
case also checked the second picture, when screen history first became
available.

For the startup comparison, each build ran gallery Atrium twice under
Xvfb with `--camera 3 --frames 10 --reflections hybrid --shot` and an
output path. The first launch used an empty NVIDIA driver cache. The
second reused that cache. Wall time includes loading, ten frames,
saving a screenshot and exit. Update and render are first-frame CPU
times from `KIN_EVAL_FRAME_LOG`. The shipped camera uses MSAA here.
The separate glossy check enables TAA.

| Build | Cold wall | Cold update | Cold render | Warm wall |
| --- | ---: | ---: | ---: | ---: |
| Q6.43 (`8bb15e78`) | 70.30 s | 52.26 s | 9.97 s | 2.67 s |
| Q7 (`8a5976e5`) | 36.42 s | 17.83 s | 10.36 s | 2.92 s |

Cold startup fell by 33.88 seconds (48%). The saving came from the
update that performs warm-up. The cold first render still took about
ten seconds. Both builds reported active hybrid reflections. The Q7
cold and warm screenshots matched exactly. Mean absolute RGB change
between builds was 0.049 levels out of 255. This is one launch per
condition on a laptop under variable load. The warm launch was
0.25 seconds slower in this sample.

### Atrium indirect light at startup

The old queue filled consecutive slices. The north wall still had almost
uniform ambient light at frame 18. Visiting probes near geometry across the
room first brings out the darker left side and the brighter right side.
A full sweep still takes 55 frames (28,160 probes, 512 updates and 65,536
scheduled rays per frame). Direct shadow maps and the refresh policy are unchanged.

Each capture started gallery Atrium (`3c3e270`, terracotta walls) at
1280 × 720 with `--camera 0 --reflections hybrid`, one `--shot` at
`--frames N` and the following `--at` positions. The baseline uses Kin
`61716176`. Both versions reported hybrid reflections throughout.

| Wall | Camera, then yaw and pitch | Pixel columns | Pixel rows |
| --- | --- | --- | --- |
| East | `450 300 150 90 0` | 168–539 and 836–1234 | 145–597 |
| West | `-450 300 150 -90 0` | 66–440 and 743–1104 | 145–597 |
| North | `0 300 -260 180 0` | 187–394 and 885–1094 | 150–587 |

The table averages the three walls equally. Each value is the mean absolute
difference in display luma (0–255, Rec. 709 weights on encoded RGB) over
the two rectangles, with inclusive pixel coordinates. The first pair uses
the original frame 180 as a common late reference. The second uses Blender
Cycles 5.2.2 at frame 18 with 128 samples and denoising. Cycles omits fog
and portal views. The rectangles exclude the portal and mirror interiors.

| Frame | Original vs late | Updated vs late | Original vs Cycles | Updated vs Cycles |
| ---: | ---: | ---: | ---: | ---: |
| 6 | 10.47 | 7.92 | 15.88 | 13.45 |
| 12 | 10.49 | 4.48 | 15.60 | 10.13 |
| 18 | 10.13 | 3.97 | 14.29 | 8.64 |
| 30 | 10.14 | 4.20 | 14.28 | 8.59 |
| 180 | 0.00 | 0.81 | 10.00 | 10.32 |

At frame 18 the north wall's error against the late reference dropped
from 18.31 to 4.21. Using each build's own frame 180 also gives a similar
overall improvement (10.13 to 4.00). The first visit uses a different ray
rotation and sees different bounce feedback. The two versions still differ
slightly at frame 180, when the updated result is a little farther from Cycles.

Separate Vulkan timestamp runs on an RTX 4080 Laptop GPU used the north
camera for 122 frames with only a final readback. Each set ran twice per
build in opposite orders. GPU times changed substantially between sets so
they are reported separately. These are medians in milliseconds for the
main view, including the GI ray pass. They exclude CPU queue construction.

| Run set | Frames | Original view | Updated view | Original GI rays | Updated GI rays |
| --- | --- | ---: | ---: | ---: | ---: |
| First | 2–55 | 2.601 | 2.826 | 0.120 | 0.087 |
| First | 56–119 | 2.644 | 2.615 | 0.118 | 0.114 |
| Second | 2–55 | 22.131 | 22.285 | 1.001 | 0.793 |
| Second | 56–119 | 22.488 | 22.558 | 0.979 | 0.985 |

The view cost rose by 0.15–0.23 ms during the first sweep. The later
measurements show no consistent change.

### Atrium wall lighting against matched Cycles frames

The marble floor uses one-metre checks in world XZ. Reading the four-metre GI stand-in with the box UVs
stretched it across 24 × 22 m and swapped the axes. The floor graph now opts into `"gi_projection": "world_xz"`.
The same bake repeats at world scale. Its nonperiodic marble noise still repeats every four metres.

Atrium also uses 0.125 m voxels and 0.50 m probe spacing, up from 28,160 to 44,928 probes. That increases
grid storage. Updating 817 probes at 80 rays each keeps a sweep at 55 frames with 65,360 scheduled rays per
frame, previously 65,536. The scene keeps at most 60% of the previous probe result to follow moving light.
These settings belong to Atrium. The engine's default spacing, interpolation and visibility tests are unchanged.

The baseline uses Kin `6afb0da5` and gallery `3c3e270`. The update uses gallery `7f52e50`. Both use the west and north cameras,
rectangles and display luma metric above. Each row uses its own animation frame in Cycles 5.2.2 at 128 samples
with denoising. Both Kin captures omit fog and bloom, as the Cycles renderer does. Atrium's
`--cycles-snapshot` now does this automatically. Regular captures and play retain both effects. The west
snapshot at frame 180 matched the separate fog-free, bloom-free capture byte for byte.

| Wall | Frame | Original mean absolute error | Updated mean absolute error |
| --- | ---: | ---: | ---: |
| West | 18 | 7.02 | 5.65 |
| West | 180 | 6.32 | 6.06 |
| West | 360 | 6.15 | 4.38 |
| North | 18 | 7.68 | 7.02 |
| North | 180 | 5.56 | 3.59 |
| North | 360 | 4.87 | 3.81 |

For 44 × 44 pixel patches at frame 180, the signed north errors at (364, 565) and (968, 565)
went from −11.67 and +16.87 to −3.09 and +7.08. The west patch at (1028, 236) went from −19.20 to
−8.95. Removing column 4 including its base and capital brightened that patch by 21.48 levels originally,
14.16 after the changes and 5.00 in Cycles. The column still costs too much indirect light. At frame 360
the same patch regressed from −9.28 to −11.19 even as the wall average improved.

Across the 250 frame transitions from 110 to 360, the largest single-frame mean absolute change in that west
patch fell from 9.62 to 5.62. The north patch at (364, 565) rose from 1.02 to 2.35. The corresponding
wall-wide changes averaged 0.082 to 0.109 west and 0.020 to 0.035 north. These measurements include the
moving lights and changes in indirect light as probes refresh.

Four 180-frame runs per configuration used Vulkan timestamps on the RTX 4080 Laptop GPU with the north
camera, hybrid reflections, normal fog and bloom, and only the final image read back. Both configurations ran
on the updated binary with the corresponding scene and cooked floor. Across completed samples from frame 2,
the GI ray pass median was 0.219 ms originally and 0.218 ms with the denser grid. The main view median went
from 5.29 to 5.88 ms and its 95th percentile from 9.73 to 21.86 ms. One updated run had a slow first sweep
that did not repeat in the other three. Treat the size of the timing change as uncertain.

### Atrium wall uniformity

The previous setup (Kin `b49bfdbb`, gallery `7f52e50`) left dark patches across the bricks.
Gallery `f62a5af` enables the optional surface filter at 1.8 probe spacings (0.90 m) and extends both
portal lamp radii from 7 to 12 m. Cycles has no corresponding lamp cutoff, so the comparisons reuse
the same references, cameras, masks and frames above. The probe and ray budgets are unchanged.

To separate patchiness from overall brightness, subtract Cycles luma from Kin luma. Within each wall
rectangle, subtract a 117 × 117 box average of that error from a 29 × 29 average, reflecting at the edges.
Report the RMS over both rectangles. This reduces the influence of fine mortar lines and broad gradients.
All measurements below are in display luma levels (0–255). Lower is better for both measures.

| Wall | Frame | Mean absolute error before → after | Patch RMS before → after |
| --- | ---: | ---: | ---: |
| West | 18 | 5.65 → 4.00 | 2.75 → 1.67 |
| West | 180 | 6.06 → 3.44 | 1.60 → 0.75 |
| West | 360 | 4.38 → 3.64 | 2.55 → 0.81 |
| North | 18 | 7.02 → 6.52 | 2.40 → 1.44 |
| North | 180 | 3.59 → 2.71 | 1.89 → 1.15 |
| North | 360 | 3.81 → 3.61 | 1.65 → 1.15 |

At frame 180 the filter alone brought patch RMS to 0.77 west and 1.15 north. Fine detail (RMS of luma
minus its 5 × 5 average) held at 4.12 west and 5.11 north. Extending the lamps alone raised west patch
RMS to 2.41 but reduced the error at (1028, 236) from −8.95 to −1.09. Both changes brought it to −0.73.
Removing column 4 still brightened the patch by 8.18 levels against 5.00 in Cycles. The north patch
at (968, 565) remains 9.96 levels too bright at frame 360.

Over the same 250 transitions, the largest changes in the west and north (364, 565) patches fell from
5.62 to 2.83 and 2.35 to 1.42. Wall-wide changes averaged 0.109 → 0.116 west and 0.035 → 0.024 north.
These include scene motion. The west patch's 95th percentile change rose from 0.09 to 0.57.

Separate runs varied too much to isolate cost. With 12 m lamps, two 420-frame north runs alternated
the filter every ten frames in opposite orders. Vulkan timestamps covered the main view with fog,
bloom and hybrid reflections at 1280 × 720 on the RTX 4080 Laptop GPU. Using the middle six samples
per block after 60 frames, the median paired difference across 34 block pairs was +0.15 ms
(interquartile range +0.11 to +0.28 ms).

### Atrium column occlusion

The baseline is Kin `70e8157c` with gallery `f62a5af`. The update changes only the solid angle used in
probe irradiance weights. Both captures keep the same lamps, surface filter, probe spacing and ray budget.
The cameras, frames, Cycles settings and metrics are as above. The new Cycles frame 360 without column 4
uses the same scene snapshot with the shaft, base and capital removed.

Removing that column isolates its effect on the 44 × 44 pixel west patch at (1028, 236). The numbers
below are increases in luma with the column removed. Disabling probe visibility for both lookup and
feedback changed the original frame 180 result from 8.18 to 8.20, so the visibility tests stayed in place.

| Frame | Cycles | Before | Updated | Excess before → after |
| --- | ---: | ---: | ---: | ---: |
| 180 | 5.00 | 8.18 | 7.34 | 3.19 → 2.35 |
| 360 | 5.50 | 6.81 | 6.42 | 1.31 → 0.92 |

Differences use unrounded values. Over the surrounding 200 × 200 pixels (columns 905–1104, rows 145–344),
mean absolute error in the column's effect fell from 2.16 to 1.62 at frame 180 and from 1.43 to 1.27 at
frame 360. Over the whole west mask the same error fell from 0.90 to 0.74 at frame 180 but rose from 0.84 to 0.91 at
frame 360. The remaining bias extends beyond the column.

| Wall | Frame | Mean absolute error before → after | Patch RMS before → after |
| --- | ---: | ---: | ---: |
| West | 18 | 4.00 → 3.17 | 1.67 → 1.53 |
| West | 180 | 3.44 → 2.73 | 0.75 → 0.72 |
| West | 360 | 3.64 → 4.11 | 0.81 → 0.81 |
| North | 18 | 6.52 → 6.56 | 1.44 → 1.42 |
| North | 180 | 2.71 → 2.42 | 1.15 → 1.14 |
| North | 360 | 3.61 → 3.41 | 1.15 → 1.14 |

At frame 360 the signed west mean rose from +2.49 to +3.43. Across 250 transitions (frames 110–360),
wall-wide changes still averaged 0.116 west and 0.024 north. The peak change at the west spot rose from
2.83 to 3.01 and at (364, 565) on the north wall from 1.42 to 1.45. The two rebuilt Atrium frame 180
captures matched the diagnostic renders byte for byte. The GPU update test also checks an analytic disk
shadow, the complementary emitter, constant lighting and unchanged visibility distances.

### Atrium lighting through a portal crossing

The baseline is Kin `1cb75c44` with gallery `f62a5af`. From frame 180 to 360, the north wall
brightened by 2.82 display luma levels. Holding the orb at its frame 180 position for the whole
run still gave a 2.75 increase. Other animation continued. On the west wall, the orb's 5 m light
cutoff missed much of the approach to the portal. Cycles uses unbounded point lights.

Gallery `ecb0053` extends the orb light to 16 m and sets GI intensity to 0.97. With these settings,
the moving lamp refreshed both portal regions every frame. At a 55-frame sweep, each affected
probe kept at most 0.6⁴ (about 13%) of its irradiance on each visit, even far from the opening.
Kin now keeps the fast response within one spacing and fades the restriction over the lamp reach.
The scene still schedules 65,360 rays per frame. Neither the ray count nor the exposure changed.

These are the same fixed cameras, wall masks and Cycles settings as above. Frames 300 and 360
straddle the crossing at frame 350. Positive signed error means Kin was brighter than Cycles.

| Frame | West signed mean before → after | North signed mean before → after | West mean absolute error before → after | North mean absolute error before → after |
| ---: | ---: | ---: | ---: | ---: |
| 18 | −2.32 → −3.30 | −6.16 → −7.22 | 3.17 → 3.83 | 6.56 → 7.49 |
| 180 | −0.22 → −0.47 | −0.70 → −2.27 | 2.73 → 2.88 | 2.42 → 3.18 |
| 300 | −3.38 → −0.62 | +2.09 → +0.18 | 3.81 → 2.29 | 2.95 → 2.67 |
| 360 | +3.43 → +1.87 | +2.93 → +0.91 | 4.11 → 3.29 | 3.41 → 2.48 |
| 540 | +2.75 → +1.17 | +3.94 → +2.06 | 3.70 → 3.02 | 4.22 → 2.75 |

Across the four samples from frame 180, mean absolute error fell from 3.59 to 2.87 west and
3.25 to 2.77 north. Average patch RMS fell from 0.78 to 0.73 west and 1.15 to 1.14 north.
Startup is darker, and the north wall still brightens as the probes settle.

To separate the shader's effect, we also ran the new gallery settings on the original shader.
The table gives the largest mean absolute change between adjacent frames in each 44 × 44 patch
from frame 110 through 540, including scene motion. The rebuilt game matched both diagnostic
captures at frame 360 byte for byte.

| Patch | Baseline | Gallery changes alone | Gallery and shader |
| --- | ---: | ---: | ---: |
| West (1028, 236) | 3.01 | 3.00 | 2.54 |
| North (364, 565) | 1.74 | 4.38 | 1.73 |

The orb returns to the same position every 458 frames. At frames 180, 638 and 1096 the north
wall's mean luma was 71.15, 76.85 and 76.62 before the changes and 69.58, 75.01 and 74.82 after.
These are Kin readings with the other animation still running. Most of the first lap's drift
remains. Over frames 541–1096 the mean absolute frame change on that wall rose slightly from
0.021 to 0.023, and the peak at the north patch was 1.90 in both runs.

### Atrium bounce convergence

Kin `45ea4cfd` and the update both use gallery `ecb0053`. The two wall cameras, scene settings,
Cycles references and masks are unchanged. Each frame still schedules 817 probes at 80 rays each.
The last probe level can now use a partially sampled cell for bounce feedback once enough visible
weight is available. The first three lighting samples in a grid that takes multiple batches to fill
also give more weight to the later visits. Distance history and the display's coverage are unchanged.
The rebuilt game matched both diagnostic wall captures byte for byte at frame 180.

The north wall measurements below are mean display luma at the same orb position on consecutive
laps. The last column averages the increase across 99 matching frame pairs, 180–278 and 638–736.
Other animation continued throughout.

| Version | Frame 180 | Frame 638 | Frame 1096 | First lap increase | Mean increase over 99 pairs |
| --- | ---: | ---: | ---: | ---: | ---: |
| Baseline | 69.58 | 75.01 | 74.82 | 5.43 | 4.09 |
| Updated feedback alone | 71.00 | 75.09 | 74.82 | 4.08 | 3.14 |
| Updated feedback and history | 71.76 | 75.13 | 74.83 | 3.37 | 2.62 |

The wall brightens sooner. At frame 180 the mean signed error fell from −2.27 to −0.09 levels
north and from −0.47 to −0.08 west. The north wall runs slightly brighter than Cycles later.

| Frame | West mean absolute error before → after | North mean absolute error before → after |
| ---: | ---: | ---: |
| 18 | 3.83 → 2.66 | 7.49 → 5.33 |
| 180 | 2.88 → 2.74 | 3.18 → 2.31 |
| 300 | 2.29 → 2.27 | 2.67 → 2.79 |
| 360 | 3.29 → 3.33 | 2.48 → 2.71 |
| 540 | 3.02 → 3.02 | 2.75 → 2.88 |

At frame 18 patch RMS fell from 1.62 to 1.43 west and 1.43 to 1.41 north. Across the four
later samples it averaged 0.73 west in both runs and 1.14 → 1.15 north. Over frames 110–540
the largest mean absolute frame change fell from 2.54 to 2.51 at the west patch and 1.73 to
1.64 at the north patch. From frame 541 through 1096 the north wall's mean absolute frame
change was 0.023 in both runs.

In the GPU startup test, one half of a floor emits light. At frame 16 of a 50-frame sweep,
changing the ceiling from black to white brightened the other half by 30.2 green channel levels
before and 38.5 after. A separate check used the thin partition in `test_gpu_gi_rooms` with
128 updates per frame. Across eight samples from frame 4 to 64 the dark room's mean over 16
floor patches peaked at 2.40 before and 2.57 after. The nearest patches were 0.4 m from the wall.

### Atrium second visits during startup

The same scene and cameras compare Kin `51700093` with a second visit to probes near meshes.
Of 44,928 probes, 17,064 fall within the initial lookup range of a mesh. That leaves enough
empty slots to revisit all of them during the first sweep. Each render still schedules 817
probes with 80 rays each. The regular rotation starts on the same frame. Both frame 180
captures from the rebuilt game matched the diagnostic run byte for byte.

| North wall mean luma | Frame 55 | Frame 180 | Frame 638 | Frame 1096 | First lap increase | Mean increase over 99 pairs |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Previous | 67.75 | 71.76 | 75.13 | 74.83 | 3.37 | 2.62 |
| Second visits | 71.31 | 72.67 | 75.17 | 74.83 | 2.51 | 2.02 |

Across frames 541–1096 the north wall's mean absolute frame change stayed at 0.023.
The earlier convergence brings out the north wall's positive bias against Cycles sooner.
The table averages the same four frames as above (180, 300, 360 and 540). The spatial
variation in the error changed very little.

| Wall | Frame 180 mean absolute error | Four-frame mean absolute error | Four-frame mean patch RMS |
| --- | ---: | ---: | ---: |
| West | 2.74 → 2.62 | 2.84 → 2.81 | 0.728 → 0.727 |
| North | 2.31 → 2.27 | 2.67 → 2.76 | 1.147 → 1.144 |

Revisiting surfaces can take more GPU time than visiting empty space. On an RTX 4080
Laptop GPU, two alternating runs per version of the north camera gave a median ray
pass of 0.092 → 0.181 ms during frames 21–42, then 0.093 ms in both versions during
frames 43–55. These are Vulkan timestamps with per-frame image readback disabled.

In the split-floor test the receiving side rose from 40.8 to 63.7 green levels between
frames 16 and 32 with a white ceiling. It stayed below 3 with a black ceiling. A second
test raised the entire room after two frames. Reassigning empty slots unconditionally
left the floor black at frame 32 after a 3.2 m move. Restoring slots within lookup range
of the moved meshes recovered the previous 101.2 levels. All 33 sampled means matched
the previous schedule across raises of 2.8, 3.2 and 3.4 m.

### Atrium spatial errors on the north and west walls

Kin `c421eefb` and gallery `ecb0053` use the same two views, masks and Cycles settings
as above. The table gives Kin minus Cycles in display luma, averaged in 44 × 44 pixel
patches centred at the indicated coordinates. A positive value means Kin is brighter.
These differences include material shading and indirect lighting as well as direct shadows.
The positions sample extremes of the four-frame mean within the wall masks.

| Patch | 180 | 300 | 360 | 540 |
| --- | ---: | ---: | ---: | ---: |
| North, lower left (209, 524) | +7.31 | +8.69 | +7.89 | +7.37 |
| North, lower right (968, 565) | +4.95 | +6.11 | +6.88 | +5.57 |
| West, upper left (95, 208) | −5.36 | −8.33 | −3.06 | −4.16 |
| West, right of portal (765, 436) | +8.60 | +1.72 | +5.19 | +10.12 |

**North.** The broad asymmetry is present in Cycles. At frame 180 the left and right
rectangles averaged 55.23 and 88.32 in Cycles, 56.49 and 88.69 in Kin. The lower-left
patch is behind `column1` at x = −4.5, z = −8.4 m. Changing just its shaft, base and
capital in both renderers gave the following results at frame 180.

| Column | Kin | Cycles | Signed error |
| --- | ---: | ---: | ---: |
| Removed | 53.05 | 53.07 | −0.02 |
| Black, metallic 1, roughness 1 | 43.74 | 38.99 | +4.76 |
| Original materials | 52.10 | 44.79 | +7.31 |

Inserting the black column darkens the patch less in Kin. Restoring the original
materials also brightens it more. This separates two observable effects in the final
image. It does not isolate a particular probe or give a linear radiance decomposition.
Removing the original column brightens Kin by 0.95 levels versus 8.28 in Cycles.
Disabling the surface filter raises Kin's response to 2.32 but increases north patch
RMS from 1.14 to 1.68 and west patch RMS from 0.68 to 2.12. With the filter enabled,
raising rays per probe from 80 to 256 keeps the north error at +7.41. Replacing the
terracotta walls in both renderers with solid sRGB (178, 98, 63), roughness 0.8,
still leaves +6.42. The probe and voxel measurements below follow up on this patch.

**West.** Kin transports light through portals. The Cycles snapshot uses a holdout
at the visible opening. At frame 180, removing both links in Kin and the holdout in
Cycles, keeping trim and lamps, changes the portal-edge error from +8.60 to +2.33.
The upper-left error goes from −5.36 to −7.25. Neither patch is inside the opening.

In separate Kin runs with the links present, disabling portal sunlight in voxel
lighting changed the portal-edge patch by −4.16, omitting linked lamp images from
GI by −1.95 and stopping probe rays from crossing by +0.01. The other paths stayed
enabled in each run. These controls use the voxel backend. Linked portals do not
support native GI. Keep the closed pair as a control when judging the wall near the
opening. The open comparison alone cannot establish that the transported light is wrong.

### Sunlight leaking onto the north column

The baseline is Kin `07506ace` with gallery `ecb0053`. At frame 180 the centre of
the lower-left patch is near (−4.61, 1.24, −10) m. All eight probes saw the wall
with full weight in the visibility test. Bypassing the test at resolve changed
the patch by +0.02 levels. A diagnostic that returned one for hits on the column
assembly and zero elsewhere gave a 29.1% share of the reconstructed irradiance
before surface filtering. Tracing 131,072 cosine-weighted directions from the
wall against the exported triangles gave 28.5%. This comparison measures angular
coverage. It gives no information about how bright those directions should be.

On the side of `column1` facing the wall, the GI sun map sampled a voxel out
along the normal. This moved the samples beyond the shadow of `column0`.
In world voxel coordinates x = −38 to −37, y = 12 to 18, z = −71, rays from
all 14 projected centres toward the sun hit `column0` in the exported meshes.
Sampling around the triangle plane with a small normal bias reduced the mean
outgoing linear luminance of those voxels from 0.707 to 0.048. The probe budget,
visibility test, surface filter and materials stayed the same.

| North patch (209, 524), frame 180 | Before | Updated | Cycles |
| --- | ---: | ---: | ---: |
| Original column | 52.10 | 48.10 | 44.79 |
| Black column | 43.74 | 43.27 | 38.99 |
| Removed column | 53.05 | 52.55 | 53.07 |

Over frames 180, 300, 360 and 540 the mean signed error here fell from +7.81 to
+3.73. The lower-right patch at (968, 565) changed from +5.88 to +5.97.
The black column still darkens the lower-left patch by only 9.28 levels at
frame 180 versus 14.08 in Cycles. The sunlight fix explains part of the excess
light reflected by the original column. It leaves the missing contrast with
the black column unresolved. With the fix in place, turning off the surface
filter increases the black column's effect to 11.09. Most of the change comes
from brightening the patch with the column removed (52.55 → 54.33). The black
patch changes only from 43.27 to 43.23. North patch RMS rises from 1.13 to
1.63 at that frame, so the filter remains enabled.

| Wall | Four-frame mean absolute error | Four-frame patch RMS | Frame 18 mean absolute error |
| --- | ---: | ---: | ---: |
| North | 2.758 → 2.275 | 1.144 → 1.127 | 5.331 → 5.810 |
| West | 2.813 → 2.814 | 0.727 → 0.725 | 2.659 → 2.700 |

Both walls were darker than Cycles during the initial fill and darkened further
at frame 18. Across transitions ending at frames 111–540, mean absolute
frame-to-frame changes over the wall masks held at 0.023 north and 0.134 west.
These measurements include the orb's motion.

### Preserving contrast where the surface filter meets an edge

Kin `385f577c` and gallery `ecb0053` are the baseline. The wall masks, cameras,
Cycles references, 1.8-spacing radius and probe budget are unchanged. Where a
column hides part of the wall, the depth test correctly rejects samples on the
column. The remaining samples can be concentrated on the brighter side of the
receiver. The updated filter measures this imbalance and adjusts the weights
of both irradiance and directional lighting in one pass.

An unconstrained plane fit brought the north lower-left error down to +1.51
at frame 180 but increased west patch RMS from 0.685 to 0.744. Requiring
opposite samples in pairs raised it to 0.787. The chosen correction retains
at least a third of each accepted weight and gives the outer ring more weight
to preserve smoothing. In the GPU test, clipping a colour ramp at one edge
shifted the original average by 1.5 half-resolution texels. The updated
average shifted by 0.67 texels.

| North patch (209, 524), frame 180 | Before | Updated | Cycles |
| --- | ---: | ---: | ---: |
| Original column | 48.10 | 47.15 | 44.79 |
| Black column | 43.27 | 42.33 | 38.99 |
| Removed column | 52.55 | 52.29 | 53.07 |

The original column now darkens the patch by 5.15 levels versus 8.28 in
Cycles. The black column darkens it by 9.96 versus 14.08. Across the whole
left rectangle, mean absolute error in the black column's effect fell from
1.51 to 1.41. The same metric for the original column went from 2.13 to 2.12.
Differences use unrounded values.

| Wall, frames 180, 300, 360 and 540 | Mean absolute error | Patch RMS | Mean absolute change per frame, 111–540 |
| --- | ---: | ---: | ---: |
| North | 2.275 → 2.243 | 1.127 → 1.111 | 0.023 → 0.023 |
| West | 2.814 → 2.785 | 0.725 → 0.729 | 0.134 → 0.133 |

Mean signed error on the north wall went from +3.73 to +2.85 at (209, 524)
and +5.97 to +5.39 at (968, 565), but rose from +4.66 to +5.29 at (234, 172).
On the west wall it went from −5.46 to −5.15 at (95, 208) and +6.33 to +6.51
at the portal edge (765, 436). At frame 18 during the initial fill, north
mean absolute error rose from 5.810 to 5.872 and west fell from 2.700 to 2.675.

### Limiting the probe offset near a wall

The baseline is Kin `6c7e9438` with gallery `ecb0053`. At the north patch
(209, 524), the closest four probes are 20 cm from the wall. Their relocation
and the lookup bias together imply a receiver about 34 cm behind them in the
four irradiance directions used by the wall. That shrinks the apparent size
of the nearby column and gives distant light too much weight.

At frame 180, a diagnostic traced 32,768 directions from each of the eight
probes and from a point 7 cm in front of the wall at (−4.61, 1.244, −9.93).
The original, black and removed column captures each matched the corresponding
uninstrumented image byte for byte. With the black column, the interpolated
probe estimate gave 0.1528 linear luma for irradiance divided by π, versus
0.1427 at the wall sample. The excess came from sky (0.0048), floor (0.0015)
and other surfaces (0.0038). Both estimates use the same voxel lighting.
The Cycles comparison below also includes material and shading differences.

The updated gather uses the opposite distance texel to limit the offset for
nearby hits. Applying the limit at all distances, even with one voxel of
allowance, raised west mean absolute error from 2.570 to 2.696 at frame 180.
Fading it out over the visibility range gave 2.580. The GPU disk test places
a plane 0.2 units behind the probe with the disk one spacing in front and
checks the analytic shadow, complementary emitter and constant field.

| North patch (209, 524), frame 180 | Before | Updated | Cycles |
| --- | ---: | ---: | ---: |
| Original column | 47.15 | 46.56 | 44.79 |
| Black column | 42.33 | 41.70 | 38.99 |
| Removed column | 52.29 | 52.01 | 53.07 |

The original column darkens the patch by 5.44 levels versus 8.28 in Cycles.
The black column darkens it by 10.30 versus 14.08. Across the left rectangle,
mean absolute error in the original column's effect fell from 2.12 to 2.06,
and in the black column's effect from 1.41 to 1.27. Differences use unrounded
values. Both versions use 65,360 rays per frame and the same surface filter.

| Wall, frames 180, 300, 360 and 540 | Mean absolute error | Patch RMS | Mean absolute change per frame, 111–540 |
| --- | ---: | ---: | ---: |
| North | 2.243 → 2.179 | 1.111 → 1.106 | 0.023 → 0.022 |
| West | 2.785 → 2.783 | 0.729 → 0.730 | 0.133 → 0.133 |

North mean signed error fell from +2.85 to +2.29 at (209, 524), +5.39 to
+5.27 at (968, 565) and +5.29 to +4.91 at (234, 172). West portal edge
error stayed at +6.51. At frame 18 during the initial fill, mean absolute
error rose from 5.872 to 6.050 north and from 2.675 to 2.688 west.

### Separating probe interpolation, ray sampling and history

Kin `472111ed` and gallery `ecb0053` are the baseline. At frame 180 all
eight probes saw the north receiver near (209, 524). The layer 20 cm from the
wall had 64% of the normalized weight. Removing the column increased that
layer's estimate by 0.0343 in linear luma, versus 0.0485 for the layer 50 cm
from the wall. The blend gave 0.0394.

The following comparisons change only the display lookup. The first two
controls select a layer by shifting the interpolation point along the normal
by zero or one spacing, keeping the visibility query unchanged. Shadow depth
is the increase in display luma when the column is removed from the scene.
The Cycles references give 8.28 for the original column and 14.08 for black.

| Frame 180 | Original shadow | Black shadow | North MAE | West MAE |
| --- | ---: | ---: | ---: | ---: |
| Usual blend | 5.44 | 10.30 | 2.21 | 2.58 |
| Near layer | 4.61 | 8.73 | 2.79 | 2.47 |
| Far layer | 7.08 | 13.42 | 2.54 | 3.09 |
| Nearest along the wall, usual depth blend | 5.48 | 10.28 | 2.27 | 2.66 |
| Usual blend without the surface filter | 6.98 | 11.52 | 2.58 | 3.77 |

Using nominal positions for the facing term improved north MAE to 2.09
at frame 180. Across frames 180, 300, 360 and 540 it went from 2.179 to
2.180 north and 2.783 to 2.834 west. Interpolating square roots of RGB
gave 2.171 north and 2.762 west, but raised frame 18 MAE from 6.050 to
6.245 north and 2.688 to 2.790 west. The production blend stays unchanged.

To isolate the probe estimate, a diagnostic sampled a 12 × 16 grid of tile
centres in each of the four wall rectangles. At each point it traced 4,096
Fibonacci directions starting 7 cm off the wall and integrated the incoming
light against the wall normal. This reference uses Kin's frame 180 voxel
lighting. It measures the error before the surface filter and material
shading. It cannot measure errors shared by the probes and the voxel field.

All three estimates use the same eight-probe weights. The replay retraces
each visit's 80 directions against frame 180, retaining the original visit
order, age weights and history limits near portals. Running this calculation
with the recorded ray answers instead reproduced the stored estimate within
0.0004 MAE in every rectangle. The dense estimate uses 4,096 fresh directions
per probe and the same directional irradiance tiles and offset correction.
The diagnostic captures matched the normal renders byte for byte.

| Frame 180, mean absolute linear luma error in irradiance / π | North left | North right | West left | West right |
| --- | ---: | ---: | ---: | ---: |
| Stored probe lighting | 0.01307 | 0.02843 | 0.01733 | 0.02086 |
| Original directions retraced at frame 180 | 0.01228 | 0.02234 | 0.01747 | 0.02139 |
| Dense probe lighting | 0.00783 | 0.01577 | 0.00456 | 0.00568 |

Refreshing the same directions scarcely helped west. Dense sampling reduced
error relative to the stored estimate by 73% west and 43% north. Rotating
the dense direction set changed the two wall averages from 0.00512 to
0.00516 west and 0.01180 to 0.01209 north. Individual wall traces differed
by about 0.0049 on average. The north right rectangle retained the largest
discrepancy with dense sampling. The remaining error includes directional
discretization and receiver offsets as well as spatial interpolation.

### Atrium probe directions and moving lamp history

The baseline is Kin `cf2cf41b` with gallery `ecb0053`. Both versions update
817 probes with 80 lighting rays each, or 65,360 rays per frame. The grid,
revisit schedule, visibility history and surface filter are unchanged.
Previously all probes in the batch traced parallel sets of directions.
The updated gather staggers the starting azimuth by stored probe index.
The voxel tracer, native ray queries and the irradiance and distance
updates use the same direction calculation.

A moving portal lamp can shorten lighting history every frame. For long
beams the new fade distance is the geometric mean of two probe spacings
and lamp reach, measured beyond the first spacing. An inverse-distance
limit left too much old light in the shutter test. The closed panel still
read 33 green levels after 24 frames, above the limit of 20. With the new
fade it read 14, from 179 open, and returned to 179 after reopening.

| Wall, frames 180, 300, 360 and 540 | Mean absolute error vs Cycles | Patch RMS | Mean absolute change per frame, 111–540 |
| --- | ---: | ---: | ---: |
| North | 2.179 → 2.091 | 1.106 → 1.113 | 0.022 → 0.020 |
| West | 2.783 → 2.391 | 0.730 → 0.637 | 0.133 → 0.093 |

These are display luma levels. The last column includes real lighting
changes. At frame 18 during the initial fill, mean absolute error fell
from 6.050 to 4.515 north and rose from 2.688 to 3.340 west.
On the north wall the four-frame signed error fell from +4.91 to +3.59
at (234, 172) but rose from +2.29 to +2.59 behind the column at (209, 524).
On the west wall it went from −5.14 to −4.85 at (95, 208) and from
+6.51 to +6.86 at the portal edge (765, 436).

Removing the left column at frame 180 brightened (209, 524) by 6.31
levels, up from 5.44 towards 8.28 in Cycles. The column shadow gained
contrast even as the patch itself became too bright. Across the north
left rectangle, mean absolute error in the column's effect fell from
2.06 to 1.93, and from 1.27 to 1.07 with a black column.

Between frames 300 and 360 the mean absolute error in the change in
display luma rose from 1.051 to 1.072 north and from 2.790 to 3.071 west.
Cycles masks the portal, so the west comparison includes different
light paths near the opening.

At frame 180 the 4,096-ray diagnostic above gave mean absolute errors of
0.02075 → 0.01782 north and 0.01909 → 0.01186 west in linear luma of
irradiance / π. Each version was compared with traces through its own
voxel lighting, including transport through the portals.
To check dependence on the rotation, four runs added 0, 1, 2 or 3 to
the batch rotation seed. Against a single fixed reference (the original
voxel field at frame 180), mean absolute error across these runs fell
from 0.02139 to 0.02020 north and from 0.02050 to 0.01269 west. West
signed bias went from +0.00272 to −0.00519, so the smoother result was
also a little darker.

For the crossing, each of the four runs had its own dense traces at
frames 300 and 360. Subtracting the frames at each receiver before
measuring absolute error gave 0.01066 → 0.01033 north and 0.02257 →
0.01074 west. The west wall's mean response still needs work. Before,
its mean change was −0.00427 against a dense −0.00499. After, it was
+0.00043 against −0.00469. Local fluctuations shrank, but the probes
missed most of the net darkening over those 60 frames. A full grid
rotation takes 55 frames.

### Atrium lamp history

Compared with Kin `a75f492f` and the same gallery scene (`ecb0053`),
voxel probes in linked rooms now retain a separate estimate for point
and spot lamps. A beam change can reduce the history of the affected
lamp channels while keeping sunlight, sky, fill and emission at their
ordinary weights. A voxel face records each channel's lamp share in
steps of 1/15. Only this attribution is quantized. The combined radiance
keeps its original precision.

The shutter test exposed why this also matters after the first bounce.
With just direct lamp lighting separated at each voxel, old light in
later bounces kept the panel at 34 green levels after 24 frames closed.
Passing the lamp estimate through each bounce reduced that to 7, from
179 open. The panel returned to 180 after 24 frames open again. The
previous combined estimate measured 179, 14 and 179 respectively.

The Atrium used the same 817 probes per frame and 80 lighting rays per
probe. The second tile for 44,928 probes and the additional ray answers
cost 22.93 MiB per view. Feeding light back into voxels requires one
extra irradiance sample per contributing probe, with the same visibility
and interpolation weights.

Using the same four rotation seeds, 768 receivers and 4,096-ray
references as above, the mean absolute error in the change from frame
300 to 360 went from 0.01074 to 0.01048 west and stayed at 0.01033
north. The west error fell in all four runs. In linear luma of
irradiance / π, the west lamp tile dimmed by 0.00035 while the rest
brightened by 0.00053. This still gives a small net increase of
0.00018 against a dense decrease of 0.00475. The two sides of the
opening both missed this darkening. The grid still takes 55 frames
to revisit all probes.

| Wall vs Cycles | Mean absolute error | Patch RMS | Mean absolute error in the change from 300 to 360 |
| --- | ---: | ---: | ---: |
| North | 2.091 → 2.091 | 1.113 → 1.113 | 1.072 → 1.071 |
| West | 2.391 → 2.364 | 0.637 → 0.632 | 3.071 → 3.007 |

These are display luma levels. The first two columns average frames
180, 300, 360 and 540. The signed error at the west portal edge
(765, 436) went from +6.86 to +6.71. Cycles masks the opening, so
this comparison also measures different light paths. The dark patch
at (95, 208) barely changed, from −4.85 to −4.84. Separating lamp
history helps the shutter respond but does little for the persistent
wall patches.

### Atrium probe layers and the north wall ledge

With Kin `ec198a91` and gallery `ecb0053`, replaying the eight probe
contributions at all 768 wall samples reproduced the previous lookup
within 0.000001 at frames 180, 300 and 360. Visibility was 1 for every
contributing probe. At frame 180 the two layers typically sat 20 and
50 cm from the wall. On the north right panel their mean signed errors
against the 4,096 wall rays were −0.0300 and +0.0186 in linear luma of
irradiance / π. The near layer carried 65% of the weight on average.

The four ray rotations above give a way to distinguish sampling variation
from a persistent spatial error. At each point and frame, subtract the
four-run mean error from each run's error. Summing the squared deviations
and dividing by the original sum of squared errors gives 54% on the north
left, 27% on the north right, 60% on the west left and 64% on the west
right. These fractions describe the four runs only.

The largest change with height was near the terrazzo ledge on the north
right. Its top is 50 cm above the floor and it projects 22.5 cm from the
wall. At frame 180, tracing the same 4,096 directions at four distances
from the wall gave the following means across the 12 horizontal samples.

| Height above floor | 7 cm | 13.5 cm | 20 cm | 50 cm | Stored blend |
| --- | ---: | ---: | ---: | ---: | ---: |
| 70.7 cm | 0.4285 | 0.4586 | 0.5048 | 0.5335 | 0.4764 |
| 85.0 cm | 0.4827 | 0.5039 | 0.5186 | 0.5439 | 0.4768 |
| 100.0 cm | 0.5009 | 0.5178 | 0.5238 | 0.5509 | 0.4763 |

At 70.7 cm, hits within 50 cm carried 15.85% of the valid cosine weight
at the 7 cm origin, but only 2.75% at 20 cm. Removing just `band_north`
increased the 7 cm result by 0.0572 and changed the 20 cm result by
−0.0002. The stored blend fell by 0.0097. The probes miss the steep
change in light close to the ledge. By 1.29 m the blend and the 7 cm
sample agreed on the effect of removal within 0.001.

The same removal in Cycles confirmed a local shadow deficit. In the
bottom 28 rows of the right mask (x = 885–1094, y = 560–587), removing
the ledge brightened Kin by 1.49 display levels and Cycles by 6.01.
The signed error fell from +5.94 to +1.42. In the corresponding left
strip *both* images darkened, by 1.36 and 0.54 respectively. A uniform
darkening near the floor would miss this difference in reflected light.

Two resolve shader trials kept visibility, coverage and the ray budget
unchanged. One replaced each trilinear share `s` by `s / (1 + 6s)`.
The other took square roots of only the two interpolation factors along
the wall. Raw MAE uses the three frames above and the 7 cm reference.
Display MAE and patch RMS use Cycles and include frame 540 as before.

| Lookup | Raw MAE north / west | Display MAE north / west | Patch RMS north / west |
| --- | ---: | ---: | ---: |
| Current | 0.01688 / 0.01183 | 2.091 / 2.364 | 1.113 / 0.632 |
| Reduced large shares | 0.01426 / 0.01054 | 2.138 / 2.357 | 1.108 / 0.634 |
| Square roots along wall | 0.01604 / 0.01058 | 2.090 / 2.351 | 1.107 / 0.631 |

Reducing large shares increased the north error at (968, 565) from
+5.52 to +6.01. The second trial barely changed that patch (+5.54) or
the original column shadow at (209, 524) at frame 180 (6.31 → 6.30,
versus 8.28 in Cycles). The production weights remain unchanged.

### Atrium short-range light at ledges

The baseline is Kin `7d16d49c` with gallery `ecb0053`. The two north
panels provide a useful control. The terrazzo ledge blocks light on
the right and reflects some onto the shaded left panel. The table shows
the change in display luma when removing just the ledge at frame 180.
Each strip covers the bottom 28 rows of its original wall mask.

| Area | Before | Updated | Cycles |
| --- | ---: | ---: | ---: |
| North right strip | +1.49 | +5.21 | +6.01 |
| North left strip | −1.36 | −0.43 | −0.54 |
| North patch (968, 565) | +0.14 | +2.43 | +2.08 |

The first trial gathered all nearby facing voxels. It darkened some
continuous surfaces twice and increased west patch RMS from 0.651 to
0.679 at frame 180. The [surface filter](rendering_3d.md#global-illumination)
now checks where a face ends, estimates the light that it replaces from
the probe's directional fit and limits the adjustment to strong contrasts.
This keeps the left strip's mean signed error near zero at frame 180
(+0.90 → −0.02), though its mean absolute error rose from 1.83 to 1.86.

| Wall | Mean absolute error | Patch RMS | MAE in the change from frame 300 to 360 | Mean absolute frame change |
| --- | ---: | ---: | ---: | ---: |
| North | 2.091 → 1.965 | 1.113 → 0.901 | 1.071 → 1.067 | 0.020 → 0.020 |
| West | 2.364 → 2.364 | 0.632 → 0.632 | 3.007 → 3.007 | 0.093 → 0.093 |

The first two columns average frames 180, 300, 360 and 540 against Cycles.
The last covers transitions ending at frames 111–540, including the moving
light. Mean absolute error in the north right strip fell from 7.02 to 3.73
and in the left strip from 2.34 to 2.25. The north patch at (209, 524)
and the dark west patch at (95, 208) remain at +2.59 and −4.84 respectively.
The rebuilt game's frame 180 captures matched the diagnostic renders
byte for byte on both walls.

The probe budget stayed at 65,360 rays per frame. In two runs per version
at 1280 × 720 on an RTX 4080 Laptop GPU, the median GPU time for the
half-resolution surface pass went from 0.183–0.185 ms to 0.372–0.399 ms.
Vulkan timestamps bracketed the surface pass only, with 35 samples per
run after warm-up. GPU clocks varied under load, so these numbers give
an approximate cost.

### Atrium west wall after surface filtering

Kin `62f227f4` and gallery `ecb0053` use the same 65,360 rays per frame.
The [probe layer comparison](#atrium-probe-layers-and-the-north-wall-ledge)
found that changing the ray rotation accounted for 60–64% of squared
error on the west wall. That comparison used linear irradiance at sparse
receivers and dense voxel traces. How much variation reaches the screen?

Replay frames 180, 300 and 360 with batch rotation offsets 0, 1, 2 and 3.
Subtract the matching Cycles image in display luma. Within each wall
rectangle, subtract the 117 × 117 box average of this error from the
29 × 29 average. At each pixel and frame, split the result into its
four-run mean and the deviation of each run from that mean. Pool the
squares over both rectangles and all three frames before taking roots.
The last column gives the deviations' share of the total squared patch
error. These are measurements of four runs, including their common bias.

| West wall, display luma | Patch RMS | RMS of the four-run mean | RMS between runs | Share |
| --- | ---: | ---: | ---: | ---: |
| Surface filter off | 1.390 | 0.837 | 1.110 | 63.7% |
| Surface filter on | 0.629 | 0.606 | 0.170 | 7.3% |

Each pair uses the same Cycles reference. Only the Kin surface filter
radius changes, from zero to 1.8 probe spacings.
Filtering reduced the RMS variation across rotations by 85%. Averaging
all four filtered results only reduced patch RMS by another 0.023 levels
relative to the pooled single runs. For the light change from frame 300
to 360, the variation accounted for 19.3% of squared error with filtering
off and 5.2% with it on, using the full difference images in both masks.

At frame 180 the upper-left patch (95, 208) averaged −5.74 levels with
a spread of 0.23 across rotations. With filtering off the mean was −6.64
and the spread was 1.79. All twelve filtered measurements of this patch
were negative, from −6.08 to −3.22. The portal-edge patch (765, 436)
was brighter than Cycles in all twelve, from +3.40 to +8.76.

Two same-budget shader trials changed the direction sets in both the
trace and the update. The first hashed the probe index before choosing
the azimuth. The second cycled the axes of the staggered directions by
index modulo three. This screening run used the default rotation offset
and included frame 540 in the four-frame averages.

| West wall | Mean absolute error | Patch RMS | MAE in the change from frame 300 to 360 |
| --- | ---: | ---: | ---: |
| Current | 2.364 | 0.632 | 3.007 |
| Hashed azimuth | 2.429 | 0.641 | 2.911 |
| Cycled axes | 2.368 | 0.635 | 2.950 |

Both alternatives reduced the error in the light change slightly. Both
increased the four-frame patch error, so the production directions stay
unchanged.

For the upper-left patch, edit both scenes at frame 180 and keep the
default rotation. These are averages in the same 44 × 44 pixel square
with filtering on. Differences use the unrounded values.

| West patch (95, 208) | Kin | Cycles | Kin − Cycles |
| --- | ---: | ---: | ---: |
| Original | 62.35 | 68.22 | −5.87 |
| Remove `column5` | 66.61 | 72.01 | −5.40 |
| Black `column5` | 55.44 | 58.70 | −3.26 |
| Remove columns 1, 2, 4 and 5 | 66.28 | 71.75 | −5.47 |
| Solid terracotta | 57.67 | 62.88 | −5.21 |
| Point lights off | 58.50 | 64.46 | −5.96 |
| Portals closed | 61.58 | 68.24 | −6.66 |
| Sun off | 49.47 | 53.12 | −3.65 |
| Sky lighting off | 23.97 | 27.92 | −3.96 |

The shaft, base and capital of `column5` stand at x = −9.6, z = 6.5 m.
Inserting the black assembly (metallic 1, roughness 1) darkens the patch
by 11.17 levels in Kin and 13.31 in Cycles. Restoring the materials
brightens it by 6.91 and 9.52. These differences largely cancel in the
net shadow of the original column (4.25 versus 3.78). Removing the
column still leaves most of the dark patch. Closing the portals reduces
the portal-edge error from +6.57 to +2.64 but increases the upper-left
deficit. Cycles masks the opening in the linked scene.

To measure the unevenness independently of a uniform brightness shift,
subtract the mean signed error of the surrounding panel from each patch's
signed error. Use the full left rectangle for (95, 208) and the full
right rectangle for (765, 436). The sun control sets the directional
light's colour to zero and keeps the sky. The sky control sets the
environment intensity to zero and keeps the sun.

| Frame 180 | Left mean error | Upper left relative to panel | Right mean error | Portal edge relative to panel |
| --- | ---: | ---: | ---: | ---: |
| Original | −1.53 | −4.34 | −0.04 | +6.61 |
| Sun off | −3.59 | −0.06 | −2.50 | +0.28 |
| Sky lighting off | −0.11 | −3.85 | −0.01 | +7.26 |

With the sun off both patches have nearly the right contrast relative
to their panels, even though both panels are too dark. Turning off sky
lighting brings both panel means close to Cycles but leaves the local
contrast errors. That points to the distribution of sunlight, including
its bounces and paths through portals, as the next place to investigate.
The controls measure changes in the final image after tone mapping.
They cannot separate the energy of individual light paths.

### Atrium sunlight through the west portal

The original Cycles snapshot masks the opening. To isolate the sunlight
that it omits, use the same snapshot with a shadow-ray control. Atrium's
portals face each other and the exit has a clear view of the sun. For
the west wall and its three trim pieces, make the material transparent
only to shadow rays in the solar disc whose line crosses x = −11.45 m
at 0 < y < 3.2 and 1 < z < 3 m. The control uses a 0.415° angular
tolerance for the 0.4° radius. Camera rays still see the holdout. This
approximates one solar path for this scene. Cycles still lacks the linked
lamps and secondary rays that Kin transports.

At frame 180 the portal-edge error at (765, 436) falls from +6.57 to
+1.53 display levels by changing the reference alone. The table shows
the increase in brightness when each path is enabled on Kin `48f76bf1`
and gallery `ecb0053`. Each pair uses the same scene on both sides of
the toggle. The floor and column runs include portal sunlight. In Cycles,
light linking excludes the indicated objects from the sun. In Kin, omit
their direct sunlight when computing outgoing voxel radiance.

| Sunlight path | Upper left, Kin | Upper left, Cycles | Portal edge, Kin | Portal edge, Cycles |
| --- | ---: | ---: | ---: | ---: |
| Through the opening | 0.88 | 1.00 | 3.94 | 5.04 |
| Onto the floor, all solar paths | 4.02 | 4.28 | 6.74 | 7.20 |
| Onto the brass capital of `column5` | 3.65 | 5.89 | 0.04 | 0.01 |

Omitting just the portal beam on the floor gave the same two patch
changes in Kin as disabling it everywhere, within 0.01 levels. The
capital alone accounted for the column's response at (95, 208). Changing
only its Cycles shader to diffuse with the same base colour and normal
reduced the response from 5.89 to 4.39. Kin at that revision treated
metal reflections as diffuse in voxel lighting. The effects include later bounces
and tone mapping, so the rows overlap and do not add linearly.

The portal test used to start a voxel away from its centre along the
normal. On the floor this raised the ray origin by 18.75 cm. The new
test starts on the triangle plane, keeping the shadow map's own bias.
At z = 2.0625 m the projected beam ends at x = −6.632 m. It now reaches
the floor samples at x = −6.8125 and −6.6875 m. Across 41 × 16 centres
spaced 12.5 cm apart from (−11.3125, 0, 1.0625) m, the old test missed
30 lit samples and added one outside the beam. The updated test agreed
with the geometric crossing at all 656 centres. In the planar GPU test,
bounced light from a narrow strip just inside the beam rose from 3 to
35 red levels. The strip just outside went from 0 to 1.

| Wall and reference | Frames | Mean absolute error | Patch RMS |
| --- | --- | ---: | ---: |
| West, solar beam | 180 | 3.227 → 3.158 | 0.655 → 0.654 |
| West, solar beam | 360 | 1.998 → 2.019 | 0.627 → 0.626 |
| West, original mask | 180, 300, 360, 540 | 2.364 → 2.381 | 0.632 → 0.632 |
| North, original snapshot | 180, 300, 360, 540 | 1.965 → 1.965 | 0.901 → 0.901 |

The correction restores the beam footprint. Its effect on the wall is
small and varies with the moving lamp. Against the original mask the
west error in the change between frames 300 and 360 rose from 3.007 to
3.021 levels. Only frames 180 and 360 have the solar beam control.
At frame 180 the upper-left error against that control went from −6.88
to −6.86 and the portal-edge error from +1.53 to +1.54. The directional
reflection from the brass was still missing at that revision.

### Atrium brass and directional sunlight

Compare Kin `900e5f05` with the directional voxel bounce on gallery
`ecb0053`. Repeat the west portal control above, toggling only direct
sunlight on the brass capital of `column5` in each renderer. At frame
180 its contribution to the 44 × 44 patch at (95, 208) went from 3.64
to 5.61 display levels. Cycles gave 5.89. Across the left panel the
mean absolute error in this contribution fell from 0.559 to 0.316
and its patch RMS from 0.278 to 0.136.

For a probe ray leaving the hit toward the probe, let `d` be the dot
product of that outgoing direction with the reflected sun direction.
Kin uses `(1 + d)^8` divided by its mean over the projected unit disk.
The denominator in `kin_gi_radiance.inc.glsl` integrates that polynomial
with the decoded reflection axis. With only this capital redirected at
full strength, powers 4, 6, 8 and 12 gave 4.90, 5.37, 5.71 and 6.18
levels at the patch. Powers 8 and 12 both gave 0.31 mean absolute
error on the left panel. The broader of the two limits peak radiance.
The renderer uses the material fraction on all eligible
metals. The following errors include all lighting.

| Wall and reference | Frames | Mean absolute error | Patch RMS |
| --- | --- | ---: | ---: |
| West, solar beam | 180 | 3.158 → 3.320 | 0.654 → 0.593 |
| West, solar beam | 360 | 2.019 → 1.947 | 0.626 → 0.587 |
| West, original mask | 180, 300, 360, 540 | 2.381 → 2.160 | 0.632 → 0.586 |
| North, original snapshot | 180, 300, 360, 540 | 1.965 → 2.019 | 0.901 → 0.869 |

Both panels of the west wall still average darker than the solar
control at frame 180. The upper-left patch improved from −6.86 to
−5.34 at 180 and from −5.44 to −3.87 at 360. On the north wall the
right panel grew brighter, increasing the overall error despite the
reduction in patch contrast. Using powers 4 and 6 across the scene
gave north errors of 1.995 and 2.007 with patch RMS 0.880 and 0.873.

Against the original snapshots the error in the change from frame
300 to 360 fell from 3.021 to 2.961 on the west wall and from 1.066
to 1.056 on the north wall. Across frames 111–540, mean absolute
frame steps stayed at 0.093 west and went from 0.020 to 0.021 north.
The largest step in the tracked 44 × 44 patches rose from 1.14 to
1.87 at (1028, 236) west and 0.62 to 0.86 at (364, 565) north.
These include motion of the lamp. The comparison does not isolate
temporal noise.

On the RTX 4080 Laptop GPU at 1280 × 720, alternate two 300-frame
west runs per build in A/B/B/A order. Use the same timestamp range
121–290 for all runs, with 817 probes × 80 rays per update. Median
probe trace time was 0.1505 → 0.1513 ms over 340 samples per build.
The inclusive view took 2.89 → 2.78 ms, within the variation between
runs. Both builds briefly fell back from hybrid reflections to SSR
before frame 18 in the timed runs. The quality runs used per-frame
readback and stayed in hybrid mode. The directional calculation
reuses the existing draws and textures.

### Tracing Atrium wall light back to probes

Kin `1cd67c5b`, gallery `ecb0053`. Use the same two 1280 × 720
views, wall rectangles and Cycles snapshots as above. Track the
incoming light at each half-resolution receiver before the wall
material, direct lighting, reflections and tone mapping. Keep the
display error separate. A large share of incoming light alone tells
us little about which path is inaccurate.

The diagnostic capture used these steps in a local build.

1. Label each voxel with its owning instance at voxelization. Match
   the static instances by their transforms. A draw's local copy
   index can change when a block is rebuilt. Save the direct sun,
   portal sun, local and portal lamp terms for each face on its own
   lighting update. Include the directional adjustment at the ray hit.
2. Record the actual 80 rays of each contributing probe update, from
   startup through frame 360. Save the first hit or sky direction,
   portal crossing, radiance, lamp answer and the angular weights
   after the near-hit correction. Retain the distinct RGB lamp
   history and ordinary history coefficients. For these flat panels,
   the north normal samples four interior irradiance texels and the
   west normal samples two plus their border copies.
3. At resolve, record the eight corner weights after visibility and
   the irradiance sampled at each corner. A probe's share is its
   normalized weight times its sampled luma divided by the combined
   luma. Within that probe, apportion the share over the retained
   rays using their angular and history weights. Group by first hit
   or by light at that hit. These are two views of the same energy.
   The feedback term includes previously mixed light and small
   packing residuals. It cannot identify every earlier bounce.
4. Compare the reconstructed luma with the pre-history resolve,
   then inspect history, spatial filtering and contact correction
   separately. Across frames 180 and 360, 83,990 west and 46,209
   north receiver samples per frame intersect the masks. The largest
   relative replay error was 0.111%. All four instrumented screenshots
   matched the ordinary captures byte for byte.

Each row averages a 44 × 44 pixel patch at frame 180. First-hit
shares use the total probe light in the patch. Error is signed Kin
minus Cycles in display levels, using the solar beam control on the
west wall and the original snapshot on the north wall.

| Wall and centre | Error | Largest first hits | Probe luma → after filters |
| --- | ---: | --- | ---: |
| West (95, 208) | −5.34 | Sky 56.7%, brass capital of column 5 (16.0%), floor 12.9% | 0.258 → 0.261 |
| West (765, 436) | +1.37 | Sky 39.3%, floor 30.8%, east wall 6.6% | 0.297 → 0.277 |
| North (209, 524) | +3.15 | Sky 36.1%, floor 26.7%, column 1 (7.0%) | 0.169 → 0.175 |
| North (968, 565) | +2.79 | Column 2 (27.4%), floor 25.9%, sky 23.8%, column 2 base 11.6% | 0.475 → 0.459 |

At the west portal edge, direct sunlight reaching a hit through the
opening accounts for 11.8% of incoming light. Probe rays that cross
an opening themselves contribute less than 0.01% there. Filtering
already darkens this patch and slightly brightens the upper left.
On the lower right of the north wall, contact correction reduces
luma from 0.477 to 0.459. Column 2 and its base together account for
39.0% of the incoming light at frame 180 and 41.0% at frame 360.

Probe 13601 supplies 43.0% of the upper-left west patch at frame
180. It last updated at frame 127. Substituting only its next
estimate from frame 182, with the other probes and weights fixed,
would lower incoming luma by 3.7%. The correlation between
light-weighted age since the latest probe update and display error,
applying the same 29 minus 117 pixel box filters to both fields,
was −0.01 on that panel at frame 180 and +0.19 at frame 360.
An earlier update alone does not explain the persistent deficit.

For comparison with the earlier light controls, use the original
masked west reference throughout this paragraph. At frame 180 the
left panel mean error was −1.52. Disabling sky illumination in both
renderers took it to −0.08. The upper-left patch relative to that
panel changed from −2.82 to −1.64. Disabling the sun instead gave
a panel mean of −3.59 and a relative patch error of −0.06. The
remaining broad bias is sensitive to sky lighting, while the
local contrast still depends on sunlight.

### What column 2 contributes to the north wall

The [probe trace](#tracing-atrium-wall-light-back-to-probes) attributed
39–41% of the incoming light at (968, 565) to the shaft and base.
To test the error, compare three scenes in Kin `1cd67c5b` and Cycles
with gallery `ecb0053`. Keep the brass capital throughout. First remove
the shaft and base. Then insert them as absorbers. Finally restore
their materials. The absorber sets only the two instances’ GI voxel
albedo to zero in Kin, preserving occupancy, normals and shadow maps.
Cycles uses black diffuse surfaces. Both panels see the wall directly.

These are mean display levels over the same 44 × 44 pixels, with fog
and bloom off. Error is Kin minus Cycles. Each middle row measures
the change from the previous scene, so the first three rows sum to
the original error up to rounding.

| Lower right (968, 565) | Kin 180 | Cycles 180 | Error 180 | Kin 360 | Cycles 360 | Error 360 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Shaft and base absent | 76.14 | 73.95 | +2.19 | 76.14 | 73.80 | +2.34 |
| Change from adding absorbers | −15.48 | −18.45 | +2.97 | −15.79 | −19.87 | +4.08 |
| Change from restoring materials | +24.35 | +26.72 | −2.37 | +25.67 | +27.18 | −1.51 |
| Original scene | 85.01 | 82.23 | +2.79 | 86.02 | 81.11 | +4.91 |

The shadow is too weak. The smaller increase from restoring the
materials hides some of that error in the displayed image. This
comparison includes later bounces, filtering and tone mapping. In
scene-linear luma the original error was +0.00489 and +0.00902,
while restoring the materials contributed −0.00161 and +0.00077.
These estimates invert the unsaturated Kin channels through sRGB,
ACES and exposure 0.95 and use the linear Cycles EXRs directly.

Switching off the sun in both renderers left −2.79 and +0.25 display
levels of error. Withholding direct sun only from the floor left
+1.30 and +3.96. For that pair, skip sunlight on upward floor voxels
in Kin and exclude the floor from the sun’s receiver collection in
Cycles. The floor accounts for part of the excess at both frames.
Removing the north ledge instead left +2.99 and +4.71. These separate
tests overlap with the column paths. Cycles still masks portals and
its point lights lack Kin’s range cutoff.

**Where the rays land.** At the lower patch, the shaft and base cover
18.0% of a cosine-weighted hemisphere facing out from the wall. This
uses four scrambled Sobol sets of 131,072 rays over the patch, testing
the exported 40-sided shaft, base and intervening ledge. Summing the
actual probe weights before multiplying by radiance gave 18.6% and
18.5%. Similar total coverage can hide different individual hits.

Reconstruct each stored ray from its probe index, update rotation
and origin. The largest direction difference on recorded sky rays
was 0.000025 in vector length. Intersect each ray credited with
direct sun from the shaft against its convex mesh, expanding every
face plane by 1 mm. The last two columns give the fraction of that
shaft sunlight carried by rays that still miss the mesh. Use the
original angular, history and receiver weights before filtering.

| Patch | Shaft response error 180 | Shaft response error 360 | Miss share 180 | Miss share 360 |
| --- | ---: | ---: | ---: | ---: |
| Lower (968, 565) | −1.68 | −0.20 | 13.5% | 5.1% |
| Upper (1072, 206) | +3.88 | +3.99 | 32.6% | 29.4% |

Here the absorber replaces just the shaft. Expanding the mesh by
3 mm gave the same rounded shares. A miss can expose a different
lit surface, so its share does not predict the change in wall luma.
The upper patch is a useful test of whether continuing past a
conservative voxel hit recovers the right surface. Check the lower
patch at the same time because the shaft response there already
runs low in display levels.

### Checking Atrium probe hits against triangle depth

The [column test](#what-column-2-contributes-to-the-north-wall) found
probe rays collecting sunlight from a shaft they pass beside. Keep
the same cameras, 44 × 44 samples, gallery `ecb0053` and 1 mm hull
expansion. Compare Kin `3346eecb` with the depth test. The percentages
are shares of the direct sunlight attributed to the shaft before
spatial filtering. Display errors include every light and bounce.

| North sample | Frame | Miss share before | After | Kin − Cycles before | After |
| --- | ---: | ---: | ---: | ---: | ---: |
| Lower (968, 565) | 180 | 13.49% | 4.23% | +2.79 | +1.61 |
| Lower (968, 565) | 360 | 5.12% | 1.40% | +4.91 | +4.38 |
| Upper (1072, 206) | 180 | 32.61% | 13.15% | +0.75 | +0.32 |
| Upper (1072, 206) | 360 | 29.43% | 22.83% | −0.34 | −0.44 |

**Why the diagonal matters.** A first attempt bounded depth along
the dominant axis of each face. This left the upper miss share at
31.18% and 27.17%. The original false hits carrying 93% and 91% of
that patch’s misattributed shaft light still stopped at the same
distance in a vertical strip centred on (x, z) = (4.1875, −8.6875).
These voxels have six occupied subcells and faces pointing mostly
toward −X or −Z. Both groups can use the same XZ diagonal.

The voxelizer now bounds every contributing triangle along a shared
axis or diagonal. Testing only the winning triangle’s plane could
discard another triangle in the same voxel. The probe ray advances
only if its entire segment misses the combined interval or its path
crosses only empty subcells. An accepted hit still uses the voxel
owner and coarse distance. This leaves false hits on curved surfaces.

Match the original rays by update, probe and ray index, checking
that the origins agree. Of the original false shaft light at the
upper sample in frame 180, 39% now leads to a backface of the shaft,
28% still to its front, 16% to the floor and 9% to the ring. These
are weights from the original capture. The backface contributes no
light and the other surfaces can have different radiance.

**Wall comparisons.** Use mean absolute display error and the RMS of
the difference between 29- and 117-pixel averages of signed error.
North and masked west use frames 180, 300, 360 and 540. The west
control with sunlight through the portal uses frames 180 and 360.

| Cycles reference | MAE before | After | Patch RMS before | After |
| --- | ---: | ---: | ---: | ---: |
| North, portals masked | 2.019 | 1.937 | 0.869 | 0.866 |
| West, portal sun | 2.634 | 2.332 | 0.590 | 0.592 |
| West, portals masked | 2.160 | 2.181 | 0.586 | 0.597 |

The north lower sample’s four-frame mean error fell from +4.02 to
+2.99. The west portal edge (765, 436) became too bright by +3.00
levels on average, up from +2.00 with portal sun. Unevenness barely
changed. Over 430 consecutive frame differences, mean absolute wall
change went from 0.0215 to 0.0216 north and 0.0934 to 0.0924 west.
Error in the change from frame 300 to 360 against the masked controls
rose from 1.056 to 1.105 north and 2.961 to 2.985 west.

**GPU time.** On the RTX 4080 Laptop GPU, the north view at
1280 × 720 kept 65,360 rays per frame. The bounds reuse the existing
voxelization word and normal texture. There are no new passes.
Run both versions in ABBA and BAAB order and take frames 121–350
of each run. Across 920 samples per version, median probe trace
time went from 0.251 to 0.252 ms and p95 from 0.300 to 0.314 ms.
Whole-view median went from 4.42 to 4.45 ms. One new run had large
spikes, raising pooled whole-view p95 from 6.39 to 14.51 ms. The
second series alone gave 6.43 and 6.32 ms respectively. The cause
of those spikes is unresolved. These steady-view measurements do
not isolate the cost of rebuilding dirty voxels.

### Do probe weights cause the dark patches in Atrium?

With Kin `ec0189bf` and gallery `ecb0053`, record the eight candidates
at every half-resolution receiver touching either wall panel. Keep the
[same views and masks](#checking-atrium-probe-hits-against-triangle-depth).
The diagnostic PNGs matched the ordinary captures byte for byte at
frames 180, 300, 360 and 540. Replaying the weights, probe values and
gain of 0.97 reproduced the pre-filter luma within 0.000001 everywhere.

Visibility reduced at least one active weight by more than 0.001% at
77–91 of 46,209 north receivers per frame and 23–30 of 83,990 west
receivers. These lie in the bottom four display rows north and the
bottom two west. Inactive probes are a separate issue. Some of the
eight were unavailable at 3,366 north and 3,864 west receivers near
the openings. At least six were available everywhere.

**Change one factor at a time.** Keep the probe updates and surface
filter fixed. In the display lookup, omit visibility, replace facing
by one, or replace each trilinear share by 1/8. The first four rows
below show these comparisons against the original Cycles images with
portal openings masked north and portal sunlight enabled west. Use
frames 180 and 360 on both walls. Average the two frame metrics.
Patch RMS measures the 29 px mean of signed error minus its 117 px
mean within each panel. All values are in 8-bit display levels.

| Display lookup | North MAE | North patch RMS | West MAE | West patch RMS |
| --- | ---: | ---: | ---: | ---: |
| Kin | 1.904 | 0.838 | 2.332 | 0.592 |
| Ignore visibility | 1.905 | 0.839 | 2.331 | 0.592 |
| Ignore facing | 1.895 | 0.838 | 2.338 | 0.592 |
| Equal distance weights | 2.151 | 0.821 | 2.297 | 0.584 |
| Replace filtered indirect RGB with Cycles | 2.466 | 0.755 | 2.009 | 0.544 |

Equal distance weights reduce unevenness slightly but increase north
MAE by 13% on these two frames, or 11% across all four. Keep the
production weights. Removing visibility also risks admitting light
through occluders elsewhere.

**Isolate the incoming light.** In Cycles, put a camera-only white
Lambertian copy 0.2 mm in front of the wall. Keep the original material
for secondary rays. Link the sun and three point lights only to the
original objects so the white copy sees sky, emission and bounces.
At 640 × 360 average two undenoised 256-sample renders with seeds 0
and 37. Smooth the linear RGB with a Gaussian of σ = 2 texels,
normalizing within the panel. In Kin replace only the diffuse light
after smoothing and ledge correction. Keep Kin’s directional fit,
direct lights, material, reflections and tone mapping. Uploading the
same data with the replacement disabled reproduced the original image.
This tests sensitivity to the diffuse estimate. The two renderers
still differ in lamp range and portal transport.

The following samples average the signed local contrast error over
44 × 44 pixels. Negative means darker than Cycles relative to the
surrounding panel. All eight probes were active at both dark spots.

| Sample | Kin 180 | Replacement 180 | Kin 360 | Replacement 360 |
| --- | ---: | ---: | ---: | ---: |
| North (1031, 533) | −1.69 | +0.06 | −1.68 | 0.00 |
| North (968, 565) | +0.98 | −0.06 | +1.33 | +0.12 |
| West (1082, 275) | −1.18 | −1.18 | −1.25 | −1.07 |
| West (765, 436) | +1.21 | +1.16 | +1.08 | +1.27 |

At north (1031, 533), the white receiver’s local increase in linear
luma of irradiance / π was 0.0238 in frame 180. The probe blend gave
0.0020, smoothing gave 0.0011 and ledge correction recovered 0.0090.
The replacement largely restored the local contrast. The patch still
averaged 2.14 display levels too dark, consistent with the broader
north bias of −2.18 that frame. At west (1082, 275), the indirect
contrast already agreed within 0.0007 in both frames. The remaining
display error warrants a separate test of direct and material shading.
Repeating the full Cycles controls with seed 83 gave correlations of
0.95–0.97 between the two resulting local error maps after replacement.

### Bounced sunlight on the Atrium north wall

The dark patch at (1031, 533) sits about 65 cm above the terrazzo
ledge. Removing the ledge in both renderers left most of the local
contrast error. In frames 180 and 360 the signed error went from
−1.69 and −1.68 to −1.37 and −1.31 display levels. The bright strip
below the patch contributes to the contrast.

**Trace the incoming light.** Repeat the [white receiver test](#do-probe-weights-cause-the-dark-patches-in-atrium)
on Kin `d66dfad7` and gallery `ecb0053`. Use the same 256-sample Cycles
seed 0 on both sides of each subtraction. Withhold sunlight from
all GI surfaces, just the floor, or just column 2's shaft and base.
In Kin, skip sunlight on upward floor voxels or in the bounds of
the shaft and base, excluding the floor. In Cycles select the meshes
by light linking. Keep the sky and lamps. Each row gives the original
minus the corresponding control, including later bounces. Filtering
and the ledge correction are nonlinear, so the rows need not add up.

At (1031, 533), average the 29 px minus 117 px contrast over the same
44 × 44 pixels. Values are linear luma of irradiance / π × 1,000,
with frames 180 and 360 paired in each cell.

| Sunlight contribution | Cycles | Probe blend | After smoothing | Original ledge correction | Revised correction |
| --- | ---: | ---: | ---: | ---: | ---: |
| All bounces | 24.59 / 24.77 | 4.32 / 19.79 | 1.81 / 3.20 | 9.67 / 11.08 | 11.98 / 13.40 |
| Sun on floor | 12.43 / 12.48 | −2.34 / 3.13 | −1.05 / −0.30 | 6.12 / 6.95 | 8.23 / 9.09 |
| Sun on column 2 | 10.70 / 10.68 | 10.20 / 20.53 | 3.95 / 4.37 | 6.80 / 6.51 | 7.63 / 7.14 |

With bounced sunlight disabled, the original indirect contrast error
was only +0.22 and +0.24 in these units. The blend already misses
the floor gradient. Smoothing also weakens the column signal, whose
raw estimate varies by a factor of two between frames.

**Correct the ledge area.** The lookup along the receiver normal
ends at the centre of the last voxel. Include the outer half-cell in
the strip's area when estimating its solid angle. The sample positions,
ray budget, history and 20% limit stay fixed. In the bottom 28 rows
of the right panel, removing the ledge increased indirect light by
43.08 / 43.17 in Cycles (mean of seeds 0 and 37). Kin recovered
35.69 / 30.39, up from 27.26 / 22.01.

Compare the rendered wall to Cycles in frames 180, 300, 360 and 540.
Average each frame's metric in display levels. The lower right region
uses x = 885–1094 and y = 476–587. Compute local contrast over the
full panel before cropping.

| North wall measurement | Before | After |
| --- | ---: | ---: |
| Mean absolute error across both panels | 1.937 | 1.927 |
| Local contrast RMS across both panels | 0.866 | 0.860 |
| Local contrast RMS in the lower right | 1.113 | 0.957 |
| Mean absolute error in the bottom 28 rows on the right | 3.389 | 2.838 |
| Signed local error at (1031, 533) | −1.723 | −1.436 |

The dark patch itself changed by less than 0.001 display levels on
average in each frame. Darkening the nearby strip reduced the contrast
error. The last six rows on the right still receive substantial
screen-space occlusion. Their mean signed error went from +0.68 to
−0.77 and their mean absolute error from 2.09 to 2.08. Frame 180
worsened there from 1.80 to 2.37. Widening the radial falloff as well
raised whole-wall contrast RMS to 0.874, so the falloff stays unchanged.

A second probe rotation sequence (offset 7,313) reduced lower-right
contrast RMS from 1.17 to 1.02 and 1.19 to 1.01 in frames 180 and
360. Across both panels it increased RMS by less than 0.003 in each.
West MAE and contrast RMS changed by less than 0.00001 on average
over those two frames with the original sequence.

### Preserving a gradient at the edge of a GI receiver

Compare Kin `306494f8` with the revised [surface filter](rendering_3d.md#global-illumination)
in gallery `ecb0053`. Keep the two rings, 0.9 m radius, 65,360 rays
per frame and [ledge correction](#bounced-sunlight-on-the-atrium-north-wall)
fixed. Reducing the outer ring's base weight from 1.5 to 0.5 improved
local contrast at (1031, 533), but increased north MAE from 1.892 to
1.897 across frames 180 and 360. Increasing the centre weight where
samples were missing raised north contrast RMS from 0.827 to 0.832.

The original filter kept at least a third of each accepted weight.
Near a boundary this can keep the average too far from the receiver.
Allow the farthest sample in the overrepresented direction to reach
zero. Bounding the shift by the reciprocal of the farthest accepted
distance keeps every multiplier between zero and two. The centre
retains weight one. The [GPU ramp test](../tests/render3d_gi_tests.cpp)
measures a shift of 0.38 half-resolution texels, down from 0.67.

Mean of frames 180, 300 and 360 in display levels, using the same north
masks, Cycles references and 29 px minus 117 px contrast measure.

| Measurement | Before | After |
| --- | ---: | ---: |
| North MAE | 1.965 | 1.936 |
| North contrast RMS | 0.863 | 0.847 |
| Left panel contrast RMS | 0.769 | 0.778 |
| Right panel contrast RMS | 0.945 | 0.909 |
| Lower right contrast RMS | 0.943 | 0.877 |
| Signed local error at (1031, 533) | −1.424 | −1.238 |
| Bottom 28 rows on the right, MAE | 2.628 | 2.497 |
| Bottom six rows on the right, MAE | 2.080 | 2.245 |

With probe rotation offset 7,313, the lower right contrast RMS also
fell, from 1.018 to 0.954 across frames 180 and 360. The tradeoff
is slightly more variation between sequences. Over both panels,
the RMS difference of the two contrast maps increased from 0.293
to 0.309 display levels. This measures sensitivity to ray directions
at matching frames. Averaging the two images per frame before computing
contrast RMS reduced the lower right error from 0.955 to 0.888 with
the change. West MAE went from 2.332 to 2.328 and contrast RMS from
0.592 to 0.591 on the same two frames with the original sequence.

**Separate the floor from the rest of the light.** Repeat the floor
sunlight subtraction on the right panel with Cycles seed 0. The table
averages frames 180 and 360. Use linear luma of irradiance / π × 1,000.
The rightmost two columns include the ledge correction. Heights are
means above the ledge over the indicated rows.

| Rows | Height | Cycles | Raw blend | Revised filter alone | Before | After |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| 552–559 | 41 cm | 113.55 | 115.45 | 119.40 | 117.94 | 118.00 |
| 560–567 | 32 cm | 99.85 | 114.87 | 118.93 | 104.41 | 104.78 |
| 568–575 | 24 cm | 79.08 | 114.20 | 118.98 | 84.94 | 86.22 |
| 576–581 | 16 cm | 54.44 | 113.70 | 118.49 | 69.59 | 70.73 |
| 582–587 | 10 cm | 43.93 | 113.55 | 118.18 | 72.63 | 72.96 |

The filter improves the combined image but cannot recover the missing
floor gradient. Floor-only MAE in the bottom 28 rows rose slightly,
from 21.33 to 21.50. The ledge correction accounts for almost the
entire falloff there. Its estimate reverses in the last six rows.

**Check the geometry independently.** The disk approximation evaluates
the cosine at each voxel centre. As the receiver approaches the ledge
plane, that cosine approaches zero. The measured total weight fell
from 0.191 to 0.186 in the last two bands. For a long perpendicular
strip of depth `d`, its fraction of the cosine-weighted hemisphere
at height `h` is `(1 − h / sqrt(h² + d²)) / 2`. At the actual
depth of 22.5 cm, the average fraction instead rises from 0.209 to
0.302. Only 10% of samples hit the shader's 0.20 limit in the last
six rows. Raising the limit alone would leave the rest unchanged.

In an offline replay, scale the recorded correction by the ratio of
this strip fraction to the capped weight, holding the directional
fit and reflected light fixed. The last six rows' mean absolute
floor error fell from 29.84 to 11.44. This uses known geometry and
exceeds the runtime correction limit. The final image is already
2.31 and 0.52 display levels too dark there. The previous ledge
area comparison suggests another four levels of darkening, while
disabling screen-space occlusion in the earlier control added about
seven.

**Isolate screen-space ambient occlusion (AO).** Repeat the earlier
[white receiver substitution](#do-probe-weights-cause-the-dark-patches-in-atrium)
with AO off. All four controls use the GI shaders from before the
ledge area adjustment. Only frames 180 and 360 receive the substituted diffuse
light. Frame 300 matched the original AO-off capture byte for byte.
Kin still shades the material, direct lights and reflections. The
AO switch also affects specular occlusion.

Mean display error against Cycles in the right panel's bottom six
rows (x = 885–1094, y = 582–587), averaged over frames 180 and 360.

| Indirect diffuse input | AO | Signed error | MAE |
| --- | --- | ---: | ---: |
| Original Kin | On | +0.47 | 2.04 |
| Original Kin | Off | +7.44 | 7.51 |
| Cycles | On | −6.68 | 6.70 |
| Cycles | Off | −0.09 | 1.19 |

With the Cycles input, AO darkened the last six rows by 6.59 levels
and rows 560–567 by only 0.01. Excess bounce light in Kin partly
masks this darkening. Removing AO everywhere would expose the
excess. Keep the disk model for now. Test a more accurate ledge
estimate together with a reduction of AO where the indirect light
already accounts for the nearby surface.

### Ledge geometry and screen-space occlusion

Compare Kin `9f8184d5` with the revised [GI surface pass](rendering_3d.md#global-illumination)
in gallery `ecb0053`. Keep the same north wall masks, Cycles references,
0.9 m filter and 65,360 rays per frame. Integrate each nearby perpendicular
strip over its finite width and depth. The geometry-only control keeps
GTAO unchanged. The combined version also reduces short-range occlusion
on the side facing a dark ledge as its footprint grows from 20% to one third
of the cosine-weighted hemisphere. Full-radius AO stays unchanged.

**Light before AO.** Repeat the floor sunlight subtraction on the right
panel at frames 180 and 360 with Cycles seed 0. In rows 582–587 the mean
floor contribution fell from 72.96 to 43.02 against 43.93 in Cycles.
Floor MAE fell from 29.84 to 11.24 in those six rows and from 21.50 to
17.14 over the bottom 28 rows. With all indirect sources and the two-seed
white receiver reference, MAE in the last six rows fell from 49.06 to
22.22. These values use linear luma of irradiance / π × 1,000.

**Final image.** Mean of frames 180, 300 and 360 in display levels.
The more accurate floor bounce exposed a second shadow from GTAO.
Reducing this overlap brings both panels below their original error in
the last six rows, with the largest improvement on the left.

| Measurement | Before | Geometry only | Geometry and GTAO |
| --- | ---: | ---: | ---: |
| North MAE | 1.936 | 1.967 | 1.924 |
| North contrast RMS | 0.847 | 0.874 | 0.832 |
| Lower right contrast RMS | 0.877 | 0.977 | 0.887 |
| Bottom 28 rows, MAE | 2.413 | 2.911 | 2.227 |
| Bottom six rows, MAE | 2.706 | 5.060 | 1.844 |
| Bottom six rows on the left, MAE | 3.172 | 4.034 | 1.675 |
| Bottom six rows on the right, MAE | 2.245 | 6.076 | 2.010 |

With probe rotation offset 7,313 at frames 180 and 360, bottom-six-row
MAE fell from 2.415 to 1.838 across both panels. The left improved from
2.502 to 1.203 while the right worsened from 2.329 to 2.467. Lower right
contrast RMS rose from 0.954 to 0.972. On the west wall the original
sequence gave the same MAE (2.3279) and contrast RMS (0.5910) to four
decimals across those two frames.

The dark patch around (1031, 533) persists. Its mean signed brightness
error stayed at −2.005 levels with the original sequence. Changes to
the surrounding wall shifted its local contrast error from −1.238 to
−1.247. The ledge explains the error at the base of the wall, but the
patch higher up needs a separate explanation.

### Why the north wall looks dark above the ledge

The appearance of the 44 × 44 patch centred at (1031, 533) depends
on the brightness of its surroundings. On Kin `e3238574` and gallery
`ecb0053`, replace just the bounced sunlight with the Cycles estimate.
The signed local contrast error falls by 80% in magnitude. The patch
still averages 1.52 display levels too dark.

Use the [white receiver](#do-probe-weights-cause-the-dark-patches-in-atrium)
at frames 180 and 360. Withhold sunlight from the floor, column 2's
shaft and base, both together, or every GI surface. Subtract each
control from the lit scene in each renderer. For the other sunlit
surfaces, subtract the no-sun control from the run with both surfaces
excluded. Include subsequent bounces. Use Cycles seed 0 for each pair
and average seeds 0 and 37 for total indirect light.

Smooth each Cycles input as in the white receiver test. Add the
Cycles minus Kin RGB difference for the selected contribution after
the GI surface pass, preserving directional shading, AO, material,
direct lights and reflections. Reinjecting Kin's own RGB matched both
original frames byte for byte. The unmodified frame 300 also matched
in every substitution. All errors below use display levels. Contrast
is the 29 px mean minus the 117 px mean, averaged over the patch.

| Contribution replaced | Mean brightness error | Contrast error 180 | Contrast error 360 |
| --- | ---: | ---: | ---: |
| None | −1.844 | −1.256 | −1.185 |
| Sun on the floor | −1.535 | −1.007 | −1.026 |
| Sun on column 2 | −1.892 | −1.150 | −1.029 |
| Sun on both | −1.579 | −0.525 | −0.606 |
| Sun on the remaining surfaces | −1.776 | −0.924 | −0.861 |
| All bounced sunlight | −1.517 | −0.203 | −0.284 |
| Indirect light with the sun off | −2.399 | −1.296 | −1.216 |
| All indirect diffuse light | −2.024 | −0.225 | −0.285 |

With the sunlight substitution the 29 px mean brightened by 0.253
levels while the 117 px mean darkened by 0.724. Both changes reduced
the contrast error. Replacing all indirect diffuse light darkened
both means, by 0.254 and 1.219 levels respectively. The residual
brightness error also appears across the right panel (−1.838 levels).

**Why separate tests understate the effect.** In linear luma of
irradiance / π × 1,000, subtract the two individual sunlight responses
from their joint response. This difference in local contrast averages
0.000 in Cycles, +0.018 in Kin's probe blend and +0.004 after filtering.
It stays within 0.001 of zero after applying the ledge area, directional
fit and per-channel limits. The brightness-dependent fade then shifts
it to −2.530. The fade compares each ledge face with the combined
illumination it replaces. Removing either source can change that
decision. Rows 555–587 below the patch contribute −2.514 to the final
difference. This explains why the separate measurements understate
the joint response error.

**Test the fade.** The first shader experiment removes the fade from
the GI correction. The second keeps the current fade within one voxel
of the ledge plane. Between one and 1.5 voxels it gradually removes
the fade for darkening, nearly perpendicular faces only. Both keep
the original GTAO input. Compare frames 180, 300 and 360 in display
levels, using the original ray directions.

| North wall measurement | Current | No fade | Keep fade near ledge |
| --- | ---: | ---: | ---: |
| Signed contrast error at (1031, 533) | −1.247 | −0.945 | −1.080 |
| Lower right contrast RMS | 0.887 | 0.793 | 0.767 |
| Left panel contrast RMS | 0.741 | 0.893 | 0.771 |
| Whole wall contrast RMS | 0.832 | 0.896 | 0.834 |
| Bottom 28 rows, MAE | 2.227 | 2.307 | 1.796 |
| Bottom six rows, MAE | 1.844 | 3.931 | 1.845 |
| Whole wall MAE | 1.924 | 1.944 | 1.910 |

Both experiments changed the patch's mean brightness by less than
0.001 levels. Keeping the fade near the ledge improved the surrounding
strip with little change to the last six rows. With probe rotation
offset 7,313 on frames 180 and 360, bottom-28-row MAE also fell from
2.818 to 2.116. Lower right contrast RMS fell from 0.972 to 0.833,
but left contrast RMS rose from 0.753 to 0.792. West MAE and contrast
RMS changed by less than 0.0001 with the original sequence on those
two frames. Keep both changes experimental given the repeatable loss
of uniformity on the left.

### Directional light at a partially lit ledge

The [distance experiment](#why-the-north-wall-looks-dark-above-the-ledge)
reduced the contrast error above the north ledge, but made the left
panel less uniform. Test whether the four-direction irradiance fit can
distinguish a shadowed ledge from a strongly side-lit wall. Use Kin
`49c4b922`, gallery `ecb0053` and the same Cycles references.

For receiver normal `n` and relative irradiance fit `w + dot(g, d)`,
the minimum over unit directions `d` tangent to the wall is
`w − length(cross(g, n))`. In rows 560–581 the median minimum was
24% of wall irradiance on the left and 47% on the right, pooling
frames 180, 300 and 360. Using just the gradient toward the ledge
also darkened the wall beside the mirror frame. The minimum checks
whether the ledge is dark even compared with the dimmest side.

Keep the original contrast fade within one voxel. For darker,
perpendicular ledges, increase the weight toward the geometric
estimate as the distance grows from one to 1.5 voxels. Allow this
increase when reflected luma falls 12.5% below the fitted minimum,
reaching full weight at 25% below. This margin limits the effect of
small differences in the fit. A nonpositive minimum allows no extra
weight. The [surface pass](rendering_3d.md#global-illumination)
computes the minimum once per receiver. No extra rays, texture
samples or buffers are needed.

Mean display errors against Cycles over the three frames. The lower
right uses rows 476–587. The last column uses the directional test
with the margin.

| North wall measurement | Original | Distance only | Directional |
| --- | ---: | ---: | ---: |
| Lower right contrast RMS | 0.887 | 0.767 | 0.772 |
| Signed contrast error at (1031, 533) | −1.247 | −1.080 | −1.088 |
| Left panel contrast RMS | 0.741 | 0.771 | 0.741 |
| Bottom 28 rows on the right, MAE | 2.444 | 2.029 | 2.122 |
| Bottom six rows, MAE | 1.844 | 1.845 | 1.843 |
| Whole wall contrast RMS | 0.832 | 0.834 | 0.817 |
| Whole wall MAE | 1.924 | 1.910 | 1.913 |

The patch's mean signed brightness error stayed near −2.01 levels.
The strip below it became darker. All three original-sequence frames
matched the baseline pixel for pixel on the left panel. With rotation
offset 7,313 on frames 180 and 360, lower right contrast RMS fell from
0.972 to 0.857. One left-panel pixel changed by one level across those
two frames. West MAE and contrast RMS stayed at 2.328 and 0.591 with
the original sequence on the same two frames.

Before shading the material, the two-seed white receiver comparison
on frames 180 and 360 also improved. In linear luma of irradiance / π
× 1,000, bottom-28-row MAE on the right fell from 30.79 to 26.69 and
lower right contrast RMS fell from 5.48 to 4.55.

### Lamp range and north wall brightness

The patch at (1031, 533) still looks dark relative to its surroundings
even when it is brighter than Cycles. The reference's unlimited point
lights account for most of the brightness difference left after
substituting indirect diffuse light. The local contrast error mainly
comes from the spatial distribution of that indirect light.

Use Kin `b7682830` and gallery `ecb0053`. Take fresh north snapshots
with `--at 0 300 -260 180 0 --camera 0 --reflections hybrid`, setting
`--frames` to 180, 300 and 360 and `--cycles-snapshot` to a separate
directory for each. All three Kin images matched the directional
captures byte for byte. Older snapshots stored an orb radius of 5 m
and portal lamp radii of 7 m. The current radii are 16 m and 12 m.
Run `tools/cycles/compare.py` with `--samples 128 --denoise`, then
again with `--kin-light-range` on the same snapshots. The option
applies Kin's distance window to both direct and bounced light in
Cycles. The sun and the Kin image stay fixed.

Values are signed Kin minus Cycles in display luma levels. The patch
uses the same 44 × 44 pixels, with contrast given by the 29 px mean
minus the 117 px mean. The last three columns use matched lamp ranges.

| Frame | Patch, unlimited | Patch, matched | Patch contrast | Right panel mean |
| ---: | ---: | ---: | ---: | ---: |
| 180 | −2.711 | −0.974 | −1.249 | +1.660 |
| 300 | −2.354 | −0.873 | −1.267 | +1.653 |
| 360 | −0.964 | +0.640 | −1.099 | +2.545 |

**Direct light.** In Cycles, use a camera-only copy of the actual
terracotta 0.2 mm in front of the north wall. Withhold each lamp from
that copy alone by light linking. Keep all original objects lit for
secondary rays. Measure the loss after tone mapping with 512 samples
per pixel, seed 0, without denoising. In Kin, suppress point lights in
the north wall's surface shader with the original white receiver
control active. The first three columns after the frame give separate
losses for unlimited Cycles lamps. The totals use all lamps together.

| Frame | Orb | West portal | East portal | Unlimited total | Matched total | Kin total |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 180 | 0.607 | 0.308 | 0.626 | 1.553 | 0.051 | 0.064 |
| 360 | 0.511 | 0.308 | 0.631 | 1.456 | 0.055 | 0.091 |

**Diffuse GI.** Repeat the [white receiver substitution](#why-the-north-wall-looks-dark-above-the-ledge)
at 180 and 360, measuring the incident light separately for each
lamp model. The mean patch bias after substitution goes from −2.001
with unlimited lights to −0.564 with matched ranges. That accounts
for 72% of the residual brightness bias.

With matched ranges, replacing Kin's diffuse GI reduces mean signed
contrast error from −1.174 to −0.347. At frame 360, Kin's diffuse GI
adds 1.20 levels over the measured GI in the 29 px average and 1.96
in the 117 px average. The broader region brightens more. A uniform
increase would worsen the right panel's positive bias. Across the two
frames, whole north wall MAE against the matched reference is 2.595
with Kin's GI and 1.490 with the substitution. The latter is a
diagnostic, with material, reflections, AO and directional shading
still evaluated by Kin.

### Sources of the north wall brightness error

The right edge receives too much bounced sunlight from the shaft of
column 2. Most of that excess is already present in the raw probe
blend. The dark-looking patch at (1031, 533) has a different pattern.
Its indirect light is slightly brighter than Cycles, but the wider
neighborhood brightens even more. The shaft alone contributes little
to that contrast error.

Use frames 180 and 360 from the [lamp range comparison](#lamp-range-and-north-wall-brightness).
Keep the original white receiver's meshes, material pages and sky,
with the current camera and matched lamp settings. Measure indirect
diffuse light on a white camera-only surface 0.2 mm in front of the
wall. Exclude direct light on the receiver. In Cycles, render at
640 × 360 with 256 samples per pixel, seed 0, without denoising.
Apply a Gaussian with σ = 2 samples within each panel, then expand
both renderers' measurements to the original pixel grid.

For each group, subtract a run with direct sunlight withheld from
those surfaces from the fully lit run. Keep geometry, lamps, sky,
emission and subsequent bounces active. Use light linking in Cycles
and mask sunlight at voxel lighting in Kin. Around (4.5, −8.4) in
the horizontal plane, include the wider base footprint through
0.48 m to catch cells occupied by its vertical sides. This can
assign some low shaft fragments to the base. Measure groups together
as well as separately because filtering and ledge correction make
the response nonlinear. Rows overlap and need not sum to the total.

Values are mean signed Kin minus Cycles in linear luminance of
irradiance divided by π, scaled by 1,000, before wall material and AO.
The edge covers x = 1047–1094 and y = 150–587. Patch contrast uses
the same 44 × 44 region and 29 px minus 117 px means as above.

| Indirect source | Right panel | Rightmost 48 px | Patch | Patch contrast |
| --- | ---: | ---: | ---: | ---: |
| All indirect light | +21.13 | +21.20 | +4.41 | −6.10 |
| Bounced sunlight | +16.01 | +17.13 | −2.84 | −6.84 |
| Sky, lamps and emission | +5.12 | +4.07 | +7.24 | +0.74 |
| Floor | +0.52 | −2.64 | −2.75 | −0.70 |
| Column 2 shaft | +6.41 | +18.93 | +5.69 | −0.10 |
| Column 2 base | −2.02 | −1.77 | −2.27 | −0.10 |
| Floor, shaft and base together | +5.63 | +15.39 | +0.68 | −3.93 |
| Remaining sunlit surfaces | +10.38 | +1.74 | −3.51 | −2.91 |

At the edge, the shaft error goes from +19.96 in the probe blend
to +19.28 after temporal and surface filtering and +18.93 after ledge
correction. Repeating Cycles with seed 37 gives +19.30 at the last
stage. The combined floor, shaft and base patch contrast error goes
from −3.93 to −4.75 with the second seed. Its sign is more reliable
than its exact magnitude.

**Filter trial.** Reducing weights for brighter neighbors and tapering
the outer ring improved patch contrast error from −1.205 to −1.058
display levels across frames 180, 300 and 360. North wall MAE went
from 2.592 to 2.577, but with a second probe sequence it went from
3.000 to 3.002. West wall MAE rose from 2.328 to 2.358 at 180 and
360 against the older unlimited-lamp reference. Keep the existing
filter. Inspect the hits on the shaft that feed the outermost probes
before adjusting spatial weights further.

The [surface final gather proposal](gi_final_gather_plan.md) compares
tracing directly from the receiver with reconstructing the difference
between a sparse measurement and the current GI estimate. It includes
the cost and movement checks required before changing the renderer.

### Bistro moving camera

The afternoon `start_walk` sequence uses frames 661–672 of a
120 Hz camera track after a 600-frame hold. Kin ran 674 frames with
the Bistro GI preset, quality 1, fixed exposure 0.00013330047750542234,
fog and bloom off. The comparison uses the archived Godot and Unreal
default captures on that same track. It measures the end-to-end
presets. The hardware reflection checks above use separate scenes.

Blender Cycles 5.2.2 rendered each camera twice at 1136×710, 128 samples
per seed. The reference averages both seeds in linear light before
applying the Bistro camera at ISO 450, ACES and sRGB. Each real-time
capture was box filtered from 3408×2130. All images use saturation
1.17. Metrics use the original captures. The viewer uses JPEG previews.

| Renderer | Mean FLIP ↓ | RGB MAE ↓ | PSNR (dB) ↑ | Motion error ↓ |
| --- | ---: | ---: | ---: | ---: |
| Kin | 0.138 | 8.33 | 24.81 | 7.88 |
| Godot | 0.283 | 17.07 | 20.49 | 10.86 |
| Unreal default | 0.177 | 10.18 | 24.15 | 6.85 |
| Cycles seed 0 against seed 1 | 0.045 | 4.78 | 31.13 | 6.23 |

Motion error is the mean absolute difference between the renderer's
and the reference's frame-to-frame luminance changes, over eleven
transitions. Both errors use levels out of 255. Kin has the lowest
image error among the real-time captures on this short turn. Unreal
tracks luminance changes more closely. The reference seeds themselves
differ appreciably, so the motion gap needs a longer, cleaner reference
before drawing conclusions about other scenes.

## What to improve and how to check it

1. **Sun shadows.** Follow up on thin foliage, moving blockers and oblique receivers. Check
   for missed shadows and flicker in motion when probes cross the distance bands.
2. **Indirect light.** Separate sky visibility from sun bounce in the doorway and under the awning.
   Repeat the [moving partition test](#q21-through-q25-at-the-same-ray-budget) when changing
   history weights. Check the time to darken again as well as the first response to new light.
3. **Reflections.** Test lateral motion between objects at the same depth and rapid changes
   in lighting. Keep local probes for off-screen detail and explicit planar views for flat mirrors.
4. **Materials.** Compare the view dependence of thin fabric and foliage under a rotating sun.
   The external port would need to restore the source backlight after loading its baked glTF.
   Check sharpening 0.5 on the other three views and a walk before changing that game's preset.
5. **Linked portals.** The [one-link tests](#q516-rolling-slits-and-turning-lamps)
   cover rolling slits and slow reversals. Keep the thin moving strip as a check
   on future sampling changes. Test the two-link sun with narrow, moving
   openings. Main-view local lamps still cross one link. GI probe rays can
   cross up to four.

For each change, keep a fixed camera and a moving sequence, compare against the same reference seeds, and
check the cost with paired runs without readbacks. Keep sample settings and shader changes in separate
comparisons. The Q7 walk has both reference seeds for all twelve cameras.

## Independent GPU checks

The planar and reflection-probe tests passed on the same Kin build. These checks exercise known geometry
and lighting inside Kin. They do not measure other engines' portal quality.

| Fixture | Observed result |
|---|---|
| Rotated portal under a roof | Direct sun RGB 196/184/172 when linked, black when unlinked or blocked on either segment. Outside the opening remained black. |
| Green emitter through an off-screen opening | Green 164 when linked, 26 with a narrow opening, 0 with either segment blocked. |
| Mirror and water seen through the portal | The green target remained visible from both camera positions. |
| HDR floor reflecting a red box | RGB 228/8/8 with SSR, 59/59/59 with SSR off or a normal map steering the ray away. |
| Specular AA on the small moving sphere | The measured swing fell from 9.49 to 1.90 times its mean. |

The focused metal and roughness, normal map, specular multiscatter and contact shadow checks also passed.

## Repeat the comparison

Use the [evaluation build instructions](../tools/eval/README.md) with the Bistro port as
`KIN_EVAL_BISTRO_SOURCE`. The external `tools/kin-bench` directory holds the suite, baked assets,
Blender and metrics environment. Set `B` to that directory. Set `KIN_BUILD` to a
`kin.eval-build/1` file pointing to the current checkout and its `kin_eval_bistro` executable, with
empty `args`. The adapter supplies the content path. To run a new pair with an active X display, use
an unused output directory per pair.

```sh
KIN_RENDER_BACKEND=gpu python3 tools/eval/eval.py run "$B/suites/bistro.json" \
  --profile quality --scene bistro --baseline "$KIN_BUILD" \
  --candidate "$B/builds/unreal-default.json" \
  --blender "$B/tools/blender-5.2.2-linux-x64/blender" \
  --metrics-python "$B/tools/venv-metrics/bin/python" \
  --out out/runs/bistro-quality-unreal
```

For Godot substitute `$B/builds/godot.json` and change the output directory.
This study reused the completed `stills-unreal` and `stills-kin-godot` capture and score jobs
and Cycles cache entry `ab16e6e414f386d32035be7d1415e70a9b7188c03c591568c3686ee09f54b5bb`.
Only Kin was rendered afresh. Local evidence is under `out/runs/renderer-quality-179/`.
Open `index.html` beside its `images/` directory for the split view and detail crops. `summary.json`
contains the image identities, scores and regions. Generated captures and external assets stay outside Git.
