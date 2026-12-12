#include "office_update.h"

#include <sddl.h>

#include <algorithm>
#include <memory>
#include <vector>

namespace pulse::office {
namespace {

constexpr wchar_t kServiceName[] = L"wuauserv";
constexpr wchar_t kServiceKey[] = L"SYSTEM\\CurrentControlSet\\Services\\wuauserv";
constexpr wchar_t kRecoveryKey[] = L"SOFTWARE\\PulseOffice\\UpdateService";
constexpr wchar_t kRecoveryValue[] = L"Recovery";
constexpr wchar_t kLockName[] = L"Global\\PulseOffice.WindowsUpdateService";
constexpr DWORD kRecoveryVersion = 1;
constexpr DWORD kLockTimeout = 5000;
constexpr DWORD kServiceTimeout = 15000;
constexpr DWORD kServicePoll = 100;

struct ServiceHandle {
    SC_HANDLE handle = nullptr;
    ~ServiceHandle() { if (handle) CloseServiceHandle(handle); }
    void Reset(SC_HANDLE next) {
        if (handle) CloseServiceHandle(handle);
        handle = next;
    }
};

struct RegistryKey {
    HKEY handle = nullptr;
    ~RegistryKey() { if (handle) RegCloseKey(handle); }
};

struct UpdateLock {
    HANDLE handle = nullptr;
    bool acquired = false;

    ~UpdateLock() {
        if (acquired) ReleaseMutex(handle);
        if (handle) CloseHandle(handle);
    }

    DWORD Acquire(const wchar_t* name) {
        PSECURITY_DESCRIPTOR raw = nullptr;
        // SYSTEM and built-in Administrators can acquire and release the machine lock.
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;;0x00100001;;;SY)(A;;0x00100001;;;BA)", SDDL_REVISION_1, &raw, nullptr))
            return GetLastError();
        const std::unique_ptr<void, decltype(&LocalFree)> security(raw, LocalFree);
        SECURITY_ATTRIBUTES attributes{sizeof(attributes), security.get(), FALSE};
        handle = CreateMutexExW(&attributes, name, 0, SYNCHRONIZE | MUTEX_MODIFY_STATE);
        if (!handle) return GetLastError();
        const DWORD wait = WaitForSingleObject(handle, kLockTimeout);
        acquired = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
        return acquired ? ERROR_SUCCESS : wait == WAIT_TIMEOUT ? ERROR_BUSY : GetLastError();
    }
};

bool IsOriginalStartType(DWORD type) {
    return type == SERVICE_AUTO_START || type == SERVICE_DEMAND_START;
}

struct RecoveryRecord {
    DWORD version = kRecoveryVersion;
    DWORD start_type = SERVICE_NO_CHANGE;
    DWORD was_running = 0;
};
static_assert(sizeof(RecoveryRecord) == 3 * sizeof(DWORD));

struct RecoveryStore {
    HKEY root;
    const wchar_t* path;
    REGSAM view;

    DWORD Open(REGSAM access, RegistryKey& key) const {
        return static_cast<DWORD>(RegOpenKeyExW(root, path, 0, access | view, &key.handle));
    }

    DWORD Read(RecoveryRecord& record) const {
        RegistryKey key;
        const DWORD opened = Open(KEY_QUERY_VALUE, key);
        if (opened != ERROR_SUCCESS) return opened;
        DWORD type = 0;
        DWORD size = sizeof(record);
        const LSTATUS read = RegQueryValueExW(key.handle, kRecoveryValue, nullptr, &type,
                                             reinterpret_cast<BYTE*>(&record), &size);
        if (read == ERROR_MORE_DATA) return ERROR_INVALID_DATA;
        if (read != ERROR_SUCCESS) return static_cast<DWORD>(read);
        if (size != sizeof(record) || type != REG_BINARY) return ERROR_INVALID_DATA;
        if (record.version != kRecoveryVersion) return ERROR_REVISION_MISMATCH;
        return IsOriginalStartType(record.start_type) && record.was_running <= 1
            ? ERROR_SUCCESS : ERROR_INVALID_DATA;
    }

    DWORD Write(const RecoveryRecord& record) const {
        RegistryKey key;
        // The dedicated HKLM key inherits the machine registry's write restrictions.
        const LSTATUS opened = RegCreateKeyExW(root, path, 0, nullptr, REG_OPTION_NON_VOLATILE,
                                               KEY_SET_VALUE | view, nullptr, &key.handle, nullptr);
        if (opened != ERROR_SUCCESS) return static_cast<DWORD>(opened);
        return static_cast<DWORD>(RegSetValueExW(key.handle, kRecoveryValue, 0, REG_BINARY,
                                               reinterpret_cast<const BYTE*>(&record), sizeof(record)));
    }

    DWORD Flush() const {
        RegistryKey key;
        const DWORD opened = Open(KEY_QUERY_VALUE, key);
        return opened ? opened : static_cast<DWORD>(RegFlushKey(key.handle));
    }

    DWORD Erase() const {
        RegistryKey key;
        const DWORD opened = Open(KEY_SET_VALUE, key);
        if (opened != ERROR_SUCCESS) return opened;
        return static_cast<DWORD>(RegDeleteValueW(key.handle, kRecoveryValue));
    }
};

struct WindowsUpdateIo {
    RecoveryStore recovery{HKEY_LOCAL_MACHINE, kRecoveryKey, KEY_WOW64_64KEY};
    UpdateLock lock;
    ServiceHandle manager;
    ServiceHandle query;
    ServiceHandle mutation;
    DWORD mutation_access = 0;

    DWORD Lock() { return lock.Acquire(kLockName); }

    DWORD Open(DWORD access, ServiceHandle& handle) {
        if (!manager.handle) {
            manager.handle = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
            if (!manager.handle) return GetLastError();
        }
        const SC_HANDLE opened = OpenServiceW(manager.handle, kServiceName, access);
        if (!opened) return GetLastError();
        handle.Reset(opened);
        return ERROR_SUCCESS;
    }

    DWORD OpenQuery() {
        return query.handle ? ERROR_SUCCESS : Open(SERVICE_QUERY_CONFIG | SERVICE_QUERY_STATUS, query);
    }

    DWORD Prepare(DWORD access) {
        const DWORD requested = mutation_access | access;
        if (requested == mutation_access) return ERROR_SUCCESS;
        const DWORD error = Open(requested, mutation);
        if (!error) mutation_access = requested;
        return error;
    }

    DWORD ReadStartType(DWORD& start_type) {
        if (const DWORD error = OpenQuery()) return error;
        DWORD bytes = 0;
        if (QueryServiceConfigW(query.handle, nullptr, 0, &bytes)) return ERROR_INVALID_DATA;
        const DWORD error = GetLastError();
        if (error != ERROR_INSUFFICIENT_BUFFER) return error;
        if (bytes < sizeof(QUERY_SERVICE_CONFIGW)) return ERROR_INVALID_DATA;
        std::vector<BYTE> config(bytes);
        auto* data = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(config.data());
        if (!QueryServiceConfigW(query.handle, data, bytes, &bytes)) return GetLastError();
        start_type = data->dwStartType;
        return ERROR_SUCCESS;
    }

    DWORD ReadStatus(SERVICE_STATUS_PROCESS& status) {
        if (const DWORD error = OpenQuery()) return error;
        DWORD bytes = 0;
        return QueryServiceStatusEx(query.handle, SC_STATUS_PROCESS_INFO, reinterpret_cast<BYTE*>(&status),
                                    sizeof(status), &bytes) ? ERROR_SUCCESS : GetLastError();
    }

    DWORD ChangeStartType(DWORD start_type) {
        return ChangeServiceConfigW(mutation.handle, SERVICE_NO_CHANGE, start_type, SERVICE_NO_CHANGE,
                                    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr)
            ? ERROR_SUCCESS : GetLastError();
    }

    DWORD Stop() {
        SERVICE_STATUS status{};
        return ControlService(mutation.handle, SERVICE_CONTROL_STOP, &status) ? ERROR_SUCCESS : GetLastError();
    }

    DWORD Start() {
        return StartServiceW(mutation.handle, 0, nullptr) ? ERROR_SUCCESS : GetLastError();
    }

    DWORD FlushServiceConfig(DWORD expected) {
        // SCM's configuration and our recovery record are stored in different hives.
        RegistryKey key;
        LSTATUS error = RegOpenKeyExW(HKEY_LOCAL_MACHINE, kServiceKey, 0, KEY_QUERY_VALUE, &key.handle);
        if (error != ERROR_SUCCESS) return static_cast<DWORD>(error);
        DWORD start_type = 0;
        DWORD bytes = sizeof(start_type);
        error = RegGetValueW(key.handle, nullptr, L"Start", RRF_RT_REG_DWORD,
                            nullptr, &start_type, &bytes);
        if (error != ERROR_SUCCESS) return static_cast<DWORD>(error);
        if (start_type != expected) return ERROR_REVISION_MISMATCH;
        return static_cast<DWORD>(RegFlushKey(key.handle));
    }

    ULONGLONG Now() const { return GetTickCount64(); }
    void Wait(DWORD milliseconds) const { Sleep(milliseconds); }
};

enum class UpdateAction { Query, Disable, Restore };
enum class WaitFor { Stable, Stopped, Running };

bool IsPending(DWORD state) {
    return state == SERVICE_START_PENDING || state == SERVICE_STOP_PENDING ||
           state == SERVICE_PAUSE_PENDING || state == SERVICE_CONTINUE_PENDING;
}

template <typename Io>
DWORD ReadService(Io& io, UpdateServiceState& result) {
    result.start_type = SERVICE_NO_CHANGE;
    result.state = 0;
    const DWORD config_error = io.ReadStartType(result.start_type);
    SERVICE_STATUS_PROCESS status{};
    const DWORD status_error = io.ReadStatus(status);
    if (!status_error) result.state = status.dwCurrentState;
    return config_error ? config_error : status_error;
}

template <typename Io>
DWORD WaitForStatus(Io& io, UpdateServiceState& result, WaitFor target) {
    const auto deadline = io.Now() + kServiceTimeout;
    for (;;) {
        SERVICE_STATUS_PROCESS status{};
        if (const DWORD error = io.ReadStatus(status)) {
            result.state = 0;
            return error;
        }
        result.state = status.dwCurrentState;
        if ((target == WaitFor::Stable && !IsPending(result.state)) ||
            (target == WaitFor::Stopped && result.state == SERVICE_STOPPED) ||
            (target == WaitFor::Running && result.state == SERVICE_RUNNING))
            return ERROR_SUCCESS;
        if (target == WaitFor::Running && result.state == SERVICE_STOPPED)
            return status.dwWin32ExitCode ? status.dwWin32ExitCode : ERROR_SERVICE_NOT_ACTIVE;
        if (target == WaitFor::Running && !IsPending(result.state)) return ERROR_SERVICE_CANNOT_ACCEPT_CTRL;
        const auto now = io.Now();
        if (now >= deadline) return ERROR_TIMEOUT;
        io.Wait(static_cast<DWORD>(std::min<ULONGLONG>(deadline - now, kServicePoll)));
    }
}

UpdateServiceState Failure(UpdateServiceState result, UpdateServiceStage stage, DWORD error) {
    result.stage = stage;
    result.error = error;
    return result;
}

template <typename Io>
UpdateServiceState ExecuteUpdate(Io& io, UpdateAction action) {
    UpdateServiceState result;
    if (action != UpdateAction::Query) {
        if (const DWORD error = io.Lock()) return Failure(result, UpdateServiceStage::Lock, error);
    }

    const DWORD service_error = ReadService(io, result);
    RecoveryRecord record;
    const DWORD backup_error = io.recovery.Read(record);
    result.has_backup = backup_error == ERROR_SUCCESS;
    if (service_error) return Failure(result, UpdateServiceStage::ReadService, service_error);
    if (backup_error && backup_error != ERROR_FILE_NOT_FOUND && backup_error != ERROR_PATH_NOT_FOUND)
        return Failure(result, UpdateServiceStage::ReadBackup, backup_error);
    if (action == UpdateAction::Query) return result;

    const auto fail = [&](UpdateServiceStage stage, DWORD error) {
        if (result.changed) ReadService(io, result);
        return Failure(result, stage, error);
    };
    const bool disabling = action == UpdateAction::Disable;
    const DWORD initial_type = result.start_type;
    if (result.has_backup && initial_type != SERVICE_DISABLED && initial_type != record.start_type)
        return fail(UpdateServiceStage::Verify, ERROR_REVISION_MISMATCH);
    if (!result.has_backup) {
        if (!disabling) return fail(UpdateServiceStage::ReadBackup, ERROR_FILE_NOT_FOUND);
        if (initial_type == SERVICE_DISABLED) return fail(UpdateServiceStage::Verify, ERROR_ALREADY_EXISTS);
        if (!IsOriginalStartType(initial_type)) return fail(UpdateServiceStage::Verify, ERROR_INVALID_DATA);
    }

    if (IsPending(result.state)) {
        if (const DWORD error = WaitForStatus(io, result, WaitFor::Stable))
            return fail(UpdateServiceStage::ReadService, error);
    }
    if (result.state != SERVICE_STOPPED && result.state != SERVICE_RUNNING)
        return fail(UpdateServiceStage::ReadService, ERROR_SERVICE_CANNOT_ACCEPT_CTRL);

    const DWORD target_type = disabling ? SERVICE_DISABLED : record.start_type;
    DWORD access = initial_type == target_type ? 0 : SERVICE_CHANGE_CONFIG;
    if (disabling && result.state != SERVICE_STOPPED) access |= SERVICE_STOP;
    if (!disabling && record.was_running && result.state != SERVICE_RUNNING) access |= SERVICE_START;
    if (const DWORD error = io.Prepare(access)) return fail(UpdateServiceStage::Access, error);

    if (!result.has_backup) {
        record.start_type = initial_type;
        record.was_running = result.state == SERVICE_RUNNING;
        if (const DWORD error = io.recovery.Write(record)) return fail(UpdateServiceStage::SaveBackup, error);
        result.has_backup = true;
    }
    if (const DWORD error = io.recovery.Flush()) return fail(UpdateServiceStage::SaveBackup, error);

    DWORD checked_type = SERVICE_NO_CHANGE;
    if (const DWORD error = io.ReadStartType(checked_type)) return fail(UpdateServiceStage::Verify, error);
    if (checked_type != initial_type) {
        result.start_type = checked_type;
        return fail(UpdateServiceStage::Verify, ERROR_REVISION_MISMATCH);
    }
    if (checked_type != target_type) {
        if (const DWORD error = io.ChangeStartType(target_type)) return fail(UpdateServiceStage::ChangeConfig, error);
        result.start_type = target_type;
        result.changed = true;
    }

    if (disabling) {
        SERVICE_STATUS_PROCESS status{};
        if (const DWORD error = io.ReadStatus(status)) return fail(UpdateServiceStage::Stop, error);
        result.state = status.dwCurrentState;
        if (result.state != SERVICE_STOPPED && result.state != SERVICE_STOP_PENDING) {
            if (const DWORD error = io.Prepare(SERVICE_STOP)) return fail(UpdateServiceStage::Access, error);
            const DWORD stop_error = io.Stop();
            if (!stop_error) {
                result.changed = true;
            } else {
                if (stop_error != ERROR_SERVICE_NOT_ACTIVE && stop_error != ERROR_SERVICE_CANNOT_ACCEPT_CTRL)
                    return fail(UpdateServiceStage::Stop, stop_error);
                if (const DWORD error = io.ReadStatus(status)) return fail(UpdateServiceStage::Stop, error);
                result.state = status.dwCurrentState;
                if (result.state != SERVICE_STOPPED && result.state != SERVICE_STOP_PENDING)
                    return fail(UpdateServiceStage::Stop, stop_error);
            }
        }
        if (const DWORD error = WaitForStatus(io, result, WaitFor::Stopped))
            return fail(UpdateServiceStage::Stop, error);
    } else if (record.was_running) {
        if (const DWORD error = WaitForStatus(io, result, WaitFor::Stable))
            return fail(UpdateServiceStage::Start, error);
        if (result.state == SERVICE_STOPPED) {
            if (const DWORD error = io.Prepare(SERVICE_START)) return fail(UpdateServiceStage::Access, error);
            const DWORD start_error = io.Start();
            if (start_error && start_error != ERROR_SERVICE_ALREADY_RUNNING)
                return fail(UpdateServiceStage::Start, start_error);
            if (!start_error) result.changed = true;
        }
        if (const DWORD error = WaitForStatus(io, result, WaitFor::Running))
            return fail(UpdateServiceStage::Start, error);
    }

    if (const DWORD error = ReadService(io, result)) return fail(UpdateServiceStage::Verify, error);
    if (result.start_type != target_type) return fail(UpdateServiceStage::Verify, ERROR_REVISION_MISMATCH);
    if (disabling && result.state != SERVICE_STOPPED)
        return fail(UpdateServiceStage::Verify, ERROR_SERVICE_CANNOT_ACCEPT_CTRL);
    if (!disabling && record.was_running && result.state != SERVICE_RUNNING)
        return fail(UpdateServiceStage::Verify, ERROR_SERVICE_NOT_ACTIVE);
    if (const DWORD error = io.FlushServiceConfig(target_type)) return fail(UpdateServiceStage::Verify, error);
    if (disabling) return result;

    if (const DWORD error = io.recovery.Erase()) return fail(UpdateServiceStage::ClearBackup, error);
    result.has_backup = false;
    if (const DWORD error = io.recovery.Flush()) {
        // Restore retry information in memory if the deletion could not be committed.
        result.has_backup = io.recovery.Write(record) == ERROR_SUCCESS;
        return fail(UpdateServiceStage::ClearBackup, error);
    }
    return result;
}

} // namespace

UpdateServiceState QueryUpdateService() {
    WindowsUpdateIo io;
    return ExecuteUpdate(io, UpdateAction::Query);
}

UpdateServiceState DisableUpdateService() {
    WindowsUpdateIo io;
    return ExecuteUpdate(io, UpdateAction::Disable);
}

UpdateServiceState RestoreUpdateService() {
    WindowsUpdateIo io;
    return ExecuteUpdate(io, UpdateAction::Restore);
}

} // namespace pulse::office
