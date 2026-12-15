# Exact duplicate files (first version)

Select one or more folder rows in Pulse's file list and open their item context menu. **Find duplicates in selected folders (recycle only)** appears directly below Open (the current menu flattens the Office actions). It scans one or more selected local folders, never a drive root. Scanning is read-only and cancellable. Nothing is checked automatically, and no keeper is recommended.

The current-folder background menu and command palette offer **Find duplicates here (can delete permanently)**. This original Pulse command can offer permanent deletion with explicit confirmation when the Recycle Bin cannot hold the files. The recycling-only guarantees below apply to the selected-folder command.

The worker filters by size, streams SHA-256, then compares bytes. Volume serial and file ID identify physical files; observed hardlink aliases appear as read-only rows. Reparse points (including directory junctions), offline/recall placeholders, unreadable files, files with named data streams, and files whose streams cannot be verified are skipped. Only files proven to have a single unnamed data stream can become candidates. At most 100 issue paths and Windows error codes are retained. Safety limits are 200,000 observed files, 50,000 queued/visited directories, and 10,000 result rows; incomplete results are marked.

Space is a logical-byte estimate for independent copies while retaining a physical copy in each group. Groups spanning multiple volumes are marked read-only, cannot be checked and contribute zero bytes to both the group and scan estimates. Linked objects are never counted as reclaimable, including links outside the selected roots. Compressed/sparse files may occupy less. **Moving to the Recycle Bin does not free that storage. Space may be freed after emptying the bin; this feature never empties it.**

Cleanup requires individually checked files and confirmation showing their full paths. Recycling an entirely checked group is disabled. Before any move, the worker reopens and locks affected ancestors, verifies parent and file identities, size, write time, link count and data streams, compares bytes again, and keeps an unchecked copy open. Cross-volume groups, hardlink selections, changed identities, unverifiable streams and unsafe/unknown recycle policies are refused. Each selected path receives an actual recycled/not-moved receipt. Results cannot be reused after a cleanup attempt.

Cleanup uses the existing native system Recycle Bin metadata writer with a caller-held DELETE handle, so the rename acts on the verified object. This entry point does not call permanent deletion, elevation, Shell fallback or quota compaction. Restore successful files through the system Recycle Bin. The first version does not add these moves to Pulse's Ctrl+Z queue.

Build and run the single-volume scan test on NTFS from an x64 Visual Studio developer prompt.

```powershell
cmake -S . -B build-duplicates-20261214 -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-duplicates-20261214 --target pulse_office_duplicates_test
.\build-duplicates-20261214\pulse_office_duplicates_test.exe --scan-only .\bench_data\duplicate-ci
```

This mode creates a fresh fixture directory under the supplied parent, checks scanning and cancellation, and simulates mixed volume IDs for the read-only and space checks. It leaves the fixtures in place and exits before calling cleanup or accessing the system Recycle Bin.

The full integration test below requires a second volume for the process temporary directory and **moves a synthetic file to the real system Recycle Bin**. Run it only when that operation is intended.

```powershell
.\build-duplicates-20261214\pulse_office_duplicates_test.exe .\bench_data\duplicate-feature-20261214
```

The full test retains its fixtures and reports the recycled payload path.
