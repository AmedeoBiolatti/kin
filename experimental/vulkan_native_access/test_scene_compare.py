"""Asset-free checks of raster cache admission and source-matched timing reports."""
import csv
import json
from pathlib import Path
import tempfile
import unittest

from run_scene_compare import compare_raster_rt, verify


def write_csv(path, rows):
    with path.open('w', newline='') as stream:
        writer = csv.DictWriter(stream, fieldnames=list(rows[0]))
        writer.writeheader()
        writer.writerows(rows)


def sample(source, ray=False):
    values = dict(source_frame=source, observed_frame=source + 1, mask=224, blas_builds=0, tlas_builds=0,
                  sun_ms=1, geometry_ms=0, blas_ms=0, tlas_ms=0, rays_ms=0, main_ms=8, output_ms=1, view_ms=10)
    if ray:
        values.update(mask=242, sun_ms=0, geometry_ms=.4, rays_ms=.5, main_ms=5, view_ms=8)
        if source == 181:
            values.update(mask=254, blas_builds=1, tlas_builds=1, blas_ms=1, tlas_ms=.1)
    return values


class Comparison(unittest.TestCase):
    def raster_fixture(self, prefix):
        rows, samples = [], []
        for frame in range(420):
            rows.append(dict(frame=frame, replaced_mesh=-1, triangles=100, native_bytes=0, allocations=0,
                             frees=0, descriptors=0, ray_active=0, shadow_cascades=4, shadow_cached=int(frame >= 2),
                             shadow_draws=0 if frame >= 2 else 10, blas_builds=0, tlas_builds=0,
                             blas_creations=0, tlas_creations=0))
            if frame < 419:
                s = sample(frame)
                s.update(mask=225 if frame < 2 else 224, sun_ms=1 if frame < 2 else 0)
                samples.append(s)
        prefix.with_suffix('.json').write_text(json.dumps(dict(shadow_mode='raster', native_allocations=0,
                                            native_frees=0, native_bytes=0, replacements=0, triangles=100, meshes=4)))
        write_csv(prefix.with_suffix('.csv'), rows)
        write_csv(Path(str(prefix) + '.gpu.csv'), samples)
        return samples

    def test_cached_raster_requires_no_as_or_ray_work(self):
        with tempfile.TemporaryDirectory() as tmp:
            prefix = Path(tmp) / 'raster'
            self.raster_fixture(prefix)
            result = verify(prefix, 240, 0, 100, 'raster')
            self.assertEqual(result['unobserved_tail_frames'], [419])

    def test_reject_sun_timestamp_on_cached_source_frame(self):
        with tempfile.TemporaryDirectory() as tmp:
            prefix = Path(tmp) / 'raster'
            samples = self.raster_fixture(prefix)
            samples[200]['mask'] = 225
            write_csv(Path(str(prefix) + '.gpu.csv'), samples)
            with self.assertRaises(AssertionError):
                verify(prefix, 240, 0, 100, 'raster')

    def test_join_uses_source_identity_and_separates_cache_confirmation(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            write_csv(root / 'raster.csv', [sample(i) for i in (180, 181, 182, 183)])
            write_csv(root / 'rt.csv', [sample(i, True) for i in (182, 180, 181)])
            rows = [dict(replaced_mesh=-1) for _ in range(184)]
            rows[181]['replaced_mesh'] = 0
            result = compare_raster_rt(root / 'raster.csv', root / 'rt.csv', rows)
            self.assertEqual(result['common_source_frames'], 3)
            cohorts = result['cohorts']
            self.assertEqual(cohorts['all']['view']['rt_minus_raster_ms']['mean'], -2)
            self.assertAlmostEqual(cohorts['replacement']['shadow_work']['rt_minus_raster_ms']['mean'], 1)
            self.assertAlmostEqual(cohorts['confirmation']['shadow_work']['rt_minus_raster_ms']['mean'], -.1)
            self.assertEqual(cohorts['settled']['view']['rt']['samples'], 1)


if __name__ == '__main__':
    unittest.main()
