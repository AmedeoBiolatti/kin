#!/usr/bin/env python3
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch
import zipfile

sys.dont_write_bytecode=True
ROOT=Path(__file__).resolve().parents[1]
sys.path.insert(0,str(ROOT/'tools'))
from accept_desktop_release import extract, abi, control_flow_guard, private_paths, readonly, snapshot
from check_bundled_fonts import check
from content_pack import extract_content_pack
import game_quality
import game_references
import game_report
import game_feedback
import check_game_install
from distribute_game import windows
from game_update import apply_update, pack_delta, restore_pack
from package_checks import renderer_event, sha


class GameVerificationTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.archive = self.root / "game.zip"
        self.files = {
            "release.json": json.dumps({"schema": "kin.release/1", "target": "game", "executable": "game",
                                        "content_directory": "assets", "gpu_3d_shader_groups": ["core"]}).encode(),
            "licenses/kin/LICENSE": b"Kin", "licenses/SDL.txt": b"SDL", "licenses/third_party_notices.md": b"notices",
            "game": b"not executable", "assets/title.kinscene": b'{"entities":[]}'}

    def package(self, **overrides):
        checksums = "".join(f"{hashlib.sha256(data).hexdigest()}  {path}\n" for path, data in self.files.items())
        with zipfile.ZipFile(self.archive, "w") as archive:
            for path, data in {**self.files, **overrides, "SHA256SUMS": checksums}.items():
                archive.writestr("game/" + path, data)

    def verify(self, *args, passed=False):
        command = [sys.executable, str(ROOT / "tools/verify_game.py"), str(self.archive), *args]
        result = subprocess.run(command, capture_output=True, text=True, encoding="utf-8")
        self.assertEqual(result.returncode, 0 if passed else 1, result.stdout + result.stderr)
        report = json.loads((self.root / "game.verify.json").read_bytes())
        self.assertEqual(report["status"], "passed" if passed else "failed")
        self.assertEqual(report["package_sha256"], hashlib.sha256(self.archive.read_bytes()).hexdigest())
        self.assertIsNone(report["run"])
        return report["diagnostics"]

    def test_private_feedback(self):
        self.package()
        suite = self.root / "suite.json"
        suite.write_text(json.dumps({"schema": "kin.game-quality/1", "cases": [
            dict(name="intro", scene="Title", frames=8, capture_frames=[1])]}))
        args = SimpleNamespace(archive=self.archive, quality=suite, consent=False, session=self.root,
                               driver_version="12.3", symbols=None, pc=None)
        with self.assertRaises(ValueError):
            game_feedback.build(args, self.root)
        args.consent = True
        data = dict(schema="kin.game-session/1", case="intro", package_sha256=sha(self.archive),
                    suite_sha256=sha(suite), exit_code=-11, account="private")
        (self.root / "session.json").write_text(json.dumps(data))
        event = dict(schema="kin.log/1", category="render", message="3D views available",
                     fields={"device": "NVIDIA private", "path": "/home/private"})
        (self.root / "player.log").write_text(json.dumps(event))
        row = dict(schema="kin.eval-frame/1", view="main", frame=0, cpu={"work_ms": 71},
                   memory={"allocation_failures": 1})
        (self.root / "frames.jsonl").write_text(json.dumps(row) + "\n{")
        report, replay = game_feedback.build(args, self.root / "scratch")
        self.assertNotIn("private", json.dumps([report, replay]))
        self.assertTrue(report["gpu_allocation_failure"])
        self.assertEqual(report["hardware"]["device_family"], "NVIDIA")
        self.assertEqual(report["outcome"], "abnormal-exit")
        self.assertEqual(next(game_quality.cases(replay))["frames"], 8)

    @unittest.skipUnless(sys.platform.startswith("linux") and all(shutil.which(x) for x in
                         ["cc", "llvm-symbolizer", "nm", "objcopy"]), "DWARF toolchain")
    def test_symbolicate_verified_stack(self):
        source = self.root / "fixture.c"
        source.write_text("int main(void) {return 0;}")
        exe = self.root / "game"
        debug = self.root / "game.debug"
        subprocess.run(["cc", "-g", "-fPIE", "-pie", source, "-o", exe], check=True)
        subprocess.run(["objcopy", "--only-keep-debug", exe, debug], check=True)
        output = subprocess.check_output(["nm", exe], text=True)
        address = next(int(s.split()[0], 16) for s in output.splitlines() if s.endswith(" T main"))
        manifest = dict(schema="kin.package-symbols/1", package_sha256="hash", files=[
            dict(path="game", status="dwarf", debug_path=debug.name, binary_sha=sha(exe), debug_sha=sha(debug))])
        symbols = self.root / "symbols.zip"
        with zipfile.ZipFile(symbols, "w") as archive:
            archive.writestr("build/manifest.json", json.dumps(manifest))
            archive.write(debug, "build/" + debug.name)
        frame = game_feedback.stack(symbols, "hash", self.root, "game", [address], self.root / "valid")[0]
        self.assertEqual(frame["function"], "main")
        self.assertTrue(frame["location"].startswith("fixture.c:1"))
        with self.assertRaises(ValueError):
            game_feedback.stack(symbols, "mismatch", self.root, "game", [address], self.root / "bad")

    def test_gui_player_without_console(self):
        event = dict(schema="kin.log/1", category="render", message="renderer created", fields={"backend": "software"})
        self.assertIn("renderer created backend=software", renderer_event(json.dumps(event)))
        event.update(message="3D views available", fields={"device": "GPU 1"})
        self.assertIn("device=GPU 1", renderer_event(json.dumps(event)))

    def test_static_verification_and_bound_sidecars(self):
        self.package()
        self.assertEqual(self.verify("--strict", "--require-group", "core", passed=True), [])
        (self.root / "game.size.json").write_text('{"package_sha256":"stale"}')
        self.assertIn("game.size.json", self.verify()[0]["message"])

    def test_bad_archive_replaces_previous_success(self):
        self.package()
        self.verify(passed=True)
        self.archive.write_bytes(b"truncated")
        self.assertEqual(self.verify()[0]["code"], "verification")

    def test_required_and_inferred_groups(self):
        self.files["assets/title.kinscene"] = b'{"entities":[{"components":{"ParticleEmitter3D":{}}}]}'
        self.package()
        self.assertEqual(self.verify(passed=True)[0]["code"], "missing-shader-group")
        self.assertEqual(self.verify("--strict")[0]["code"], "missing-shader-group")
        self.assertEqual(self.verify("--require-group", "lighting")[0]["code"], "required-shader-group")

    def test_unavailable_assets_fail_before_launch(self):
        self.files["assets/title.kinscene"] = b'{"entities":[{"components":{"Mirror3D":{"normal":"water.png"}}}]}'
        self.package()
        error = self.verify("--run", "game")[0]
        self.assertEqual((error["code"], error["path"]), ("missing-file", "water.png"))
        self.assertIn("title.kinscene", error["message"])

    def test_inventory_executable_and_licenses(self):
        self.package(game=b"changed")
        self.assertIn("checksums", self.verify()[0]["message"])
        self.package()
        self.assertIn("executable", self.verify("--run", "another")[0]["message"])
        del self.files["licenses/SDL.txt"]
        self.package()
        self.assertIn("SDL.txt", self.verify()[0]["message"])

    def test_tar_links_and_parent_paths_rejected(self):
        for kind, name in [(tarfile.SYMTYPE, "game/link"), (tarfile.LNKTYPE, "game/hardlink"),
                           (tarfile.REGTYPE, "game/../outside")]:
            archive = self.root / "bad.tar.gz"
            with tarfile.open(archive, "w:gz") as packed:
                item = tarfile.TarInfo(name)
                item.type = kind
                item.linkname = "../outside"
                packed.addfile(item)
            with self.subTest(name=name), self.assertRaises(ValueError):
                extract(archive, self.root / "out")


    def verified_player(self, version, system="Linux", **metadata):
        self.archive = self.root / f"game-{version}.zip"
        exe = "game.exe" if system == "Windows" else "game"
        self.files["release.json"] = json.dumps(dict(schema="kin.release/1", target="game", executable=exe,
            system=system, architecture="x86_64", version=version, content_directory="assets", **metadata)).encode()
        self.files[exe] = b"fixture"
        self.package()
        proof = dict(schema="kin.game-verification/1", status="passed", target="game", run={"frames": 10},
                     package_sha256=sha(self.archive))
        self.archive.with_suffix(".verify.json").write_text(json.dumps(proof))
        return self.archive

    def distribute(self, *args, passed=True):
        run = subprocess.run([sys.executable, str(ROOT / "tools/distribute_game.py"), str(self.archive),
                              "--output", str(self.root / "staging"), *map(str, args)], capture_output=True, text=True)
        self.assertEqual(run.returncode, 0 if passed else 1, run.stdout + run.stderr)
        return Path(run.stdout.strip()) if passed else run.stderr

    def test_release_and_rollback(self):
        self.files["assets/retired.txt"] = b"old"
        previous = self.verified_player("1.0")
        del self.files["assets/retired.txt"]
        self.files["assets/added.txt"] = b"new"
        self.verified_player("2.0")
        stage = self.distribute("--previous", previous, "--steam-app-id", 1100, "--steam-depot-id", 1101)
        self.assertIn("Exec=/opt/game/game", (stage / "game.desktop").read_text())
        self.assertIn('"Preview" "1"', (stage / "steam.vdf").read_text())
        self.assertEqual(sha(stage / "rollback" / previous.name), sha(previous))
        manifest = json.loads((stage / "distribution.json").read_bytes())
        update = stage / manifest["update"]
        with zipfile.ZipFile(update) as patch_file:
            self.assertNotIn("update/files/game", patch_file.namelist())
        with self.assertRaises(ValueError):
            apply_update(self.archive, update, self.root / "wrong", manifest["update_sha256"])
        self.assertFalse((self.root / "wrong").exists())
        apply_update(previous, update, self.root / "restored", manifest["update_sha256"])
        self.assertEqual(snapshot(self.root / "restored"), snapshot(stage / "player"))
        self.assertFalse((self.root / "restored/assets/retired.txt").exists())
        self.assertIn("already exists", self.distribute(passed=False))

    @unittest.skipUnless(sys.platform.startswith("linux"), "Linux desktop entry")
    def test_install_update_and_rollback(self):
        previous = self.verified_player("1.0")
        self.verified_player("2.0")
        stage = self.distribute("--previous", previous)
        steps = []
        self.assertTrue((stage / "player/game").stat().st_mode & 0o111)
        with patch("check_game_install.launch") as launch:
            check_game_install.check(stage, self.root / "profile-run", False, steps)
        self.assertEqual([call.args[1]["version"] for call in launch.call_args_list], ["1.0", "2.0", "1.0", "2.0"])
        self.assertIn("interrupted-download", steps)
        self.assertIn("uninstall", steps)
        (stage / "game.desktop").write_text("changed")
        with self.assertRaises(ValueError):
            check_game_install.check(stage, self.root / "changed", False, [])

    def test_required_suite_blocks_skipped_and_stale_checks(self):
        self.verified_player("1.0", quality_sha256="approved", quality_cases=["title"])
        receipt = self.archive.with_suffix(".verify.json")
        data = json.loads(receipt.read_bytes())
        self.assertIn("quality", self.distribute(passed=False))
        for digest, status, passed in [("old", "passed", False), ("approved", "inconclusive", False),
                                       ("approved", "passed", True)]:
            data["quality"] = dict(suite_sha256=digest, cases={"title": {"status": status, "failures": []}})
            receipt.write_text(json.dumps(data))
            self.distribute(passed=passed)

    def test_distribution_needs_runtime_proof(self):
        self.verified_player("1.0")
        receipt = self.archive.with_suffix(".verify.json")
        data = json.loads(receipt.read_bytes())
        for invalid in [dict(status="recorded"), dict(run=None), dict(package_sha256="wrong"), dict(status="failed")]:
            receipt.write_text(json.dumps({**data, **invalid}))
            self.assertIn("runtime verification", self.distribute(passed=False))
        self.assertEqual(list((self.root / "staging").iterdir()), [])

    def test_windows_installer(self):
        self.verified_player("1.0", "Windows")
        args = ["--installer"] if shutil.which("makensis") else []
        folder = self.distribute(*args)
        script = (folder / "installer.nsi").read_text(encoding="utf-8-sig")
        self.assertIn("game.exe", script)
        self.assertNotIn("RMDir /r", script)
        if args:
            self.assertEqual((folder / "game-1.0-setup.exe").read_bytes()[:2], b"MZ")

    def test_signing_requires_a_successful_signature_check(self):
        (self.root / "player").mkdir()
        args = SimpleNamespace(installer=True, makensis="makensis", signtool="signtool",
                               sign_thumbprint="a" * 40, timestamp_url="https://timestamp.invalid")
        (self.root / "game-1.0-setup.exe").write_bytes(b"fixture")
        game = dict(target="game", version="1.0", executable="game.exe")
        def verify(command, **options):
            if command[:2] == ["signtool", "verify"]:
                raise subprocess.CalledProcessError(1, command)
        with patch("distribute_game.subprocess.run", side_effect=verify) as execute:
            with self.assertRaises(subprocess.CalledProcessError):
                windows(self.root, game, args)
        self.assertIn(args.sign_thumbprint, execute.call_args_list[1].args[0])
        self.assertIn(args.timestamp_url, execute.call_args_list[1].args[0])


class QualityTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)

    def case(self, **settings):
        case = dict(name="intro", scene="Title", frames=4, capture_frames=[1, 2])
        return next(game_quality.cases({"schema": "kin.game-quality/1", "cases": [{**case, **settings}]}))

    def test_validation(self):
        for invalid in [dict(name="../shot"), dict(capture_frames=[1, 1]), dict(capture_frames=[0]),
                        dict(capture_frames=[5]), dict(args=["--frames=3"]), dict(budgets={"ram": 4}),
                        dict(capture_frames=[1], max_temporal_error_levels=1), dict(warmup_frames=4)]:
            with self.subTest(invalid=invalid), self.assertRaises((ValueError, game_quality.common.EvalError)):
                self.case(**invalid)

    def test_timing_windows_and_missing_data(self):
        case = self.case(warmup_frames=1, budgets={"frame_p99_ms": 8, "gpu_resources_mb": 10},
                         windows=[dict(name="reload", first=1, last=1, every=2, max_ms=12)])
        rows = [dict(schema="kin.eval-frame/1", view="main", frame=i, cpu={"work_ms": ms},
                     memory={"peak_rss_bytes": 4 * 1048576}) for i, ms in enumerate([20, 2, 7, 4])]
        path = self.root / "frames.jsonl"
        game_quality.common.write_rows(path, rows)
        values = game_quality.measure(path, case)
        self.assertEqual(values["ram_mb"], 4)
        self.assertEqual(values["frame_p99_ms"], 7)
        self.assertEqual(values["window.reload.max_ms"], 20)
        failures = []
        previous = {"frame_p99_ms": {"median": 4}, "window.reload.max_ms": {"median": 20}}
        game_quality.check_budgets(case, [values], previous, 5, failures)
        self.assertEqual(len(failures), 3)  # Relative timing, missing GPU counter and absolute reload limit.
        rows[1]["frame"] = 2
        game_quality.common.write_rows(path, rows)
        with self.assertRaises(ValueError):
            game_quality.measure(path, case)

    def test_offline_report(self):
        folder = self.root / "intro"
        folder.mkdir()
        (folder / "reference-1.png").touch()
        (folder / "player.log").touch()
        case = dict(status="regressed", captures={"frame-1.png": "hash"})
        data = dict(target="<script>", status="failed", package_sha256="hash", command=["verify"],
                    quality={"cases": {"intro": case}})
        game_report.write_report(data, self.root)
        html = (self.root / "index.html").read_text(encoding="utf-8")
        self.assertNotIn("<script>", html)
        self.assertIn('href="intro/player.log"', html)
        self.assertIn('type="range"', html)
        self.assertEqual(json.loads((self.root / "verification.json").read_bytes()), data)

    def test_gameplay_conditions(self):
        case = self.case(capture_frames=[], expect=[dict(path="/state/collected", value=1),
                         dict(path="/state/errors", op="absent")])
        game_quality.check_report({"state": {"collected": 1}}, case["expect"])
        for state in [{}, {"collected": True}, {"collected": 1, "errors": []}]:
            with self.assertRaises(ValueError):
                game_quality.check_report({"state": state}, case["expect"])
        with self.assertRaises(ValueError):
            self.case(steps=[dict(tick=-1)])
        with self.assertRaises(ValueError):
            game_quality.check_report({"ui_overflow": ["clipped"]}, [])

    def test_paired_trials(self):
        for values, expected in [([10, 10, 10], "passed"), ([11, 12, 12], "regressed"),
                                 ([10, 11, 9], "inconclusive"), ([10, 10], "inconclusive")]:
            self.assertEqual(game_quality.comparison([10] * len(values), values, 5)["status"], expected)
        case = self.case(repeats=3, budgets={"frame_p95_ms": 20})
        order = []
        def trial(player, *_):
            order.append(player)
            return {"frame_p95_ms": 10}
        item = dict(runs=[], failures=[])
        with patch("game_quality.trial", side_effect=trial):
            game_quality.benchmark("B", "A", case, self.root, item, None, 5)
        self.assertEqual(order, list("ABBAAB"))
        self.assertFalse(item["failures"])

    def test_memory_growth_and_hitches_exclude_warmup(self):
        case = self.case(warmup_frames=1, hitch_ms=5)
        rows = [dict(schema="kin.eval-frame/1", view="main", frame=i, cpu={"work_ms": ms},
                     memory={"rss_bytes": i * 1048576, "allocation_failures": 0}) for i, ms in enumerate([20, 2, 7, 4])]
        path = self.root / "frames.jsonl"
        game_quality.common.write_rows(path, rows)
        result = game_quality.measure(path, case)
        self.assertEqual(result["ram_growth_mb"], 2)
        self.assertEqual(result["hitches"], 1)
        self.assertNotIn("gpu_growth_mb", result)

    def test_baseline_requires_matching_hardware(self):
        args = SimpleNamespace(quality=self.root / "suite.json", quality_out=self.root, hardware="machine-b",
                               record=False, baseline=self.root / "previous.json")
        args.quality.write_text(json.dumps({"schema": "kin.game-quality/1", "cases": [
            {"name": "intro", "scene": "Title", "frames": 2, "budgets": {"frame_p95_ms": 10}}]}))
        def report():
            return dict(schema="kin.game-verification/1", status="passed", package_sha256="hash",
                        run={"backend": "software"}, diagnostics=[])
        params = (self.root / "game", {}, {"target": "game"}, args)
        prior = report()
        with patch("game_quality.play", return_value=None), patch("game_quality.measure", return_value={"frame_p95_ms": 4}):
            args.archive = args.quality
            args.baseline = None
            game_quality.run_suite(*params, prior)
        args.baseline = self.root / "previous.json"
        args.baseline.write_text(json.dumps(prior))
        args.hardware = "machine-a"
        with self.assertRaisesRegex(ValueError, "hardware"):
            game_quality.run_suite(*params, report())

    def test_versioned_approval_requires_unchanged_recording(self):
        suite = self.root / "suite.json"
        suite.write_text(json.dumps({"schema": "kin.game-quality/1", "cases": [
            dict(name="intro", scene="Title", frames=1, capture_frames=[1])]}))
        recording = self.root / "record.json"
        source = self.root / "intro/frame-1.png"
        source.parent.mkdir()
        source.write_bytes(b"recorded")
        key = dict(target="game", backend="software", suite=game_quality.common.fingerprint(json.loads(suite.read_bytes())))
        quality = dict(**key, directory=str(self.root), recording=True,
                       cases={"intro": {"captures": {source.name: sha(source)}}})
        recording.write_text(json.dumps(dict(schema="kin.game-verification/1", status="recorded",
                                              target="game", quality=quality, package_sha256="hash")))
        root = self.root / "v1"
        digest = game_references.approve(recording, suite, root)
        params = (root, digest, key, [self.case(capture_frames=[1])])
        self.assertEqual(game_references.validate(*params)["version"], "v1")
        with self.assertRaises(ValueError):
            game_references.approve(recording, suite, root)
        (root / "intro/frame-1.png").write_bytes(b"modified")
        with self.assertRaises(ValueError):
            game_references.validate(*params)
        source.write_bytes(b"modified")
        with self.assertRaises(ValueError):
            game_references.approve(recording, suite, self.root / "v2")

    def test_spatial_and_temporal_differences(self):
        try:
            from PIL import Image
            import numpy
        except ImportError:
            self.skipTest("Optional visual scoring dependencies unavailable")
        approved = self.root / "approved"
        approved.mkdir()
        case = self.case(max_temporal_error_levels=0)
        for name in ["frame-1.png", "frame-2.png"]:
            Image.new("RGB", (16, 16), "white").save(approved / name)
            shutil.copyfile(approved / name, self.root / name)
        failures = []
        game_quality.compare_frames(case, self.root, approved, failures)
        self.assertFalse(failures)
        before = sha(approved / "frame-2.png")
        Image.new("RGB", (16, 16), "black").save(self.root / "frame-2.png")
        result = game_quality.compare_frames(case, self.root, approved, failures)
        self.assertEqual(len(failures), 2)
        self.assertEqual(result["per_frame"][1]["changed_pixels"], 256)
        self.assertTrue((self.root / "diff-2.png").exists())
        self.assertEqual(sha(approved / "frame-2.png"), before)


class ReleaseAcceptanceTests(unittest.TestCase):
    def setUp(self):
        self.temp=tempfile.TemporaryDirectory();self.addCleanup(self.temp.cleanup)
        self.root=Path(self.temp.name)

    def test_zip_paths_and_duplicates(self):
        for name in ('../escape','/absolute','game/../escape','game/C:/bad','game\\bad'):
            archive=self.root/'bad.zip'
            with zipfile.ZipFile(archive,'w') as zipped:
                item=zipfile.ZipInfo()
                item.filename=name  # Preserve malformed backslashes on Windows too.
                zipped.writestr(item,b'bad')
            with self.subTest(name=name), self.assertRaises(ValueError):
                extract(archive,self.root/'out')
        archive=self.root/'case.zip'
        with zipfile.ZipFile(archive,'w') as zipped:
            zipped.writestr('game/A',b'a');zipped.writestr('game/a',b'b')
        with self.assertRaises(ValueError): extract(archive,self.root/'out')

    def test_zip_rejects_windows_normalization(self):
        archive=self.root/'backslash.zip'
        with zipfile.ZipFile(archive,'w') as zipped:
            item=zipfile.ZipInfo()
            item.filename='game\\bad'
            zipped.writestr(item,b'bad')
        with patch('zipfile.os.sep', '\\'):
            with self.assertRaises(ValueError): extract(archive,self.root/'out')

    def test_content_pack_checksums_and_paths(self):
        import struct
        import zlib
        payload = b'content'
        pack = self.root/'game.kinpak'
        def write(name, checksum=None):
            name = name.encode('utf-8')
            index = struct.pack('<QQII', 32, len(payload), zlib.crc32(payload), len(name)) + name
            header = struct.pack('<8sIIQII', b'KINPAK\x1a\n', 1, 1, 32 + len(payload), len(index),
                                 zlib.crc32(index) if checksum is None else checksum)
            pack.write_bytes(header + payload + index)
        write('lang/ja.kinlang')
        extract_content_pack(pack, self.root/'content')
        self.assertEqual((self.root/'content/lang/ja.kinlang').read_bytes(), payload)
        write('../escape')
        with self.assertRaisesRegex(ValueError, 'Unsafe'):
            extract_content_pack(pack, self.root/'bad')
        write('good', 0)
        with self.assertRaisesRegex(ValueError, 'checksum'):
            extract_content_pack(pack, self.root/'bad')

    def test_shifted_pack_assets_reused(self):
        import struct
        import zlib
        old, new = self.root / "old.kinpak", self.root / "new.kinpak"
        for path, first in [(old, b"x"), (new, b"longer")]:
            payload = first + b"stable" * 1000
            index = b""
            for name, pos, blob in [(b"a", 32, first), (b"b", 32 + len(first), payload[len(first):])]:
                index += struct.pack("<QQII", pos, len(blob), zlib.crc32(blob), len(name)) + name
            header = struct.pack("<8sIIQII", b"KINPAK\x1a\n", 1, 2, 32 + len(payload), len(index), zlib.crc32(index))
            path.write_bytes(header + payload + index)
        spans, payload = pack_delta(old, new)
        self.assertLess(len(payload), 200)
        self.assertEqual(restore_pack(old.read_bytes(), payload, spans), new.read_bytes())

    def test_abi_limits_use_numeric_versions(self):
        (self.root/'game').write_bytes(b'\x7fELF')
        with patch('accept_desktop_release.shutil.which',return_value='/usr/bin/readelf'),patch('accept_desktop_release.subprocess.check_output') as read:
            read.side_effect=['Advanced Micro Devices X86-64','Name: GLIBC_2.9 Name: GLIBC_2.38 Name: GLIBCXX_3.4.32']
            self.assertEqual(abi(self.root,'2.39','3.4.33')['GLIBC'],'2.38')
            read.side_effect=['Advanced Micro Devices X86-64','Name: GLIBC_2.40']
            with self.assertRaises(ValueError): abi(self.root,'2.39','3.4.33')
            read.side_effect=['ARM','']
            with self.assertRaises(ValueError): abi(self.root,'2.39','3.4.33')

    def test_programs_name_no_build_folder(self):
        (self.root/'game').write_bytes(b'\x7fELF..\0./engine/log.cpp\0')
        (self.root/'notes.txt').write_bytes(b'/home/ci/kin/readme') # (not a program)
        private_paths(self.root,Path('/home/ci/kin'))
        for data in (b'\x7fELF..\0/home/ci/kin/engine/log.cpp\0', b'MZ..\0\\Home\\CI\\kin\\game.pdb\0'):
            (self.root/'game').write_bytes(data)
            with self.subTest(data=data), self.assertRaisesRegex(ValueError,'game names a folder.*/home/ci/kin/'):
                private_paths(self.root,Path('/home/ci/kin'))

    def test_control_flow_guard_flag(self):
        def program(flags):
            data=bytearray(0x200);data[:2]=b'MZ';data[0x3c]=0x80;data[0x80:0x84]=b'PE\0\0'
            data[0x80+24+70:0x80+24+72]=flags.to_bytes(2,'little')
            (self.root/'game.exe').write_bytes(data);return self.root/'game.exe'
        control_flow_guard(program(0xc160))
        for flags in (0x8160,0x4000):
            with self.subTest(flags=flags), self.assertRaisesRegex(ValueError,'Control Flow Guard'):
                control_flow_guard(program(flags))
        (self.root/'game.exe').write_bytes(b'\x7fELF')
        with self.assertRaises(ValueError): control_flow_guard(self.root/'game.exe')

    def test_readonly_roundtrip(self):
        import os
        if os.name!='nt' and os.geteuid()==0: self.skipTest('Root bypasses Unix permissions')
        folder=self.root/'game';folder.mkdir();(folder/'signal_siege').write_bytes(b'game')
        before=snapshot(folder)
        readonly(folder,True)
        try:
            with self.assertRaises(PermissionError): (folder/'write').write_text('bad', encoding='utf-8')
            with self.assertRaises(PermissionError): (folder/'signal_siege').write_bytes(b'changed')
        finally: readonly(folder,False)
        self.assertEqual(snapshot(folder),before)

    def test_fonts_hashes_and_new_locales(self):
        source=ROOT/'examples/content/lang';root=self.root/'assets';shutil.copytree(source,root)
        check(root)
        (root/'new.kinlang').write_text(json.dumps({'text':'\U0001f600'}), encoding='utf-8')
        with self.assertRaisesRegex(ValueError,'regenerate'): check(root)
        (root/'new.kinlang').unlink();(root/'fonts/latin.ttf').write_bytes(b'corrupt')
        with self.assertRaisesRegex(ValueError,'provenance'): check(root)

    def test_toolchain_contract(self):
        for system,arch,compiler,version,msvc,number,success in [
            ('Linux','x86_64','GNU','13.4',False,0,True),
            ('Linux','x86_64','GNU','15.2',False,0,False),
            ('Linux','aarch64','GNU','13.4',False,0,False),
            ('Windows','AMD64','MSVC','19.44',True,1944,True),
            ('Windows','AMD64','MSVC','19.30',True,1930,True),
            ('Windows','AMD64','MSVC','19.29',True,1929,False),
            ('Windows','AMD64','MSVC','19.50',True,1950,False),
            ('Windows','AMD64','Clang','18',False,0,False)]:
            script=self.root/'contract.cmake'
            script.write_text(f'''cmake_minimum_required(VERSION 3.22)
set(KIN_RELEASE_CONTRACT ON)
set(CMAKE_SIZEOF_VOID_P 8)
set(CMAKE_SYSTEM_NAME {system})
set(CMAKE_SYSTEM_PROCESSOR {arch})
set(CMAKE_CXX_COMPILER_ID {compiler})
set(CMAKE_CXX_COMPILER_VERSION {version})
set(MSVC {'TRUE' if msvc else 'FALSE'})
set(MSVC_VERSION {number})
include("{ROOT.as_posix()}/cmake/kin_release_contract.cmake")
''', encoding='utf-8')
            result=subprocess.run(['cmake','-P',str(script)],capture_output=True,text=True)
            self.assertEqual(result.returncode==0,success,result.stdout+result.stderr)

    def test_font_check_uses_explicit_utf8(self):
        result = subprocess.run(
            [sys.executable, '-X', 'warn_default_encoding', '-W',
             'error::EncodingWarning', str(ROOT/'tools/check_bundled_fonts.py')],
            capture_output=True, text=True, encoding='utf-8')
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__=='__main__': unittest.main()
