import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import unittest
import zipfile

import pack_workbench_exe as setup


class WorkbenchSetupTest(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.zip = self.root / "candidate.zip"
        self.files = ["pulse.exe", "Pulse.Preview.exe", "Pulse.Document.exe", "pdfium.dll", "licenses/test.txt"]
        with zipfile.ZipFile(self.zip, "w") as z:
            rows = []
            for name in self.files:
                data = name.encode()
                z.writestr("PulseWorkbench/app/" + name, data)
                rows.append(dict(path="app/" + name, sha256=hashlib.sha256(data).hexdigest(), size=len(data)))
            z.writestr("PulseWorkbench/manifest.json", json.dumps(dict(edition="PulseWorkbench", files=rows)))

    def test_reject_unlisted_files(self):
        with zipfile.ZipFile(self.zip, "a") as z:
            z.writestr("PulseWorkbench/app/other.exe", b"x")
        with zipfile.ZipFile(self.zip) as z, self.assertRaisesRegex(ValueError, "Unlisted"):
            setup.verify_payload(z, self.root / "payload")

    @unittest.skipUnless(os.name == "nt", "Requires Windows and NSIS")
    def test_install_and_rollback(self):
        try:
            compiler = setup.find_nsis()
        except FileNotFoundError as exc:
            self.skipTest(str(exc))
        with zipfile.ZipFile(self.zip) as z:
            source = setup.render(setup.verify_payload(z, self.root / "payload"))
        # Redirect all persistent state, including the default path, to this private test directory.
        source = source.replace("RequestExecutionLevel highest", "RequestExecutionLevel user")
        source = source.replace(r"$LOCALAPPDATA\Programs\Pulse", r"$EXEDIR\default")
        source = source.replace("$SMPROGRAMS", "$EXEDIR")
        source = source.replace('ReadRegStr $0 HKCU', 'ReadINIStr $0 "$EXEDIR\\test.ini"')
        source = source.replace('WriteRegStr HKCU', 'WriteINIStr "$EXEDIR\\test.ini"')
        source = "\n".join('    StrCpy $0 ""' if 'ReadRegStr $0 HKLM' in l else l for l in source.splitlines())
        self.assertNotIn("RegStr", source)
        self.assertNotIn("SMPROGRAMS", source)
        (self.root / "test.nsi").write_text(source, encoding="utf-8-sig")
        subprocess.run([compiler, "/V2", "test.nsi"], cwd=self.root, check=True)

        def install(*args, status=0):
            # NSIS requires /D= unquoted, even when it contains spaces.
            cmd = f'"{self.root / "PulseInstaller.exe"}" /S ' + " ".join(args)
            result = subprocess.run(cmd, cwd=self.root, timeout=90)
            self.assertEqual(result.returncode, status)

        dest = self.root / "中文 Pulse"
        link = self.root / "Pulse.lnk"
        ini = self.root / "test.ini"
        install("/NoShortcut", f"/D={dest}")
        self.assertFalse(link.exists() or ini.exists())
        for name in self.files:
            self.assertEqual((dest / name).read_bytes(), name.encode())
        keep = dest / "keep.txt"
        keep.write_bytes(b"mine")
        install(f"/D={dest}")
        self.assertTrue(link.exists() and ini.exists())
        for remove in (link, ini):
            remove.unlink()
            (dest / "pulse.exe").write_bytes(b"old")
            install()
            self.assertEqual((dest / "pulse.exe").read_bytes(), b"pulse.exe")
            self.assertEqual(keep.read_bytes(), b"mine")
        occupied = self.root / "occupied"
        occupied.mkdir()
        (occupied / "pulse.exe").write_bytes(b"mine")
        install("/NoShortcut", f"/D={occupied}", status=1)
        self.assertEqual((occupied / "pulse.exe").read_bytes(), b"mine")
        (dest / "Pulse.Document.exe").write_bytes(b"old")
        (dest / "licenses/test.txt").unlink()
        (dest / "licenses/test.txt").mkdir()
        install("/NoShortcut", f"/D={dest}", status=2)
        self.assertEqual((dest / "Pulse.Document.exe").read_bytes(), b"old")
        self.assertTrue((dest / "licenses/test.txt").is_dir())


if __name__ == "__main__":
    unittest.main()
