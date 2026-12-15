#include "office_duplicates.h"
#include "../ops/elevated_delete.h"
#include <bcrypt.h>
#include <algorithm>
#include <map>
#include <memory>
#include <tuple>
#include <utility>
#pragma comment(lib, "bcrypt.lib")

namespace pulse::office::duplicates {
namespace {
constexpr DWORD kUnsafe = FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_OFFLINE | 0x40000u | 0x400000u;
constexpr size_t kMaxFiles = 200000, kMaxIssues = 100;
struct Handle {
    HANDLE value = INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE h = INVALID_HANDLE_VALUE) : value(h) {}
    ~Handle() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle(Handle&& other) noexcept : value(std::exchange(other.value, INVALID_HANDLE_VALUE)) {}
    Handle& operator=(Handle&& other) noexcept {
        if (this != &other) { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); value = std::exchange(other.value, INVALID_HANDLE_VALUE); }
        return *this;
    }
    Handle(const Handle&) = delete;
    explicit operator bool() const { return value != INVALID_HANDLE_VALUE; }
};
std::wstring Api(const std::wstring& path) { return L"\\\\?\\" + path; }
std::wstring Normal(std::wstring path) {
    if (path.starts_with(L"\\\\?\\")) path.erase(0, 4);
    std::replace(path.begin(), path.end(), L'/', L'\\');
    if (path.size() < 4 || path[1] != L':' || path[2] != L'\\' || path.size() > 32000) return {};
    std::vector<wchar_t> full(32768);
    const DWORD n = GetFullPathNameW(path.c_str(), static_cast<DWORD>(full.size()), full.data(), nullptr);
    if (!n || n >= full.size()) return {};
    path.assign(full.data(), n);
    while (path.size() > 3 && path.back() == L'\\') path.pop_back();
    if (path.size() <= 3 || path.find(L':', 2) != std::wstring::npos) return {};
    return path;
}
bool Directory(const std::wstring& path, std::vector<Handle>& locks) {
    Handle h(CreateFileW(Api(path).c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
        nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_OPEN_NO_RECALL, nullptr));
    BY_HANDLE_FILE_INFORMATION info{};
    if (!h || !GetFileInformationByHandle(h.value, &info) || !(info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
        (info.dwFileAttributes & kUnsafe)) return false;
    locks.push_back(std::move(h));
    return true;
}
bool Parents(const std::wstring& path, std::vector<Handle>& locks, bool include_leaf = false) {
    if (Normal(path) != path) return false;
    for (size_t at = 3; at < path.size(); ++at)
        if (path[at] == L'\\' && !Directory(path.substr(0, at), locks)) return false;
    return !include_leaf || Directory(path, locks);
}
bool FileParents(const File& file, std::vector<Handle>& locks) {
    if (!Parents(file.path, locks) || locks.empty()) return false;
    BY_HANDLE_FILE_INFORMATION info{};
    return GetFileInformationByHandle(locks.back().value, &info) &&
        file.parent == Identity{info.dwVolumeSerialNumber, info.nFileIndexHigh, info.nFileIndexLow};
}
bool OnlyDefaultStream(HANDLE handle, uint64_t size) {
    std::vector<BYTE> bytes(64 * 1024);
    if (GetFileInformationByHandleEx(handle, FileStreamInfo, bytes.data(), static_cast<DWORD>(bytes.size()))) {
        const auto* stream = reinterpret_cast<const FILE_STREAM_INFO*>(bytes.data());
        if (stream->NextEntryOffset == 0 && stream->StreamNameLength == 7 * sizeof(wchar_t) &&
            std::wstring_view(stream->StreamName, 7) == L"::$DATA" && stream->StreamSize.QuadPart >= 0 &&
            static_cast<uint64_t>(stream->StreamSize.QuadPart) == size) return true;
    }
    // Unknown stream enumeration is not proof of absence. Never offer cleanup
    // on such a file, even if its unnamed data stream matches another file.
    SetLastError(ERROR_NOT_SUPPORTED);
    return false;
}
bool Info(HANDLE h, File& file) {
    BY_HANDLE_FILE_INFORMATION i{};
    if (!GetFileInformationByHandle(h, &i) || (i.dwFileAttributes & (kUnsafe | FILE_ATTRIBUTE_DIRECTORY))) return false;
    file.identity = {i.dwVolumeSerialNumber, i.nFileIndexHigh, i.nFileIndexLow};
    file.size = (static_cast<uint64_t>(i.nFileSizeHigh) << 32) | i.nFileSizeLow;
    file.modified = (static_cast<uint64_t>(i.ftLastWriteTime.dwHighDateTime) << 32) | i.ftLastWriteTime.dwLowDateTime;
    file.links = i.nNumberOfLinks;
    return (file.identity.high || file.identity.low) && OnlyDefaultStream(h, file.size);
}
bool Same(const File& a, const File& b) {
    return a.identity == b.identity && a.size == b.size && a.modified == b.modified && a.links == b.links;
}
Handle Open(const File& file, bool deleting = false) {
    Handle h(CreateFileW(Api(file.path).c_str(), GENERIC_READ | (deleting ? DELETE : 0), FILE_SHARE_READ,
        nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_OPEN_NO_RECALL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    File current;
    if (!h || !Info(h.value, current) || !Same(file, current)) return Handle{};
    return h;
}
bool Hash(HANDLE h, std::array<unsigned char, 32>& result, const std::atomic_bool& cancel) {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) return false;
    bool ok = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
    auto bytes = std::make_unique<unsigned char[]>(64 * 1024);
    while (ok && !cancel.load()) {
        DWORD read = 0;
        if (!ReadFile(h, bytes.get(), 64 * 1024, &read, nullptr)) { ok = false; break; }
        if (!read) break;
        ok = BCryptHashData(hash, bytes.get(), read, 0) >= 0;
    }
    ok = ok && !cancel.load() && BCryptFinishHash(hash, result.data(), static_cast<ULONG>(result.size()), 0) >= 0;
    if (hash) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(algorithm, 0);
    return ok;
}
bool Equal(HANDLE a, HANDLE b, const std::atomic_bool& cancel) {
    LARGE_INTEGER zero{};
    if (!SetFilePointerEx(a, zero, nullptr, FILE_BEGIN) || !SetFilePointerEx(b, zero, nullptr, FILE_BEGIN)) return false;
    auto left = std::make_unique<unsigned char[]>(65536), right = std::make_unique<unsigned char[]>(65536);
    for (;;) {
        if (cancel.load()) return false;
        DWORD na = 0, nb = 0;
        if (!ReadFile(a, left.get(), 65536, &na, nullptr) || !ReadFile(b, right.get(), 65536, &nb, nullptr) ||
            na != nb || !std::equal(left.get(), left.get() + na, right.get())) return false;
        if (!na) return true;
    }
}
void Skip(Scan& result, const std::wstring& path, DWORD error) {
    ++result.skipped;
    if (result.issues.size() < kMaxIssues) result.issues.push_back({path, error ? error : ERROR_ACCESS_DENIED});
}
using Key = std::tuple<DWORD, DWORD, DWORD>;
Key Id(const Identity& id) { return {id.volume, id.high, id.low}; }
}

bool IsCrossVolume(const Group& group) {
    return std::any_of(group.files.begin(), group.files.end(), [&](const File& file) {
        return file.identity.volume != group.files.front().identity.volume;
    });
}

uint64_t Reclaimable(const Group& group) {
    if (group.files.size() < 2 || IsCrossVolume(group)) return 0;
    size_t independent = 0;
    for (const auto& file : group.files) if (file.links == 1) ++independent;
    // A linked object always stays. Otherwise reserve one independent copy.
    const size_t copies = independent == group.files.size() ? independent - 1 : independent;
    return copies * group.files.front().size;
}

Scan Find(const std::vector<std::wstring>& roots, std::atomic_bool& cancel, Progress& progress) {
    Scan result;
    std::vector<File> files;
    std::map<Key, size_t> identities;
    std::map<Key, bool> directories;
    // Explicit stack keeps ancestor locks alive without recursive C++ calls.
    struct Pending { std::wstring path; };
    std::vector<Pending> pending;
    for (const auto& root : roots) {
        auto path = Normal(root);
        if (path.empty()) Skip(result, root, ERROR_INVALID_NAME);
        else pending.push_back({std::move(path)});
    }
    while (!pending.empty() && !cancel.load() && !result.limited) {
        auto directory = std::move(pending.back().path); pending.pop_back();
        std::vector<Handle> locks;
        if (!Parents(directory, locks, true)) { Skip(result, directory, ERROR_CANT_ACCESS_FILE); continue; }
        BY_HANDLE_FILE_INFORMATION di{};
        if (!GetFileInformationByHandle(locks.back().value, &di)) { Skip(result, directory, GetLastError()); continue; }
        if (!directories.emplace(Key{di.dwVolumeSerialNumber, di.nFileIndexHigh, di.nFileIndexLow}, true).second) continue;
        WIN32_FIND_DATAW entry{};
        HANDLE search = FindFirstFileExW((Api(directory) + L"\\*").c_str(), FindExInfoBasic, &entry, FindExSearchNameMatch, nullptr, 0);
        if (search == INVALID_HANDLE_VALUE) { Skip(result, directory, GetLastError()); continue; }
        do {
            if (cancel.load()) break;
            if (wcscmp(entry.cFileName, L".") == 0 || wcscmp(entry.cFileName, L"..") == 0) continue;
            const auto path = directory + L"\\" + entry.cFileName;
            if (entry.dwFileAttributes & kUnsafe) { Skip(result, path, ERROR_CANT_ACCESS_FILE); continue; }
            if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
                if (pending.size() + directories.size() >= 50000) { result.limited = true; break; }
                pending.push_back({path}); continue;
            }
            File file; file.path = path;
            file.parent = {di.dwVolumeSerialNumber, di.nFileIndexHigh, di.nFileIndexLow};
            Handle h(CreateFileW(Api(path).c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_OPEN_NO_RECALL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
            if (!h || !Info(h.value, file)) { Skip(result, path, GetLastError()); continue; }
            if (++progress.files > kMaxFiles) { result.limited = true; break; }
            const auto [it, fresh] = identities.emplace(Id(file.identity), files.size());
            if (!fresh) { files[it->second].aliases.push_back(path); ++result.hardlinks; continue; }
            files.push_back(std::move(file));
            if (files.size() >= kMaxFiles) { result.limited = true; break; }
        } while (FindNextFileW(search, &entry));
        const DWORD enumeration_error = GetLastError();
        FindClose(search);
        if (!cancel.load() && !result.limited && enumeration_error != ERROR_NO_MORE_FILES) Skip(result, directory, enumeration_error);
    }
    std::map<uint64_t, std::vector<size_t>> sizes;
    for (size_t i = 0; i < files.size(); ++i) sizes[files[i].size].push_back(i);
    for (const auto& [size, candidates] : sizes) {
        (void)size;
        if (cancel.load()) break;
        if (candidates.size() < 2) continue;
        std::map<std::array<unsigned char, 32>, std::vector<size_t>> hashes;
        for (const size_t index : candidates) {
            if (cancel.load()) break;
            File& file = files[index];
            std::vector<Handle> locks;
            if (!FileParents(file, locks)) { Skip(result, file.path, ERROR_CANT_ACCESS_FILE); continue; }
            auto h = Open(file);
            if (!h || !Hash(h.value, file.hash, cancel)) { Skip(result, file.path, ERROR_READ_FAULT); continue; }
            ++progress.hashed;
            hashes[file.hash].push_back(index);
        }
        for (const auto& [hash, matches] : hashes) {
            (void)hash;
            if (matches.size() < 2 || cancel.load()) continue;
            std::vector<Group> verified;
            for (const size_t index : matches) {
                if (cancel.load()) break;
                const auto& file = files[index];
                std::vector<Handle> locks;
                if (!FileParents(file, locks)) { Skip(result, file.path, ERROR_CANT_ACCESS_FILE); continue; }
                auto candidate = Open(file);
                if (!candidate) { Skip(result, file.path, ERROR_FILE_INVALID); continue; }
                bool joined = false;
                for (auto& group : verified) {
                    std::vector<Handle> keeper_locks;
                    if (!FileParents(group.files.front(), keeper_locks)) continue;
                    auto keeper = Open(group.files.front());
                    if (keeper && Equal(keeper.value, candidate.value, cancel)) {
                        group.files.push_back(file); joined = true; break;
                    }
                }
                if (!joined) verified.push_back({{file}});
            }
            for (auto& group : verified) if (group.files.size() > 1) result.groups.push_back(std::move(group));
        }
    }
    result.cancelled = cancel.load();
    if (result.cancelled) result.groups.clear();
    size_t result_rows = 0;
    for (auto it = result.groups.begin(); it != result.groups.end();) {
        size_t rows = it->files.size();
        for (const auto& file : it->files) rows += file.aliases.size();
        if (rows > 10000 - result_rows) { result.limited = true; it = result.groups.erase(it); }
        else { result_rows += rows; ++it; }
    }
    for (const auto& group : result.groups) result.reclaimable += Reclaimable(group);
    return result;
}

CleanResult Recycle(const Scan& scan, const std::vector<Selection>& selected, std::atomic_bool& cancel) {
    CleanResult result;
    const auto reject = [&](DWORD error) {
        result.error = error;
        for (auto& item : result.items) if (!item.recycled && !item.error) item.error = error;
        return std::move(result);
    };
    try {
        result.items.reserve(selected.size());
        if (scan.cancelled || selected.empty()) return reject(ERROR_CANCELLED);
        std::map<size_t, std::vector<size_t>> choices;
        for (const auto& item : selected) {
            if (item.group >= scan.groups.size() || item.file >= scan.groups[item.group].files.size()) return reject(ERROR_INVALID_PARAMETER);
            auto& indices = choices[item.group];
            if (std::find(indices.begin(), indices.end(), item.file) != indices.end()) return reject(ERROR_INVALID_PARAMETER);
            indices.push_back(item.file);
            result.items.push_back({scan.groups[item.group].files[item.file].path, {}, 0, false});
        }
        if (cancel.load()) return reject(ERROR_CANCELLED);
        std::map<std::wstring, size_t> item_indices;
        for (size_t i = 0; i < result.items.size(); ++i) item_indices.emplace(result.items[i].path, i);
        std::vector<Handle> locks;
        struct Target { const File* file; HANDLE handle; uint64_t limit; };
        std::vector<Target> targets;
        std::vector<Handle> files;
        for (const auto& [gi, indices] : choices) {
            const auto& group = scan.groups[gi];
            if (indices.size() >= group.files.size()) return reject(ERROR_INVALID_PARAMETER);
            size_t keeper_index = 0;
            while (std::find(indices.begin(), indices.end(), keeper_index) != indices.end()) ++keeper_index;
            const auto& keeper = group.files[keeper_index];
            if (IsCrossVolume(group)) return reject(ERROR_NOT_SAME_DEVICE);
            if (!FileParents(keeper, locks)) return reject(ERROR_CANT_ACCESS_FILE);
            auto kept = Open(keeper);
            if (!kept) return reject(ERROR_FILE_INVALID);
            for (const auto index : indices) {
                const auto& file = group.files[index];
                if (file.identity.volume != keeper.identity.volume || file.identity == keeper.identity || file.links != 1)
                    return reject(ERROR_NOT_SAME_DEVICE);
                if (!FileParents(file, locks)) return reject(ERROR_CANT_ACCESS_FILE);
                auto h = Open(file, true);
                if (!h || !Equal(kept.value, h.value, cancel)) return reject(ERROR_FILE_INVALID);
                const auto policy = ops::QueryRecyclePolicy(file.path);
                if (!policy.available || policy.volume_error || policy.limits.disabled || !policy.limits.max_bytes ||
                    file.size > policy.limits.max_bytes) return reject(ERROR_NOT_SUPPORTED);
                const auto bin = file.path.substr(0, 3) + L"$Recycle.Bin\\" + pulse::CurrentUserSidString();
                if (!Parents(bin, locks, true)) return reject(ERROR_NOT_SUPPORTED);
                targets.push_back({&file, h.value, policy.limits.max_bytes});
                files.push_back(std::move(h));
            }
            files.push_back(std::move(kept));
        }
        // All affected groups have been checked before the first mutation. Held
        // source/keeper/ancestor handles deny replacement and writes until finished.
        for (const auto& target : targets) {
            if (cancel.load()) return reject(ERROR_CANCELLED);
            const auto policy = ops::QueryRecyclePolicy(target.file->path);
            if (!policy.available || policy.volume_error || policy.limits.disabled || !policy.limits.max_bytes ||
                target.file->size > policy.limits.max_bytes) return reject(ERROR_NOT_SUPPORTED);
            if (!OnlyDefaultStream(target.handle, target.file->size)) return reject(ERROR_NOT_SUPPORTED);
            auto moved = ops::native_recycle::RecycleItemNative(target.file->path, target.limit, cancel,
                {}, true, {}, {}, target.handle);
            if (!moved.handled || FAILED(moved.hr) || !moved.mutated)
                return reject(moved.metrics.fallback_win32_error ? moved.metrics.fallback_win32_error : ERROR_NOT_SUPPORTED);
            ++result.recycled;
            auto& item = result.items[item_indices.at(target.file->path)];
            item.recycled = true; item.payload = std::move(moved.recycled_payload);
        }
        return result;
    } catch (...) {
        return reject(ERROR_NOT_ENOUGH_MEMORY);
    }
}
}
