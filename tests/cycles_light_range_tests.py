"""Run with blender -b --factory-startup --python-exit-code 1 --python tests/cycles_light_range_tests.py"""

from pathlib import Path
import sys
import tempfile

import bpy
import numpy as np

sys.path.insert(0, str(Path(__file__).parents[1] / "tools" / "cycles"))
import render_snapshot as snapshot  # noqa: E402


def render(path):
    scene.render.filepath = str(path)
    bpy.ops.render.render(write_still=True)
    image = bpy.data.images.load(str(path))
    result = np.array(image.pixels[:]).reshape(height, width, 4)
    bpy.data.images.remove(image)
    return result[:, :, 0]


width, height = 512, 32
snapshot.bt.clear()
snapshot.bt.setup_render(width, height, 32)
snapshot.bt.world((0, 0, 0))
scene = bpy.context.scene
scene.cycles.max_bounces = 0
scene.render.image_settings.file_format = "OPEN_EXR"
scene.render.image_settings.color_depth = "32"
bpy.ops.mesh.primitive_plane_add(size=32)
material = bpy.data.materials.new(name="Diffuse receiver")
material.use_nodes = True
tree = material.node_tree
diffuse = tree.nodes.new("ShaderNodeBsdfDiffuse")
tree.links.new(diffuse.outputs[0], tree.nodes["Material Output"].inputs["Surface"])
bpy.context.object.data.materials.append(material)
bpy.ops.object.camera_add(location=(0, 0, 5))
scene.camera = bpy.context.object
scene.camera.data.type = "ORTHO"
scene.camera.data.ortho_scale = 8.0

# The finite emitter is centred one metre above the plane. Measuring to the sampled
# point on its surface instead would shift the fade appreciably at this size.
y, x = np.mgrid[:height, :width]
scale = scene.camera.data.ortho_scale / width
distance = np.sqrt(1 + ((x + 0.5 - width / 2) * scale - 0.5) ** 2 + ((y + 0.5 - height / 2) * scale) ** 2)
radius = 3.0
expected = np.maximum(1 - (distance / radius) ** 4, 0) ** 2
with tempfile.TemporaryDirectory() as tmp:
    for kind in ("POINT", "SPOT"):
        lamp = snapshot.lamp(kind, kind, (0.5, 1, 0), (1, 1, 1), 0.3)
        if kind == "SPOT":
            lamp.spot_size = np.radians(175)
            lamp.spot_blend = 0
        original = render(Path(tmp) / "original.exr")
        snapshot.light_window(bpy.data.objects[kind], radius)
        limited = render(Path(tmp) / "limited.exr")
        assert original.min() > 0
        assert limited[distance > radius + 0.1].max() == 0
        error = np.abs(limited / original - expected).mean()
        assert error < 0.0002, (kind, error)
        lamp.energy = 0
