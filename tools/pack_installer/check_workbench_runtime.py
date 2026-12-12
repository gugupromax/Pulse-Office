"""Exercise the executables and protocols required by the Workbench office tools."""

import argparse
import json
from pathlib import Path
import subprocess
import tempfile
import zipfile


OCR_FILES = (
    "ocr-worker.exe",
    "_internal/python312.dll",
    "_internal/onnxruntime/capi/onnxruntime_pybind11_state.pyd",
    "_internal/rapidocr_onnxruntime/config.yaml",
    "_internal/rapidocr_onnxruntime/models/ch_PP-OCRv4_det_infer.onnx",
    "_internal/rapidocr_onnxruntime/models/ch_PP-OCRv4_rec_infer.onnx",
    "_internal/rapidocr_onnxruntime/models/ch_ppocr_mobile_v2.0_cls_infer.onnx",
    "_internal/pypdfium2_raw/pdfium.dll",
)
LIBREOFFICE_FILES = (
    "program/soffice.com", "program/soffice.exe", "program/soffice.bin",
    "program/writerlo.dll", "program/services.rdb", "program/vcruntime140.dll",
    "program/vcruntime140_1.dll", "program/msvcp140.dll", "share/registry/main.xcd",
    "share/registry/writer.xcd", "license.txt", "NOTICE",
)


def require_files(directory, files, label):
    for name in files:
        path = directory / name
        if not path.is_file() or not path.stat().st_size:
            raise SystemExit(f"Missing {label} runtime file: {path}")


def check_ocr(directory):
    exe = (directory / "ocr-worker.exe").resolve()
    sample = Path(__file__).resolve().parents[2] / "office/ocr/smoke.png"
    request = {"version": 1, "op": "recognize", "id": "pulse-office-ocr",
               "path": str(sample), "pages": "all", "dpi": 200}
    result = subprocess.run([exe], cwd=exe.parent, input=json.dumps(request) + "\n",
                            text=True, encoding="utf-8", capture_output=True, timeout=180,
                            creationflags=subprocess.CREATE_NO_WINDOW)
    if result.returncode:
        raise SystemExit(f"OCR worker failed ({result.returncode}): {result.stderr}")
    frames = [json.loads(line) for line in result.stdout.splitlines()]
    if ([frame.get("kind") for frame in frames] != ["ready", "page", "done"] or
            any(frame.get("version") != 1 or frame.get("id") != request["id"] for frame in frames)):
        raise SystemExit(f"Unexpected OCR response: {result.stdout}")
    lines = [entry["text"] for entry in frames[1]["lines"]]
    if lines != ["Office", "OCR 2026"]:
        raise SystemExit(f"Unexpected OCR text: {lines}")
    print("OCR worker verified: Office / OCR 2026", flush=True)


def check_libreoffice(directory):
    exe = (directory / "program/soffice.com").resolve()
    open_xml = "http://schemas.openxmlformats.org"
    with tempfile.TemporaryDirectory(prefix="pulse-word-to-pdf-") as temp:
        work = Path(temp).resolve()
        docx = work / "probe.docx"
        with zipfile.ZipFile(docx, "w") as doc:
            doc.writestr("[Content_Types].xml", f'''<Types xmlns="{open_xml}/package/2006/content-types">
<Default Extension="rels" ContentType="application/vnd.openxmlformats-package.relationships+xml"/>
<Override PartName="/word/document.xml" ContentType="application/vnd.openxmlformats-officedocument.wordprocessingml.document.main+xml"/>
</Types>''')
            doc.writestr("_rels/.rels", f'''<Relationships xmlns="{open_xml}/package/2006/relationships">
<Relationship Id="rId1" Type="{open_xml}/officeDocument/2006/relationships/officeDocument" Target="word/document.xml"/>
</Relationships>''')
            doc.writestr("word/document.xml", f'''<w:document xmlns:w="{open_xml}/wordprocessingml/2006/main">
<w:body><w:p><w:r><w:t>Pulse Word to PDF</w:t></w:r></w:p></w:body></w:document>''')
        profile = (work / "profile").as_uri()
        out = work / "output"
        out.mkdir()
        log = work / "conversion.log"
        with log.open("wb") as sink:
            command = [exe, f"-env:UserInstallation={profile}", "--headless", "--nologo", "--nodefault",
                       "--norestore", "--convert-to", "pdf:writer_pdf_Export", "--outdir", out, docx]
            with subprocess.Popen(command, cwd=exe.parent, stdout=sink, stderr=subprocess.STDOUT,
                                  creationflags=subprocess.CREATE_NO_WINDOW) as process:
                try:
                    exit_code = process.wait(timeout=180)
                except subprocess.TimeoutExpired:
                    subprocess.run(["taskkill.exe", "/T", "/F", "/PID", str(process.pid)],
                                   capture_output=True, creationflags=subprocess.CREATE_NO_WINDOW, timeout=10)
                    process.kill()
                    raise SystemExit(f"Word to PDF timed out: {log.read_bytes()!r}") from None
        pdf = out / "probe.pdf"
        if exit_code or not pdf.is_file() or not pdf.read_bytes().startswith(b"%PDF-"):
            raise SystemExit(f"Word to PDF failed ({exit_code}): {log.read_bytes()!r}")
    print("LibreOffice verified: DOCX converted to PDF", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ocr-dir", type=Path)
    parser.add_argument("--libreoffice-dir", type=Path)
    args = parser.parse_args()
    if not args.ocr_dir and not args.libreoffice_dir:
        parser.error("at least one runtime directory is required")
    if args.ocr_dir:
        require_files(args.ocr_dir, OCR_FILES, "OCR")
        check_ocr(args.ocr_dir)
    if args.libreoffice_dir:
        require_files(args.libreoffice_dir, LIBREOFFICE_FILES, "LibreOffice")
        check_libreoffice(args.libreoffice_dir)
