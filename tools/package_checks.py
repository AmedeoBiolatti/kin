"""Shared desktop archive and installation checks for Kin games."""
import hashlib
import json
import os
import shutil
import stat
import subprocess
import tarfile
import zipfile


def renderer_event(line):
    """GUI players may have only a structured file log and no console."""
    if not line.startswith("{"):
        return line
    try:
        event = json.loads(line)
    except ValueError:
        return line
    if (not isinstance(event, dict) or event.get("schema") != "kin.log/1" or
            event.get("category") != "render" or not isinstance(event.get("fields"), dict)):
        return line
    fields = event["fields"]
    if event.get("message") == "renderer created":
        return "renderer created backend=" + str(fields.get("backend", ""))
    if event.get("message") == "3D views available":
        return "3D views available device=" + str(fields.get("device", ""))
    return line


def sha(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def snapshot(root):
    return {p.relative_to(root).as_posix(): sha(p) for p in sorted(root.rglob("*")) if p.is_file()}


def check_inventory(root):
    expected = {}
    for line in (root / "SHA256SUMS").read_text(encoding="utf-8").splitlines():
        digest, relative = line.split("  ", 1)
        if relative in expected:
            raise ValueError("Duplicate checksum entry: " + relative)
        expected[relative] = digest
    before = snapshot(root)
    actual = {name: digest for name, digest in before.items() if name != "SHA256SUMS"}
    for name in sorted(set(expected) | set(actual)):
        if expected.get(name) != actual.get(name):
            raise ValueError("Player file inventory/checksums mismatch: " + name)
    return before


def extract(archive, destination):
    """Extract one game folder. Accept ordinary files and directories only."""
    names = set()

    def checked(name):
        parts = name.rstrip("/").split("/")
        if any(p in ("", ".", "..") or ":" in p or "\\" in p or "\0" in p for p in parts):
            raise ValueError("Unsafe archive path: " + repr(name))
        key = name.rstrip("/").casefold()
        if key in names:
            raise ValueError("Duplicate archive path: " + name)
        names.add(key)
        return destination.joinpath(*parts)

    if archive.name.endswith(".tar.gz"):
        with tarfile.open(archive, "r:gz") as packed:
            for item in packed:
                target = checked(item.name)
                if item.isdir():
                    target.mkdir(parents=True, exist_ok=True)
                elif item.isfile():
                    target.parent.mkdir(parents=True, exist_ok=True)
                    with packed.extractfile(item) as source, target.open("xb") as output:
                        shutil.copyfileobj(source, output)
                    if item.mode & 0o111:
                        target.chmod(0o755)
                else:
                    raise ValueError("Unsupported tar entry: " + item.name)
    else:
        with zipfile.ZipFile(archive) as packed:
            for item in packed.infolist():
                # ZipInfo can normalize backslashes on Windows and truncate at NUL.
                if item.orig_filename != item.filename or stat.S_ISLNK(item.external_attr >> 16):
                    raise ValueError("Unsafe ZIP entry: " + repr(item.orig_filename))
                checked(item.filename)
            packed.extractall(destination)
    roots = list(destination.iterdir())
    if len(roots) != 1 or not roots[0].is_dir():
        raise ValueError("Expected one package root")
    return roots[0]


def readonly(root, enable, executable=None):
    if os.name == "nt":
        user = subprocess.check_output(["whoami"], text=True).strip()
        # A read-only grant alone cannot override the runner's writable group
        # grants. Keep WRITE_DAC so the owner can restore the temporary tree.
        operation = ["/deny", f"{user}:(OI)(CI)(WD,AD,WEA,WA,DE,DC)"] if enable else ["/remove:d", user]
        subprocess.run(["icacls", str(root), *operation, "/T", "/Q"],
                       check=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    else:
        for path in sorted(root.rglob("*"), reverse=True):
            if path.is_symlink():
                continue
            mode = 0o555 if path.is_dir() or (path.parent == root and path.name == executable) else 0o444
            path.chmod(mode if enable else mode | 0o200)
        root.chmod(0o555 if enable else 0o755)


def readonly_enforced(root):
    probe = root / ".kin-write-probe"
    try:
        with probe.open("xb"):
            pass
    except PermissionError:
        return True
    probe.unlink()
    return False
