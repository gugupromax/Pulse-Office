"""Generate the native archive declaration bound to a Pulse executable."""
import argparse
import hashlib
import json
from pathlib import Path


def generate(declaration, plugin_dir, output):
    def digest(name):
        return hashlib.sha256((plugin_dir / name).read_bytes()).hexdigest()

    manifest = json.loads(declaration.read_text(encoding="utf-8"))
    if manifest["id"] != "pulse.7zip":
        raise ValueError("Expected the Pulse archive declaration")
    manifest["native"] = {
        "version": 1, "architecture": "windows-x64", "library": "pulse_7zip.dll",
        "sha256": digest("pulse_7zip.dll"),
        "files": [{"path": name, "sha256": digest(name)}
                  for name in ("pulse_7zip_worker.exe", "7z.dll")]
    }
    output.parent.mkdir(parents=True, exist_ok=True)
    payload = output.with_suffix(".json")
    payload.write_text(json.dumps(manifest, ensure_ascii=False, separators=(",", ":")), encoding="utf-8")
    output.write_text(f'PULSE_BUNDLED_ARCHIVE RCDATA "{payload.resolve().as_posix()}"\n', encoding="utf-8")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("declaration", "plugin_dir", "output"):
        parser.add_argument(name, type=Path)
    args = parser.parse_args()
    generate(args.declaration, args.plugin_dir, args.output)
