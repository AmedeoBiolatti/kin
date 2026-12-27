#!/usr/bin/env python3
"""Convert a consented local session into diagnostics and a replayable quality case. No upload."""
import argparse
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tarfile
import tempfile
import zipfile

from eval.kineval import common
from game_quality import VISUAL, cases, measure
from package_checks import check_inventory, extract, sha


def hardware(path):
    result = {}
    if not path.is_file():
        return result
    with path.open(encoding="utf-8", errors="replace") as stream:
        for line in stream:
            try:
                event = json.loads(line)
            except ValueError:
                continue
            if (not isinstance(event, dict) or event.get("schema") != "kin.log/1"
                    or event.get("category") != "render" or not isinstance(event.get("fields"), dict)):
                continue
            fields = event["fields"]
            if event.get("message") == "gpu backend created" and fields.get("driver") in ("vulkan", "direct3d12", "metal"):
                result["driver"] = fields["driver"]
            if event.get("message") == "3D views available":
                # Never copy free-form log fields, even a device string can include local identifiers.
                model = re.match(r"(llvmpipe|NVIDIA|AMD|Intel|Apple|Radeon|SwiftShader)\b", str(fields.get("device")), re.I)
                if model:
                    result["device_family"] = model[1]
                for key in ("depth_bits", "max_samples", "max_samples_hdr"):
                    if re.fullmatch(r"[0-9]{1,3}", str(fields.get(key))):
                        result[key] = int(fields[key])
    return result


def stack(symbols, package_digest, root, exe, offsets, temp):
    if not offsets or len(offsets) > 128 or any(type(v) is not int or not 0 <= v < 2**64 for v in offsets):
        raise ValueError("Provide 1 to 128 module-relative instruction addresses")
    folder = extract(symbols, temp / "symbols")
    manifest = common.read_json(folder / "manifest.json")
    if manifest["schema"] != "kin.package-symbols/1" or manifest["package_sha256"] != package_digest:
        raise ValueError("Symbol package mismatch")
    entries = [e for e in manifest["files"] if e["path"] == exe]
    if len(entries) != 1 or entries[0]["binary_sha"] != sha(root / exe):
        raise ValueError("Missing or mismatched executable symbols")
    entry = entries[0]
    debug = common.within(folder, entry["debug_path"])
    if entry["status"] not in ("dwarf", "pdb") or sha(debug) != entry["debug_sha"]:
        raise ValueError("Invalid debug file")
    obj = debug
    if entry["status"] == "pdb":
        # LLVM locates the matching PDB beside the image.
        obj = debug.parent / exe
        shutil.copyfile(root / exe, obj)
    result = []
    for pc in offsets:
        proc = subprocess.run(["llvm-symbolizer", "--relative-address", "--no-inlines", "--basenames",
                               "--obj=" + str(obj), hex(pc)], capture_output=True, check=True, timeout=10,
                              text=True, encoding="utf-8", errors="replace")
        lines = proc.stdout.splitlines()
        if len(lines) < 2 or lines[0] == "??":
            result.append(dict(offset=hex(pc), status="unresolved"))
            continue
        name = lines[0] if not re.search(r"[/\\]", lines[0]) else "<redacted>"
        result.append(dict(offset=hex(pc), function=name[:256], location=re.split(r"[/\\]", lines[1])[-1][:160]))
    return result


def launch(args, temp, root, exe, game, suite, digest):
    """Run a bounded windowed reproduction without touching the player's profile."""
    plan = next((c for c in cases(suite) if c["name"] == args.launch), None)
    if not plan or plan["steps"]:
        raise ValueError("Choose a windowed reproduction case without server steps")
    session = temp / "local"
    session.mkdir()
    profile = temp / "profile"
    profile.mkdir()
    env = dict(os.environ, KIN_EVAL_FRAME_LOG=str(session / "frames.jsonl"), KIN_LOG_FILE=str(session / "player.log"),
               KIN_LOG_LEVEL="info", KIN_NO_ERROR_DIALOG="1")
    for key in ("HOME", "USERPROFILE", "APPDATA", "LOCALAPPDATA", "XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_CACHE_HOME"):
        env[key] = str(profile)
    for key in ("KIN_CONTENT", "KIN_EVAL_CAPTURE_FRAMES", "KIN_EVAL_PIPELINE_FILE"):
        env.pop(key, None)
    if not game.get("static_runtime"):
        for key in ("content_pack", "content_directory"):
            if key in game:
                env["KIN_CONTENT"] = str(common.within(root, game[key]))
    if os.name != "nt" and args.archive.suffix == ".zip":
        (root / exe).chmod(0o755)
    flags = [*plan["args"], f"--seed={plan['seed']}", f"--frames={plan['frames']}"]
    if plan["camera"]:
        flags.append("--camera=" + plan["camera"])
    data = dict(schema="kin.game-session/1", case=plan["name"], package_sha256=digest, suite_sha256=sha(args.quality),
                exit_code=None)
    try:
        run = subprocess.run([str(root / exe), *flags], cwd=session, env=env, timeout=plan["timeout"],
                             stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        data["exit_code"] = run.returncode
    except subprocess.TimeoutExpired:
        data["timeout"] = True
    common.write_json(session / "session.json", data)
    return session


def build(args, temp):
    if not args.consent:
        raise ValueError("Session processing requires --consent")
    digest = sha(args.archive)
    suite = common.read_json(args.quality)
    root = extract(args.archive, temp / "player")
    inventory = check_inventory(root)
    game = common.read_json(root / "release.json")
    exe = common.identifier(game["executable"])
    if exe not in inventory:
        raise ValueError("Executable not found")
    source = args.session or launch(args, temp, root, exe, game, suite, digest)
    session = common.read_json(source / "session.json")
    if (session["schema"] != "kin.game-session/1" or session["package_sha256"] != digest or
            session["suite_sha256"] != sha(args.quality)):
        raise ValueError("Session requires the matching archive and trusted suite")
    plans = list(cases(suite))
    selected = [i for i, c in enumerate(plans) if c["name"] == session["case"]]
    if len(selected) != 1:
        raise ValueError("Unknown reproduction case")
    index = selected[0]
    case = plans[index]
    code = session["exit_code"]
    if code is not None:
        common.number(code, "exit code", -(2**31), 2**32 - 1, True)
    outcome = "timeout" if session.get("timeout") is True else "exited" if code == 0 else "abnormal-exit"
    report = dict(schema="kin.game-feedback/1", package_sha256=digest, case=case["name"], exit_code=code,
                  outcome=outcome, hardware=hardware(source / "player.log"))
    if args.driver_version:
        if not re.fullmatch(r"[0-9]+(?:\.[0-9]+){1,5}", args.driver_version):
            raise ValueError("Use a numeric driver version")
        report["hardware"]["driver_version"] = args.driver_version
    if args.symbols or args.pc:
        if not args.pc or not args.symbols:
            raise ValueError("Symbolication requires both --symbols and --pc")
        report["stack"] = stack(args.symbols, digest, root, exe, args.pc, temp)
    frames = source / "frames.jsonl"
    if frames.is_file():
        # A crash can truncate the last write. Aggregate complete rows only.
        complete = temp / "complete.jsonl"
        with frames.open("rb") as source, complete.open("wb") as target:
            for line in source:
                if line.endswith(b"\n"):
                    target.write(line)
        count = len(common.rows(complete))
        if count:
            values = measure(complete, dict(case, frames=count, warmup=min(case["warmup"], count - 1), windows={}))
            report.update(frames=count, measurements=values)
            if values.get("allocation_failures", 0):
                report["gpu_allocation_failure"] = True
    # Copy only trusted game-authored inputs. Player text and captured state are never used as arguments.
    route = dict(suite["cases"][index])
    for key in ("capture_frames", *VISUAL):
        route.pop(key, None)
    if not route.get("expect") and not route.get("steps"):
        route["expect"] = [dict(path="/status", value="ok")]
    replay = dict(suite, cases=[route])
    replay.pop("references", None)
    return report, replay


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    mode = parser.add_mutually_exclusive_group(required=True)
    mode.add_argument("--session", type=Path)
    mode.add_argument("--launch", metavar="CASE", help="Run this trusted case in a window with an isolated profile")
    parser.add_argument("--quality", required=True, type=Path)
    parser.add_argument("--output", required=True, type=Path)
    parser.add_argument("--consent", required=True, action="store_true")
    parser.add_argument("--driver-version")
    parser.add_argument("--symbols", type=Path)
    parser.add_argument("--pc", type=lambda x: int(x, 0), action="append")
    args = parser.parse_args()
    try:
        with tempfile.TemporaryDirectory() as directory:
            report, replay = build(args, Path(directory))
        args.output.mkdir(parents=True, exist_ok=False)
        common.write_json(args.output / "feedback.json", report)
        common.write_json(args.output / "regression.json", replay)
    except (OSError, KeyError, TypeError, ValueError, common.EvalError, subprocess.SubprocessError,
            tarfile.TarError, zipfile.BadZipFile) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
