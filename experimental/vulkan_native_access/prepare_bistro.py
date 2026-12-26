#!/usr/bin/env python3
"""Bake bounded opaque Bistro geometry subsets; assets stay outside the repository.

Consumes the existing Bistro port's baked content, not its original Godot files.
Uses only the standard library. No textures, material shading, bodies or foliage.
"""
import argparse
import array
import hashlib
import json
import math
from pathlib import Path
import struct
import sys


def glb(path):
    data = path.read_bytes()
    magic, version, size = struct.unpack_from('<III', data)
    assert magic == 0x46546C67 and version == 2 and size == len(data)
    length, kind = struct.unpack_from('<II', data, 12)
    assert kind == 0x4E4F534A
    doc = json.loads(data[20:20 + length])
    offset = 20 + length
    length, kind = struct.unpack_from('<II', data, offset)
    assert kind == 0x004E4942
    return doc, data[offset + 8:offset + 8 + length]


def accessor(doc, data, index):
    a = doc['accessors'][index]
    assert 'sparse' not in a and not a.get('normalized')
    v = doc['bufferViews'][a['bufferView']]
    assert v['buffer'] == 0
    code, size = {5126: ('f', 4), 5125: ('I', 4), 5123: ('H', 2), 5121: ('B', 1)}[a['componentType']]
    count = {'SCALAR': 1, 'VEC3': 3}[a['type']]
    stride = v.get('byteStride', count * size)
    start = v.get('byteOffset', 0) + a.get('byteOffset', 0)
    return [struct.unpack_from('<' + code * count, data, start + i * stride) for i in range(a['count'])]


def matrix12(m):
    # Bistro level: row-major basis, then translation; glTF: column-major 4x4.
    return [m[r * 3 + c] if r < 3 and c < 3 else m[9 + r] if c == 3 and r < 3
            else float(r == c) for c in range(4) for r in range(4)]


def multiply(a, b):
    return [sum(a[k * 4 + r] * b[c * 4 + k] for k in range(4)) for c in range(4) for r in range(4)]


def transformed(positions, normals, m):
    # Inverse-transpose normal; also preserve front winding under mirrored placements.
    a, b, c, d, e, f, g, h, i = (m[j] for j in (0, 4, 8, 1, 5, 9, 2, 6, 10))
    cof = (e*i-f*h, f*g-d*i, d*h-e*g, c*h-b*i, a*i-c*g, b*g-a*h, b*f-c*e, c*d-a*f, a*e-b*d)
    det = a * cof[0] + b * cof[1] + c * cof[2]
    assert math.isfinite(det) and abs(det) > 1e-10
    out = []
    for p, n in zip(positions, normals):
        pos = [sum(m[k * 4 + r] * p[k] for k in range(3)) + m[12 + r] for r in range(3)]
        normal = [sum(cof[r * 3 + k] * n[k] for k in range(3)) / det for r in range(3)]
        length = math.sqrt(sum(v*v for v in normal))
        assert length > 0 and all(math.isfinite(v) for v in pos + normal)
        out.append((*pos, *(v / length for v in normal)))
    return out, det < 0


def prepare(content, out, sizes):
    level_path = content / 'level/level.json'
    level = json.loads(level_path.read_text())
    sources = {str(level_path.resolve()): hashlib.sha256(level_path.read_bytes()).hexdigest()}
    primitives = []
    opaque = excluded = 0
    for model_index, model in enumerate(level['models']):
        placements = [s for s in level['statics'] if s['model'] == model_index and not s.get('night')]
        if not placements:
            continue
        path = content / 'models' / (model['name'] + '.glb')
        sources[str(path.resolve())] = hashlib.sha256(path.read_bytes()).hexdigest()
        doc, data = glb(path)
        assert all('children' not in n for n in doc['nodes']), 'baked Bistro nodes must be flat'
        for placement in placements:
            for node in doc['nodes']:
                if 'mesh' not in node:
                    continue
                m = multiply(matrix12(placement['matrix']), node['matrix'])
                for primitive in doc['meshes'][node['mesh']]['primitives']:
                    assert primitive.get('mode', 4) == 4
                    material = doc['materials'][primitive['material']] if 'material' in primitive else {}
                    override = level['materials'].get(material.get('name', ''), {})
                    indices = accessor(doc, data, primitive['indices'])
                    count = len(indices) // 3
                    # The port's additive override is outside glTF alphaMode.
                    if material.get('alphaMode', 'OPAQUE') != 'OPAQUE' or override.get('blend_mode', 0) != 0:
                        excluded += count
                        continue
                    vertices, mirrored = transformed(accessor(doc, data, primitive['attributes']['POSITION']),
                                                     accessor(doc, data, primitive['attributes']['NORMAL']), m)
                    primitives.append((vertices, [x[0] for x in indices], mirrored, count))
                    opaque += count
    assert max(sizes) <= opaque, f'only {opaque} opaque triangles available'
    out.mkdir(parents=True, exist_ok=True)
    outputs = []
    # Prefer complete nearby opaque parts. Dropping triangles uniformly makes
    # holes throughout every surface, changing visibility far more than size.
    eye = (-3.035, 1.655, 5.09)
    def distance(primitive):
        vertices = primitive[0]
        lo = [min(v[k] for v in vertices) for k in range(3)]
        hi = [max(v[k] for v in vertices) for k in range(3)]
        return sum(max(lo[k] - eye[k], eye[k] - hi[k], 0)**2 for k in range(3))
    ordered = sorted(primitives, key=distance)
    for size in sizes:
        chosen, remaining, skipped = [], size, []
        for primitive in ordered:
            if primitive[3] <= remaining:
                chosen.append(primitive)
                remaining -= primitive[3]
            else:
                skipped.append(primitive)
        if remaining:
            vertices, indices, mirrored, _ = skipped[0]
            chosen.append((vertices, indices[:remaining * 3], mirrored, remaining))
        # World placements are baked into four equal-sized BLASes, no stress copies.
        groups = [array.array('f') for _ in range(4)]
        selected = 0
        for vertices, indices, mirrored, count in chosen:
            for source_index in range(count):
                tri = indices[source_index * 3:source_index * 3 + 3]
                if mirrored:
                    tri[1], tri[2] = tri[2], tri[1]
                for index in tri:
                    groups[min(3, selected * 4 // size)].extend(vertices[index])
                selected += 1
        assert selected == size
        doc = {'asset': {'version': '2.0'}, 'scene': 0, 'scenes': [{'nodes': list(range(4))}],
               'nodes': [{'mesh': i} for i in range(4)], 'meshes': [], 'accessors': [], 'bufferViews': []}
        binary = bytearray()
        for group in groups:
            bounds = dict(min=[min(group[k::6]) for k in range(3)], max=[max(group[k::6]) for k in range(3)])
            if sys.byteorder != 'little':
                group.byteswap()
            offset = len(binary)
            binary.extend(group.tobytes())
            view = len(doc['bufferViews'])
            doc['bufferViews'].append({'buffer': 0, 'byteOffset': offset, 'byteLength': len(group) * 4, 'byteStride': 24})
            first = len(doc['accessors'])
            for component in (0, 3):
                a = {'bufferView': view, 'byteOffset': component * 4, 'componentType': 5126,
                     'count': len(group) // 6, 'type': 'VEC3'}
                if component == 0:
                    a.update(bounds)
                doc['accessors'].append(a)
            doc['meshes'].append({'primitives': [{'attributes': {'POSITION': first, 'NORMAL': first + 1}}]})
        stem = f'bistro-{size}'
        doc['buffers'] = [{'uri': stem + '.bin', 'byteLength': len(binary)}]
        (out / (stem + '.bin')).write_bytes(binary)
        path = out / (stem + '.gltf')
        path.write_text(json.dumps(doc) + '\n')
        outputs.append({'triangles': size, 'meshes': 4, 'partial_part_triangles': remaining,
                        'whole_part_triangles': size - remaining,
                        'path': str(path.resolve()),
                        'gltf_sha256': hashlib.sha256(path.read_bytes()).hexdigest(),
                        'buffer_sha256': hashlib.sha256(binary).hexdigest()})
        print(f'{size} opaque triangles, {len(binary)/1048576:.1f} MiB geometry', flush=True)
    report = {'original': level['original'], 'opaque_source_triangles': opaque, 'excluded_triangles': excluded,
              'source_sha256': sources, 'outputs': outputs,
              'profile': 'static opaque geometry only; world placements baked; nearby whole parts then one clipped part; neutral material'}
    (out / 'provenance.json').write_text(json.dumps(report, indent=2) + '\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--content', required=True, type=Path)
    parser.add_argument('--out', required=True, type=Path)
    parser.add_argument('--triangles', nargs='+', type=int, default=[100000, 500000, 1000000])
    args = parser.parse_args()
    assert all(4 <= size <= 2000000 and size % 4 == 0 for size in args.triangles)
    prepare(args.content, args.out, args.triangles)
