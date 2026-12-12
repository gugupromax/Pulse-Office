import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

from check_workbench_runtime import LIBREOFFICE_FILES, OCR_FILES


class WorkbenchPackagingTest(unittest.TestCase):
    def test_missing_runtime_fails_before_replacing_archive(self):
        packer = Path(__file__).with_name("pack_workbench.py")
        with tempfile.TemporaryDirectory() as temp:
            base = Path(temp)
            output = base / "candidate.zip"
            last_package = b"previous candidate"
            output.write_bytes(last_package)
            ocr = base / "ocr"
            libreoffice = base / "libreoffice"
            command = [sys.executable, str(packer), "--build", str(base), "--out", str(output),
                       "--ocr-dir", str(ocr), "--libreoffice-dir", str(libreoffice)]

            for folder, files in ((ocr, OCR_FILES), (libreoffice, LIBREOFFICE_FILES)):
                for name in files:
                    path = folder / name
                    path.parent.mkdir(parents=True, exist_ok=True)
                    path.write_bytes(b"sentinel")

            for path, label in ((ocr / OCR_FILES[4], "OCR"),
                                (libreoffice / "program/writerlo.dll", "LibreOffice")):
                with self.subTest(runtime=label):
                    path.unlink()
                    result = subprocess.run(command, capture_output=True, text=True, check=False)
                    self.assertNotEqual(result.returncode, 0)
                    self.assertIn(f"Missing {label} runtime file: {path}", result.stderr)
                    self.assertEqual(output.read_bytes(), last_package)
                    path.write_bytes(b"sentinel")


if __name__ == "__main__":
    unittest.main()
