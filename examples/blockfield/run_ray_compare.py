#!/usr/bin/env python3
"""Compare the actual streamed Blockfield route with raster and experimental RT sun shadows.

Uses the existing sequential/RAM-bounded runner. Run inside an X11 display (xvfb-run
with a 2560x1440 screen is sufficient). No terrain snapshot or alternative mesher.
"""
import argparse
import csv
import hashlib
import json
import math
import os
from pathlib import Path
import statistics

from run_render_compare import bounded_run, percentile


def load_csv(path):
    with path.open() as stream:
        return list(csv.DictReader(stream))


def distribution(values):
    return {"samples": len(values), "p50": percentile(values, 50),
            "p95": percentile(values, 95), "mean": statistics.mean(values)}


def verify_rows(rows, mode, label):
    assert rows and int(rows[-1]["resident_chunks"]) <= 49, label
    assert all(int(r["ray_active"]) == int(mode == "rt") and not r["ray_fallback"] for r in rows), label
    if mode != "rt":
        return 0, 0
    stable = moving = 0
    for index in range(2, len(rows)):
        current, previous, before = rows[index], rows[index-1], rows[index-2]
        # Build counters observe successful submission on the following render.
        if all(previous[k] == before[k] for k in ("mesh_revision", "chunks_evicted")):
            assert all(current[k] == previous[k] for k in ("blas_builds", "tlas_builds")), (label, index, "unexpected AS build")
            stable += 1
            moving += any(current[k] != previous[k] for k in ("camera_x", "camera_y", "camera_z"))
    assert stable > 20, (label, "camera-only reuse coverage")
    assert 0 <= int(rows[-1]["mesh_revision"]) - int(rows[-1]["blas_builds"]) <= 1, (label, "mesh builds not represented")
    assert max(int(r["native_peak_bytes"]) for r in rows) <= 32*1024*1024, label
    assert all(int(r["native_allocations"]) == 2 and int(r["native_frees"]) == 0 for r in rows), (label, "native memory churn")
    assert all(int(r["descriptor_sets"]) == 64 for r in rows), (label, "descriptor churn")
    return stable, moving


def compare_rows(left, right):
    assert len(left) == len(right)
    # Main visibility and the actual world/stream/edit state must agree. Sun shadow
    # pixels may differ because hard ray visibility and filtered cascades differ.
    keys = ("frame", "step", "resident_chunks", "triangles", "draws", "resident_mesh_bytes", "edits",
            "chunks_built", "chunks_evicted", "mesh_revision", "blocks_changed", "world_hash",
            "camera_x", "camera_y", "camera_z", "camera_yaw", "camera_pitch", "camera_fov")
    for index, (a, b) in enumerate(zip(left, right)):
        for key in keys:
            assert a[key] == b[key], (index, key, a[key], b[key])


def summarize_gpu(path, rows, state, mode, label):
    samples = load_csv(path)
    assert state['timestamp_supported'] and not state['timestamp_error'], (label, state)
    assert state['timestamp_query_pools'] == 1 and state['timestamp_skipped'] == 0, label
    assert all(int(r['timestamp_query_pools']) == 1 and int(r['timestamp_skipped']) == 0 for r in rows), label
    phases = ['sun', 'geometry', 'blas', 'tlas', 'rays', 'main', 'output', 'view']
    seen, measured = set(), []
    for sample in samples:
        source, observed, mask = (int(sample[k]) for k in ['source_frame', 'observed_frame', 'mask'])
        assert 0 <= source < observed < len(rows) and source not in seen, (label, source, observed)
        seen.add(source)
        assert mask & (1 << 7) and mask & (1 << 5) and mask & (1 << 6) and mask < 256, label
        for phase in phases:
            value = float(sample[phase+'_ms'])
            assert math.isfinite(value) and value >= 0, (label, source, phase)
        assert sum(float(sample[p+'_ms']) for p in phases[:-1]) <= float(sample['view_ms']) + .001, (label, source, 'overlapping phase sum')
        if mode == 'rt':
            assert mask & (1 << 1) and mask & (1 << 4) and not mask & 1, label
            for phase, index in [('blas', 2), ('tlas', 3)]:
                builds = int(sample[phase+'_builds'])
                assert bool(mask & (1 << index)) == bool(builds), (label, source, phase)
                assert builds == int(rows[source+1][phase+'_builds']) - int(rows[source][phase+'_builds']), (label, source, phase, 'source build attribution')
        else:
            assert not mask & 30 and not int(sample['blas_builds']) and not int(sample['tlas_builds']), label
        if source >= 180:
            measured.append(sample)
    assert len(measured) >= len(rows)-180-16, (label, 'insufficient completed source frames', len(measured))
    result = dict(method='Vulkan bottom-of-pipe boundary timestamps', source_frames_attributed=True, percentiles_valid=True,
                  timestamp_period_ns=state['timestamp_period_ns'], timestamp_valid_bits=state['timestamp_valid_bits'],
                  samples=len(measured), requested_samples=len(rows)-180, query_pools=1, skipped=0,
                  unobserved_tail_frames=[i for i in range(180, len(rows)) if i not in seen], phases={})
    missing = result['unobserved_tail_frames']
    assert not missing or missing == list(range(missing[0], len(rows))), (label, 'interior source-frame gap')
    for index, phase in enumerate(phases):
        active = [float(s[phase+'_ms']) for s in measured if int(s['mask']) & (1 << index)]
        result['phases'][phase] = dict(active_frames=len(active),
            mean_over_all_source_frames_ms=sum(active)/len(measured),
            active_frame_ms=distribution(active) if active else None)
    for name, build in [('build_frames', True), ('reuse_frames', False)]:
        subset = [s for s in measured if bool(int(s['blas_builds']) or int(s['tlas_builds'])) == build]
        if subset:
            result[name] = {phase: distribution([float(s[phase+'_ms']) for s in subset]) for phase in phases}
            result[name]['as_builds'] = distribution([float(s['blas_ms'])+float(s['tlas_ms']) for s in subset])
    return result



def compare_gpu_policies(trace_path, build_path):
    trace = {int(s['source_frame']): s for s in load_csv(trace_path) if int(s['source_frame']) >= 180}
    build = {int(s['source_frame']): s for s in load_csv(build_path) if int(s['source_frame']) >= 180}
    common = sorted(trace.keys() & build.keys())
    assert len(common) >= max(len(trace), len(build))-16, 'insufficient shared GPU source frames'
    for source in common:
        for key in ('mask', 'blas_builds', 'tlas_builds'):
            assert trace[source][key] == build[source][key], (source, key, 'policy source attribution')
    result = dict(common_source_frames=len(common), cohorts={})
    for name, condition in [('all', lambda s: True),
                            ('build', lambda s: int(s['blas_builds']) or int(s['tlas_builds'])),
                            ('reuse', lambda s: not (int(s['blas_builds']) or int(s['tlas_builds'])))]:
        sources = [source for source in common if condition(trace[source])]
        if not sources:
            continue
        cohort = {}
        for metric in ('blas', 'tlas', 'rays', 'main', 'view', 'as_plus_rays'):
            def value(sample):
                if metric == 'as_plus_rays':
                    return sum(float(sample[p+'_ms']) for p in ('blas', 'tlas', 'rays'))
                return float(sample[metric+'_ms'])
            a = [value(trace[source]) for source in sources]
            b = [value(build[source]) for source in sources]
            cohort[metric] = dict(trace=distribution(a), build=distribution(b),
                                  build_minus_trace_ms=distribution([y-x for x,y in zip(a,b)]))
        result['cohorts'][name] = cohort
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("binary", type=Path)
    parser.add_argument("output", type=Path)
    parser.add_argument("--frames", type=int, default=900, help="measured frames after the game's 180-frame warm-up")
    parser.add_argument("--repeats", type=int, default=2)
    parser.add_argument("--heights", type=int, nargs="+", choices=[720, 1440], default=[720, 1440])
    parser.add_argument("--skip-captures", action="store_true")
    parser.add_argument("--profile", action="store_true", help="record CPU source scopes (KIN_ENABLE_PROFILING=ON)")
    parser.add_argument("--gpu-timestamps", action="store_true", help="record source-attributed Vulkan GPU pass timings")
    parser.add_argument("--compare-blas", action="store_true", help="compare RT fast-trace/fast-build BLAS; enables GPU timestamps")
    args = parser.parse_args()
    args.gpu_timestamps = args.gpu_timestamps or args.compare_blas
    if not 240 <= args.frames <= 4800 or not 1 <= args.repeats <= 4:
        parser.error("use 240..4800 frames and 1..4 repeats")
    root = args.output.resolve()
    root.mkdir(parents=True, exist_ok=True)
    binary = args.binary.resolve()
    env = dict(os.environ, KIN_RENDER_BACKEND="gpu", KIN_REQUIRE_GPU_TESTS="1", SDL_VIDEO_DRIVER="x11",
               SDL_AUDIO_DRIVER="dummy", XDG_DATA_HOME=str(root/"user-data"))
    runs, pairs = [], []
    variants = ['trace', 'build'] if args.compare_blas else ['raster', 'rt']
    for height in args.heights:
        width = height * 16 // 9
        for repeat in range(1, args.repeats+1):
            paired = {}
            modes = variants if repeat % 2 else list(reversed(variants))
            for mode in modes:
                shadow_mode = 'rt' if args.compare_blas else mode
                label = f"{height}p-{repeat}-{mode}"
                metrics = root / f"{label}.csv"
                report = root / f"{label}.json"
                telemetry = root / f"{label}.jsonl"
                command = [binary, "--shadow-mode", shadow_mode, "--distance", "3", "--benchmark", "--headless",
                           "--frames", str(180+args.frames), "--seed", "1", "--width", str(width), "--height", str(height),
                           "--metrics", metrics, "--report", report]
                if args.compare_blas:
                    command += ['--blas-mode', mode]
                if args.profile:
                    command += ["--profile-lines", "--profile-json="+str(root / f"{label}.profile.json")]
                if args.gpu_timestamps:
                    command += ['--gpu-metrics', root / f'{label}.gpu.csv']
                # End-of-run captures are untimed shutdown work, after the telemetry rows.
                if repeat == 1 and not args.skip_captures:
                    command += ["--screenshot="+str(root / f"{label}.png")]
                process = bounded_run(command, label, root,
                                      env=dict(env, KIN_EVAL_FRAME_LOG=str(telemetry)), rss_limit=3072)
                rows = load_csv(metrics)
                if args.profile:
                    profile = json.loads((root / f"{label}.profile.json").read_text())
                    if not any(s["name"] == "render3d.scene" for s in profile["samples"]):
                        raise RuntimeError("CPU source scopes missing: build with KIN_ENABLE_PROFILING=ON")
                state = json.loads(report.read_text())["scenes"][0]["state"]
                assert len(rows) == 180+args.frames == state["frames_rendered"], label
                assert state["warmup_frames"] == 180 and state["shadow_comparison"] == shadow_mode, label
                assert state["samples_used"] == 1 and not state["taa_dispatches"] and not state["contact_dispatches"], label
                if args.compare_blas:
                    assert state['blas_mode'] == mode and state['blas_fast_build'] == (mode == 'build'), label
                stable, moving = verify_rows(rows, shadow_mode, label)
                if shadow_mode == "rt":
                    assert moving > 20, (label, "moving-camera reuse coverage")
                measured = rows[180:]
                assert int(measured[-1]["blocks_changed"]) > int(measured[0]["blocks_changed"]), label
                assert int(measured[-1]["chunks_evicted"]) > int(measured[0]["chunks_evicted"]), label
                assert int(measured[-1]["mesh_revision"]) > int(measured[0]["mesh_revision"]), label
                frames = [json.loads(line) for line in telemetry.read_text().splitlines()]
                assert len(frames) == len(rows), label
                changed, unchanged = [], []
                for index in range(180, len(rows)):
                    source_changed = any(rows[index][k] != rows[index-1][k] for k in ("mesh_revision", "chunks_evicted"))
                    (changed if source_changed else unchanged).append(float(rows[index]["cpu_render_ms"]))
                result = dict(label=label, mode=shadow_mode, blas_mode=mode if args.compare_blas else "trace", width=width, height=height, repeat=repeat,
                              unchanged_source_reuse_frames=stable, camera_only_reuse_frames=moving, process=process,
                              cpu_frame_work_ms=distribution([r["cpu"]["work_ms"] for r in frames[180:]]),
                              frame_interval_ms=distribution([r["cpu"]["interval_ms"] for r in frames[180:]]),
                              cpu_render_ms=distribution([float(r["cpu_render_ms"]) for r in measured]),
                              cpu_render_source_change_ms=distribution(changed),
                              cpu_render_unchanged_source_ms=distribution(unchanged),
                              native_peak_bytes=max(int(r["native_peak_bytes"]) for r in rows),
                              world_hash=state["world_hash"], blocks_changed=state["blocks_changed"],
                              chunks_evicted=state["chunks_evicted"], blas_builds=int(rows[-1]["blas_builds"]),
                              tlas_builds=int(rows[-1]["tlas_builds"]),
                              native_allocations=int(rows[-1]["native_allocations"]),
                              native_frees=int(rows[-1]["native_frees"]),
                              measured_blas_creations=int(rows[-1]["blas_creations"])-int(rows[179]["blas_creations"]),
                              measured_tlas_creations=int(rows[-1]["tlas_creations"])-int(rows[179]["tlas_creations"]),
                              descriptor_sets=int(rows[-1]["descriptor_sets"]),
                              slot_reuses=int(rows[-1]["slot_reuses"]),
                              gpu_timing={"method":"delayed fence completion estimate", "source_frame":None,
                                          "percentiles_valid":False,
                                          "sample_serials_observed":len({r["gpu_sample_serial"] for r in measured})})
                if args.gpu_timestamps:
                    result['gpu_timing'] = summarize_gpu(root / f'{label}.gpu.csv', rows, state, shadow_mode, label)
                if args.compare_blas:
                    assert result['measured_blas_creations'] == result['measured_tlas_creations'] == 0, (label, 'warmed object churn')
                runs.append(result)
                paired[mode] = rows
                (root / "runs.json").write_text(json.dumps(runs, indent=2)+"\n")
                print(f'{label}: CPU frame work p50 {result["cpu_frame_work_ms"]["p50"]:.3f} ms, '
                      f'interval p50 {result["frame_interval_ms"]["p50"]:.3f} ms', flush=True)
            compare_rows(paired[variants[0]], paired[variants[1]])
            pair = dict(height=height, repeat=repeat, matching_world_stream_edits_camera_and_main_visibility=True)
            if args.compare_blas:
                pair['gpu_comparison'] = compare_gpu_policies(root / f'{height}p-{repeat}-trace.gpu.csv',
                                                             root / f'{height}p-{repeat}-build.gpu.csv')
            pairs.append(pair)
            (root / "pairs.json").write_text(json.dumps(pairs, indent=2)+"\n")
        if not args.skip_captures:
            captures = {}
            for mode in variants:
                shadow_mode = 'rt' if args.compare_blas else mode
                label = f"{height}p-stationary-{mode}"
                command = [binary, "--shadow-mode", shadow_mode, "--distance", "3", "--benchmark", "--headless", "--frames", "180",
                           "--width", str(width), "--height", str(height), "--seed", "1",
                           "--metrics", root / f"{label}.csv", "--report", root / f"{label}.json",
                           "--screenshot="+str(root / f"{label}.png")]
                if args.compare_blas:
                    command += ['--blas-mode', mode]
                bounded_run(command, label, root, env=env, rss_limit=3072)
                captures[mode] = load_csv(root / f"{label}.csv")
                verify_rows(captures[mode], shadow_mode, label)
            compare_rows(captures[variants[0]], captures[variants[1]])
    metadata = dict(binary=str(binary), binary_sha256=hashlib.file_digest(binary.open("rb"),"sha256").hexdigest(),
                    frames=args.frames, repeats=args.repeats, heights=args.heights, native_budget_bytes=32*1024*1024,
                    captures=not args.skip_captures,
                    cpu_source_profiles=args.profile,
                    gpu_timestamps=args.gpu_timestamps, compare_blas=args.compare_blas,
                    timing="CPU work/intervals include gameplay and present; optional GPU query boundaries are separately source-attributed and may perturb overlap",
                    pairs=pairs, runs=runs)
    (root / "summary.json").write_text(json.dumps(metadata,indent=2)+"\n")
    print("PASS Blockfield paired route: RT admission, cache reuse, terrain edits, streaming and matched source state",flush=True)


if __name__ == "__main__":
    main()
