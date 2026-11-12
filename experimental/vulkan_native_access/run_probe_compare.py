#!/usr/bin/env python3
"""Bounded room comparison: voxel/triangle-hit GI, fixed probes and raster direct shadows."""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'examples/blockfield'))
from run_ray_compare import distribution, load_csv
from run_render_compare import bounded_run
from run_scene_compare import gpu_snapshot


def check(prefix, mode, frames, rays=64):
    state = json.loads(prefix.with_suffix('.json').read_text())
    rows = load_csv(prefix.with_suffix('.csv'))
    samples = load_csv(Path(str(prefix) + '.gpu.csv'))
    assert state['mode'] == mode and state['frames'] == frames and not state['native_error']
    assert state['rays_per_probe'] == rays
    assert len(rows) == frames
    for r in rows:
        frame = int(r['frame'])
        assert int(r['phase']) == (0 if frame < 120 else 1 if frame < 240 else 2)
        assert int(r['ray_gi_active']) == int(mode == 'rt')
        assert int(r['gi_resolved']) == int(mode != 'off')
        assert int(r['gi_rays']) == (0 if mode == 'off' else 1728*rays)
        if mode == 'rt':
            assert int(r['native_bytes']) == 32*1048576 and int(r['allocations']) == 2 and int(r['frees']) == 0
            if frame >= 96:
                assert all(r[k] == rows[95][k] for k in ('allocations', 'frees', 'as_creations', 'descriptors'))
    seen = set()
    for s in samples:
        source, observed, mask = (int(s[k]) for k in ('source_frame', 'observed_frame', 'mask'))
        assert 0 <= source < observed < frames and source not in seen
        seen.add(source)
        assert bool(mask & 16) == (mode != 'off')
        expected_blas = int(mode == 'rt' and source == 0)
        expected_tlas = int(mode == 'rt' and source in (0, 120))
        assert int(s['blas_builds']) == expected_blas and int(s['tlas_builds']) == expected_tlas
        for phase in ('sun', 'geometry', 'blas', 'tlas', 'gather', 'main', 'output', 'view'):
            assert math.isfinite(float(s[phase+'_ms'])) and float(s[phase+'_ms']) >= 0
        if mode == 'rt':
            for p in ('blas', 'tlas'):
                assert int(s[p+'_builds']) == int(rows[source+1][p+'_builds']) - int(rows[source][p+'_builds'])
    missing = [i for i in range(frames) if i not in seen]
    assert len(missing) <= 16 and (not missing or missing == list(range(missing[0], frames)))
    measured = [s for s in samples if int(s['source_frame']) >= 96]
    assert len(measured) >= max(0, frames-112)
    return dict(state=state, unobserved_tail_frames=missing,
                phases={p: distribution([float(s[p+'_ms']) for s in measured])
                        for p in ('gather', 'blas', 'tlas', 'view')} if measured else {})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--repeats', type=int, default=2)
    parser.add_argument('--width', type=int, default=480)
    parser.add_argument('--rays', type=int, default=64, choices=range(16,257), metavar='16..256')
    parser.add_argument('--skip-captures', action='store_true')
    args = parser.parse_args()
    assert 1 <= args.repeats <= 4 and 96 <= args.width <= 1280
    binary, out = args.binary.resolve(), args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    env = dict(os.environ, KIN_RENDER_BACKEND='gpu', KIN_REQUIRE_GPU_TESTS='1', SDL_VIDEO_DRIVER='x11', SDL_AUDIO_DRIVER='dummy')
    runs, pairs = [], []
    metadata = dict(binary=str(binary), binary_sha256=hashlib.file_digest(binary.open('rb'), 'sha256').hexdigest(),
        width=args.width, rays_per_probe=args.rays, attempted_primary_rays=1728*args.rays, frames=360, warmup=96, runs=runs, pairs=pairs,
        timing_quality='GPU exclusivity unverified; inspect telemetry; contention makes timings provisional',
        scope='Triangle gather retains voxel placement and probe update/resolve; native beauty skips voxel lighting; opaque uniform diffuse materials')
    for repeat in range(args.repeats):
        profiles = ('off', 'voxel', 'rt') if repeat % 2 == 0 else ('rt', 'voxel', 'off')
        sources = {}
        for mode in profiles:
            name = f'r{repeat}-{mode}'
            prefix = out / name
            (out / (name+'.gpu-before.txt')).write_text(gpu_snapshot())
            process = bounded_run([binary, '--gi-room', mode, prefix, '360', str(args.width), str(args.rays)], name, out, env=env, rss_limit=3072)
            (out / (name+'.gpu-after.txt')).write_text(gpu_snapshot())
            runs.append(dict(name=name, process=process, **check(prefix, mode, 360, args.rays)))
            sources[mode] = load_csv(prefix.with_suffix('.csv'))
        for a, b in zip(sources['voxel'], sources['rt']):
            assert all(a[k] == b[k] for k in ('frame', 'phase', 'triangles', 'gi_rays', 'gi_probes', 'shadow_draws', 'shadow_cached'))
        sample = {mode: {int(s['source_frame']): s for s in load_csv(out / f'r{repeat}-{mode}.gpu.csv')
                         if int(s['source_frame']) >= 96} for mode in ('voxel', 'rt')}
        common = sorted(sample['voxel'].keys() & sample['rt'].keys())
        assert len(common) >= 248
        pairs.append(dict(repeat=repeat, common_source_frames=len(common),
            metrics={phase: {mode: distribution([float(sample[mode][i][phase+'_ms']) for i in common]) for mode in ('voxel','rt')}
                     for phase in ('gather','view')}))
        (out/'results.json').write_text(json.dumps(metadata, indent=2)+'\n')
    # save_image writes deterministic PNGs without per-run metadata. Equal output
    # here would make the benchmark a no-op GI test despite successful counters.
    for repeat in range(args.repeats):
        images = [(out/f'r{repeat}-{mode}.png').read_bytes() for mode in ('off','voxel','rt')]
        assert len(set(images)) == 3, 'room must show indirect lighting and distinct gather results'
    if not args.skip_captures:
        for frames in (96, 128, 240, 248):
            for mode in ('off','voxel','rt'):
                name = f'capture-{frames}-{mode}'
                prefix = out/name
                bounded_run([binary,'--gi-room',mode,prefix,str(frames),str(args.width),str(args.rays)],name,out,env=env,rss_limit=3072)
                check(prefix,mode,frames,args.rays)
            assert len({(out/f'capture-{frames}-{mode}.png').read_bytes() for mode in ('off','voxel','rt')}) == 3
    print('PASS probe room: matched geometry/probes/raster shadows, native cache, movement and material updates',flush=True)


if __name__ == '__main__':
    main()
