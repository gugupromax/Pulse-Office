"""Package the per-user workbench with an explicit runtime allowlist."""
import argparse
import hashlib
import json
from pathlib import Path
import tempfile
import zipfile

from check_workbench_runtime import (
    LIBREOFFICE_FILES, OCR_FILES, check_libreoffice, check_ocr, require_files,
)

root = Path(__file__).resolve().parents[2]
parser = argparse.ArgumentParser()
parser.add_argument("--build", type=Path, required=True)
parser.add_argument("--support", type=Path)
parser.add_argument("--ocr-dir", type=Path, required=True)
parser.add_argument("--libreoffice-dir", type=Path, required=True)
parser.add_argument("--out", type=Path)
args = parser.parse_args()
version = (root / "version.txt").read_text().strip()
revision = (root / "cmake/workbench-revision.txt").read_text().strip()
version += f"-workbench.{revision}"
output = args.out or root / "dist" / f"PulseWorkbench-{version}-windows-x64.zip"
support = args.support or args.build
require_files(args.ocr_dir, OCR_FILES, "OCR")
require_files(args.libreoffice_dir, LIBREOFFICE_FILES, "LibreOffice")
files = {}
for name in ("pulse.exe", "Pulse.Preview.exe", "Pulse.AI.exe", "Pulse.Content.exe", "Pulse.Document.exe",
             "pulse_elevated.exe", "pulse_shell.exe", "pulse_hotkey_broker.exe", "lumatext.dll", "pdfium.dll"):
    binary = args.build / name
    if not binary.is_file():
        if name in ("pulse.exe", "Pulse.Preview.exe"):
            raise SystemExit(f"Missing workbench output: {binary}")
        binary = support / name
    if not binary.is_file():
        raise SystemExit(f"Missing supporting file: {binary}")
    files[f"app/{name}"] = binary
for name, location in (
    ("Pulse-Office/LICENSE", "LICENSE"),
    ("Pulse-Office/NOTICE", "NOTICE"),
    ("MultiTool-Office/LICENSE", "office/ocr/LICENSE"),
    ("MultiTool-Office/NOTICE", "office/ocr/NOTICE"),
    ("MultiTool-Office/THIRD-PARTY-NOTICES.txt", "office/ocr/THIRD-PARTY-NOTICES.txt"),
    ("ib-pinyin/LICENSE.txt", "third_party/ib-pinyin-cpp/LICENSE.txt"),
    ("md4c/LICENSE.md", "third_party/md4c/LICENSE.md"),
):
    files[f"app/licenses/{name}"] = root / location
for category in ("PDFium", "LumaText"):
    folder = support / "licenses" / category
    notices = [path for path in folder.rglob("*") if path.is_file()]
    if not notices:
        raise SystemExit(f"Missing notices: {folder}")
    for path in notices:
        files[f"app/licenses/{category}/{path.relative_to(folder).as_posix()}"] = path
for name, folder in (("ocr-worker", args.ocr_dir), ("libreoffice", args.libreoffice_dir)):
    for path in folder.rglob("*"):
        if path.is_file() and path.suffix.lower() != ".msi":
            files[f"app/{name}/{path.relative_to(folder).as_posix()}"] = path

check_ocr(args.ocr_dir)
check_libreoffice(args.libreoffice_dir)


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


output.parent.mkdir(parents=True, exist_ok=True)
with tempfile.TemporaryDirectory(prefix=".workbench-", dir=output.parent) as staging:
    temp = Path(staging) / output.name
    manifest = dict(edition="PulseWorkbench", version=version, files=[])
    print(f"Packaging {len(files)} runtime files", flush=True)
    with zipfile.ZipFile(temp, "w", zipfile.ZIP_DEFLATED) as archive:
        for name, path in sorted(files.items()):
            member = zipfile.ZipInfo.from_file(path, f"PulseWorkbench/{name}")
            member.compress_type = zipfile.ZIP_DEFLATED
            checksum = hashlib.sha256()
            size = 0
            with path.open("rb") as source, archive.open(member, "w") as target:
                for block in iter(lambda: source.read(1024 * 1024), b""):
                    target.write(block)
                    checksum.update(block)
                    size += len(block)
            manifest["files"].append(dict(path=name, size=size, sha256=checksum.hexdigest()))
        for name in ("Install-PulseWorkbench.cmd", "Install-PulseWorkbench.ps1"):
            archive.write(root / "scripts" / name, f"PulseWorkbench/{name}")
        archive.write(root / "docs/workbench.md", "PulseWorkbench/README.md")
        archive.writestr("PulseWorkbench/manifest.json", json.dumps(manifest, indent=2, ensure_ascii=False))
    temp.replace(output)
print(output, output.stat().st_size, digest(output))
