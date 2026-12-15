import hashlib
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path
from zipfile import ZipFile


class WorkbenchPackagingTest(unittest.TestCase):
    def test_packaging_ignores_stale_office_runtimes(self):
        packer = Path(__file__).with_name("pack_workbench.py")
        with tempfile.TemporaryDirectory() as temp:
            base = Path(temp)
            build = base / "build"
            output = base / "candidate.zip"
            command = [sys.executable, str(packer), "--build", str(build), "--out", str(output)]
            for name in (
                "pulse.exe", "Pulse.Preview.exe", "Pulse.AI.exe", "Pulse.Content.exe", "Pulse.Document.exe",
                "pulse_elevated.exe", "pulse_shell.exe", "pulse_hotkey_broker.exe", "lumatext.dll", "pdfium.dll",
                "licenses/PDFium/LICENSE", "licenses/LumaText/LICENSE",
            ):
                path = build / name
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_bytes(name.encode())

            for stale in (False, True):
                with self.subTest(stale=stale):
                    if stale:
                        for name in ("ocr-worker/ocr-worker.exe", "libreoffice/program/soffice.exe", "pulse_office_archive.dll"):
                            path = build / name
                            path.parent.mkdir(parents=True, exist_ok=True)
                            path.write_bytes(b"sentinel")
                    result = subprocess.run(command, capture_output=True, text=True)
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                    with ZipFile(output) as archive:
                        members = {name.removeprefix("PulseWorkbench/") for name in archive.namelist()}
                        manifest = json.loads(archive.read("PulseWorkbench/manifest.json"))
                        files = {entry["path"]: entry for entry in manifest["files"]}
                        self.assertEqual(files.keys(), {name for name in members if name.startswith("app/")})
                        self.assertFalse(any(name.startswith(("app/ocr-worker/", "app/libreoffice/"))
                                             for name in members))
                        self.assertNotIn("app/pulse_office_archive.dll", members)
                        self.assertFalse(any(name.startswith("app/licenses/MultiTool-Office/") for name in members))
                        for name in ("Pulse.Document.exe", "pdfium.dll", "licenses/PDFium/LICENSE"):
                            entry = files[f"app/{name}"]
                            expected = (build / name).read_bytes()
                            self.assertEqual(archive.read(f"PulseWorkbench/app/{name}"), expected)
                            self.assertEqual(entry["sha256"], hashlib.sha256(expected).hexdigest())
                            self.assertEqual(entry["size"], len(expected))

            previous_package = output.read_bytes()
            for missing in ("Pulse.Document.exe", "pdfium.dll"):
                with self.subTest(missing=missing):
                    path = build / missing
                    data = path.read_bytes()
                    path.unlink()
                    result = subprocess.run(command, capture_output=True, text=True)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(f"Missing supporting file: {path}", result.stderr)
                    self.assertEqual(output.read_bytes(), previous_package)
                    path.write_bytes(data)


if __name__ == "__main__":
    unittest.main()
