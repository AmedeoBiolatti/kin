#!/usr/bin/env python3
"""Verify graph closure, conservative classification and audit-only behavior."""
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import unittest

TOOLS = Path(__file__).resolve().parents[1] / "tools"
sys.dont_write_bytecode = True
sys.path.insert(0, str(TOOLS))
from asset_dependencies import discover
from make_asset_report_fixture import create_fixture, create_dependency_fixture
from report_game_assets import analyze


class AssetReportTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="kin asset report ")
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name)
        self.assets, self.manifest = create_fixture(self.directory)

    def edit(self, change):
        data = json.loads(self.manifest.read_text())
        change(data)
        self.manifest.write_text(json.dumps(data))

    def report(self):
        return analyze(self.assets, self.manifest)

    def test_transitive_dependencies_dynamic_groups_and_real_bytes(self):
        report = self.report()
        self.assertTrue(report["valid"])
        self.assertTrue(report["reachability_complete"])
        self.assertFalse(report["pruning_applied"])
        entries = {entry["path"]: entry for entry in report["files"]}
        self.assertEqual(entries["textures/hero.png"]["status"], "reachable")
        self.assertIn("dependency:catalogs/hero.json", entries["textures/hero.png"]["reasons"])
        for name in ("en", "fr", "ja", "ar"):
            self.assertEqual(entries[f"locales/{name}.kinlang"]["status"], "reachable")
        self.assertEqual(entries["seasonal/winter.bin"]["status"], "reachable")
        self.assertEqual({path for path, item in entries.items() if item["status"] == "unused_candidate"},
                         {"unused/old-level.png", "unused/old-music.wav"})
        actual = sum(path.stat().st_size for path in self.assets.rglob("*") if path.is_file())
        self.assertEqual(actual, report["totals"]["bytes"])
        self.assertEqual(actual, sum(report["totals"][key]["bytes"] for key in
                                    ("reachable", "unused_candidate", "uncertain")))

    def test_unknown_file_blocks_candidates(self):
        (self.assets / "plugin.custom").write_bytes(b"could load unused/old-level.png")
        report = self.report()
        self.assertTrue(report["valid"])
        self.assertFalse(report["reachability_complete"])
        self.assertEqual(report["totals"]["unused_candidate"]["bytes"], 0)
        self.assertIn("plugin.custom", report["unlisted_files"])

    def test_incomplete_roots_and_reachable_dependencies(self):
        for change in (lambda data: data.update(roots_complete=False),
                       lambda data: data["assets"]["catalogs/hero.json"].update(dependencies_complete=False),
                       lambda data: data["assets"].pop("textures/hero.png")):
            with self.subTest(change=change):
                original = self.manifest.read_bytes()
                self.edit(change)
                report = self.report()
                self.assertTrue(report["valid"])
                self.assertEqual(report["totals"]["unused_candidate"]["files"], 0)
                self.manifest.write_bytes(original)

    def test_missing_files_block_candidates_even_when_unreachable(self):
        for path in ("audio/play.wav", "unused/old-level.png"):
            with self.subTest(path=path):
                data = (self.assets / path).read_bytes()
                (self.assets / path).unlink()
                report = self.report()
                self.assertFalse(report["valid"])
                self.assertEqual(report["totals"]["unused_candidate"]["files"], 0)
                self.assertTrue(any(item["code"] == "missing-file" and item["path"] == path
                                    for item in report["diagnostics"]))
                (self.assets / path).write_bytes(data)

    def test_cycles_are_finite_and_reachable(self):
        self.edit(lambda data: data["assets"]["textures/hero.png"].update(dependencies=["scenes/main.json"]))
        report = self.report()
        self.assertTrue(report["reachability_complete"])
        self.assertEqual(report["totals"]["reachable"]["files"], 9)

    def test_no_manifest_keeps_everything_uncertain(self):
        report = analyze(self.assets, None)
        self.assertTrue(report["valid"])
        self.assertEqual(report["totals"]["uncertain"]["files"], report["totals"]["files"])

    def test_bad_paths_types_duplicate_keys_and_typos(self):
        original = self.manifest.read_bytes()
        for path in ("../escape.png", "/absolute.png", "C:/absolute.png", "dir\\file.png", "a//b", "a/./b"):
            with self.subTest(path=path):
                self.edit(lambda data: data.update(roots=[path]))
                self.assertFalse(self.report()["valid"])
                self.manifest.write_bytes(original)
        for text in ('{"schema":"kin.asset-manifest/1","roots":[],"roots":[]}',
                     '{"schema":"kin.asset-manifest/1","roots_complete":"true"}',
                     '{"schema":"kin.asset-manifest/1","assets":{"a":{"dependences":[]}}}',
                     '{"schema":"kin.asset-manifest/1","roots":"file"}'):
            self.manifest.write_text(text)
            self.assertFalse(self.report()["valid"])

    def test_case_collision_and_symlinks(self):
        (self.assets / "DUPLICATE.bin").write_bytes(b"a")
        (self.assets / "duplicate.bin").write_bytes(b"b")
        if not (self.assets / "DUPLICATE.bin").samefile(self.assets / "duplicate.bin"):
            self.assertFalse(self.report()["valid"])
        (self.assets / "DUPLICATE.bin").unlink(missing_ok=True)
        (self.assets / "duplicate.bin").unlink(missing_ok=True)
        link = self.assets / "linked.bin"
        try:
            link.symlink_to(self.directory / "assets.manifest.json")
        except OSError:
            self.skipTest("Symlinks require privileges on this platform")
        self.assertFalse(self.report()["valid"])

    def test_cli_determinism_no_mutation_and_invalid_exit(self):
        before = {path.relative_to(self.assets).as_posix(): hashlib.sha256(path.read_bytes()).hexdigest()
                  for path in self.assets.rglob("*") if path.is_file()}
        output = self.directory / "report.json"
        command = [sys.executable, str(TOOLS / "report_game_assets.py"), "--assets", str(self.assets),
                   "--manifest", str(self.manifest), "--output", str(output)]
        subprocess.run(command, check=True, capture_output=True)
        first = output.read_bytes()
        subprocess.run(command, check=True, capture_output=True)
        self.assertEqual(first, output.read_bytes())
        after = {path.relative_to(self.assets).as_posix(): hashlib.sha256(path.read_bytes()).hexdigest()
                 for path in self.assets.rglob("*") if path.is_file()}
        self.assertEqual(before, after)
        inside = command[:-1] + [str(self.assets / "report.json")]
        self.assertNotEqual(subprocess.run(inside, capture_output=True).returncode, 0)
        self.assertFalse((self.assets / "report.json").exists())
        manifest_bytes = self.manifest.read_bytes()
        overwrite = command[:-1] + [str(self.manifest)]
        self.assertNotEqual(subprocess.run(overwrite, capture_output=True).returncode, 0)
        self.assertEqual(manifest_bytes, self.manifest.read_bytes())
        self.edit(lambda data: data.update(roots=["missing.png"]))
        self.assertNotEqual(subprocess.run(command, capture_output=True).returncode, 0)
        self.assertFalse(json.loads(output.read_text())["valid"])


class DependencyTrackingTests(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="kin dependency tracking ")
        self.addCleanup(self.temp.cleanup)
        self.directory = Path(self.temp.name)
        self.assets, self.manifest = create_dependency_fixture(self.directory)

    def report(self):
        return analyze(self.assets, self.manifest)

    def test_prefab_overrides_material_variants_and_missing_case(self):
        hero = self.assets / "prefabs/hero.kinprefab"
        hero.write_text(json.dumps({"schema": "kin.prefab/1", "prefabs": [{
            "asset": "prefabs/effect.kinprefab", "overrides": {"spark": {
                "ModelMaterials3D": {"asset": "spark.kinmaterials"},
                "ParticleEmitter3D": {"texture": "spark.png"}}}}]}))
        (self.assets / "prefabs/effect.kinprefab").write_text(json.dumps({
            "schema": "kin.prefab/1", "entities": [{"id": "spark", "components": {
                "DecalRenderer3D": {"enabled": False, "texture": "spark.png"}}}]}))
        (self.assets / "spark.png").write_bytes(b"texture")
        (self.assets / "spark.kinmaterials").write_text(json.dumps({
            "schema": "kin.materials3d/1", "variants": {"blue": {"parts": [
                {"material": {"normal": {"asset": "Normal.png"}, "params": {"glow": "spark.png"}}}]}}}))
        (self.assets / "normal.png").write_bytes(b"normal")
        audit = analyze(self.assets, self.manifest, packaged=True, shader_groups=["core"])
        self.assertFalse(audit["valid"])
        missing = next(d for d in audit["diagnostics"] if d["code"] == "missing-file")
        self.assertEqual(missing["path"], "Normal.png")
        for value in ("normal.png", "spark.kinmaterials", "/variants/blue/parts/0/material/normal/asset"):
            self.assertIn(value, missing["message"])
        warnings = [d for d in audit["diagnostics"] if d["code"] == "missing-shader-group"]
        self.assertEqual(len(warnings), 1)
        self.assertIn("particles", warnings[0]["message"])
        self.assertIn("/overrides/spark", warnings[0]["message"])
        self.assertEqual(next(f for f in audit["files"] if f["path"] == "spark.png")["root_chain"],
                         ["scenes/main.kinscene", "prefabs/hero.kinprefab", "spark.png"])

    def test_material_parent_chain_reachability_and_limit(self):
        (self.assets / "prefabs/hero.kinprefab").write_text(json.dumps({"entities": [{"components": {
            "ModelMaterials3D": {"asset": "0.kinmaterials"}}}]}))
        for i in range(16):
            fields = {"parent": f"{i + 1}.kinmaterials"} if i < 15 else {"material": {"texture": "paint.png"}}
            (self.assets / f"{i}.kinmaterials").write_text(json.dumps({"schema": "kin.materials3d/1", **fields}))
        (self.assets / "paint.png").write_bytes(b"paint")
        report = self.report()
        self.assertTrue(report["valid"], report["diagnostics"])
        chain = next(f["root_chain"] for f in report["files"] if f["path"] == "paint.png")
        self.assertEqual(chain[2:-1], [f"{i}.kinmaterials" for i in range(16)])
        (self.assets / "extra.kinmaterials").write_text(json.dumps({
            "schema": "kin.materials3d/1", "parent": "0.kinmaterials"}))
        self.assertTrue(any(d["code"] == "material-parent" and d["path"] == "extra.kinmaterials"
                            for d in self.report()["diagnostics"]))

    def test_glb_and_gltf_external_uris_are_model_relative(self):
        model = self.assets / "scenes/model.glb"
        chunk = json.dumps({"images": [{"uri": "../textures/wood%20grain.png"}, {"bufferView": 0}],
                            "buffers": [{"uri": "data:application/octet-stream;base64,AAAA"}]}).encode()
        chunk += b" " * (-len(chunk) % 4)
        model.write_bytes(struct.pack("<4sIII4s", b"glTF", 2, 20 + len(chunk), len(chunk), b"JSON") + chunk)
        report = self.report()
        self.assertEqual([edge["target"] for edge in report["dependency_edges"] if edge["source"] == "scenes/model.glb"],
                         ["textures/wood grain.png"])
        self.assertFalse(report["valid"])
        (self.assets / "textures/wood grain.png").write_bytes(b"wood")
        self.assertTrue(self.report()["valid"])
        model.with_suffix(".gltf").write_text(json.dumps({"buffers": [{"uri": "%2e%2e/../escape.bin"}]}))
        self.assertTrue(any(d["code"] == "dependency-discovery" and d["path"] == "scenes/model.gltf"
                            for d in self.report()["diagnostics"]))

    def test_baked_pages_clips_and_compound_colliders(self):
        (self.assets / "prefabs/hero.kinprefab").write_text(json.dumps({"entities": [{"components": {
            "SceneEnvironment3D": {"baked_lighting": "bake", "ao_enabled": True},
            "AnimatorAsset3D": {"asset": "hero.kinanimator"}, "Collider3D": {"asset": "hero.kincollider"}}}]}))
        (self.assets / "bake").mkdir()
        (self.assets / "bake/lighting.json").write_text(json.dumps({
            "version": 1, "pages": [{"file": "page.bin"}], "probes": {"file": "probes.bin"}}))
        (self.assets / "hero.kinanimator").write_text(json.dumps({
            "schema": "kin.animator3d/1", "machine": {"asset": "hero.machine", "name": "ground"},
            "clips": [{"asset": "run.anim"}]}))
        (self.assets / "hero.kincollider").write_text(json.dumps({
            "schema": "kin.collider3d/1", "shape": {"children": [{"mesh": "body.mesh"}]}}))
        audit = analyze(self.assets, self.manifest, packaged=True, shader_groups=["core", "ao", "baked"])
        self.assertEqual({d["path"] for d in audit["diagnostics"] if d["code"] == "missing-file"},
                         {"bake/page.bin", "bake/probes.bin", "hero.machine", "run.anim", "body.mesh"})
        self.assertFalse(any(d["code"] == "missing-shader-group" for d in audit["diagnostics"]))
        self.assertFalse(audit["pruning_applied"])

    def test_cooked_material_graph_may_ship_without_source(self):
        (self.assets / "surface.kinmaterials").write_text(json.dumps({
            "schema": "kin.materials3d/1", "material": {"graph": "paint.kingraph"}}))
        graph = self.assets / "paint.kingraph"
        graph.write_bytes(b"source")
        self.assertTrue(self.report()["valid"])
        audit = analyze(self.assets, None, packaged=True)
        self.assertTrue(any(d["path"] == "paint.kingraph.spv" for d in audit["diagnostics"]))
        graph.unlink()
        (self.assets / "paint.kingraph.spv").write_bytes(b"bad")
        self.assertFalse(analyze(self.assets, None, packaged=True)["valid"])
        (self.assets / "paint.kingraph.spv").write_bytes(b"KINGRAPH" + struct.pack("<II", 1, 0))
        self.assertTrue(analyze(self.assets, None, packaged=True)["valid"])

    def test_shader_header_and_unrelated_json(self):
        (self.assets / "lighting.json").write_bytes(b"game-specific format")
        (self.assets / "test.kinmaterials").write_text(json.dumps({
            "schema": "kin.materials3d/1", "material": {"shader": "metal.spv", "subsurface": 0.4}}))
        shader = self.assets / "metal.spv"
        shader.write_bytes(b"bad")
        audit = analyze(self.assets, None, packaged=True)
        self.assertTrue(any("SPIR-V" in d["message"] for d in audit["diagnostics"]))
        shader.write_bytes(struct.pack("<5I", 0x07230203, 0x10000, 0, 1, 0))
        audit = analyze(self.assets, None, packaged=True, shader_groups=["core"])
        self.assertTrue(audit["valid"])
        self.assertTrue(any("post" in d["message"] for d in audit["diagnostics"]))

    def test_native_skeleton_atlas_dependency(self):
        (self.assets / "hero.kinskel").write_text(json.dumps({"schema":"kin.skeleton2d/1", "texture_asset":"textures/hero.png"}))
        result = discover(self.assets, "hero.kinskel", {"hero.kinskel", "textures/hero.png"}, dict)
        self.assertTrue(result["complete"])
        self.assertEqual(result["edges"][0]["target"], "textures/hero.png")
        self.assertEqual(result["edges"][0]["origin"], "scanner:kinskel")

    def edit(self, change):
        data = json.loads(self.manifest.read_text())
        change(data)
        self.manifest.write_text(json.dumps(data))

    def test_real_formats_transitive_edges_and_explicit_roots(self):
        report = self.report()
        self.assertTrue(report["reachability_complete"], report["diagnostics"])
        entries = {entry["path"]: entry for entry in report["files"]}
        self.assertEqual(entries["textures/hero.png"]["root_chain"], ["scenes/main.kinscene",
            "scripts/main.lua", "catalogs/hero.kinsprites", "textures/hero.png"])
        self.assertEqual(entries["audio/play.wav"]["root_chain"], ["audio/main.kinaudio", "audio/play.wav"])
        self.assertEqual(entries["prefabs/hero.kinprefab"]["status"], "reachable")
        self.assertIn("dynamic-group:seasonal", report["root_sources"]["seasonal/winter.bin"])
        self.assertNotIn("catalogs/hero.kinsprites", report["root_sources"])
        edge = next(edge for edge in report["dependency_edges"] if edge["source"] == "catalogs/hero.kinsprites"
                    and edge["target"] == "textures/hero.png")
        self.assertEqual((edge["origin"], edge["location"]), ("scanner:kinsprites", "line:1"))
        self.assertEqual(entries["catalogs/hero.kinsprites"]["completeness_source"], "scanner")
        self.assertEqual(entries["scripts/main.lua"]["completeness_source"], "manifest")

    def test_all_localized_texture_and_catalog_relative_audio_variants_kept(self):
        entries = {entry["path"]: entry for entry in self.report()["files"]}
        self.assertEqual(entries["l10n/fr/textures/hero.png"]["status"], "reachable")
        self.assertEqual(entries["audio/l10n/ja/play.wav"]["status"], "reachable")
        self.assertEqual(entries["audio/l10n/ja/play.wav"]["root_chain"],
                         ["audio/main.kinaudio", "audio/l10n/ja/play.wav"])

    def test_scanning_does_not_promote_unrooted_scene(self):
        (self.assets / "scenes/unused.kinscene").write_text('{"schema":"kin.scene/1"}')
        entries = {entry["path"]: entry for entry in self.report()["files"]}
        self.assertEqual(entries["scenes/unused.kinscene"]["status"], "unused_candidate")
        self.assertEqual(entries["scenes/unused.kinscene"]["root_chain"], [])

    def test_removed_root_is_not_inferred_from_discovery(self):
        self.edit(lambda data: data.update(roots=["scenes/main.kinscene"]))
        entries = {entry["path"]: entry for entry in self.report()["files"]}
        self.assertEqual(entries["audio/main.kinaudio"]["status"], "unused_candidate")
        self.assertEqual(entries["audio/play.wav"]["status"], "unused_candidate")

    def test_missing_discovered_reference_invalidates_graph(self):
        (self.assets / "audio/main.kinaudio").write_text("clip missing nowhere.wav\n")
        report = self.report()
        self.assertFalse(report["valid"])
        self.assertEqual(report["totals"]["unused_candidate"]["files"], 0)
        self.assertTrue(any(item["path"] == "audio/nowhere.wav" for item in report["diagnostics"]))

    def test_manifest_cannot_erase_discovered_dependencies(self):
        self.edit(lambda data: data["assets"].update({"catalogs/hero.kinsprites":
                  {"dependencies": [], "dependencies_complete": True}}))
        entries = {entry["path"]: entry for entry in self.report()["files"]}
        self.assertIn("textures/hero.png", entries["catalogs/hero.kinsprites"]["dependencies"])

    def test_scripts_custom_components_and_unknown_files_need_declarations(self):
        for path in ("scripts/main.lua", "scenes/main.kinscene", "prefabs/hero.kinprefab"):
            with self.subTest(path=path):
                original = self.manifest.read_bytes()
                self.edit(lambda data: data["assets"].pop(path))
                report = self.report()
                self.assertFalse(report["reachability_complete"])
                self.assertIn(path, report["incomplete_dependencies"])
                self.assertEqual(report["totals"]["unused_candidate"]["files"], 0)
                self.manifest.write_bytes(original)
        (self.assets / "extension.custom").write_text("anything")
        self.assertEqual(self.report()["totals"]["unused_candidate"]["files"], 0)

    def test_explicit_incomplete_overrides_catalog_inference(self):
        self.edit(lambda data: data["assets"].update({"catalogs/hero.kinsprites": {"dependencies_complete": False}}))
        self.assertIn("catalogs/hero.kinsprites", self.report()["incomplete_dependencies"])

    def test_invalid_formats_and_path_escapes_cannot_be_overridden(self):
        path = self.assets / "catalogs/hero.kinsprites"
        for text in ("texture hero ../../outside.png", "unknown hidden.png", "texture hero", "texture hero /outside.png"):
            with self.subTest(text=text):
                path.write_text(text)
                report = self.report()
                self.assertFalse(report["valid"])
                self.assertEqual(report["totals"]["unused_candidate"]["files"], 0)

    def test_catalog_parent_references_normalize_within_root(self):
        (self.assets / "audio/main.kinaudio").write_text("clip play ../audio/play.wav\n")
        report = self.report()
        self.assertTrue(report["valid"])
        node = next(item for item in report["files"] if item["path"] == "audio/main.kinaudio")
        self.assertIn("audio/play.wav", node["dependencies"])

    def test_catalog_edits_change_graph_without_manifest_edits(self):
        before = self.manifest.read_bytes()
        (self.assets / "catalogs/hero.kinsprites").write_text(
            "texture hero unused/old-level.png\nsprite hero hero 0 0 32 32\n")
        entries = {entry["path"]: entry for entry in self.report()["files"]}
        self.assertEqual(entries["unused/old-level.png"]["status"], "reachable")
        self.assertEqual(entries["textures/hero.png"]["status"], "unused_candidate")
        self.assertEqual(before, self.manifest.read_bytes())

    def test_existing_scene_prefab_fixture_and_determinism(self):
        root = TOOLS.parent / "tests/fixtures/scene_with_prefab"
        first = analyze(root / "assets", root / "assets.manifest.json")
        self.assertTrue(first["reachability_complete"], first["diagnostics"])
        self.assertEqual(first["totals"]["reachable"]["files"], 4)
        self.assertEqual(first, analyze(root / "assets", root / "assets.manifest.json"))


if __name__ == "__main__":
    unittest.main()
