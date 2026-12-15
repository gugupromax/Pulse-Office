"""Build the flat, upgradeable Windows setup from the verified Workbench ZIP."""
import argparse
import hashlib
import json
import os
from pathlib import Path, PureWindowsPath
import re
import shutil
import subprocess
import tempfile
import zipfile


def find_nsis():
    compiler = shutil.which("makensis.exe")
    if compiler:
        return Path(compiler)
    for env, folder in (("LOCALAPPDATA", "tauri/NSIS"), ("ProgramFiles(x86)", "NSIS"),
                        ("ProgramFiles", "NSIS")):
        if os.getenv(env):
            path = Path(os.environ[env]) / folder / "makensis.exe"
            if path.is_file():
                return path
    raise FileNotFoundError("NSIS 3 required: put makensis.exe on PATH")


def verify_payload(archive, payload):
    root = "PulseWorkbench/"
    names = archive.namelist()
    if len(names) != len(set(names)):
        raise ValueError("Duplicate ZIP entries")
    manifest = json.loads(archive.read(root + "manifest.json"))
    if manifest["edition"] != "PulseWorkbench":
        raise ValueError("Expected PulseWorkbench manifest")
    reserved = getattr(os.path, "isreserved", lambda s: PureWindowsPath(s).is_reserved())
    files = {}
    for row in manifest["files"]:
        name = row["path"]
        # Paths become literal NSIS instructions and Windows filenames.
        parts = name.split("/")
        if (parts[0] != "app" or len(parts) < 2 or
                any(not re.fullmatch(r"[\w()+. -]+", part) or part.endswith((" ", "."))
                    or reserved(part) for part in parts[1:])):
            raise ValueError(f"Invalid manifest path: {name}")
        relative = "\\".join(parts[1:])
        if relative.casefold() in files:
            raise ValueError(f"Duplicate runtime file: {name}")
        files[relative.casefold()] = relative
        target = payload.joinpath(*parts[1:])
        target.parent.mkdir(parents=True, exist_ok=True)
        digest = hashlib.sha256()
        with archive.open(root + name) as source, target.open("xb") as dest:
            for block in iter(lambda: source.read(1024 * 1024), b""):
                dest.write(block)
                digest.update(block)
        if target.stat().st_size != row["size"] or digest.hexdigest() != row["sha256"]:
            raise ValueError(f"Manifest mismatch: {name}")
    if {root + r["path"] for r in manifest["files"]} != {n for n in names if n.startswith(root + "app/")}:
        raise ValueError("Unlisted runtime files")
    if not {"pulse.exe", "pulse.preview.exe", "pulse.document.exe", "pdfium.dll"} <= files.keys():
        raise ValueError("Incomplete Pulse runtime")
    return sorted(files.values())


def render(files):
    parents = sorted({str(p) for f in files for p in PureWindowsPath(f).parents if p.parts},
                     key=lambda p: (p.count("\\"), p))

    def call(path, function):
        return f'    StrCpy $RelativeFile "{path}"\n    Call {function}'

    commands = {
        "@PARENTS@": [call(p, "PrepareTargetDirectory") + '\n    IfErrors error'
                      + f'\n    CreateDirectory "$StageDir\\previous\\{p}"\n    IfErrors error' for p in parents],
        "@PUBLISH@": [call(p, "PublishFile") + '\n    IfErrors rollback' for p in files],
        "@RESTORE@": [call(p, "RestoreFile") for p in reversed(files)],
        "@CLEANUP@": ([f'    Delete "$StageDir\\previous\\{p}"' for p in files]
                      + [f'    RMDir "$StageDir\\{tree}\\{p}"' for tree in ("new", "previous")
                         for p in reversed(parents)]
                      + ['    RMDir "$StageDir\\new"', '    RMDir "$StageDir\\previous"', '    RMDir "$StageDir"']),
    }
    source = Path(__file__).with_name("workbench.nsi").read_text(encoding="utf-8")
    for placeholder, lines in commands.items():
        source = source.replace(placeholder, "\n".join(lines))
    return source


def build(zip_path, output):
    if output.suffix.lower() != ".exe" or zip_path.resolve() == output.resolve():
        raise ValueError("Expected a separate .exe output")
    compiler = find_nsis()
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent, prefix=".setup-") as temp:
        stage = Path(temp)
        with zipfile.ZipFile(zip_path) as archive:
            files = verify_payload(archive, stage / "payload")
        (stage / "setup.nsi").write_text(render(files), encoding="utf-8-sig")
        subprocess.run([compiler, "/V2", "setup.nsi"], cwd=stage, check=True)
        (stage / "PulseInstaller.exe").replace(output)
    print(output, output.stat().st_size, f"({len(files)} files)")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--zip", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    build(args.zip, args.out)
