#!/usr/bin/env python3
"""Approve one reviewed recording as a new, immutable reference directory."""
import argparse
from pathlib import Path
import shutil
import tempfile

from eval.kineval import common
from package_checks import sha


def frames(cases):
    return [f"{case['name']}/frame-{i}.png" for case in cases for i in case["capture_frames"]]


def approve(receipt, suite, destination, artifacts=None):
    from game_quality import cases

    record = common.read_json(receipt)
    config = common.read_json(suite)
    quality = record["quality"]
    if (record["schema"] != "kin.game-verification/1" or record["status"] != "recorded"
            or not quality["recording"] or quality["suite"] != common.fingerprint(config)):
        raise ValueError("Approval needs a successful recording of this suite")
    version = common.identifier(destination.name)
    source = artifacts or Path(quality["directory"])
    manifest = dict(schema="kin.game-references/1", version=version, package_sha256=record["package_sha256"],
                    target=record["target"], backend=quality["backend"], suite=quality["suite"], frames={})
    destination.parent.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=destination.parent) as temp:
        stage = Path(temp) / version
        for key in frames(cases(config)):
            case, file = key.split("/")
            (stage / case).mkdir(exist_ok=True, parents=True)
            shutil.copyfile(common.within(source, key), stage / key)
            digest = sha(stage / key)
            if digest != quality["cases"][case]["captures"][file]:
                raise ValueError(f"{key} changed since recording")
            manifest["frames"][key] = digest
        if not manifest["frames"] or destination.exists():
            raise ValueError("Use a new version directory for a nonempty recording")
        common.write_json(stage / "approved.json", manifest)
        stage.rename(destination)
    return sha(destination / "approved.json")


def validate(root, expected, key, scenarios):
    path = root / "approved.json"
    manifest = common.read_json(path)
    digest = sha(path)
    if (manifest["schema"] != "kin.game-references/1" or (expected and digest != expected)
            or any(manifest[k] != key[k] for k in ("suite", "target", "backend"))):
        raise ValueError("Reference manifest does not match the approval, suite, game or backend")
    for frame in frames(scenarios):
        if sha(common.within(root, frame)) != manifest["frames"].get(frame):
            raise ValueError(f"{frame} differs from approval")
    return {"version": manifest["version"], "sha256": digest, "package_sha256": manifest["package_sha256"]}


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("receipt", type=Path)
    parser.add_argument("suite", type=Path)
    parser.add_argument("destination", type=Path)
    parser.add_argument("--artifacts", type=Path, help="Downloaded run directory, if relocated")
    parser.add_argument("--approve", action="store_true", required=True, help="Confirm review of every candidate")
    args = parser.parse_args()
    try:
        print(approve(args.receipt, args.suite, args.destination, args.artifacts))
    except (OSError, KeyError, TypeError, ValueError, common.EvalError) as error:
        parser.error(str(error))
