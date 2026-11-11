#!/usr/bin/env python3
"""Bounded opaque Bistro BLAS-policy or raster/RT shadow comparison."""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import statistics
import shutil
import subprocess
import sys

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'examples/blockfield'))
from run_ray_compare import compare_gpu_policies, distribution, load_csv
from run_render_compare import bounded_run


def sha(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def gpu_snapshot():
    if not shutil.which('nvidia-smi'):
        return 'NVIDIA telemetry unavailable; GPU exclusivity unverified'
    result = subprocess.run(['nvidia-smi'], capture_output=True, text=True, timeout=10)
    return result.stdout + result.stderr


def verify(prefix, frames, cadence, triangles, mode='rt'):
    state = json.loads(prefix.with_suffix('.json').read_text())
    rows = load_csv(prefix.with_suffix('.csv'))
    samples = load_csv(Path(str(prefix) + '.gpu.csv'))
    assert len(rows) == frames + 180 and state['triangles'] == triangles and state['meshes'] == 4
    ray = mode == 'rt'
    assert state['shadow_mode'] == mode
    assert state['native_allocations'] == (2 if ray else 0) and state['native_frees'] == 0
    assert state['replacements'] == ((len(rows) - 1) // cadence if cadence else 0)
    baseline = rows[179]
    for frame, row in enumerate(rows):
        replacement = (frame // cadence - 1) % 4 if cadence and frame and frame % cadence == 0 else -1
        assert int(row['frame']) == frame and int(row['replaced_mesh']) == replacement
        assert int(row['triangles']) == triangles and int(row['native_bytes']) == state['native_bytes']
        assert int(row['allocations']) == (2 if ray else 0) and int(row['frees']) == 0
        assert int(row['descriptors']) == (64 if ray else 0) and int(row['ray_active']) == int(ray)
        if not ray:
            assert int(row['native_bytes']) == 0 and int(row['shadow_cascades']) == 4
            assert bool(int(row['shadow_cached'])) != bool(int(row['shadow_draws']))
            if frame >= 2 and replacement < 0 and int(rows[frame - 1]['replaced_mesh']) < 0:
                assert int(row['shadow_cached']) == 1
        if frame >= 180:
            assert all(row[key] == baseline[key] for key in ('blas_creations', 'tlas_creations'))
    seen = set()
    phases = ['sun', 'geometry', 'blas', 'tlas', 'rays', 'main', 'output', 'view']
    for s in samples:
        source, observed, mask = (int(s[k]) for k in ('source_frame', 'observed_frame', 'mask'))
        assert 0 <= source < observed < len(rows) and source not in seen
        seen.add(source)
        expected = (4 if source == 0 else int(int(rows[source]['replaced_mesh']) >= 0)) if ray else 0
        assert int(s['blas_builds']) == expected and int(s['tlas_builds']) == int(bool(expected))
        wanted_mask = (254 if expected else 242) if ray else 224 + int(int(rows[source]['shadow_draws']) > 0)
        assert mask == wanted_mask, (source, mask, wanted_mask)
        for p in phases:
            assert math.isfinite(float(s[p + '_ms'])) and float(s[p + '_ms']) >= 0
        assert sum(float(s[p + '_ms']) for p in phases[:-1]) <= float(s['view_ms']) + .001
        for p in ('blas', 'tlas'):
            assert int(s[p + '_builds']) == int(rows[source + 1][p + '_builds']) - int(rows[source][p + '_builds'])
    missing = [i for i in range(len(rows)) if i not in seen]
    assert len(missing) <= 16 and (not missing or missing == list(range(missing[0], len(rows))))
    assert len([s for s in samples if int(s['source_frame']) >= 180]) >= frames - 16
    return {'state': state, 'unobserved_tail_frames': missing,
            'mesh_upload_ms': distribution([float(r['mesh_upload_ms']) for r in rows[180:] if int(r['replaced_mesh']) >= 0])
            if cadence else None}


def compare_raster_rt(raster_path, rt_path, rows):
    raster = {int(s['source_frame']): s for s in load_csv(raster_path) if int(s['source_frame']) >= 180}
    rt = {int(s['source_frame']): s for s in load_csv(rt_path) if int(s['source_frame']) >= 180}
    common = sorted(raster.keys() & rt.keys())
    assert common and len(common) >= max(len(raster), len(rt)) - 16, 'insufficient shared source frames'
    result = dict(common_source_frames=len(common), cohorts={})
    for name, condition in [('all', lambda source: True),
                            ('replacement', lambda source: int(rows[source]['replaced_mesh']) >= 0),
                            ('reuse', lambda source: int(rows[source]['replaced_mesh']) < 0),
                            ('confirmation', lambda source: int(rows[source]['replaced_mesh']) < 0 and int(rows[source - 1]['replaced_mesh']) >= 0),
                            ('settled', lambda source: int(rows[source]['replaced_mesh']) < 0 and int(rows[source - 1]['replaced_mesh']) < 0)]:
        sources = [source for source in common if condition(source)]
        if not sources:
            continue
        cohort = {}
        for metric in ('sun', 'geometry', 'blas', 'tlas', 'rays', 'main', 'output', 'view', 'shadow_work'):
            def value(sample):
                if metric == 'shadow_work':
                    return sum(float(sample[p + '_ms']) for p in ('sun', 'geometry', 'blas', 'tlas', 'rays'))
                return float(sample[metric + '_ms'])
            a = [value(raster[source]) for source in sources]
            b = [value(rt[source]) for source in sources]
            cohort[metric] = dict(raster=distribution(a), rt=distribution(b),
                                  rt_minus_raster_ms=distribution([y - x for x, y in zip(a, b)]))
        result['cohorts'][name] = cohort
    return result


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('binary', type=Path)
    parser.add_argument('geometry', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--triangles', type=int, nargs='+', default=[100000, 500000, 1000000])
    parser.add_argument('--cadences', type=int, nargs='+', default=[0, 1, 4, 16, 60])
    parser.add_argument('--frames', type=int, default=600)
    parser.add_argument('--repeats', type=int, default=3)
    parser.add_argument('--height', type=int, choices=[720, 1440], default=720)
    parser.add_argument('--provisional', action='store_true', help='label known concurrent GPU work; no policy recommendation')
    parser.add_argument('--compare-raster', action='store_true', help='compare cached four-cascade raster shadows against RT fast-trace')
    args = parser.parse_args()
    assert 240 <= args.frames <= 4800 and 1 <= args.repeats <= 4
    assert all(c in (0, 1, 4, 16, 60) for c in args.cadences)
    binary, geometry, out = args.binary.resolve(), args.geometry.resolve(), args.output.resolve()
    out.mkdir(parents=True, exist_ok=True)
    provenance = json.loads((geometry / 'provenance.json').read_text())
    for entry in provenance['outputs']:
        model = geometry / Path(entry['path']).name
        assert sha(model) == entry['gltf_sha256'] and sha(model.with_suffix('.bin')) == entry['buffer_sha256']
    env = dict(os.environ, KIN_RENDER_BACKEND='gpu', KIN_REQUIRE_GPU_TESTS='1',
               SDL_VIDEO_DRIVER='x11', SDL_AUDIO_DRIVER='dummy', XDG_DATA_HOME=str(out / 'user-data'))
    pairs, runs, captures = [], [], {}
    metadata = {'binary': str(binary), 'binary_sha256': sha(binary), 'geometry': provenance,
                'frames': args.frames, 'warmup': 180, 'repeats': args.repeats, 'height': args.height,
                'native_budget_bytes': 512 * 1048576, 'runs': runs, 'pairs': pairs,
                'compare_raster': args.compare_raster,
                'raster_shadows': dict(cascades=4, resolution=2048, distance=250, cache=True),
                'timing_quality': 'provisional: known concurrent GPU work' if args.provisional else 'GPU exclusivity unverified; inspect telemetry',
                'timing': 'source-matched Vulkan boundary intervals; one quarter of geometry replaced per event; '
                          'mesh uploads separately timed on CPU; no timed readbacks or added GPU waits'}
    for repeat in range(args.repeats):
        # Reverse the case order as well as policy order to expose thermal/order effects.
        cases = [(t, c) for t in args.triangles for c in args.cadences]
        if repeat % 2:
            cases.reverse()
        for triangles, cadence in cases:
            model = geometry / f'bistro-{triangles}.gltf'
            prefixes = {}
            variants = ('raster', 'rt') if args.compare_raster else ('trace', 'build')
            for policy in (variants if repeat % 2 == 0 else variants[::-1]):
                mode = policy if args.compare_raster else 'rt'
                label = f'{triangles}-c{cadence}-r{repeat}-{policy}'
                prefix = out / label
                prefixes[policy] = prefix
                command = [binary, '--model', model, '--out', prefix, '--shadow-mode', mode,
                           '--blas-mode', 'trace' if args.compare_raster else policy,
                           '--cadence', str(cadence), '--frames', str(args.frames), '--height', str(args.height),
                           '--width', str(args.height * 16 // 9)]
                # One image per case/policy, after all timed rendering.
                if repeat == 0:
                    command += ['--screenshot', prefix.with_suffix('.png')]
                (out / (label + '.gpu-before.txt')).write_text(gpu_snapshot())
                process = bounded_run(command, label, out, env=env, rss_limit=3072)
                (out / (label + '.gpu-after.txt')).write_text(gpu_snapshot())
                runs.append(dict(name=label, triangles=triangles, cadence=cadence, repeat=repeat, policy=policy,
                                 process=process, **verify(prefix, args.frames, cadence, triangles, mode)))
                if repeat == 0 and args.compare_raster:
                    digest = sha(prefix.with_suffix('.png'))
                    key = triangles, policy
                    assert captures.setdefault(key, digest) == digest, 'replacement cadence changed image content'
            if repeat == 0 and not args.compare_raster:
                assert sha(prefixes['trace'].with_suffix('.png')) == sha(prefixes['build'].with_suffix('.png')), 'policy images differ'
            a, b = (load_csv(prefixes[p].with_suffix('.csv')) for p in variants)
            assert all(all(x[k] == y[k] for k in ('frame', 'replaced_mesh', 'triangles')) for x, y in zip(a, b))
            if args.compare_raster:
                comparison = compare_raster_rt(Path(str(prefixes['raster']) + '.gpu.csv'),
                                               Path(str(prefixes['rt']) + '.gpu.csv'), a)
            else:
                comparison = compare_gpu_policies(Path(str(prefixes['trace']) + '.gpu.csv'),
                                                   Path(str(prefixes['build']) + '.gpu.csv'))
            pairs.append(dict(triangles=triangles, cadence=cadence, repeat=repeat, **comparison))
            (out / 'results.json').write_text(json.dumps(metadata, indent=2) + '\n')
    summary = []
    for triangles in args.triangles:
        for cadence in args.cadences:
            group = [p['cohorts']['all'] for p in pairs if p['triangles'] == triangles and p['cadence'] == cadence]
            row = dict(triangles=triangles, cadence=cadence, repeats=len(group))
            metrics = ('sun', 'geometry', 'blas', 'tlas', 'rays', 'main', 'output', 'view', 'shadow_work') if args.compare_raster else ('blas', 'tlas', 'rays', 'main', 'view', 'as_plus_rays')
            for metric in metrics:
                row[metric] = {policy: statistics.median(p[metric][policy]['mean'] for p in group) for policy in variants}
                delta = 'rt_minus_raster_ms' if args.compare_raster else 'build_minus_trace_ms'
                row[metric]['paired_mean_deltas_ms'] = [p[metric][delta]['mean'] for p in group]
            summary.append(row)
    (out / 'summary.json').write_text(json.dumps(summary, indent=2) + '\n')
    print(f'PASS {len(pairs)} source-matched pairs; native memory/AS/descriptor stability; '
          + ('raster/RT captures retained for quality inspection' if args.compare_raster else 'capture parity'), flush=True)


if __name__ == '__main__':
    main()
