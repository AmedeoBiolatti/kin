#!/usr/bin/env python3
"""Exercise a trusted staged desktop release on its native OS in a disposable profile."""
import argparse
import configparser
from contextlib import contextmanager
import os
from pathlib import Path
import platform
import shutil
import subprocess
import tempfile
import zipfile

from distribute_game import read, verified
from eval.kineval.common import write_json
from game_update import apply_update
from package_checks import check_inventory, renderer_event, snapshot
from report_game_assets import asset_path


def require(condition, message):
    if not condition:
        raise ValueError(message)


def desktop(stage, game, temp):
    entry = stage / (game["target"] + ".desktop")
    config = configparser.ConfigParser(interpolation=None)
    config.optionxform = str
    config.read(entry, encoding="utf-8")
    fields = config["Desktop Entry"]
    prefix = Path(fields["Path"])
    require(prefix.is_absolute() and ".." not in prefix.parts and fields["Type"] == "Application"
            and fields["Exec"] == str(prefix / game["executable"]), "Invalid desktop launch command")
    applications = temp / "data/applications"
    applications.mkdir(parents=True)
    shutil.copyfile(entry, applications / entry.name)
    if shutil.which("desktop-file-validate"):
        subprocess.run(["desktop-file-validate", str(applications / entry.name)], check=True)
    return temp / "root" / prefix.relative_to("/")


@contextmanager
def install(stage, game, temp, expected, steps):
    if game["system"] == "Linux":
        root = desktop(stage, game, temp)
        shutil.copytree(stage / "player", root)
        require(check_inventory(root) == expected, "Installed file mismatch")
        steps.append("desktop")
        yield root
        shutil.rmtree(root)
        (temp / "data/applications" / (game["target"] + ".desktop")).unlink()
        return
    name = f"{game['target']}-{game['version']}"
    setup = stage / (name + "-setup.exe")
    root = temp / "installed game"
    # Run only on a disposable account. The real Start Menu shortcut is per-user.
    programs = subprocess.check_output(["powershell", "-NoProfile", "-Command",
                                        "[Environment]::GetFolderPath('Programs')"], text=True).strip()
    shortcut = Path(programs) / (name + ".lnk")
    require(Path(programs).is_absolute() and not os.path.lexists(shortcut), "Start Menu path unavailable or occupied")
    # NSIS needs the trailing /D and _?= paths unquoted, even with spaces.
    subprocess.run(f'"{setup}" /S /D={root}', check=True, timeout=120)
    uninstaller = root / "uninstall.exe"
    try:
        require(uninstaller.is_file() and shortcut.is_file(), "Missing uninstaller or shortcut")
        subprocess.run(["powershell", "-NoProfile", "-Command",
                        "$s=(New-Object -ComObject WScript.Shell).CreateShortcut($env:KIN_LINK); "
                        "if ($s.TargetPath -ne $env:KIN_TARGET) {exit 1}"], check=True,
                       env=dict(os.environ, KIN_LINK=str(shortcut), KIN_TARGET=str(root / game["executable"])))
        actual = snapshot(root)
        actual.pop("uninstall.exe")
        require(actual == expected, "Installer changed the player")
        steps.append("nsis-shortcut")
        yield root
    finally:
        if uninstaller.is_file():
            subprocess.run(f'"{uninstaller}" /S _?={root}', check=True, timeout=120)
    require(not shortcut.exists() and set(snapshot(root)) <= {"uninstall.exe"}, "Incomplete uninstall")


def launch(root, game, temp, save, gpu):
    data = temp / "profile"
    data.mkdir(exist_ok=True)
    env = dict(os.environ, HOME=str(data), USERPROFILE=str(data), APPDATA=str(data), LOCALAPPDATA=str(data),
               XDG_DATA_HOME=str(data), XDG_CONFIG_HOME=str(data), XDG_CACHE_HOME=str(data),
               KIN_NO_ERROR_DIALOG="1", SDL_AUDIO_DRIVER="dummy", KIN_LOG_FILE=str(temp / "player.log"),
               KIN_RENDER_BACKEND="gpu" if gpu else "sdl")
    if not gpu:
        env.update(SDL_VIDEO_DRIVER="dummy", SDL_RENDER_DRIVER="software")
    for name in ("KIN_CONTENT", "KIN_EVAL_FRAME_LOG", "KIN_EVAL_CAPTURE_FRAMES", "KIN_EVAL_PIPELINE_FILE"):
        env.pop(name, None)
    if not game.get("static_runtime"):
        for key in ("content_pack", "content_directory"):
            if key in game:
                env["KIN_CONTENT"] = str(root / asset_path(game[key]))
    binary = root / game["executable"]
    before = snapshot(root)
    if save:
        subprocess.run([str(binary), "--check-user-data"], cwd=temp, env=env, check=True, timeout=120)
        require(any(not p.endswith(".log") for p in snapshot(data)), "No saved data")
    run = temp / "run.json"
    run.unlink(missing_ok=True)
    log = temp / "player.log"
    log.unlink(missing_ok=True)
    subprocess.run([str(binary), "--headless", "--render", "--frames=10", "--seed=7", "--report=run.json"],
                   cwd=temp, env=env, check=True, timeout=120)
    report = read(run)
    require(report.get("status") == "ok" and report.get("frames") == 10 and report.get("seed") == 7,
            "Installed game did not complete its smoke run")
    expected = "SDL_GPU" if gpu else "software"
    with log.open(encoding="utf-8", errors="replace") as stream:
        require(any(f"renderer created backend={expected}" in renderer_event(line) for line in stream),
                "Installed game used a different renderer")
    require(snapshot(root) == before, "Installed game wrote to its installation")


def upgrade(stage, spec, game, expected, temp, save, steps, gpu):
    backup = stage / "rollback"
    previous = backup / asset_path(spec["rollback"])
    old, prior, _ = verified(previous, backup / "verification.json", temp / "old")
    require(all(prior[k] == game[k] for k in ("target", "system", "architecture"))
            and prior["version"] == spec["previous_version"], "Rollback identity changed")
    launch(old, prior, temp, save, gpu)
    before = snapshot(old)
    saved = snapshot(temp / "profile")
    update = stage / asset_path(spec["update"])
    partial = temp / "interrupted.zip"
    with update.open("rb") as stream:
        partial.write_bytes(stream.read(update.stat().st_size // 2))
    new = temp / "updated"
    try:
        apply_update(previous, partial, new, spec["update_sha256"])
    except (ValueError, zipfile.BadZipFile):
        pass
    else:
        raise ValueError("Interrupted download accepted")
    require(not new.exists() and snapshot(old) == before, "Interruption damaged previous installation")
    steps.append("interrupted-download")
    apply_update(previous, update, new, spec["update_sha256"])
    require(check_inventory(new) == expected and snapshot(temp / "profile") == saved, "Update damaged data")
    launch(new, game, temp, save, gpu)
    steps.append("updated")
    require(snapshot(old) == before, "Previous installation changed")
    launch(old, prior, temp, save, gpu)
    steps.append("rollback")


def check(stage, temp, save, steps):
    check_inventory(stage)
    spec = read(stage / "distribution.json")
    require(spec["schema"] == "kin.game-distribution/1", "Invalid distribution")
    archive = stage / asset_path(spec["archive"])
    source, game, _ = verified(archive, stage / "verification.json", temp / "source")
    require(game["system"] == platform.system(), "Run on the target operating system")
    expected = check_inventory(source)
    gpu = read(stage / "verification.json")["run"].get("backend") == "SDL_GPU"
    if "update" in spec:
        upgrade(stage, spec, game, expected, temp, save, steps, gpu)
    with install(stage, game, temp, expected, steps) as root:
        launch(root, game, temp, save, gpu)
        steps.append("launch")
        saved = snapshot(temp / "profile")
    require(snapshot(temp / "profile") == saved, "Uninstall removed player data")
    steps.append("uninstall")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("stage", type=Path)
    parser.add_argument("--user-data", action="store_true", help="Game supports --check-user-data")
    parser.add_argument("--output", type=Path, required=True)
    args = parser.parse_args()
    result = dict(schema="kin.game-install/1", status="failed", steps=[], user_data=args.user_data)
    try:
        with tempfile.TemporaryDirectory(prefix="Kin install ") as directory:
            check(args.stage.resolve(), Path(directory).resolve(), args.user_data, result["steps"])
        result.update(status="passed", package_sha256=read(args.stage / "distribution.json")["package_sha256"])
    finally:
        write_json(args.output, result)
