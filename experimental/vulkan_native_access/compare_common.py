"""Shared bounded-run and source-frame helpers for the native Vulkan experiments."""

import csv
import json
import os
from pathlib import Path
import statistics
import subprocess
import time



def available_mib():
    for line in Path('/proc/meminfo').read_text().splitlines():
        if line.startswith('MemAvailable:'):
            return int(line.split()[1]) / 1024
    raise RuntimeError('Cannot read available memory')


def process_tree(pid):
    result = [pid]
    try:
        children = Path(f'/proc/{pid}/task/{pid}/children').read_text().split()
        for child in children:
            result.extend(process_tree(int(child)))
    except (FileNotFoundError, ProcessLookupError):
        pass
    return result


def bounded_run(command, label, root, env=None, rss_limit=1536):
    if available_mib() < 2048:
        raise RuntimeError('Less than 2 GiB RAM available; benchmark deferred')
    start = time.monotonic()
    peak = 0
    log_path = root / f'{label}.log'
    time_path = root / f'{label}.time'
    with log_path.open('w') as log:
        process = subprocess.Popen(['/usr/bin/time', '-f', '%M', '-o', str(time_path), *map(str, command)],
                                   stdout=log, stderr=subprocess.STDOUT, env=env, start_new_session=True)
        try:
            while process.poll() is None:
                rss = 0
                for pid in process_tree(process.pid):
                    try:
                        for line in Path(f'/proc/{pid}/status').read_text().splitlines():
                            if line.startswith('VmRSS:'):
                                rss += int(line.split()[1]) / 1024
                    except (FileNotFoundError, ProcessLookupError):
                        pass
                peak = max(peak, rss)
                if rss > rss_limit or available_mib() < 1024 or time.monotonic() - start > 300:
                    raise RuntimeError(f'{label}: exceeded RAM or time limit ({rss:.0f} MiB RSS)')
                time.sleep(0.1)
        except BaseException:
            import signal
            os.killpg(process.pid, signal.SIGTERM)
            try:
                process.wait(timeout=5)
            except subprocess.TimeoutExpired:
                os.killpg(process.pid, signal.SIGKILL)
                process.wait()
            raise
    if time_path.exists():
        for line in time_path.read_text().splitlines():
            if line.isdigit():
                peak = max(peak, int(line) / 1024)
    if process.returncode:
        raise RuntimeError(f'{label} failed ({process.returncode}): {log_path.read_text()[-4000:]}')
    result = {'command': list(map(str, command)), 'peak_rss_mib': peak, 'elapsed_seconds': time.monotonic() - start}
    (root / f'{label}.process.json').write_text(json.dumps(result, indent=2) + '\n')
    print(f'{label}: {result["elapsed_seconds"]:.1f}s, peak RSS {peak:.1f} MiB', flush=True)
    return result


def percentile(values, percent):
    return sorted(values)[(len(values) - 1) * percent // 100]


def load_csv(path):
    with path.open() as stream:
        return list(csv.DictReader(stream))


def distribution(values):
    return {"samples": len(values), "p50": percentile(values, 50),
            "p95": percentile(values, 95), "mean": statistics.mean(values)}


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
