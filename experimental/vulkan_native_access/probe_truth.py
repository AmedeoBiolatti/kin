"""Cycles reference for an exported --gi-room case, using the existing reference camera/light mapping.

blender -b -t 8 --python probe_truth.py -- SCENE.json OUTPUT_PREFIX [samples=512] [seed=0] [bounces=8]
Runs on CPU so quality references do not compete with GPU performance jobs.
Writes scene-linear NPZ, ACES/sRGB PNG and render settings. Use two seeds to measure reference noise.
"""
import json
from pathlib import Path
import sys
import time

import bpy
import numpy as np

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools/reference"))
from blender_truth import blender, camera, clear, setup_render, sun, world
sys.path.insert(0, str(ROOT / "tools/models"))
from glb import png


def main():
    args = sys.argv[sys.argv.index("--") + 1:]
    source, output = Path(args[0]), Path(args[1])
    samples, seed = int(args[2]) if len(args) > 2 else 512, int(args[3]) if len(args) > 3 else 0
    bounces = int(args[4]) if len(args) > 4 else 8
    assert 1 <= samples <= 16384 and 1 <= bounces <= 32
    doc = json.loads(source.read_text())
    assert doc["schema"] == "kin.probe-room/1" and doc["output"] == "aces-srgb"
    width, height = doc["width"], doc["height"]
    clear()
    setup_render(width, height, samples, seed, False)
    scene = bpy.context.scene
    scene.cycles.device = "CPU"
    scene.cycles.diffuse_bounces = bounces
    scene.cycles.max_bounces = max(16, bounces + 8)
    scene.render.image_settings.file_format = "OPEN_EXR"
    scene.render.image_settings.color_depth = "32"
    scene.render.filepath = str(output) + ".exr"
    world(doc["ambient"])
    if max(doc["sun_colour"]) > 0:
        sun("sun", doc["sun_direction"], doc["sun_colour"])
    camera(doc["eye"], doc["target"], doc["fov"], width, height)
    geometry = []
    for i, mesh in enumerate(doc["meshes"]):
        data = bpy.data.meshes.new(f"mesh-{i}")
        ids = mesh["indices"]
        data.from_pydata([blender(p) for p in mesh["positions"]], [],
                         [ids[j:j + 3] for j in range(0, len(ids), 3)])
        if ids:
            for polygon in data.polygons:
                polygon.use_smooth = True
            data.normals_split_custom_set_from_vertices([blender(n) for n in mesh["normals"]])
        geometry.append(data)
    for i, part in enumerate(doc["parts"]):
        material = bpy.data.materials.new(f"part-{i}")
        material.use_nodes = True
        nodes, links = material.node_tree.nodes, material.node_tree.links
        if max(part["emission"]) > 0 and max(part["albedo"]) == 0:
            emitter = nodes.new("ShaderNodeEmission")
            emitter.inputs["Color"].default_value = (*part["emission"], 1)
            emitter.inputs["Strength"].default_value = 1
            links.new(emitter.outputs[0], nodes["Material Output"].inputs["Surface"])
        else:
            bsdf = nodes["Principled BSDF"]
            bsdf.inputs["Base Color"].default_value = (*part["albedo"], 1)
            bsdf.inputs["Roughness"].default_value = part["roughness"]
            bsdf.inputs["Metallic"].default_value = part["metallic"]
        mesh = geometry[part["mesh"]]
        if not mesh.materials:
            mesh.materials.append(material)
        obj = bpy.data.objects.new(f"part-{i}", mesh)
        scene.collection.objects.link(obj)
        obj.location = blender(part["at"])
        obj.scale = (part["size"][0], part["size"][2], part["size"][1])
        obj.material_slots[0].link = "OBJECT"
        obj.material_slots[0].material = material
    start = time.monotonic()
    bpy.ops.render.render(write_still=True)
    seconds = time.monotonic() - start
    image = bpy.data.images.load(str(output) + ".exr", check_existing=False)
    rgba = np.asarray(image.pixels[:], dtype=np.float32).reshape(height, width, 4)[::-1].copy()
    linear = np.maximum(rgba[:, :, :3], 0)
    np.savez_compressed(str(output) + ".npz", rgba=rgba)
    x = linear * doc["exposure"]
    aces = np.clip((x * (2.51 * x + .03)) / (x * (2.43 * x + .59) + .14), 0, 1)
    encoded = np.where(aces <= .0031308, aces * 12.92, 1.055 * aces ** (1 / 2.4) - .055)
    pixels = np.empty((height, width, 4), dtype=np.uint8)
    pixels[:, :, :3] = np.rint(encoded * 255).astype(np.uint8)
    pixels[:, :, 3] = 255
    Path(str(output) + ".png").write_bytes(png(width, height, pixels.tobytes()))
    settings = dict(source=str(source), blender=bpy.app.version_string, device="CPU", samples=samples, seed=seed,
                    denoise=False, adaptive_sampling=False, max_bounces=scene.cycles.max_bounces,
                    diffuse_bounces=scene.cycles.diffuse_bounces, seconds=seconds, output="ACES fit then sRGB",
                    material_mapping="Principled metallic/roughness; black emitter is pure emission",
                    limitations="Kin gathers use diffuse geometric-normal shading; no full BRDF parity claim")
    Path(str(output) + ".json").write_text(json.dumps(settings, indent=2) + "\n")
    print("PASS probe Cycles reference", samples, seed, round(seconds, 2), "seconds", flush=True)


if __name__ == "__main__":
    main()
