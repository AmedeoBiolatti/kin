# 3D rendering quality — Bistro, 12 December 2026

**Start with the width of sun shadows.** The shadow across the foreground cobbles is much darker and sharper
in Kin than in Cycles. The café chairs need crisp shadows at their feet. Doubling each shadow map's side
improves the chair crop but makes the cobbles worse. Keep both regions in the same test.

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

## What to improve and how to check it

1. **Sun shadows.** [The cascade shader](../engine/shaders/kin_shadows.inc.glsl) compares a fixed 3 × 3
   footprint in texels. Its world-space width changes with map density. Prototype a bounded blocker search
   and a filter whose width depends on the separation between caster and receiver and the angular size of
   the sun. Keep the existing comparison path for a zero angle. Check the cost of obtaining blocker depth
   before adding a binding. [Unreal's shadow documentation](https://dev.epicgames.com/documentation/en-us/unreal-engine/virtual-shadow-maps-in-unreal-engine)
   illustrates contact hardening and the limitations of a single depth layer. Validate the road and chair
   crops together, measure the 10–90% transition width on a flat receiver at several blocker heights, and
   move the camera through a cascade blend. Watch for leaks, detached feet, self-shadowing and shimmer.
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
