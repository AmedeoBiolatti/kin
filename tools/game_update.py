#!/usr/bin/env python3
"""Build a new installation from a trusted Kin update and the previous player archive."""
import argparse
import json
from pathlib import Path
import shutil
import tempfile
import zipfile

from content_pack import read_content_pack
from package_checks import check_inventory, extract, sha
from report_game_assets import asset_path, unique_object


def pack_delta(old, new):
    # Reuse unchanged assets even when an earlier edit shifted every later offset.
    source, before = read_content_pack(old)
    target, after = read_content_pack(new)
    entries = {name: (offset, size) for name, offset, size in before}
    spans, payload, cursor = [], bytearray(), 0
    for name, start, size in sorted(after, key=lambda x: x[1]):
        prev, count = entries.get(name, (0, 0))
        if (size and size == count and start >= cursor and
                source[prev:prev + size] == target[start:start + size]):
            payload.extend(target[cursor:start])
            spans.append([start, prev, size])
            cursor = start + size
    payload.extend(target[cursor:])
    return spans, payload


def create_update(old, new, archive, pack):
    before, after = check_inventory(old), check_inventory(new)
    manifest = dict(schema="kin.game-update/1", base=before["SHA256SUMS"], files=after,
                    executable=[], reuse={})
    with zipfile.ZipFile(archive, "x", compression=zipfile.ZIP_DEFLATED) as output:
        for name, digest in after.items():
            path = new / name
            if path.stat().st_mode & 0o111:
                manifest["executable"].append(name)
            if before.get(name) == digest:
                continue
            if name == pack and name in before:
                spans, payload = pack_delta(old / name, path)
                manifest["reuse"][name] = spans
                output.writestr("update/files/" + name, payload)
            else:
                output.write(path, "update/files/" + name)
        output.writestr("update/manifest.json", json.dumps(manifest, sort_keys=True))


def restore_pack(source, payload, spans):
    target, cursor = bytearray(), 0
    for start, old, size in spans:
        count = start - len(target)
        if count < 0 or cursor + count > len(payload) or old < 0 or size <= 0 or old + size > len(source):
            raise ValueError("Invalid asset span in update")
        target.extend(payload[cursor:cursor + count])
        target.extend(source[old:old + size])
        cursor += count
    target.extend(payload[cursor:])
    return target


def apply_update(previous, archive, destination, expected_sha256):
    if sha(archive) != expected_sha256:
        raise ValueError("Update digest mismatch")
    if destination.exists():
        raise ValueError("Choose a new installation directory")
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination.parent) as scratch:
        temp = Path(scratch)
        old = extract(previous, temp / "old")
        before = check_inventory(old)
        update = extract(archive, temp / "update")
        spec = json.loads((update / "manifest.json").read_bytes(), object_pairs_hook=unique_object)
        if spec["schema"] != "kin.game-update/1" or before["SHA256SUMS"] != spec["base"]:
            raise ValueError("Update does not match this installation")
        target = temp / "new"
        target.mkdir()
        for name, digest in spec["files"].items():
            path = target / asset_path(name)
            path.parent.mkdir(parents=True, exist_ok=True)
            data = update / "files" / name
            if name in spec["reuse"]:
                restored = restore_pack((old / name).read_bytes(), data.read_bytes(), spec["reuse"][name])
                path.write_bytes(restored)
            else:
                shutil.copyfile(old / name if before.get(name) == digest else data, path)
            if name in spec["executable"]:
                path.chmod(0o755)
        if check_inventory(target) != spec["files"]:
            raise ValueError("Reconstructed game does not match the release")
        target.rename(destination)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("previous", type=Path)
    parser.add_argument("update", type=Path)
    parser.add_argument("destination", type=Path)
    parser.add_argument("--sha256", required=True, help="Expected update digest from the trusted release manifest")
    args = parser.parse_args()
    apply_update(args.previous, args.update, args.destination, args.sha256)
