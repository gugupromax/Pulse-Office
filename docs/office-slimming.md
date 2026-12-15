# Pulse Office feature reduction

Pulse Office no longer provides its profile-based sidebar to-do list, Windows startup-item manager, Windows Update service controls, program firewall manager, or popup blocker. Their sidebar and command-palette actions, dedicated implementations, and popup-monitor startup/shutdown hooks have been removed. Existing profile data is left in place and is no longer consumed by these features. Sidebar section 8 is retired; system tools retain section id 9 so persisted section masks remain meaningful. The original file tag named 待办 is unchanged.

The inactive OCR worker, LibreOffice document-to-PDF conversion, and Rust archive extractor sources and preparation scripts have been removed. Current collectors for both setup and Workbench packages exclude those runtimes and their dedicated notices, including stale copies left in a build directory. No existing build, backup, installation, or package is removed by this source change.

## Retained dependencies

- `office_archive.cpp` calls the installed standalone 7-Zip through `workbench_tools`; it is not the retired Rust extractor.
- Current PDF text export calls `ReadPdfTextForExport` through the document reader and `Pulse.Document.exe`, which uses PDFium. The document host, PDFium, native Office/ZIP/XML readers, and their notices remain required for current export, preview, and original content features.
- Original archive previews, archive extensions and their codec/worker infrastructure remain. They are distinct from `pulse_office_archive.dll`.
- The dialog runtime manifest validator and packaging dependency allowlist still recognize `pulse_office_archive.dll` in an explicitly supplied historical immutable manifest. This only preserves compatibility with old bundles; current collectors do not add the DLL and no current Office path loads it. Historical packages retain their own notices.
- Right-click menu management, default-app queries, memory optimization, C-drive cleanup, Everything, original preview, text editing/conversion, image conversion, and both duplicate-file workflows remain.

## Verification scope

Use the isolated launchers and evidence under `bench_data/office-slim-20261214`; no daily installed executable or operating-system setting is changed. Synthetic package tests verify stale retired runtimes are excluded and current Document/PDFium payloads remain. Focused sidebar ordering tests preserve old mask positions, and text-save tests preserve conflict/recovery behavior. Final visual checks must use the actual isolated file-manager entry point; a successful build alone is not UI acceptance.
