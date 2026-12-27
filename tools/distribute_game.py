#!/usr/bin/env python3
"""Stage a versioned desktop release from an already verified Kin player. Never publish."""
import argparse
import json
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile
import tarfile

from game_update import apply_update, create_update
from package_checks import check_inventory, extract, sha, snapshot
from report_game_assets import unique_object


def read(path):
    return json.loads(path.read_bytes(), object_pairs_hook=unique_object)


def verified(archive, receipt, temp):
    stem = archive.name[:-7] if archive.name.endswith(".tar.gz") else archive.stem
    receipt = receipt or archive.with_name(stem + ".verify.json")
    proof = read(receipt)
    if (proof.get("schema") != "kin.game-verification/1" or proof.get("status") != "passed"
            or proof.get("quality", {}).get("recording") or not proof.get("run")
            or proof["run"].get("frames") != 10 or proof.get("package_sha256") != sha(archive)):
        raise ValueError(f"{archive.name} requires a passing runtime verification for these exact bytes")
    root = extract(archive, temp)
    check_inventory(root)
    release = read(root / "release.json")
    quality = proof.get("quality", {})
    cases = quality.get("cases", {})
    if "quality_sha256" in release:
        if (quality.get("suite_sha256") != release["quality_sha256"] or not cases
                or set(cases) != set(release["quality_cases"])):
            raise ValueError("Missing or stale required quality evidence")
    if (quality.get("status", "passed") != "passed"
            or any(item.get("status", "passed" if "quality_sha256" not in release else None) != "passed"
            or item.get("failures") for item in cases.values())
            or any(d.get("severity") == "error" for d in proof.get("diagnostics", []))):
        raise ValueError("Unresolved verification failures or inconclusive results")
    if (release["schema"] != "kin.release/1" or release["target"] != proof["target"]
            or release["system"] not in ("Linux", "Windows")):
        raise ValueError("Invalid release identity")
    for field in ("version", "target", "architecture", "executable"):
        if not re.fullmatch(r"[a-zA-Z0-9][a-zA-Z0-9_.-]*", release[field]):
            raise ValueError("Invalid release " + field)
    if not (root / release["executable"]).is_file():
        raise ValueError("Missing game executable")
    if release["system"] == "Linux" and archive.suffix == ".zip":
        # zipfile extraction does not preserve the executable bit.
        (root / release["executable"]).chmod(0o755)
    return root, release, receipt


def windows(stage, game, args):
    target, version, exe = game["target"], game["version"], game["executable"]
    name = f"{target}-{version}"
    setup = stage / f"{name}-setup.exe"
    # Uninstall only known package files, leaving any player-created files alone.
    files = sorted((stage / "player").rglob("*"), reverse=True)
    cleanup = []
    for path in files:
        relative = path.relative_to(stage / "player").as_posix().replace("/", "\\").replace("$", "$$")
        if any(c in relative for c in '"\r\n'):
            raise ValueError("Unsafe NSIS filename")
        operation = "RMDir" if path.is_dir() else "Delete"
        cleanup.append(f'  {operation} "$INSTDIR\\{relative}"')
    script = stage / "installer.nsi"
    script.write_text(fr'''Unicode true
Name "{name}"
OutFile "{setup.name}"
RequestExecutionLevel user
InstallDir "$LOCALAPPDATA\Programs\{target}\{version}"
Section
  SetOutPath "$INSTDIR"
  File /r "player\*.*"
  WriteUninstaller "$INSTDIR\uninstall.exe"
  CreateShortcut "$SMPROGRAMS\{name}.lnk" "$INSTDIR\{exe}"
SectionEnd
Section "Uninstall"
  Delete "$SMPROGRAMS\{name}.lnk"
''' + "\n".join(cleanup) + r'''
  Delete "$INSTDIR\uninstall.exe"
  RMDir "$INSTDIR"
SectionEnd
''', encoding="utf-8-sig")
    if args.installer:
        subprocess.run([args.makensis, script.name], cwd=stage, check=True, stdout=sys.stderr)
        if not setup.is_file() or not setup.stat().st_size:
            raise ValueError("Installer compiler produced no installer")
    if args.sign_thumbprint:
        subprocess.run([args.signtool, "sign", "/sha1", args.sign_thumbprint, "/fd", "SHA256",
                        "/tr", args.timestamp_url, "/td", "SHA256", str(setup)], check=True, stdout=sys.stderr)
        subprocess.run([args.signtool, "verify", "/pa", "/all", str(setup)], check=True, stdout=sys.stderr)


def linux(stage, game, prefix):
    target = game["target"]
    root = prefix or "/opt/" + target
    if not re.fullmatch(r"/[A-Za-z0-9_.-]+(?:/[A-Za-z0-9_.-]+)*", root) or ".." in root.split("/"):
        raise ValueError("Use an absolute Linux install path without spaces or shell characters")
    (stage / f"{target}.desktop").write_text(
        f"[Desktop Entry]\nType=Application\nName={target}\nExec={root}/{game['executable']}\n"
        f"Path={root}\nTerminal=false\nCategories=Game;\n", encoding="utf-8")


def steam(stage, app, depot):
    if not all(0 < value < 2**32 for value in (app, depot)):
        raise ValueError("Invalid Steam app or depot ID")
    (stage / "steam.vdf").write_text(f'''"AppBuild"
{{
    "AppID" "{app}"
    "ContentRoot" "player"
    "BuildOutput" "steam-output"
    "Preview" "1"
    "Depots"
    {{
        "{depot}"
        {{
            "FileMapping"
            {{
                "LocalPath" "*"
                "DepotPath" "."
                "Recursive" "1"
            }}
        }}
    }}
}}
''', encoding="utf-8")


def stage_release(args):
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output, prefix=".staging-") as work:
        temp = Path(work)
        root, game, receipt = verified(args.archive, args.verification, temp / "input")
        name = "-".join(game[k] for k in ("target", "version", "system", "architecture"))
        destination = args.output / name
        if destination.exists():
            raise ValueError(f"Release directory already exists: {destination}")
        stage = temp / name
        stage.mkdir()
        player = stage / "player"
        root.rename(player)
        shutil.copyfile(args.archive, stage / args.archive.name)
        shutil.copyfile(receipt, stage / "verification.json")
        manifest = dict(schema="kin.game-distribution/1", release=name, archive=args.archive.name,
                        package_sha256=read(receipt)["package_sha256"], signed_installer=bool(args.sign_thumbprint))
        if sha(stage / args.archive.name) != manifest["package_sha256"]:
            raise ValueError("Package changed during staging")
        if game["system"] == "Windows":
            if args.linux_prefix:
                raise ValueError("A Linux prefix requires a Linux release")
            windows(stage, game, args)
        elif args.installer:
            raise ValueError("An installer requires a Windows release")
        else:
            linux(stage, game, args.linux_prefix)
        if args.steam_app_id is not None:
            steam(stage, args.steam_app_id, args.steam_depot_id)
        if args.previous:
            old, prior, old_receipt = verified(args.previous, args.previous_verification, temp / "prior")
            if (any(prior[k] != game[k] for k in ("target", "system", "architecture"))
                    or prior["version"] == game["version"]):
                raise ValueError("Rollback must be another version of this game on the same platform")
            rollback = stage / "rollback"
            rollback.mkdir()
            shutil.copyfile(args.previous, rollback / args.previous.name)
            shutil.copyfile(old_receipt, rollback / "verification.json")
            patch = stage / f"from-{prior['version']}.zip"
            create_update(old, player, patch, game.get("content_pack"))
            digest = sha(patch)
            restored = temp / "restored"
            apply_update(rollback / args.previous.name, patch, restored, digest)
            if snapshot(restored) != snapshot(player):
                raise ValueError("Update did not reproduce the verified release")
            manifest.update(rollback=args.previous.name, previous_version=prior["version"],
                            update=patch.name, update_sha256=digest)
        (stage / "distribution.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        checks = "".join(f"{digest}  {path}\n" for path, digest in snapshot(stage).items())
        (stage / "SHA256SUMS").write_text(checks, encoding="utf-8")
        stage.rename(destination)
        return destination


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("archive", type=Path)
    parser.add_argument("--verification", type=Path, help="Defaults to the adjacent .verify.json")
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--previous", type=Path, help="Verified previous player for rollback and incremental update")
    parser.add_argument("--previous-verification", type=Path)
    parser.add_argument("--linux-prefix")
    parser.add_argument("--steam-app-id", type=int)
    parser.add_argument("--steam-depot-id", type=int)
    parser.add_argument("--installer", action="store_true", help="Compile the Windows NSIS installer")
    parser.add_argument("--makensis", default="makensis")
    parser.add_argument("--sign-thumbprint", help="Signing certificate in the Windows user's certificate store")
    parser.add_argument("--timestamp-url")
    parser.add_argument("--signtool", default="signtool")
    args = parser.parse_args()
    if (args.steam_app_id is None) != (args.steam_depot_id is None):
        parser.error("Supply both Steam IDs")
    if args.previous_verification and not args.previous:
        parser.error("--previous-verification requires --previous")
    if args.sign_thumbprint is not None or args.timestamp_url is not None:
        if (not args.installer or not re.fullmatch("[a-fA-F0-9]{40}", args.sign_thumbprint or "")
                or not (args.timestamp_url or "").startswith("https://")):
            parser.error("Signing requires --installer, a certificate thumbprint and an HTTPS timestamp URL")
    try:
        print(stage_release(args))
    except (OSError, ValueError, TypeError, KeyError, subprocess.SubprocessError, zipfile.BadZipFile,
            tarfile.TarError) as error:
        print(f"Distribution failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
