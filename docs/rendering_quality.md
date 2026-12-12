# 3D rendering quality — Bistro, 12 December 2026

**Sun shadow width was the first target.** The fixed filter left the shadow across the cobbles darker and
sharper than in Cycles. Doubling each map's side helped the chairs but hurt the cobbles.
[Q1](#q1-sun-shadows) compares three approaches to softening distant shadows while keeping contacts crisp.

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

## What to improve and how to check it

1. **Sun shadows.** Follow up on thin foliage, moving blockers and oblique receivers. Check
   for missed shadows and flicker in motion when probes cross the distance bands.
2. **Indirect light.** Keep the terrace awning, shaded doorway and sunlit street in the comparison.
   Test the sky, first bounce and AO separately with fixed exposure before changing probe weights.
   For a controlled test, use a thin partition, move the blocker and cross a GI window boundary.
   Record shadow-side leakage, lit-side bias and frames to recover. A missing bounce and excessive
   occlusion can look alike in a final image. Compare diffuse-only output with the same Cycles material.
3. **Reflections.** Track the scooter mirror, the painted body and the wet ground separately.
   Move a coloured object from inside the screen to just outside it, then behind an occluder. Log the
   transition from [screen traces](rendering_3d.md#screen-space-reflections) to a local box probe and
   environment at several roughnesses. A [screen-space effect](https://docs.godotengine.org/en/4.4/tutorials/3d/environment_and_post_processing.html)
   cannot recover hidden geometry from the current depth image. Check brightness jumps and history trails.
   Retain explicit planar views for flat mirrors.
4. **Materials.** Check the import first. The Cycles exporter restores backlighting on the red awning using
   the original material. The Bistro port restores additive blend and emission but has no corresponding
   backlight assignment in `src/game/level_view.cpp`. Test that mapping with Kin's existing surface
   `backlight` input. Use the [material lineup](rendering_3d.md#comparing-with-the-source-engines-the-material-lineup)
   to isolate roughness, normal maps and colour encoding from GI. Check any sharpening change on the
   chalkboard text and a moving highlight, including a lower resolution.
5. **Linked portals.** Bistro has none. Keep a direct-view reference for each mapped exit camera, a mirror
   visible through the opening, and blockers on each side. Move the eye across the threshold and test
   the aperture boundary separately from the interior. Inspect clipped silhouettes, depth, exposure
   and history on the first frame after crossing. [Current light transport](rendering_3d.md#mirrors-and-portals-on-entities)
   allows one link for direct sun and up to four crossings for GI rays. Point and spot lights and volumetric
   fog have no equivalent direct transport. Establish an analytic one-link lamp test before extending this.

For each change, keep a fixed camera and a moving sequence, compare against the same reference seeds, and
check the cost with paired runs without readbacks. Keep sample settings and shader changes in separate
comparisons. The archived moving reference timed out before both seeds completed.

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
