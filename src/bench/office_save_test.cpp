#include "../app/office_file_data.h"
#include "../app/office_todo_store.h"
#include "../common/utf8_file.h"

#include <cstdio>
#include <filesystem>
#include <objbase.h>

namespace {
namespace fs = std::filesystem;
enum class Commit { Normal, Race, PartialFailure };
Commit commit = Commit::Normal;
fs::path external_version, original_version;
bool intercepted = false;

BOOL WINAPI ReplaceFileForTest(LPCWSTR path, LPCWSTR temporary, LPCWSTR backup,
                               DWORD flags, LPVOID exclude, LPVOID reserved) {
    if (commit == Commit::Race) {
        intercepted = ReplaceFileW(path, external_version.c_str(), original_version.c_str(),
            0, nullptr, nullptr) != FALSE;
        if (!intercepted) return FALSE;
    }
    if (commit == Commit::PartialFailure) {
        // Reproduce the documented 1177 state with the two real version files.
        intercepted = MoveFileW(path, backup) != FALSE;
        if (intercepted) SetLastError(ERROR_UNABLE_TO_MOVE_REPLACEMENT_2);
        return FALSE;
    }
    return ReplaceFileW(path, temporary, backup, flags, exclude, reserved);
}
}

// Intercept only the final commit; the rest of the production save runs as usual.
#define ReplaceFileW ReplaceFileForTest
#include "../app/office_text_document.cpp"
#undef ReplaceFileW

namespace {
using namespace pulse::office;

int failures = 0;
void Check(bool result, const char* name) {
    std::printf("[%s] %s\n", result ? "PASS" : "FAIL", name);
    if (!result) ++failures;
}

bool HasText(const fs::path& path, const std::wstring& expected) {
    std::wstring text;
    return pulse::ReadUtf8File(path.wstring(), text) && text == expected;
}

void CheckDocuments(const fs::path& root) {
    const auto path = root / L"document.txt";
    Document original;
    if (!pulse::WriteUtf8FileAtomic(path.wstring(), L"initial\r\n") ||
        !LoadDocument(path.wstring(), original)) {
        Check(false, "load original document");
        return;
    }
    const auto saved = SaveDocument(path.wstring(), original, L"normal\r\nedit");
    Check(saved.result == SaveResult::Saved && HasText(path, L"normal\r\nedit") &&
        std::distance(fs::directory_iterator(root), fs::directory_iterator()) == 1,
        "normal save keeps CRLF and removes its verified backup");
    Check(SaveDocument(path.wstring(), original, L"stale").result == SaveResult::Changed &&
        HasText(path, L"normal\r\nedit"), "save rejects an already stale snapshot");

    const auto lock = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    Check(lock != INVALID_HANDLE_VALUE && LoadDocument(path.wstring(), original) &&
        SaveDocument(path.wstring(), original, L"locked edit").result == SaveResult::Failed &&
        HasText(path, L"normal\r\nedit") &&
        std::distance(fs::directory_iterator(root), fs::directory_iterator()) == 1,
        "ordinary replacement failure keeps the original without a temporary file");
    if (lock != INVALID_HANDLE_VALUE) CloseHandle(lock);

    external_version = root / L"external.txt";
    original_version = root / L"renamed.txt";
    if (!pulse::WriteUtf8FileAtomic(external_version.wstring(), L"external") ||
        !LoadDocument(path.wstring(), original)) {
        Check(false, "prepare a competing editor save");
        return;
    }
    commit = Commit::Race;
    const auto collision = SaveDocument(path.wstring(), original, L"pulse edit");
    Check(intercepted && collision.result == SaveResult::Changed &&
        HasText(collision.backup, L"external") && HasText(collision.draft, L"pulse edit") &&
        HasText(original_version, L"normal\r\nedit"),
        "replacement after comparison reports a conflict and preserves both versions");

    external_version = root / L"identical.txt";
    original_version = root / L"before-identical.txt";
    if (!LoadDocument(path.wstring(), original) ||
        !pulse::WriteUtf8FileAtomic(external_version.wstring(), L"pulse edit")) {
        Check(false, "prepare an identical competing file");
        return;
    }
    const auto external = CreateFileW(external_version.c_str(), FILE_WRITE_ATTRIBUTES,
        0, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (external == INVALID_HANDLE_VALUE) {
        Check(false, "open the identical competing file");
        return;
    }
    const bool timestamp_set = SetFileTime(external, nullptr, nullptr, &original.identity.ftLastWriteTime) != FALSE;
    CloseHandle(external);
    Document replacement;
    const bool identical = timestamp_set && LoadDocument(external_version.wstring(), replacement) &&
        replacement.bytes == original.bytes &&
        CompareFileTime(&replacement.identity.ftLastWriteTime, &original.identity.ftLastWriteTime) == 0;
    intercepted = false;
    const auto identity_conflict = SaveDocument(path.wstring(), original, L"next draft");
    Check(identical && intercepted && identity_conflict.result == SaveResult::Changed &&
        HasText(identity_conflict.backup, L"pulse edit") && HasText(identity_conflict.draft, L"next draft"),
        "replacement identity detects a conflict with identical content and write time");

    if (!LoadDocument(path.wstring(), original)) {
        Check(false, "prepare partial replacement");
        return;
    }
    intercepted = false;
    commit = Commit::PartialFailure;
    const auto failure = SaveDocument(path.wstring(), original, L"failed draft");
    Check(intercepted && failure.result == SaveResult::Failed &&
        HasText(failure.backup, L"next draft") && HasText(failure.draft, L"failed draft"),
        "partial Win32 replacement failure leaves both recovery files");
}

void CheckTodos(const fs::path& root) {
    const auto path = (root / L"todos.json").wstring();
    TodoList first;
    const auto first_id = AddTodo(first, L"Existing");
    if (!first_id || !SaveTodos(path, first)) {
        Check(false, "prepare to-do store");
        return;
    }
    auto next = first;
    const auto next_id = AddTodo(next, L"New");
    SetTodoDone(next, first_id, true);
    const auto lock = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    const bool rejected = !CommitTodos(path, first, std::move(next));
    if (lock != INVALID_HANDLE_VALUE) CloseHandle(lock);
    const auto unchanged = LoadTodos(path);
    Check(lock != INVALID_HANDLE_VALUE && rejected && first.items.size() == 1 &&
        !first.items.front().done && first.next_id == next_id &&
        unchanged.items.size() == 1 && !unchanged.items.front().done && unchanged.next_id == next_id,
        "failed to-do commit preserves both the current model and the disk file");
    const bool retried = CommitTodos(path, first, std::move(next));
    const auto loaded = LoadTodos(path);
    Check(retried && first.items.size() == 2 && first.items.front().done &&
        loaded.items.size() == 2 && loaded.items.front().done && loaded.items.back().id == next_id,
        "the same to-do changes commit after the destination unlocks");
}
}

int wmain() {
    GUID nonce{};
    wchar_t tag[40]{};
    if (FAILED(CoCreateGuid(&nonce)) || !StringFromGUID2(nonce, tag, ARRAYSIZE(tag))) return 2;
    const auto root = fs::absolute(fs::path(L"bench_data") / (std::wstring(L"office_save_") + tag));
    if (!fs::create_directories(root)) return 2;
    CheckDocuments(root);
    CheckTodos(root);
    if (failures) {
        std::wprintf(L"[INFO] Fixture retained at %ls\n", root.c_str());
        return 1;
    }
    fs::remove_all(root);
    return 0;
}
