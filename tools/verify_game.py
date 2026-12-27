#!/usr/bin/env python3
"""Check a Kin desktop archive. Only run a trusted game with explicit --run."""
import argparse
from copy import copy
import json
import os
from pathlib import Path
import struct
import subprocess
import sys
import tarfile
import tempfile
import zipfile
import zlib

sys.dont_write_bytecode = True
from content_pack import extract_content_pack
from package_checks import check_inventory, extract, readonly, readonly_enforced, renderer_event, sha, snapshot
from report_game_assets import analyze, asset_path, unique_object


def read_object(path):
    value = json.loads(path.read_bytes(), object_pairs_hook=unique_object)
    if not isinstance(value, dict):
        raise ValueError(f"Expected a JSON object in {path.name}")
    return value


def check_release(root, inventory, sidecars, args, report):
    identity = read_object(root / "release.json")
    if identity.get("schema") != "kin.release/1":
        raise ValueError("Unsupported release.json schema")
    for path in sidecars:
        if path.exists():
            data = read_object(path)
            if data.pop("package_sha256", None) != report["package_sha256"]:
                raise ValueError(f"{path.name} does not match the archive hash")
            if path.name.endswith(".release.json") and data != identity:
                raise ValueError("Release sidecar does not match the installed release.json")
            report["sidecars"].append(path.name)
    executable = asset_path(identity.get("executable"))
    if "/" in executable or executable not in inventory or not (root / executable).stat().st_size:
        raise ValueError(f"Missing or invalid package executable: {executable}")
    if args.run is not None and executable != args.run:
        raise ValueError(f"Expected executable {args.run}, found {executable}")
    if args.archive.name.endswith(".tar.gz") and os.name != "nt" and not os.access(root / executable, os.X_OK):
        raise ValueError(f"Missing executable permission: {executable}")
    for path in ("licenses/kin/LICENSE", "licenses/third_party_notices.md", "licenses/SDL.txt"):
        if path not in inventory or not (root / path).stat().st_size:
            raise ValueError(f"Missing or empty license: {path}")
    groups = identity.get("gpu_3d_shader_groups")
    if not isinstance(groups, list) or not all(isinstance(group, str) for group in groups):
        raise ValueError("Invalid 3D shader group inventory")
    report.update(target=identity["target"], gpu_3d_shader_groups=groups, installed_files=len(inventory))
    for group in sorted(set(args.require_group) - set(groups)):
        report["diagnostics"].append(dict(severity="error", code="required-shader-group",
                                          path=executable, message=f"Required shader group '{group}' is absent"))
    return identity


def check_content(root, temp, identity, args, report):
    if "content_pack" in identity and "content_directory" in identity:
        raise ValueError("Conflicting content locations in release.json")
    if "content_pack" in identity:
        content = root / asset_path(identity["content_pack"])
        assets = temp / "unpacked content"
        assets.mkdir()
        extract_content_pack(content, assets)
    elif "content_directory" in identity:
        content = assets = root / asset_path(identity["content_directory"])
        if not assets.is_dir():
            raise ValueError(f"Missing content directory: {assets.name}")
    elif args.manifest:
        raise ValueError("An asset manifest was supplied for a package without content")
    else:
        return None

    audit = analyze(assets, args.manifest, packaged=True, shader_groups=identity["gpu_3d_shader_groups"])
    report["assets"] = dict(audit["totals"], dependencies=len(audit["dependency_edges"]),
                            requested_groups=sorted({request["group"] for scan in audit["scanned_assets"].values()
                                                     for request in scan.get("shader_requests", [])}))
    # Incomplete declarations limit unused-file classification, never loading.
    informational = {"unlisted-file", "no-manifest", "incomplete-roots", "incomplete-dependencies"}
    report["diagnostics"].extend(item for item in audit["diagnostics"] if item["code"] not in informational)
    return content


def compare_players(binary, env, identity, args, report, temp):
    from game_quality import run_suite
    if not args.compare_archive:
        return run_suite(binary, env, identity, args, report)
    prior = copy(args)
    prior.archive = args.compare_archive
    prior.manifest = None
    old = temp / "baseline"
    root = extract(prior.archive, old)
    before = check_inventory(root)
    checks = dict(diagnostics=[], strict=False)
    game = check_release(root, before, [], prior, checks)
    content = check_content(root, old, game, prior, checks)
    if failed(checks) or any(game[k] != identity[k] for k in ("target", "system", "architecture")):
        raise ValueError("Invalid comparison package or different game/platform")
    other = env.copy()
    other.pop("KIN_CONTENT", None)
    if content and not game.get("static_runtime"):
        other["KIN_CONTENT"] = str(content)
    try:
        readonly(root, True, game["executable"])
        run_suite(binary, env, identity, args, report, (root / game["executable"], other, prior.archive))
        if snapshot(root) != before:
            raise ValueError("Baseline game modified its installation")
    finally:
        readonly(root, False, game["executable"])


def run_player(root, temp, identity, content, args, report):
    binary = root / identity["executable"]
    work = temp / "unrelated working directory"
    work.mkdir()
    log_file = work / "player.log"
    env = dict(os.environ)
    for key in ("LD_LIBRARY_PATH", "DYLD_LIBRARY_PATH", "SDL_DYNAMIC_API", "KIN_CONTENT", "SDL_RENDER_DRIVER",
                "KIN_EVAL_FRAME_LOG", "KIN_EVAL_CAPTURE_FRAMES", "KIN_EVAL_PIPELINE_FILE",
                "KIN_AUDIT_TRACE", "KIN_AUDIT_CAMERA", "KIN_AUDIT_SIZE", "KIN_AUDIT_PIXEL", "KIN_AUDIT_INPUT"):
        env.pop(key, None)
    for key in ("HOME", "USERPROFILE", "APPDATA", "LOCALAPPDATA", "XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME"):
        (temp / key).mkdir()
        env[key] = str(temp / key)
    if os.name == "nt":
        # Windows environment lookups ignore case. The plain dict copy has uppercase keys.
        system_root = os.environ["SystemRoot"]
        env["PATH"] = os.pathsep.join([str(Path(system_root) / "System32"), system_root])
    # Dev builds also know the absolute source tree. Exercise the exported bytes.
    if content and not identity.get("static_runtime"):
        env["KIN_CONTENT"] = str(content)
    env.update(KIN_NO_ERROR_DIALOG="1", SDL_AUDIO_DRIVER="dummy", KIN_LOG_FORMAT="text",
               KIN_LOG_LEVEL="info", KIN_LOG_FILE=str(log_file),
               KIN_RENDER_BACKEND="gpu" if args.gpu else "sdl")
    if not args.gpu:
        env.update(SDL_VIDEO_DRIVER="dummy", SDL_RENDER_DRIVER="software")
    if args.vulkan_validation:
        env.update(VK_INSTANCE_LAYERS="VK_LAYER_KHRONOS_validation", VK_LOADER_DEBUG="layer",
                   VK_VALIDATION_REPORT_FLAGS="error:warn", VK_VALIDATION_DEBUG_ACTION="VK_DBG_LAYER_ACTION_LOG_MSG")

    def launch(*options):
        result = subprocess.run([str(binary), *options], env=env, cwd=work, capture_output=True,
                                text=True, encoding="utf-8", errors="replace", timeout=120)
        log = result.stdout + result.stderr
        if result.returncode:
            raise ValueError(f"{binary.name} exited with {result.returncode}\n{log[-2000:]}")
        return log

    try:
        readonly(root, True, binary.name)
        enforced = readonly_enforced(root)
        if not enforced:
            report["diagnostics"].append(dict(severity="warning", code="writable-install", path="",
                                              message="This account bypasses read-only install permissions"))
        options = ["--headless", "--render", "--frames=10", "--seed=7", "--report=run.json"]
        if args.capture:
            options.append("--screenshot=frame.png")
        log = launch(*options)
        # GUI builds on Windows may have no console.
        if log_file.exists():
            log += "\n" + log_file.read_text(encoding="utf-8", errors="replace")
        run = read_object(work / "run.json")
        if (run.get("schema") != "kin.run_report/1" or run.get("status") != "ok"
                or run.get("frames") != 10 or run.get("seed") != 7):
            raise ValueError("Player did not complete the requested ten frames with seed 7")
        backend = "SDL_GPU" if args.gpu else "software"
        if not any(f"renderer created backend={backend}" in renderer_event(line) for line in log.splitlines()):
            raise ValueError(f"The game did not use the requested renderer ({backend})")
        missing = run.get("localization", {}).get("missing_text", [])
        if missing:
            report["diagnostics"].append(dict(severity="warning", code="missing-text", path=binary.name,
                                              message=f"Missing localization keys: {missing}"))
        if args.vulkan_validation:
            if 'Insert instance layer "VK_LAYER_KHRONOS_validation"' not in log:
                raise ValueError("The Khronos validation layer was not loaded")
            if "validation error" in log.lower() or "vk_error_validation_failed_ext" in log.lower():
                raise ValueError("Vulkan validation reported errors")
        for line in sorted(set(log.splitlines())):
            if any(fragment in line for fragment in ("shader group was omitted", "since its lighting was baked",
                                                     "the scene's lighting was baked with", "lightmap UVs not made")):
                report["diagnostics"].append(dict(severity="warning", code="renderer", path=binary.name, message=line))
        result = dict(frames=run["frames"], backend=backend, read_only_enforced=enforced,
                      vulkan_validation=args.vulkan_validation)
        if args.capture:
            frame = work / "frame.png"
            with frame.open("rb") as stream:
                header = stream.read(24)
            if (len(header) != 24 or not header.startswith(b"\x89PNG\r\n\x1a\n\x00\x00\x00\rIHDR")
                    or not all(struct.unpack(">II", header[16:]))):
                raise ValueError("Missing or invalid rendered PNG")
            result["frame_sha256"] = sha(frame)
        if args.user_data or (args.quality and read_object(args.quality).get("user_data") is True):
            data = temp / ("APPDATA" if os.name == "nt" else "XDG_DATA_HOME")
            before = snapshot(data)
            launch("--check-user-data")
            if snapshot(data) == before:
                raise ValueError("--check-user-data did not save anything in the isolated user directory")
            launch("--check-user-data")
            result["user_data"] = True
        report["run"] = result
        if args.quality:
            compare_players(binary, env, identity, args, report, temp)
    finally:
        readonly(root, False, binary.name)


def failed(report):
    return any(item["severity"] == "error" or report["strict"] for item in report["diagnostics"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--manifest", type=Path)
    parser.add_argument("--require-group", action="append", default=[])
    parser.add_argument("--strict", action="store_true", help="Treat actionable warnings as errors")
    parser.add_argument("--run", metavar="EXECUTABLE", help="Launch this trusted packaged game after static checks")
    parser.add_argument("--gpu", action="store_true")
    parser.add_argument("--capture", action="store_true")
    parser.add_argument("--user-data", action="store_true", help="Run the game's --check-user-data twice")
    parser.add_argument("--vulkan-validation", action="store_true", help="Require a clean Vulkan validation run")
    parser.add_argument("--quality", type=Path, help="Trusted kin.game-quality/1 suite to run after the smoke test")
    parser.add_argument("--quality-out", type=Path, help="Parent for a fresh run directory")
    parser.add_argument("--references", type=Path, help="Reviewed game_references.py version directory")
    parser.add_argument("--reference-sha256", help="Pin the approved.json digest")
    parser.add_argument("--record", action="store_true", help="Capture candidates only, never approve or verify them")
    parser.add_argument("--hardware", help="Controlled runner identifier for budget comparisons")
    comparison = parser.add_mutually_exclusive_group()
    comparison.add_argument("--baseline", type=Path, help="Previously passed verification report from the same runner")
    comparison.add_argument("--compare-archive", type=Path, help="Trusted prior archive for alternating paired trials")
    parser.add_argument("--require-physical-gpu", action="store_true", help="Require hardware graphics diagnostics")
    parser.add_argument("--output", type=Path)
    args = parser.parse_args()
    args.gpu = args.gpu or args.vulkan_validation or args.require_physical_gpu
    if args.require_physical_gpu and not args.quality:
        parser.error("--require-physical-gpu needs a quality suite")
    if (args.references or args.reference_sha256) and (not args.quality or args.record):
        parser.error("Reference options require a quality comparison")
    if not args.quality and (args.quality_out or args.record or args.hardware or args.baseline):
        parser.error("Quality options require --quality")
    if (args.baseline or args.compare_archive) and (args.record or not args.hardware):
        parser.error("Baseline comparison requires --hardware and cannot use --record")
    if not args.run and (args.gpu or args.capture or args.user_data or args.quality):
        parser.error("Runtime checks require --run EXECUTABLE")
    archive = args.archive
    stem = archive.name[:-7] if archive.name.endswith(".tar.gz") else archive.stem
    sidecars = [archive.with_name(f"{stem}.{kind}.json") for kind in ("release", "size", "components", "assets", "cook")]
    output = args.output or archive.with_name(stem + (".record.json" if args.record else ".verify.json"))
    if any(path and output.resolve() == path.resolve() for path in
           [archive, args.manifest, args.quality, args.baseline, args.compare_archive, *sidecars]):
        parser.error("The output must be separate from the archive and its metadata")
    report = dict(schema="kin.game-verification/1", strict=args.strict, sidecars=[], diagnostics=[], run=None)
    try:
        report["package_sha256"] = sha(archive)
        with tempfile.TemporaryDirectory(prefix="Kin verification ") as directory:
            temp = Path(directory).resolve()
            root = extract(archive, temp / "installed game")
            before = check_inventory(root)
            identity = check_release(root, before, sidecars, args, report)
            if args.run and "quality_sha256" in identity:
                if not args.quality or sha(args.quality) != identity["quality_sha256"]:
                    raise ValueError("This package requires the exact --quality suite declared at packaging")
            content = check_content(root, temp, identity, args, report)
            if args.run and not failed(report):
                run_player(root, temp, identity, content, args, report)
                if snapshot(root) != before:
                    raise ValueError("The game modified its installation")
    except (OSError, ValueError, KeyError, TypeError, EOFError, RuntimeError, subprocess.SubprocessError,
            tarfile.TarError, zipfile.BadZipFile, zlib.error) as error:
        report["diagnostics"].append(dict(severity="error", code="verification", path=archive.name, message=str(error)))
    report["status"] = "failed" if failed(report) else ("recorded" if args.record else "passed")
    if "quality" in report:
        from game_report import write_report
        report["command"] = ["python3", "tools/verify_game.py", *sys.argv[1:]]
        write_report(report, Path(report["quality"]["directory"]))
    output.parent.mkdir(parents=True, exist_ok=True)
    output.write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    for item in report["diagnostics"]:
        print(f"{item['severity']} [{item['code']}] {item['path']} {item['message']}", file=sys.stderr)
    print(f"Verification {report['status']} for {archive.name} ({output})")
    return int(failed(report))


if __name__ == "__main__":
    sys.exit(main())
