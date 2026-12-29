"""Offline reference discovery matching Kin's built-in asset path semantics.

This inspects data; it never executes Lua or treats observed loads as roots.
"""
import json
from pathlib import PurePosixPath
import posixpath
import struct
from urllib.parse import unquote


LEAVES = {".png", ".jpg", ".jpeg", ".bmp", ".qoi", ".wav", ".ogg", ".flac",
          ".mp3", ".ttf", ".otf", ".spv", ".kinlang"}


def reference(owner, value, inventory, relative_to_catalog=False):
    if (not isinstance(value, str) or not value or value.startswith("/") or "\\" in value
            or ":" in value or any(ord(char) < 32 for char in value)):
        raise ValueError(f"Invalid dependency path in {owner}: {value!r}")
    base = str(PurePosixPath(owner).parent) if relative_to_catalog else "."

    def resolve(prefix):
        path = posixpath.normpath(posixpath.join(prefix, value))
        if path in (".", "..") or path.startswith("../"):
            raise ValueError(f"Dependency escapes asset root in {owner}: {value!r}")
        return path

    result = {resolve(base)}
    # Localization::localized_path checks l10n/<tag>/<relative>. Retain every
    # existing locale variant, without assuming one training/user locale.
    prefix = "" if base == "." else base + "/"
    localized = prefix + "l10n/"
    tags = {path[len(localized):].split("/", 1)[0] for path in inventory if path.startswith(localized)}
    if not value.startswith("l10n/") or relative_to_catalog:
        for tag in tags:
            candidate = resolve(localized + tag)
            if candidate in inventory:
                result.add(candidate)
    return sorted(result)


# Only fields bound to content paths by Kin's built-in components. Names,
# material variants, animation clips and arbitrary game fields are not paths.
SCENE_FILES = {
    "ModelRenderer3D": ("asset",), "SkinnedMeshRenderer": ("asset",),
    "ModelMaterials3D": ("asset",), "AnimatorAsset3D": ("asset",),
    "Collider3D": ("asset",), "TerrainRenderer3D": ("terrain",),
    "Mirror3D": ("normal",), "ReflectionProbe3D": ("baked",),
    "DecalRenderer3D": ("texture", "normal"), "ParticleEmitter3D": ("texture",),
    "SceneEnvironment3D": ("grade_lut", "grade_lut_to", "glow_dirt", "clouds_weather"),
}
ENVIRONMENT_GROUPS = {
    "ao_enabled": "ao", "contact_shadows": "contact", "ssr_enabled": "lighting",
    "gi_enabled": "gi", "baked_lighting": "baked", "clouds_enabled": "clouds",
    "occlusion_culling": "clusters", "auto_exposure": "post",
    "depth_of_field": "post", "motion_blur": "post",
}


def scan_scene(document, add, request):
    def components(values, location):
        for kind, fields in values.items():
            if kind not in SCENE_FILES or not isinstance(fields, dict):
                continue
            at = f"{location}/{kind}"
            for name in SCENE_FILES[kind]:
                if fields.get(name):
                    add(fields[name], f"{at}/{name}")
            if kind == "SceneEnvironment3D" and fields.get("baked_lighting"):
                add(fields["baked_lighting"].rstrip("/") + "/lighting.json", at + "/baked_lighting")
            if fields.get("enabled") is False:
                continue
            if kind == "SceneEnvironment3D":
                for name, group in ENVIRONMENT_GROUPS.items():
                    if fields.get(name):
                        request(group, f"{at}/{name}")
            elif kind in ("ParticleEmitter3D", "DecalRenderer3D", "ReflectionProbe3D"):
                request({"ParticleEmitter3D": "particles", "DecalRenderer3D": "decals",
                         "ReflectionProbe3D": "lighting"}[kind], at)
            elif kind in ("ModelRenderer3D", "SkinnedMeshRenderer", "TerrainRenderer3D"):
                request("core", at)

    for index, entity in enumerate(document.get("entities", [])):
        components(entity.get("components", {}), f"/entities/{index}/components")
    for index, prefab in enumerate(document.get("prefabs", [])):
        add(prefab.get("asset"), f"/prefabs/{index}/asset")
        for entity, overrides in prefab.get("overrides", {}).items():
            components(overrides, f"/prefabs/{index}/overrides/{entity}")


def scan_materials(document, add, request, inventory, packaged):
    def material(fields, at):
        if fields.get("subsurface"):
            request("post", at + "/subsurface")
        for key in ("texture", "normal", "metallic_roughness", "occlusion", "emissive_texture", "shader"):
            if fields.get(key):
                add(fields[key], f"{at}/{key}", shader=key == "shader")
        graph = fields.get("graph")
        if graph:
            cooked = graph + ".spv"
            # A shipping pack can intentionally omit graph source.
            if graph in inventory or cooked not in inventory:
                add(graph, at + "/graph")
            if packaged or cooked in inventory:
                add(cooked, at + "/graph", graph=True)
        for name, value in fields.get("params", {}).items():
            if isinstance(value, (str, dict)):
                add(value, f"{at}/params/{name}")

    def layer(data, at):
        material(data.get("material", {}), at + "/material")
        for index, part in enumerate(data.get("parts", [])):
            material(part["material"], f"{at}/parts/{index}/material")

    if "parent" in document:
        add(document["parent"], "/parent")
    layer(document, "")
    for name, data in document.get("variants", {}).items():
        layer(data, "/variants/" + name)


def material_parent_errors(materials):
    """Check the same root-relative chains and variant selections as apply_asset."""
    for path, info in materials.items():
        parent, variant = info["parent"], info["variant"]
        if parent not in materials:  # Missing files are reported by the normal dependency check.
            continue
        if variant and variant not in materials[parent]["variants"]:
            yield path, f"Unknown material variant '{variant}' in {parent}"
        chain = [path]
        while parent in materials:
            if parent in chain:
                yield path, f"Material parent cycle at {parent}"
                break
            if len(chain) == 16:
                yield path, f"Material parent chain exceeds 16 files at {parent}"
                break
            chain.append(parent)
            parent = materials[parent]["parent"]


def gltf_json(source, object_hook):
    if source.suffix.lower() == ".gltf":
        return json.loads(source.read_text(encoding="utf-8-sig"), object_pairs_hook=object_hook)
    # Read just the JSON chunk. Embedded buffers and images add no file edges.
    with source.open("rb") as stream:
        header = stream.read(20)
        if len(header) != 20:
            raise ValueError("Truncated GLB header")
        magic, version, total, length, kind = struct.unpack("<4sIII4s", header)
        if (magic != b"glTF" or version != 2 or kind != b"JSON" or
                total != source.stat().st_size or length > total - 20 or length % 4):
            raise ValueError("Invalid GLB header or JSON chunk")
        return json.loads(stream.read(length), object_pairs_hook=object_hook)


def check_shader_header(path, graph):
    """Match the file header checks in Assets3D, without compiling game code."""
    size = path.stat().st_size
    with path.open("rb") as stream:
        header = stream.read(20)
    if graph:
        if size < 16 or header[:8] != b"KINGRAPH":
            raise ValueError(f"Invalid cooked material graph: {path.name}")
        version = int.from_bytes(header[8:12], "little")
        if version not in range(1, 6) or (version > 1 and size <= 20):
            raise ValueError(f"Unsupported or truncated cooked material graph: {path.name}")
    elif size < 20 or size > 4 * 1024 * 1024 or size % 4 or header[:4] != b"\x03\x02\x23\x07":
        raise ValueError(f"Invalid material SPIR-V: {path.name}")


def discover(root, path, inventory, object_hook, *, packaged=False, lighting=False):
    suffix = PurePosixPath(path).suffix.lower()
    if suffix in LEAVES:
        return {"format": "leaf", "complete": True, "edges": [], "notes": []}
    if not lighting and suffix not in (".kinscene", ".kinprefab", ".kinsprites", ".kinaudio", ".kinskel",
                                       ".kinmaterials", ".kinanimator", ".kincollider", ".gltf", ".glb"):
        return None
    edges, notes, requests = [], [], []
    material = None

    def request(group, location):
        requests.append({"group": group, "location": location})

    def add(value, location, catalog_relative=False, *, shader=False, graph=False):
        if isinstance(value, dict):
            value = value["asset"]
            location += "/asset"
        for target in reference(path, value, inventory, catalog_relative):
            if packaged and (shader or graph) and target in inventory:
                check_shader_header(root / target, graph)
            edges.append({"source": path, "target": target, "origin": "scanner:" + suffix[1:], "location": location})

    if suffix in (".glb", ".gltf"):
        document = gltf_json(root / path, object_hook)
        for name in ("buffers", "images"):
            for index, item in enumerate(document.get(name, [])):
                uri = item.get("uri")
                if uri and not uri.startswith("data:"):
                    add(unquote(uri, errors="strict"), f"/{name}/{index}/uri", True)
        complete = not document.get("extensionsUsed")
        if not complete:
            notes.append("glTF extensions can add application-defined references")
    elif suffix in (".kinmaterials", ".kinanimator", ".kincollider") or lighting:
        document = json.loads((root / path).read_bytes(), object_pairs_hook=object_hook)
        complete = True
        if lighting:
            if not isinstance(document, dict) or document.get("version") != 1:
                raise ValueError(f"Unsupported baked lighting format in {path}")
            for index, page in enumerate(document.get("pages", [])):
                if ".." in page["file"]:
                    raise ValueError(f"Invalid lightmap page path in {path}")
                add(page["file"], f"/pages/{index}/file", True)
            if isinstance(document.get("probes"), dict):
                add(document["probes"].get("file", "probes.bin"), "/probes/file", True)
            if str(PurePosixPath(path).with_name("layouts.bin")) in inventory:
                add("layouts.bin", "saved layouts", True)
        elif suffix == ".kinmaterials" and document.get("schema") == "kin.materials3d/1":
            scan_materials(document, add, request, inventory, packaged)
            parent = document.get("parent")
            variant = None
            if isinstance(parent, dict):
                variant = parent.get("variant")
                if "variant" in parent and (not isinstance(variant, str) or not 1 <= len(variant) <= 4096):
                    raise ValueError(f"Invalid parent variant in {path}")
                parent = parent["asset"]
            material = {"parent": posixpath.normpath(parent) if parent else None,
                        "variant": variant, "variants": sorted(document.get("variants", {}))}
        elif suffix == ".kinanimator" and document.get("schema") == "kin.animator3d/1":
            if document.get("machine"):
                add(document["machine"], "/machine")
            for index, clip in enumerate(document.get("clips", [])):
                add(clip, f"/clips/{index}")
        elif suffix == ".kincollider" and document.get("schema") == "kin.collider3d/1":
            def shape(node, location):
                if node.get("mesh"):
                    add(node["mesh"], location + "/mesh")
                for index, child in enumerate(node.get("children", [])):
                    shape(child, f"{location}/children/{index}")
            shape(document["shape"], "/shape")
        else:
            raise ValueError(f"Unsupported {suffix} schema in {path}")
    elif suffix == ".kinskel":
        text = (root / path).read_text(encoding="utf-8")
        document = json.loads(text, object_pairs_hook=object_hook)
        if not isinstance(document, dict) or document.get("schema") != "kin.skeleton2d/1":
            raise ValueError(f"Unsupported skeleton schema in {path}")
        if document.get("texture_asset"):
            add(document["texture_asset"], "/texture_asset")
        complete = True
    elif suffix in (".kinscene", ".kinprefab"):
        document = json.loads((root / path).read_bytes(), object_pairs_hook=object_hook)
        expected = "kin.scene/1" if suffix == ".kinscene" else "kin.prefab/1"
        if not isinstance(document, dict) or document.get("schema", expected) != expected:
            raise ValueError(f"Unsupported {suffix} schema in {path}")
        if suffix == ".kinscene":
            script = document.get("script", "")
            if not isinstance(script, str):
                raise ValueError(f"Scene script must be a path string: {path}")
            if script:
                add(script, "/script")
        scan_scene(document, add, request)
        # Component fields can be game-defined strings/asset IDs. Their binding
        # to files cannot be inferred from the scene/prefab container schema.
        notes.append("component bindings require an explicit completeness declaration")
        complete = False
    else:
        text = (root / path).read_text(encoding="utf-8")
        directives = ({"texture": 3, "sheet": 5, "sprite": 7, "sheet_sprite": 4}
                      if suffix == ".kinsprites" else {"bus": 3, "clip": 3, "cue": 4})
        for number, line in enumerate(text.splitlines(), 1):
            tokens = line.split("#", 1)[0].split()
            if not tokens:
                continue
            if tokens[0] not in directives or len(tokens) < directives[tokens[0]]:
                raise ValueError(f"Unknown/malformed catalog directive in {path}:{number}")
            if tokens[0] in ("texture", "clip"):
                add(tokens[2], f"line:{number}", suffix == ".kinaudio")
        complete = True
    result = {"format": suffix[1:], "complete": complete, "edges": edges, "notes": notes,
              "shader_requests": requests}
    if material is not None:
        result["material"] = material
    return result
