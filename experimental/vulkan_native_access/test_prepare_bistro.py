"""Asset-free regression checks for the benchmark's geometry preparation."""
import contextlib
import io
import json
from pathlib import Path
import struct
import tempfile
import unittest

from prepare_bistro import accessor, matrix12, multiply, prepare, transformed


class Preparation(unittest.TestCase):
    def test_mirrored_nonuniform_transform(self):
        m = matrix12([-2, 0, 0, 0, 3, 0, 0, 0, 4, 10, 20, 30])
        result, mirrored = transformed([(1, 2, 3)], [(1, 1, 0)], m)
        self.assertTrue(mirrored)
        self.assertEqual(result[0][:3], (8, 26, 42))
        self.assertAlmostEqual(result[0][3] / result[0][4], -1.5)
        self.assertAlmostEqual(sum(x*x for x in result[0][3:]), 1)
        translated = multiply(matrix12([1, 0, 0, 0, 1, 0, 0, 0, 1, 5, 6, 7]), m)
        self.assertEqual(transformed([(1, 2, 3)], [(0, 1, 0)], translated)[0][0][:3], (13, 32, 49))

    def test_material_exclusions_sampling_and_provenance(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / 'models').mkdir()
            (root / 'level').mkdir()
            # Four distinct triangles, then three material variants that must be excluded.
            positions = [p for x in range(4) for p in ((x, 0, 0), (x + .5, 0, 0), (x, 1, 0))]
            binary = struct.pack('<36f', *(v for p in positions for v in p))
            binary += struct.pack('<36f', *([0, 0, 1] * 12))
            binary += struct.pack('<12I', *range(12))
            doc = {'asset': {'version': '2.0'}, 'nodes': [{'mesh': 0, 'matrix': matrix12([1, 0, 0, 0, 1, 0, 0, 0, 1, 0, 0, 0])}],
                   'meshes': [{'primitives': [{'attributes': {'POSITION': 0, 'NORMAL': 1}, 'indices': 2, 'material': m}
                                              for m in range(4)]}],
                   'materials': [{'name': 'solid'}, {'name': 'cutout', 'alphaMode': 'MASK'},
                                 {'name': 'glass', 'alphaMode': 'BLEND'}, {'name': 'additive'}],
                   'buffers': [{'byteLength': len(binary)}],
                   'bufferViews': [{'buffer': 0, 'byteOffset': offset, 'byteLength': length}
                                   for offset, length in ((0, 144), (144, 144), (288, 48))],
                   'accessors': [{'bufferView': i, 'componentType': 5126 if i < 2 else 5125,
                                  'type': 'VEC3' if i < 2 else 'SCALAR', 'count': 12} for i in range(3)]}
            # A missing material uses glTF's opaque default.
            doc['meshes'][0]['primitives'].append({'attributes': {'POSITION': 0, 'NORMAL': 1}, 'indices': 2})
            text = json.dumps(doc).encode()
            text += b' ' * (-len(text) % 4)
            path = root / 'models/fixture.glb'
            path.write_bytes(struct.pack('<IIIII', 0x46546C67, 2, 28 + len(text) + len(binary), len(text), 0x4E4F534A)
                             + text + struct.pack('<II', len(binary), 0x004E4942) + binary)
            level = {'original': {}, 'models': [{'name': 'fixture'}], 'statics': [{'model': 0,
                     'matrix': [1, 0, 0, 0, 1, 0, 0, 0, 1, 10, 0, 0]}],
                     'materials': {'additive': {'blend_mode': 1}}}
            (root / 'level/level.json').write_text(json.dumps(level))
            with contextlib.redirect_stdout(io.StringIO()):
                prepare(root, root / 'out', [4])
            report = json.loads((root / 'out/provenance.json').read_text())
            self.assertEqual(report['opaque_source_triangles'], 8)
            self.assertEqual(report['excluded_triangles'], 12)
            self.assertEqual(report['outputs'][0]['whole_part_triangles'], 4)
            self.assertEqual(report['outputs'][0]['partial_part_triangles'], 0)
            output = json.loads((root / 'out/bistro-4.gltf').read_text())
            data = (root / 'out/bistro-4.bin').read_bytes()
            self.assertEqual(len(output['meshes']), 4)
            for group in range(4):
                self.assertEqual(accessor(output, data, group * 2)[0], (10 + group, 0, 0))


if __name__ == '__main__':
    unittest.main()
