#include "../app/office_duplicates.h"
#include "../ops/elevated_delete.h"
#include "../common/recycle_index.h"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <thread>
#include <winioctl.h>
#include <chrono>
namespace fs = std::filesystem;
namespace dup = pulse::office::duplicates;
int failures = 0;
void Check(bool ok, const char* name) { std::cout << (ok ? "[PASS] " : "[FAIL] ") << name << '\n'; if (!ok) ++failures; }
void Write(const fs::path& path, const std::string& text) { std::ofstream file(path, std::ios::binary); file << text; }
dup::Scan Scan(const std::vector<std::wstring>& roots) { std::atomic_bool cancel{false}; dup::Progress p; return dup::Find(roots, cancel, p); }
bool Junction(const fs::path& path, const fs::path& target) {
    if (!CreateDirectoryW(path.c_str(), nullptr)) return false;
    HANDLE handle = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    struct Mount { DWORD tag; WORD length, reserved, offset, bytes, print_offset, print_bytes; wchar_t name[2048]; } data{};
    const std::wstring name = L"\\??\\" + target.wstring();
    data.tag = IO_REPARSE_TAG_MOUNT_POINT; data.bytes = static_cast<WORD>(name.size()*sizeof(wchar_t));
    data.print_offset = static_cast<WORD>(data.bytes + sizeof(wchar_t));
    data.length = static_cast<WORD>(8 + data.print_offset + sizeof(wchar_t));
    memcpy(data.name, name.c_str(), data.bytes + sizeof(wchar_t)); DWORD returned = 0;
    const bool ok = DeviceIoControl(handle, FSCTL_SET_REPARSE_POINT, &data, data.length+8, nullptr, 0, &returned, nullptr) != FALSE;
    CloseHandle(handle); return ok;
}
void Sparse(const fs::path& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    DWORD returned = 0; DeviceIoControl(h, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &returned, nullptr);
    LARGE_INTEGER end{}; end.QuadPart = 256ull*1024*1024; SetFilePointerEx(h, end, nullptr, FILE_BEGIN); SetEndOfFile(h); CloseHandle(h);
}
int wmain(int argc, wchar_t** argv) {
    const bool scan_only = argc == 3 && std::wstring(argv[1]) == L"--scan-only";
    if (!scan_only && (argc != 2 || argv[1][0] == L'-')) return 2;
    const auto parent = fs::absolute(argv[scan_only ? 2 : 1]);
    fs::create_directories(parent);
    const fs::path root = parent / (L"fixture-" + std::to_wstring(GetCurrentProcessId()) + L"-" + std::to_wstring(GetTickCount64()));
    if (!fs::create_directory(root)) return 2;
    fs::create_directories(root / L"a" / L"nested"); fs::create_directories(root / L"b"); fs::create_directories(root / L"empty");
    const auto a = root / L"a" / L"original.bin", b = root / L"b" / L"renamed.bin";
    Write(a, "exact bytes\n"); Write(b, "exact bytes\n"); Write(root/L"b"/L"different.bin", "other bytes\n");
    const auto scan = Scan({(root/L"a").wstring(), (root/L"b").wstring(), (root/L"a"/L"nested").wstring(), (root/L"a").wstring()});
    Check(scan.groups.size() == 1 && scan.groups[0].files.size() == 2 && scan.reclaimable == 12, "renamed exact copies; same-size different content excluded; overlapping roots deduplicated");
    Check(Scan({(root/L"empty").wstring()}).groups.empty(), "empty/no-match");
    Check(Scan({root.root_path().wstring()}).groups.empty(), "whole drive root rejected");
    std::atomic_bool cancel{true}; dup::Progress progress;
    const auto cancelled = dup::Find({root.wstring()}, cancel, progress);
    Check(cancelled.cancelled && cancelled.groups.empty(), "pre-cancel has no actionable results");
    const auto hard = root/L"a"/L"hard.bin";
    Check(CreateHardLinkW(hard.c_str(), a.c_str(), nullptr) != FALSE, "NTFS hardlink fixture created");
    const auto links = Scan({root.wstring()});
    Check(links.groups.size() == 1 && links.groups[0].files.size() == 2 && links.hardlinks == 1 && links.reclaimable == 12,
        "volume/file ID merges hardlinks and excludes them from recoverable estimate");
    fs::create_directories(root/L"scope"); fs::create_directories(root/L"outside");
    Write(root/L"scope"/L"local.bin", "junction bytes"); Write(root/L"outside"/L"remote.bin", "junction bytes");
    Check(Junction(root/L"scope"/L"junction", root/L"outside"), "synthetic directory junction created");
    const auto junction = Scan({(root/L"scope").wstring()});
    Check(junction.groups.empty() && junction.skipped == 1, "directory junction not followed");
    Check(Scan({(root/L"scope"/L"junction").wstring()}).groups.empty(), "junction root rejected");
    HANDLE busy = CreateFileW((root/L"scope"/L"local.bin").c_str(), GENERIC_READ, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    Check(Scan({(root/L"scope").wstring()}).skipped >= 2, "unreadable locked fixture safely skipped"); CloseHandle(busy);
    Write(root/L"scope"/L"offline.bin", "cloud bytes");
    SetFileAttributesW((root/L"scope"/L"offline.bin").c_str(), FILE_ATTRIBUTE_OFFLINE);
    Check(Scan({(root/L"scope").wstring()}).skipped >= 2, "offline placeholder attribute safely skipped without reading");
    fs::create_directories(root/L"cancel"); Sparse(root/L"cancel"/L"one.bin"); Sparse(root/L"cancel"/L"two.bin");
    std::atomic_bool live_cancel{false}, finished{false}; dup::Progress live_progress; dup::Scan interrupted;
    std::thread running([&] { interrupted=dup::Find({(root/L"cancel").wstring()},live_cancel,live_progress); finished.store(true); });
    const auto deadline=GetTickCount64()+10000;
    while(!finished.load() && !live_progress.hashed.load() && GetTickCount64()<deadline) std::this_thread::yield();
    const auto cancel_at=GetTickCount64(); live_cancel.store(true); running.join();
    Check(interrupted.cancelled && interrupted.groups.empty() && GetTickCount64()-cancel_at<2000, "running hash scan cancels promptly with no actionable partial groups");
    fs::create_directories(root/L"streams");
    const auto stream_a=root/L"streams"/L"a.bin", stream_b=root/L"streams"/L"b.bin";
    Write(stream_a,"unnamed data equal"); Write(stream_b,"unnamed data equal");
    Write(fs::path(stream_a.wstring()+L":note"),"unique named stream data");
    const auto named=Scan({(root/L"streams").wstring()});
    Check(named.groups.empty() && named.skipped==1 && !named.issues.empty() && named.issues[0].error==ERROR_NOT_SUPPORTED,"named NTFS data stream excluded even when default stream matches");
    if (scan.groups.size() != 1 || scan.groups[0].files.size() != 2) return 1;
    auto mixed = scan.groups.front();
    mixed.files.back().identity.volume ^= 1;
    Check(!dup::IsCrossVolume(scan.groups.front()) && dup::IsCrossVolume(mixed) && dup::Reclaimable(mixed) == 0,
        "mixed-volume group is read-only with zero reclaimable bytes");
    if (scan_only) return failures ? 1 : 0;
    std::atomic_bool no_cancel{false};
    std::atomic_bool cancel_cleanup{true};
    const auto stopped=dup::Recycle(scan,{{0,0}},cancel_cleanup);
    Check(stopped.error==ERROR_CANCELLED && stopped.items.size()==1 && !stopped.items[0].recycled && stopped.items[0].error==ERROR_CANCELLED,"cancelled cleanup retains an explicit not-moved receipt for each selection");
    const auto all = dup::Recycle(scan, {{0,0},{0,1}}, no_cancel);
    Check(all.error && all.recycled == 0 && fs::exists(a) && fs::exists(b), "all-selected group refused without mutation");
    size_t hard_index = links.groups.empty() ? 0 : (links.groups[0].files[0].links > 1 ? 0 : 1);
    const auto hard_result = dup::Recycle(links, {{0,hard_index}}, no_cancel);
    Check(hard_result.error && hard_result.recycled == 0 && fs::exists(a) && fs::exists(hard), "hardlink cleanup refused");
    // Fresh separate roots make the remaining destructive checks independent.
    fs::create_directories(root/L"clean");
    const auto kept = root/L"clean"/L"keep.bin", extra = root/L"clean"/L"extra.bin";
    Write(kept, "safe synthetic recycle bytes"); Write(extra, "safe synthetic recycle bytes");
    auto clean_scan = Scan({(root/L"clean").wstring()});
    size_t extra_index = clean_scan.groups[0].files[0].path == extra.wstring() ? 0 : 1;
    const auto before = fs::last_write_time(extra);
    fs::rename(extra, root/L"clean"/L"old-extra.bin"); Write(extra, "safe synthetic recycle bytes"); fs::last_write_time(extra, before);
    const auto stale = dup::Recycle(clean_scan, {{0,extra_index}}, no_cancel);
    Check(stale.error && stale.recycled == 0 && fs::exists(extra), "replaced identity with identical size/time/bytes refused");
    // Scan fresh, then change bytes without changing size or write time.
    clean_scan = Scan({(root/L"clean").wstring()});
    extra_index = 0;
    for (size_t i=0;i<clean_scan.groups[0].files.size();++i) if(clean_scan.groups[0].files[i].path==extra.wstring()) extra_index=i;
    const auto same_time = fs::last_write_time(extra);
    Write(extra, "DIFF synthetic recycle bytes"); fs::last_write_time(extra, same_time);
    const auto changed = dup::Recycle(clean_scan, {{0,extra_index}}, no_cancel);
    Check(changed.error && !changed.recycled && fs::exists(extra), "content recheck rejects same-size/time changes");
    Write(extra, "safe synthetic recycle bytes");
    clean_scan = Scan({(root/L"clean").wstring()});
    for (size_t i=0;i<clean_scan.groups[0].files.size();++i) if(clean_scan.groups[0].files[i].path==extra.wstring()) extra_index=i;
    auto crossed = clean_scan; crossed.groups[0].files[extra_index].identity.volume ^= 1;
    const auto cross = dup::Recycle(crossed, {{0,extra_index}}, no_cancel);
    Check(cross.error && !cross.recycled && fs::exists(extra), "cross-volume identity refused");
    fs::create_directories(root/L"parent-swap");
    Write(root/L"parent-swap"/L"one.bin", "parent identity fixture"); Write(root/L"parent-swap"/L"two.bin", "parent identity fixture");
    const auto parent_scan=Scan({(root/L"parent-swap").wstring()});
    fs::rename(root/L"parent-swap",root/L"parent-old"); fs::create_directory(root/L"parent-swap");
    fs::rename(root/L"parent-old"/L"one.bin",root/L"parent-swap"/L"one.bin");
    fs::rename(root/L"parent-old"/L"two.bin",root/L"parent-swap"/L"two.bin");
    const auto parent_changed=dup::Recycle(parent_scan,{{0,0}},no_cancel);
    Check(parent_changed.error && !parent_changed.recycled && fs::exists(root/L"parent-swap"/L"one.bin"), "replaced parent directory refused even when file identities are unchanged");
    wchar_t temp[32768]{}; GetTempPathW(32768,temp);
    const auto cross_root=fs::path(temp)/(L"PulseDupCross-"+std::to_wstring(GetCurrentProcessId()));
    fs::create_directories(cross_root); fs::create_directories(root/L"cross-volume");
    Write(cross_root/L"one.bin","real cross volume fixture"); Write(root/L"cross-volume"/L"two.bin","real cross volume fixture");
    const auto volumes=Scan({cross_root.wstring(),(root/L"cross-volume").wstring()});
    Check(volumes.groups.size()==1 && volumes.reclaimable == 0 && volumes.groups[0].files[0].identity.volume!=volumes.groups[0].files[1].identity.volume,"real C/E synthetic cross-volume group found");
    const auto across=dup::Recycle(volumes,{{0,0}},no_cancel);
    Check(across.error && !across.recycled && fs::exists(cross_root/L"one.bin") && fs::exists(root/L"cross-volume"/L"two.bin"),"real cross-volume cleanup refused before mutation");
    std::wcout << L"Cross-volume synthetic fixture: " << cross_root.wstring() << L'\n';
    fs::create_directories(root/L"late-stream");
    const auto late_a=root/L"late-stream"/L"a.bin", late_b=root/L"late-stream"/L"b.bin";
    Write(late_a,"late stream fixture"); Write(late_b,"late stream fixture");
    const auto late=Scan({(root/L"late-stream").wstring()});
    const auto late_time=fs::last_write_time(late_a);
    Write(fs::path(late_a.wstring()+L":note"),"do not lose this stream"); fs::last_write_time(late_a,late_time);
    size_t late_index=late.groups[0].files[0].path==late_a.wstring()?0:1;
    const auto late_result=dup::Recycle(late,{{0,late_index}},no_cancel);
    Check(late_result.error && !late_result.recycled && fs::exists(late_a) && fs::exists(late_b),"stream added after scan refuses cleanup with source identities and times unchanged");
    Check(late_result.items.size()==1 && !late_result.items[0].recycled && late_result.items[0].error!=0,"per-item refusal reports not moved");
    Check(CreateHardLinkW((root/L"outside-alias.bin").c_str(), a.c_str(), nullptr)!=FALSE,"hardlink alias outside selected roots created");
    const auto external_link=Scan({(root/L"a").wstring(),(root/L"b").wstring()});
    Check(external_link.groups.size()==1 && external_link.groups[0].files.size()==2 && external_link.reclaimable==12,"out-of-scope hardlink adds no recoverable storage; only independent copy counted");
    const auto policy = pulse::ops::QueryRecyclePolicy(extra.wstring());
    const auto recycled = dup::Recycle(clean_scan, {{0,extra_index}}, no_cancel);
    std::wcout << L"Recycle policy: available=" << policy.available << L", max=" << policy.limits.max_bytes << L"; error=" << recycled.error << L'\n';
    Check(!recycled.error && recycled.recycled == 1 && !fs::exists(extra) && fs::exists(kept) && (recycled.items.size()==1 && recycled.items[0].recycled) && fs::exists(recycled.items[0].payload), "synthetic selection moved to system Recycle Bin, unchecked copy retained");
    Check(recycled.items.size()==1 && recycled.items[0].recycled && recycled.items[0].path==extra.wstring() && !recycled.items[0].payload.empty(),"per-item success reports actual original and recycle paths");
    if ((recycled.items.size()==1 && recycled.items[0].recycled)) {
        auto index = recycled.items[0].payload; auto slash=index.find_last_of(L'\\'); index[slash+2]=L'I';
        pulse::recycle::IndexRecord record;
        Check(pulse::recycle::ReadIndex(index, record) && record.original_path == extra.wstring(), "system recycle metadata retains original synthetic path");
        std::wcout << L"Recycled payload: " << recycled.items[0].payload << L'\n';
    }
    std::wcout << L"Preserved synthetic fixture: " << root.wstring() << L'\n';
    return failures ? 1 : 0;
}
