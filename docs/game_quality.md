# Checking game visuals and performance

Exercise the archive that players receive. Start with
[package verification](shipping.md#verifying-a-package) and a trusted game built
with this version of Kin. The runner needs Python 3.10 or later. Image scoring
uses Pillow and NumPy on the verification host. Captures need image I/O in
the game. Frame measurements use Kin's existing evaluation output even when
runtime profiling is disabled.

## A suite in the game repository

Use [Camp Walk's suite](../examples/camp_walk/quality.json) as a small example.
Its loose limits exercise software Vulkan. Choose limits for your own release
hardware. Add the suite to the game's existing call once references are ready.

```cmake
kin_game(my_game TITLE "My Game" VERIFY_GPU QUALITY tests/quality.json)
```

`my_game_verify` runs the smoke test first and then each case in the suite.
The archive is read-only and the game sees an isolated user profile. The
verifier also checks the installation for changes after the suite.
Packaging records the exact suite file's SHA-256 and case names in `release.json`.
Runtime verification then needs that file, including its original line endings.
Repackage after changing it. Staging checks the receipt against the archive
and refuses missing cases, recordings, failures and inconclusive measurements.
Keep receipts in trusted storage. A digest identifies the bytes, and access
controls determine who can replace a receipt.

Open `index.html` in the printed run directory. Keep the directory together
when downloading it. The offline report links to the JSON receipt, suite, logs
and captures, with side-by-side images, a slider, change masks, timing tables
and a reproduction command. Local paths in the command may need adjustment
on another host. Treat full reports as internal developer artifacts.

```json
{
  "schema": "kin.game-quality/1",
  "references": "approved",
  "max_regression_percent": 5,
  "budgets": {
    "startup_ms": 2000, "frame_p95_ms": 16.67, "frame_p99_ms": 25,
    "ram_mb": 1024, "gpu_resources_mb": 512, "package_mb": 250
  },
  "cases": [
    {
      "name": "camp-route",
      "scene": "Camp walk",
      "camera": "follow",
      "args": ["--loop-demo", "--graphics=medium"],
      "seed": 7,
      "frames": 1440,
      "warmup_frames": 60,
      "repeats": 3,
      "timeout_seconds": 900,
      "capture_frames": [175, 176, 177],
      "channel_tolerance": 2,
      "max_changed_pixels": 50,
      "min_ssim": 0.999,
      "max_temporal_error_levels": 0.1,
      "windows": [
        {"name": "first-draw", "first": 1, "last": 1, "max_ms": 2000},
        {"name": "reload", "first": 26, "last": 28, "every": 240, "max_ms": 80}
      ]
    }
  ]
}
```

A case names the expected final active scene from `Scene::name()`. Use
`args` for the game's own scene selection, input replay, transitions, graphics
preset or stress route. Kin supplies the frame count and root RNG seed. Keep
game logic and the initial state deterministic. An optional `camera` passes
`--camera=NAME` to the game. Confirm the selected camera by writing
`json.field("camera", name)` from the scene's `write_report`. Camp Walk supports
`overview` and `follow`. Its `--loop-demo` repeats the 240-step route including
a level reload, prop edits, movement, pickups and pushing.

A case can combine captures, budgets and gameplay checks. Use short visual cases
and longer performance cases to avoid replaying a long benchmark for screenshots.
A case's `budgets` overrides individual suite limits. The default is one run
with a 300-second timeout, no warmup and seed 7.

## Find defects without approved images

Use an instrumented QA package with `KIN_ENABLE_RENDER_PROBE=ON` and
`KIN_ENABLE_IMAGE_IO=ON`. The development presets supply these. Keep the
probe disabled in player builds. The audit runs in separate processes with
fresh user directories, so a scripted menu action cannot change the settings
for a later measurement. Audit cases can share a suite with image comparisons
and budgets. Recording references skips audits.

```sh
python3 tools/verify_game.py out/build/dev-3d/packages/signal_siege-*.tar.gz \
  --run signal_siege --quality examples/signal_siege/audit.json --quality-out out/runs/hud
python3 tools/verify_game.py out/build/dev-3d/packages/camp_walk-*.tar.gz \
  --run camp_walk --gpu --quality examples/camp_walk/audit.json --quality-out out/runs/camp
```

Start with a short case in a scene that is already deterministic. For example,
this case checks two display sizes while traversing the visible controls.

```json
{
  "schema": "kin.game-quality/1",
  "cases": [{
    "name": "options", "scene": "Settings", "frames": 24, "seed": 7,
    "audit": {
      "checks": ["ui", "render"],
      "resolutions": [[800, 600], [1280, 720]],
      "inputs": ["idle", "tab"],
      "fail_on": "error",
      "suppress": [{
        "code": "ui.child_overflow", "target": "sale-badge",
        "reason": "The badge intentionally hangs over the card edge."
      }]
    }
  }]
}
```

Pick only the relevant checks. An absent UI2 trace, missing 3D view, invalid
signal or unconfirmed matrix setting fails the case. Each axis is optional.
All combinations run, up to 64 per case.

| Axis | Values and game support |
|---|---|
| `resolutions` | Window sizes in points. The report uses captured pixel dimensions for overlays. |
| `locales` | Locale tags or `pseudo` for `en-XA`. The game must use Kin localization. |
| `ui_scales` | 0.5 to 4. Handle `--ui-scale N` and report `ui_scale` in the active scene. |
| `graphics` | `low`, `medium`, `high`, `auto`. Handle `--graphics=NAME` and report `graphics.requested`. |
| `cameras` | `stationary`, `slow_pan` (5°), `orbit` (45° around a point five units ahead), `approach` or `retreat` (one unit). These override the initial SceneSession3D camera after composition. |
| `inputs` | `idle`, `tab` (6+ frames), `controller` (12+, Start, D-pad and Back via B), `dialog` (6+, Enter, Tab and Escape), `scroll` (4+, wheel at window center). |

Use only trusted test scenes with safe actions. Input routes send fixed events
every other frame after the first layout. A game can ignore them. Use `expect`
to confirm the intended resulting state or `steps` for a separate, authored
gameplay traversal. See [Signal Siege](../examples/signal_siege/controller.json).

### Reading a finding

Open `index.html` and expand a finding. A red rectangle marks the affected
area and green shows the comparison bounds when available. Follow the link
to inspect the full frame. Each variant keeps `findings.json`, `audit.jsonl`,
`probe.json`, logs and captures. The trace can contain UI text, scene
state and mesh positions. Keep it with internal QA artifacts.

- `ui` compares solved child bounds with the parent's padded content box,
  allowing one pixel of rounding and overflow along an enabled scroll axis.
  Floating panels are checked against the viewport. Anchored overlays are
  exempt. Ordinary siblings on the same layer are checked for overlap.
  UI2 diagnostics cover text and paint overflow, invalid rectangles, duplicate
  IDs, unbalanced stacks and estimated contrast. When Pillow and the frame
  are available, low contrast warnings also require a luminance ratio below
  4.5 in the captured text rectangle, ignoring the brightest and darkest 2%
  of samples. This is a screening heuristic for flat backgrounds. Focus and hit checks need
  semantic controls and interaction regions. They flag missing traversal
  targets, stuck focus, hidden or covered controls and mismatched hit areas.
  Custom drawing without layout metadata only has pixel and draw evidence.
- `render` uses the [render probe](testing.md#render-probe) for spikes,
  flicker and likely drawing sources. It also checks for overlapping sources
  that switch order and switch back. Pillow and NumPy enable extra luminance,
  shimmer and fading trail checks on the final four frames. Use longer cases
  to give the probe time to learn normal motion.
- `scene` checks renderer fallbacks, material ranges, exposure jumps, empty
  views, camera jitter, one-frame disappearances, alternating near clipping,
  transparent ordering, shadow counts and LOD changes. Geometry checks sample
  the first submission of each view. They test opaque rigid triangles for
  positive-area overlap on nearly coincident planes (0.0001 world units).
  Mesh overlap alone is an observation. When the probe finds flicker, a
  second run samples the center of the strongest region in the first view.
  Alternating nonzero pick IDs at similar depths raise a depth conflict
  warning. Assign stable IDs and use a stationary camera for attribution.
  Multiple inset views, animated meshes, intentional fades and cached shadows
  can make these observations ambiguous.
- Structured asset, content, audio and render warnings and errors appear with
  their log messages. The frame number is zero for log-only evidence.

The verifier groups repeated findings by code and target within a variant,
keeps the most severe and highest-scoring example, and replays up to 16
leading findings for missing captures. A replay can differ if the game is
nondeterministic. Each trace is limited to 64 MiB. Geometry export stops at
24,000 triangles, instance tracing at 2,048 copies per view, and geometry
analysis at 48,000 transformed triangles or 150,000 pairs. Sibling and draw
order checks consider up to 256 siblings per layer and 128 named draws per
frame respectively. Review coverage notes before accepting a clean result.

The default `fail_on` blocks `error` findings such as child overflow and
failed simulation constraints. `warning` also blocks likely defects.
`observation` includes lower-confidence patterns. Suppressions match one
exact code and target, require a reason and leave the evidence visible.
Blocking findings fail verification and prevent a passed release receipt.

### Simulation signals

Report game-specific values from `Scene::write_report`. With `simulation`
enabled, each path reads a JSON pointer relative to the active scene's
state on every rendered frame. The optional boolean `when` resets history
whenever it is false. Use short runs with a known timestep. Choose thresholds
in the game's units. [Camp Walk](../examples/camp_walk/audit.json) checks
attachments, movement, animation events and physics queries.

```json
{
  "checks": ["simulation"],
  "signals": [
    {"name": "penetration", "path": "/max_penetration", "rule": "max", "limit": 0.02},
    {"name": "tunnel", "path": "/missed_sweep", "rule": "forbidden"},
    {"name": "foot_slide", "path": "/foot_world", "when": "/planted", "rule": "delta", "limit": 0.03},
    {"name": "attached", "path": "/prop_attached", "rule": "required"},
    {"name": "camera_clip", "path": "/camera_clearance", "rule": "min", "limit": 0.01},
    {"name": "camera_jitter", "path": "/eye", "rule": "jitter", "limit": 0.02, "severity": "warning"},
    {"name": "stuck", "path": "/position", "when": "/walking", "rule": "stalled", "limit": 0.1, "window": 30},
    {"name": "audio_peak", "path": "/peak_amplitude", "rule": "max", "limit": 1},
    {"name": "sound_burst", "path": "/sounds_played", "rule": "delta", "limit": 8},
    {"name": "entities", "path": "/entity_count", "rule": "growth", "window": 240, "limit": 0}
  ]
}
```

`min` and `max` bound scalar values. `required` and `forbidden` check booleans.
`delta` bounds the distance between successive scalars or vectors. `jitter`
detects a jump followed by a return within 10% of the limit. `stalled`
flags a path that stays within the limit of its starting point over `window`
frame intervals. `growth` bounds the net increase across that window. Match
the window to a repeated reload cycle to compare equivalent points. A
signal without an active measurement window appears in the coverage notes.

## Approve references deliberately

For the first run, package the game and use the CLI. Replace the archive path
and executable name for your build. A GPU run needs a working display and driver.

```sh
python3 tools/verify_game.py "$archive" --run camp_walk --gpu \
  --quality examples/camp_walk/quality.json --quality-out out/runs/quality --record
```

This produces a fresh run directory and a separate `.record.json` with status
`recorded`. It cannot qualify a release. After reviewing every image, seal a
new version. The command prints the digest of `approved.json`.

```sh
python3 tools/game_references.py "$record_receipt" examples/camp_walk/quality.json \
  out/runs/references/v1 --approve
python3 tools/verify_game.py "$archive" --run camp_walk --gpu \
  --quality examples/camp_walk/quality.json --references out/runs/references/v1 \
  --reference-sha256 "$reviewed_digest"
```

The manifest binds the target, renderer, suite, recording archive and image
digests. The recording archive can differ from the candidate. Keep separate
versions per driver. Use `--artifacts` when a downloaded recording directory
has moved. Store the approved directory in versioned artifact storage. For
`kin_game(QUALITY ...)`, point the suite's `references` path at the restored
directory, including its manifest. Standalone comparisons without a declaration
can also use loose images for experiments.

CI reuses the Linux shipping build. With no pin it records and compares two
runs of the same archive and warns that only repeatability was checked. To
adopt or replace an approved version, dispatch CI with `record` enabled,
review the `camp-recording` artifact, then dispatch
[Approve reviewed Camp Walk captures](../.github/workflows/game-references.yml)
on main with the recording run ID and a new version. Restrict its
`visual-approval` environment to reviewers. Copy the two values in its job
summary to repository variables `KIN_CAMP_REFERENCE_RUN` and
`KIN_CAMP_REFERENCE_SHA256`. Keep an archival copy and renew the artifact
before retention expires. An incomplete pin or missing pinned artifact fails CI.

Capture numbers are one-based, unique and increasing. A single simulation saves
the specified frames, preserving motion and temporal history. The runner checks
the scene, camera, seed and frame count and rejects recorded UI overflows.
[Kin's evaluation metrics](../tools/eval/README.md) compare full-resolution sRGB
frames without resizing. Exact RGB matching is the default. A pixel counts
once if any channel exceeds `channel_tolerance` on a 0–255 scale. Diff masks
highlight those pixels. Optional SSIM and temporal thresholds also fail the run.
Temporal error measures the mean absolute difference between reference and
candidate luminance changes across successive captures. Use consecutive frames
for flicker. `fps` defaults to 60 and describes the sequence in the score report.

Include views of shadow receivers, material highlights, dark areas, silhouettes
and text near the screen edges. Use motion around disocclusions for history
artifacts. A difference flags a changed picture. Inspect the capture and mask
to identify the cause.

## Check gameplay

The [Signal Siege suite](../examples/signal_siege/quality.json) exercises two
window sizes and languages. `user_data: true` requires the game's
`--check-user-data` round trip twice in an isolated profile. In `expect`,
use [scenario conditions](automation.md#simulation-time-and-conditions)
against the final run report, omitting `observe`. A missing counter cannot
satisfy equality to zero. Games can expose inventory, physics errors, dropped
events and other state through `Scene::write_report`. Nonzero process exits,
timeouts, missing text keys and reported UI overflow fail the run.

```json
{
  "schema": "kin.game-quality/1",
  "cases": [{
    "name": "restart", "scene": "Camp walk", "args": ["--demo"], "frames": 30,
    "expect": [{"path": "/scenes/0/state/level_resets", "value": 1}]
  }]
}
```

For interactive routes, use the [controller suite](../examples/signal_siege/controller.json)
with a development package built with `KIN_ENABLE_SCENE_SERVER=ON`. Its `steps`
run through `kin_test.py` and keep the scenario trace and JUnit results. Bound
each action sequence using `tick`, `wait` or `always`. The last active scene
must match `scene`. Driven steps run in a separate process from fixed-frame
`expect`, capture and budget passes. Use game-authored deterministic routes,
such as `--loop-demo`, when measuring gameplay on a shipping build. Keep the
development server disabled for players.

## Measure and compare releases

```sh
python3 tools/verify_game.py "$archive" --run camp_walk --gpu \
  --quality examples/camp_walk/quality.json --quality-out out/runs/quality \
  --hardware lab-a-vulkan-driver42 --output out/runs/quality/current.json \
  --baseline releases/previous.verify.json
```

Omit `--baseline` to establish the first measured release. Use the same
`--hardware` label for a controlled CPU, GPU, driver and power configuration.
The runner also checks platform, architecture, game, renderer, the logged
3D device when available and suite hash.
Keep the machine idle, stabilize shader caches and use multiple repetitions.
Run the same build twice to check that the threshold exceeds the noise
on this host before making a comparison a release gate.
Every repetition must meet absolute limits. A median above the previous median
by more than `max_regression_percent` (default 5) fails the comparison. A
different workload, missing requested counter or incomplete frame log fails
explicitly. Store the report with the unchanged archive it identifies.

| Limit | Measurement |
| --- | --- |
| `startup_ms` | Elapsed from scene app evaluation initialization through first present, including initial loading and shader work. Excludes process launch and earlier game setup. |
| `frame_p95_ms`, `frame_p99_ms`, `frame_max_ms` | CPU frame work through present after warmup, including blocking waits. GPU execution can overlap several frames. |
| `ram_mb` | Peak process resident memory through the last sampled frame on Linux or Windows. |
| `gpu_resources_mb` | Peak Kin-owned SDL_GPU texture, buffer and transfer payloads. Driver memory and physical VRAM usage can differ. |
| `package_mb` | Compressed player archive size. |
| `ram_growth_mb`, `gpu_growth_mb` | Positive difference in resident and Kin-owned bytes between the first measured frame and the last. Compare equivalent points in the load cycle. |
| `allocation_failures` | GPU allocation failures through the final frame. |
| `hitches` | Number of measured CPU frames above `hitch_ms`, default 50. |
| `pipeline_creation_ms` | Sum of reported graphics pipeline creation durations including parallel work. Enables debug logging. |
| `pipeline_prewarm_ms` | Time to replay the recorded pipelines at warm startup. |

All sizes use MiB. Named windows bound the worst CPU frame in inclusive,
one-based ranges, including warmup. `every` repeats a range to the end of the
run. Isolate first draws and shader preparation, scene transitions, repeated loads
and steady gameplay this way. For sustained tests, increase `frames` and
`timeout_seconds`. Each timed run gets its own `frames.jsonl` and excludes PNG
readbacks. The verification report contains measurements, scores and artifact
paths. Preserve the raw logs when investigating outliers.

### Paired runs

Use [the controlled benchmark](../examples/camp_walk/benchmark.json) for a
cold start and a longer warm route with repeated reloads. Calibrate its
illustrative limits on the target device.

```sh
python3 tools/verify_game.py "$archive" --run camp_walk --require-physical-gpu \
  --quality examples/camp_walk/benchmark.json --hardware "$runner_id" \
  --compare-archive "$previous_archive" --quality-out out/runs/performance
```

Both archives must be trusted. Each pair alternates execution order. Kin
checks the device and applies absolute limits to every candidate run. With at
least three pairs, the existing paired bootstrap estimates a 95% interval
for median percentage change. An interval wholly above the limit regresses.
An interval crossing it, insufficient pairs or intermittent zero baselines
are inconclusive. Consistent zeros pass, and a consistently positive value
against all zeros regresses. Missing counters are unsupported. All three
non-passing outcomes block staging. See `quality.status` and each budget's
`comparison` in the receipt. The previous `--baseline` mode still compares
medians from earlier receipts without paired confidence estimates.

`cache` defaults to the verification profile. `cold` gives each trial a new
Kin pipeline file and fresh cache directories for drivers honoring those
settings. `warm` primes them with one full unmeasured run first. Neither
mode clears OS caches or forces a driver to discard internal state.
The [manual benchmark workflow](../.github/workflows/game-benchmark.yml)
uses a dedicated Linux host labeled `kin-benchmark` with a working display,
trusted archives under `KIN_PACKAGES`, and a `KIN_BENCHMARK_ID` environment
variable in GitHub's protected `kin-benchmark` environment. Include the
hardware, driver and power configuration in that ID. Restrict the runner
to trusted workflows. It runs only by dispatch from main.

## Local diagnostic bundles

Use only with consent. For a windowed reproduction with a fresh profile,
run a trusted case for its configured number of frames. To process an
existing verification session offline, replace `--launch wet-camp` with
`--session path/to/case/run-1`. The latter reads the existing `session.json`,
frame log and player log without running the game.

```sh
python3 tools/game_feedback.py "$archive" --consent --launch wet-camp \
  --quality examples/camp_walk/quality.json --output out/runs/feedback-1
```

`feedback.json` contains the exit outcome, selected hardware fields, frame
and memory summaries where available. Add `--driver-version 1.2.3` when
known. For a crash, supply the matching `--symbols` ZIP and one `--pc 0x...`
per executable-relative instruction offset from a debugger or crash handler.
The tool checks archive, executable and debug hashes before using
`llvm-symbolizer`. A missing stack stays absent. A crash can lose buffered
frames. The tool ignores partial final lines. Keep debug symbols private.

`regression.json` copies the trusted route, seed, assertions and limits for
use with `--quality`. It omits visual checks tied to a different suite and
does not record player input. Add a focused assertion for the failure before
keeping the case. Review both files before sharing. Neither raw logs, save
data nor environment variables are included. No feedback is uploaded.
