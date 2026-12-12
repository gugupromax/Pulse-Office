#include "office_startup_extra.h"

#include "../common/path_utils.h"

#include <bcrypt.h>
#include <sddl.h>
#include <taskschd.h>
#include <wrl/client.h>

#include <algorithm>
#include <limits>
#include <memory>
#include <string_view>
#include <utility>

namespace pulse::office {
namespace {

using Microsoft::WRL::ComPtr;
using Fingerprint = decltype(StartupExtraEntry::configuration);
constexpr auto kTask = StartupExtraSource::LogonTask;
constexpr auto kService = StartupExtraSource::AutoService;
constexpr wchar_t kBackupPath[] = L"SOFTWARE\\PulseOffice\\StartupServices";
constexpr wchar_t kServicePath[] = L"SYSTEM\\CurrentControlSet\\Services\\";
constexpr DWORD kBackupVersion = 1;

HRESULT Win32Error() {
    return HRESULT_FROM_WIN32(GetLastError());
}

void Issue(StartupExtraList& list, StartupExtraSource source, std::wstring location, HRESULT error) {
    list.issues.push_back({source, std::move(location), error});
}

struct DigestProvider {
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    NTSTATUS status = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0);

    ~DigestProvider() { if (algorithm) BCryptCloseAlgorithmProvider(algorithm, 0); }

    HRESULT Hash(std::wstring_view text, Fingerprint& result) const {
        if (status < 0) return HRESULT_FROM_NT(status);
        if (text.size() > (std::numeric_limits<ULONG>::max)() / sizeof(wchar_t))
            return HRESULT_FROM_WIN32(ERROR_ARITHMETIC_OVERFLOW);
        BCRYPT_HASH_HANDLE hash = nullptr;
        NTSTATUS code = BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0);
        if (code < 0) return HRESULT_FROM_NT(code);
        code = BCryptHashData(hash, reinterpret_cast<PUCHAR>(const_cast<wchar_t*>(text.data())),
                              static_cast<ULONG>(text.size() * sizeof(wchar_t)), 0);
        if (code >= 0) code = BCryptFinishHash(hash, result.data(), static_cast<ULONG>(result.size()), 0);
        BCryptDestroyHash(hash);
        return code < 0 ? HRESULT_FROM_NT(code) : S_OK;
    }
};

struct Bstr {
    BSTR value = nullptr;
    ~Bstr() { SysFreeString(value); }
    std::wstring_view View() const {
        return value ? std::wstring_view(value, SysStringLen(value)) : std::wstring_view{};
    }
};

struct TaskScheduler {
    HRESULT initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ComPtr<ITaskService> service;
    ~TaskScheduler() {
        service.Reset();
        if (SUCCEEDED(initialized)) CoUninitialize();
    }

    HRESULT Connect() {
        if (FAILED(initialized) && initialized != RPC_E_CHANGED_MODE) return initialized;
        const HRESULT created = CoCreateInstance(CLSID_TaskScheduler, nullptr, CLSCTX_INPROC_SERVER,
                                                  IID_PPV_ARGS(service.GetAddressOf()));
        if (FAILED(created)) return created;
        const VARIANT empty{};
        return service->Connect(empty, empty, empty, empty);
    }

    HRESULT Folder(std::wstring_view path, ComPtr<ITaskFolder>& result) {
        Bstr name{SysAllocStringLen(path.data(), static_cast<UINT>(path.size()))};
        if (!name.value) return E_OUTOFMEMORY;
        return service->GetFolder(name.value, result.GetAddressOf());
    }
};

VARIANT ItemIndex(LONG number) {
    VARIANT index{};
    index.vt = VT_I4;
    index.lVal = number;
    return index;
}

HRESULT HasLogonTrigger(ITaskDefinition& definition) {
    ComPtr<ITriggerCollection> triggers;
    HRESULT status = definition.get_Triggers(triggers.GetAddressOf());
    if (FAILED(status)) return status;
    LONG count = 0;
    if (FAILED(status = triggers->get_Count(&count))) return status;
    for (LONG i = 1; i <= count; ++i) {
        ComPtr<ITrigger> trigger;
        if (FAILED(status = triggers->get_Item(i, trigger.GetAddressOf()))) return status;
        TASK_TRIGGER_TYPE2 type{};
        if (FAILED(status = trigger->get_Type(&type))) return status;
        if (type != TASK_TRIGGER_LOGON) continue;
        VARIANT_BOOL enabled = VARIANT_FALSE;
        if (FAILED(status = trigger->get_Enabled(&enabled))) return status;
        if (enabled == VARIANT_TRUE) return S_OK;
    }
    return S_FALSE;
}

std::wstring FirstExecutable(ITaskDefinition& definition) {
    ComPtr<IActionCollection> actions;
    LONG count = 0;
    if (FAILED(definition.get_Actions(actions.GetAddressOf())) || FAILED(actions->get_Count(&count))) return {};
    for (LONG i = 1; i <= count; ++i) {
        ComPtr<IAction> action;
        ComPtr<IExecAction> executable;
        Bstr path;
        if (SUCCEEDED(actions->get_Item(i, action.GetAddressOf())) && SUCCEEDED(action.As(&executable)) &&
            SUCCEEDED(executable->get_Path(&path.value))) return std::wstring(path.View());
    }
    return {};
}

HRESULT ReadTask(IRegisteredTask& task, const DigestProvider& digest, StartupExtraEntry& item,
                 bool read_command) {
    item.source = kTask;
    Bstr path;
    HRESULT status = task.get_Path(&path.value);
    if (FAILED(status)) return status;
    item.location = path.View();
    ComPtr<ITaskDefinition> definition;
    if (FAILED(status = task.get_Definition(definition.GetAddressOf()))) return status;
    status = HasLogonTrigger(*definition.Get());
    if (status != S_OK) return status;

    Bstr name;
    Bstr xml;
    VARIANT_BOOL enabled = VARIANT_FALSE;
    if (FAILED(status = task.get_Name(&name.value)) || FAILED(status = task.get_Enabled(&enabled)) ||
        FAILED(status = task.get_Xml(&xml.value))) return status;
    item.name = name.View();
    item.enabled = enabled == VARIANT_TRUE;
    if (read_command) item.command = FirstExecutable(*definition.Get());
    return digest.Hash(xml.View(), item.configuration);
}

void ScanTasks(const DigestProvider& digest, StartupExtraList& list) {
    TaskScheduler scheduler;
    ComPtr<ITaskFolder> root;
    HRESULT status = scheduler.Connect();
    if (SUCCEEDED(status)) status = scheduler.Folder(L"\\", root);
    if (FAILED(status)) {
        Issue(list, kTask, L"\\", status);
        return;
    }

    std::vector<ComPtr<ITaskFolder>> folders;
    folders.push_back(std::move(root));
    while (!folders.empty()) {
        auto folder = std::move(folders.back());
        folders.pop_back();
        Bstr path;
        if (FAILED(status = folder->get_Path(&path.value))) Issue(list, kTask, {}, status);

        ComPtr<IRegisteredTaskCollection> tasks;
        LONG count = 0;
        status = folder->GetTasks(TASK_ENUM_HIDDEN, tasks.GetAddressOf());
        if (SUCCEEDED(status)) status = tasks->get_Count(&count);
        if (FAILED(status)) Issue(list, kTask, std::wstring(path.View()), status);
        for (LONG i = 1; SUCCEEDED(status) && i <= count; ++i) {
            ComPtr<IRegisteredTask> task;
            HRESULT read = tasks->get_Item(ItemIndex(i), task.GetAddressOf());
            StartupExtraEntry item;
            if (SUCCEEDED(read)) read = ReadTask(*task.Get(), digest, item, true);
            if (read == S_OK) list.items.push_back(std::move(item));
            else if (FAILED(read))
                Issue(list, kTask, item.location.empty() ? std::wstring(path.View()) : std::move(item.location), read);
        }

        ComPtr<ITaskFolderCollection> nested;
        count = 0;
        status = folder->GetFolders(0, nested.GetAddressOf());
        if (SUCCEEDED(status)) status = nested->get_Count(&count);
        if (FAILED(status)) Issue(list, kTask, std::wstring(path.View()), status);
        for (LONG i = 1; SUCCEEDED(status) && i <= count; ++i) {
            ComPtr<ITaskFolder> child;
            const HRESULT read = nested->get_Item(ItemIndex(i), child.GetAddressOf());
            if (SUCCEEDED(read)) folders.push_back(std::move(child));
            else Issue(list, kTask, std::wstring(path.View()), read);
        }
    }
}

bool SameTask(const StartupExtraEntry& listed, const StartupExtraEntry& current) {
    return listed.configuration == current.configuration && listed.enabled == current.enabled &&
           path::EqualInsensitive(listed.location, current.location);
}

template <typename Task>
HRESULT ToggleTask(Task& task, const StartupExtraEntry& listed, bool enabled, const DigestProvider& digest) {
    StartupExtraEntry current;
    const HRESULT read = ReadTask(task, digest, current, false);
    if (FAILED(read)) return read;
    if (read != S_OK || !SameTask(listed, current)) return HRESULT_FROM_WIN32(ERROR_RETRY);
    if (current.enabled == enabled) return S_OK;
    const HRESULT changed = task.put_Enabled(enabled ? VARIANT_TRUE : VARIANT_FALSE);
    if (FAILED(changed)) return changed;
    VARIANT_BOOL observed = VARIANT_FALSE;
    const HRESULT checked = task.get_Enabled(&observed);
    if (FAILED(checked)) return checked;
    return (observed == VARIANT_TRUE) == enabled ? S_OK : HRESULT_FROM_WIN32(ERROR_RETRY);
}

HRESULT SetTaskEnabled(const StartupExtraEntry& entry, bool enabled, const DigestProvider& digest) {
    const size_t last = entry.location.find_last_of(L'\\');
    if (last == std::wstring::npos || !entry.location.starts_with(L'\\') ||
        entry.location.starts_with(L"\\\\") || last + 1 == entry.location.size() ||
        entry.location.find_first_of(L"/:\0", 0, 3) != std::wstring::npos) return E_INVALIDARG;
    TaskScheduler scheduler;
    HRESULT status = scheduler.Connect();
    if (FAILED(status)) return status;
    ComPtr<ITaskFolder> folder;
    status = scheduler.Folder(std::wstring_view(entry.location).substr(0, last ? last : 1), folder);
    if (FAILED(status)) return status;
    Bstr name{SysAllocString(entry.location.c_str() + last + 1)};
    if (!name.value) return E_OUTOFMEMORY;
    ComPtr<IRegisteredTask> task;
    status = folder->GetTask(name.value, task.GetAddressOf());
    if (FAILED(status)) return status;
    return ToggleTask(*task.Get(), entry, enabled, digest);
}

struct ScHandle {
    SC_HANDLE handle = nullptr;
    ~ScHandle() { if (handle) CloseServiceHandle(handle); }
};

struct RegistryKey {
    HKEY handle = nullptr;
    ~RegistryKey() { if (handle) RegCloseKey(handle); }
};

struct ServiceLock {
    HANDLE handle = nullptr;
    bool acquired = false;
    ~ServiceLock() {
        if (acquired) ReleaseMutex(handle);
        if (handle) CloseHandle(handle);
    }

    HRESULT Acquire(const std::wstring& service_name) {
        PSECURITY_DESCRIPTOR raw = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"D:P(A;;0x00100001;;;SY)(A;;0x00100001;;;BA)", SDDL_REVISION_1, &raw, nullptr))
            return Win32Error();
        const std::unique_ptr<void, decltype(&LocalFree)> security(raw, LocalFree);
        SECURITY_ATTRIBUTES attributes{sizeof(attributes), security.get(), FALSE};
        const wchar_t* name = path::EqualInsensitive(service_name, L"wuauserv")
            ? L"Global\\PulseOffice.WindowsUpdateService" : L"Global\\PulseOffice.StartupServices";
        handle = CreateMutexExW(&attributes, name, 0, SYNCHRONIZE | MUTEX_MODIFY_STATE);
        if (!handle) return Win32Error();
        const DWORD wait = WaitForSingleObject(handle, 5000);
        acquired = wait == WAIT_OBJECT_0 || wait == WAIT_ABANDONED;
        return acquired ? S_OK : wait == WAIT_TIMEOUT ? HRESULT_FROM_WIN32(ERROR_BUSY) : Win32Error();
    }
};

struct ServiceConfig {
    DWORD start_type = SERVICE_NO_CHANGE;
    Fingerprint configuration{};
    std::wstring command;
    std::wstring display;
};

bool CanListService(DWORD type) {
    return type == SERVICE_AUTO_START || type == SERVICE_DISABLED;
}

void AppendField(std::wstring& buffer, std::wstring_view value) {
    buffer += std::to_wstring(value.size());
    buffer += L':';
    buffer += value;
}

HRESULT ReadService(SC_HANDLE service, const DigestProvider& digest, ServiceConfig& result) {
    DWORD size = 0;
    if (QueryServiceConfigW(service, nullptr, 0, &size)) return E_UNEXPECTED;
    const DWORD error = GetLastError();
    if (error != ERROR_INSUFFICIENT_BUFFER) return HRESULT_FROM_WIN32(error);
    if (size < sizeof(QUERY_SERVICE_CONFIGW)) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
    std::vector<BYTE> buffer(size);
    auto* config = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buffer.data());
    if (!QueryServiceConfigW(service, config, size, &size)) return Win32Error();
    result.start_type = config->dwStartType;
    if (!CanListService(result.start_type) || !(config->dwServiceType & SERVICE_WIN32)) return S_FALSE;

    SERVICE_DELAYED_AUTO_START_INFO delayed{};
    if (!QueryServiceConfig2W(service, SERVICE_CONFIG_DELAYED_AUTO_START_INFO,
                              reinterpret_cast<BYTE*>(&delayed), sizeof(delayed), &size)) return Win32Error();
    // Hash the fields that identify the registration. Exclude the start type we change.
    std::wstring identity;
    for (const auto value : {config->dwServiceType, config->dwErrorControl, config->dwTagId,
                             static_cast<DWORD>(delayed.fDelayedAutostart)})
        AppendField(identity, std::to_wstring(value));
    for (const wchar_t* value : {config->lpBinaryPathName, config->lpLoadOrderGroup,
                                 config->lpServiceStartName, config->lpDisplayName})
        AppendField(identity, value ? value : L"");
    for (auto dep = config->lpDependencies; dep && *dep;) {
        const std::wstring_view dependency(dep);
        AppendField(identity, dependency);
        dep += dependency.size() + 1;
    }
    result.command = config->lpBinaryPathName ? config->lpBinaryPathName : L"";
    result.display = config->lpDisplayName ? config->lpDisplayName : L"";
    return digest.Hash(identity, result.configuration);
}

struct ServiceBackup {
    DWORD version = kBackupVersion;
    Fingerprint configuration{};
};
static_assert(sizeof(ServiceBackup) == sizeof(DWORD) + sizeof(Fingerprint));

struct ServiceBackups {
    HKEY root = HKEY_LOCAL_MACHINE;
    const wchar_t* path = kBackupPath;
    REGSAM view = KEY_WOW64_64KEY;

    HRESULT Read(const std::wstring& name, ServiceBackup& backup) const {
        RegistryKey key;
        LSTATUS status = RegOpenKeyExW(root, path, 0, KEY_QUERY_VALUE | view, &key.handle);
        if (status == ERROR_FILE_NOT_FOUND || status == ERROR_PATH_NOT_FOUND) return S_FALSE;
        if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);
        DWORD type = 0;
        DWORD size = sizeof(backup);
        status = RegQueryValueExW(key.handle, name.c_str(), nullptr, &type,
                                  reinterpret_cast<BYTE*>(&backup), &size);
        if (status == ERROR_FILE_NOT_FOUND) return S_FALSE;
        if (status == ERROR_MORE_DATA || (status == ERROR_SUCCESS &&
            (type != REG_BINARY || size != sizeof(backup)))) return HRESULT_FROM_WIN32(ERROR_INVALID_DATA);
        if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);
        return backup.version == kBackupVersion ? S_OK : HRESULT_FROM_WIN32(ERROR_REVISION_MISMATCH);
    }

    HRESULT Save(const std::wstring& name, const ServiceBackup& backup) const {
        RegistryKey key;
        LSTATUS status = RegCreateKeyExW(root, path, 0, nullptr, REG_OPTION_NON_VOLATILE,
                                         KEY_SET_VALUE | KEY_QUERY_VALUE | view, nullptr, &key.handle, nullptr);
        if (status == ERROR_SUCCESS)
            status = RegSetValueExW(key.handle, name.c_str(), 0, REG_BINARY,
                                    reinterpret_cast<const BYTE*>(&backup), sizeof(backup));
        if (status == ERROR_SUCCESS) status = RegFlushKey(key.handle);
        return HRESULT_FROM_WIN32(status);
    }

    HRESULT Erase(const std::wstring& name) const {
        RegistryKey key;
        LSTATUS status = RegOpenKeyExW(root, path, 0, KEY_SET_VALUE | KEY_QUERY_VALUE | view, &key.handle);
        if (status == ERROR_SUCCESS) status = RegDeleteValueW(key.handle, name.c_str());
        if (status == ERROR_SUCCESS) status = RegFlushKey(key.handle);
        return HRESULT_FROM_WIN32(status);
    }
};

void AddService(SC_HANDLE manager, const std::wstring& name, const DigestProvider& digest,
                const ServiceBackups& backups, StartupExtraList& list) {
    ScHandle service{OpenServiceW(manager, name.c_str(), SERVICE_QUERY_CONFIG)};
    if (!service.handle) {
        Issue(list, kService, name, Win32Error());
        return;
    }
    ServiceConfig config;
    HRESULT status = ReadService(service.handle, digest, config);
    if (status == S_FALSE) return;
    if (FAILED(status)) {
        Issue(list, kService, name, status);
        return;
    }
    if (config.start_type == SERVICE_DISABLED) {
        ServiceBackup backup;
        status = backups.Read(name, backup);
        if (status == S_FALSE) return;
        if (FAILED(status) || backup.configuration != config.configuration) {
            Issue(list, kService, name, FAILED(status) ? status : HRESULT_FROM_WIN32(ERROR_RETRY));
            return;
        }
    }
    list.items.push_back({kService, config.display.empty() ? name : std::move(config.display), name,
                          std::move(config.command), config.start_type == SERVICE_AUTO_START, config.configuration});
}

void ScanServices(const DigestProvider& digest, StartupExtraList& list) {
    ScHandle manager{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT | SC_MANAGER_ENUMERATE_SERVICE)};
    if (!manager.handle) {
        Issue(list, kService, {}, Win32Error());
        return;
    }
    ServiceBackups backups;
    // EnumServicesStatusEx has a 256 KB page limit. Follow the continuation handle.
    std::vector<BYTE> buffer(256 * 1024);
    DWORD next = 0;
    do {
        const DWORD previous = next;
        DWORD needed = 0, count = 0;
        const BOOL done = EnumServicesStatusExW(manager.handle, SC_ENUM_PROCESS_INFO, SERVICE_WIN32,
            SERVICE_STATE_ALL, buffer.data(), static_cast<DWORD>(buffer.size()), &needed, &count, &next, nullptr);
        const DWORD error = done ? ERROR_SUCCESS : GetLastError();
        if (error && error != ERROR_MORE_DATA) {
            Issue(list, kService, {}, HRESULT_FROM_WIN32(error));
            return;
        }
        const auto* services = reinterpret_cast<const ENUM_SERVICE_STATUS_PROCESSW*>(buffer.data());
        for (DWORD i = 0; i < count; ++i)
            AddService(manager.handle, services[i].lpServiceName, digest, backups, list);
        if (done) return;
        if (next == previous || !next) {
            Issue(list, kService, {}, HRESULT_FROM_WIN32(ERROR_MORE_DATA));
            return;
        }
    } while (next);
}

struct LiveService {
    SC_HANDLE handle;
    const std::wstring& name;
    const DigestProvider& digest;

    HRESULT Read(ServiceConfig& config) const { return ReadService(handle, digest, config); }

    HRESULT Change(DWORD target) const {
        return ChangeServiceConfigW(handle, SERVICE_NO_CHANGE, target, SERVICE_NO_CHANGE,
                                    nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr)
            ? S_OK : Win32Error();
    }

    HRESULT ConfirmPersisted(DWORD target) const {
        const auto path = std::wstring(kServicePath) + name;
        RegistryKey key;
        LSTATUS status = RegOpenKeyExW(HKEY_LOCAL_MACHINE, path.c_str(), 0, KEY_QUERY_VALUE, &key.handle);
        if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);
        DWORD actual = 0, size = sizeof(actual);
        status = RegGetValueW(key.handle, nullptr, L"Start", RRF_RT_REG_DWORD, nullptr, &actual, &size);
        if (status != ERROR_SUCCESS) return HRESULT_FROM_WIN32(status);
        if (actual != target) return HRESULT_FROM_WIN32(ERROR_RETRY);
        return HRESULT_FROM_WIN32(RegFlushKey(key.handle));
    }
};

bool MatchesService(const ServiceConfig& config, const Fingerprint& fingerprint, DWORD type) {
    return config.start_type == type && config.configuration == fingerprint;
}

template <typename Service, typename Backups>
HRESULT ToggleService(const Service& service, const Backups& backups, const StartupExtraEntry& entry, bool enabled) {
    const DWORD original = entry.enabled ? SERVICE_AUTO_START : SERVICE_DISABLED;
    const DWORD target = enabled ? SERVICE_AUTO_START : SERVICE_DISABLED;
    ServiceConfig config;
    HRESULT status = service.Read(config);
    if (FAILED(status)) return status;
    if (status != S_OK || !MatchesService(config, entry.configuration, original))
        return HRESULT_FROM_WIN32(ERROR_RETRY);
    if (original == target) return S_OK;

    if (enabled) {
        ServiceBackup backup;
        status = backups.Read(entry.location, backup);
        if (FAILED(status)) return status;
        if (status != S_OK || backup.configuration != config.configuration)
            return HRESULT_FROM_WIN32(ERROR_RETRY);
    } else {
        // Once the original automatic mode is durable, an interrupted request can be retried.
        status = backups.Save(entry.location, {kBackupVersion, config.configuration});
        if (FAILED(status)) return status;
        status = service.Read(config);
        if (FAILED(status)) return status;
        if (status != S_OK || !MatchesService(config, entry.configuration, original))
            return HRESULT_FROM_WIN32(ERROR_RETRY);
    }
    status = service.Change(target);
    if (FAILED(status)) return status;

    status = service.Read(config);
    if (FAILED(status)) return status;
    if (status != S_OK || !MatchesService(config, entry.configuration, target))
        return HRESULT_FROM_WIN32(ERROR_RETRY);
    status = service.ConfirmPersisted(target);
    if (FAILED(status)) return status;
    return enabled ? backups.Erase(entry.location) : S_OK;
}

HRESULT SetServiceEnabled(const StartupExtraEntry& entry, bool enabled, const DigestProvider& digest) {
    if (entry.location.empty() || entry.location.size() > 256 ||
        entry.location.find_first_of(L"\\/\0", 0, 3) != std::wstring::npos) return E_INVALIDARG;
    ScHandle manager{OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT)};
    if (!manager.handle) return Win32Error();
    ScHandle service{OpenServiceW(manager.handle, entry.location.c_str(), SERVICE_QUERY_CONFIG | SERVICE_CHANGE_CONFIG)};
    if (!service.handle) return Win32Error();
    ServiceLock lock;
    const HRESULT acquired = lock.Acquire(entry.location);
    if (FAILED(acquired)) return acquired;
    return ToggleService(LiveService{service.handle, entry.location, digest}, ServiceBackups{}, entry, enabled);
}

} // namespace

StartupExtraList ListExtraStartupEntries() {
    StartupExtraList list;
    DigestProvider digest;
    ScanTasks(digest, list);
    ScanServices(digest, list);
    std::stable_sort(list.items.begin(), list.items.end(), [](const auto& a, const auto& b) {
        return CompareStringOrdinal(a.name.c_str(), -1, b.name.c_str(), -1, TRUE) == CSTR_LESS_THAN;
    });
    return list;
}

HRESULT SetExtraStartupEnabled(const StartupExtraEntry& entry, bool enabled) {
    DigestProvider digest;
    switch (entry.source) {
    case StartupExtraSource::LogonTask: return SetTaskEnabled(entry, enabled, digest);
    case StartupExtraSource::AutoService: return SetServiceEnabled(entry, enabled, digest);
    }
    return E_INVALIDARG;
}

} // namespace pulse::office
