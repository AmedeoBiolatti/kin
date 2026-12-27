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

A case can have only captures, only budgets or both. Use short visual cases
and longer performance cases to avoid replaying a long benchmark for screenshots.
A case's `budgets` overrides individual suite limits. The default is one run
with a 300-second timeout, no warmup and seed 7.

## Approve references deliberately

For the first run, package the game and use the CLI. Replace the archive path
and executable name for your build. A GPU run needs a working display and driver.

```sh
python3 tools/verify_game.py "$archive" --run camp_walk --gpu \
  --quality examples/camp_walk/quality.json --quality-out out/runs/quality --record
```

This produces a fresh run directory and a separate `.record.json` with status
`recorded`. It cannot qualify a release. Inspect the PNGs, then copy only approved
files into the reference folder relative to the suite. For example, the overview
expects `references/camp-overview/frame-4.png`. Keep driver-specific references
separate. No run overwrites approved frames. Omit `--record` for the actual check.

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

All sizes use MiB. Named windows bound the worst CPU frame in inclusive,
one-based ranges, including warmup. `every` repeats a range to the end of the
run. Isolate first draws and shader preparation, scene transitions, repeated loads
and steady gameplay this way. For sustained tests, increase `frames` and
`timeout_seconds`. Each timed run gets its own `frames.jsonl` and excludes PNG
readbacks. The verification report contains measurements, scores and artifact
paths. Preserve the raw logs when investigating outliers.
