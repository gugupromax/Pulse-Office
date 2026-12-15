#include "office_associations.h"

#include "../ops/archive_open_fallback.h"

#include <shellapi.h>
#include <shlwapi.h>
#include <shobjidl.h>
#include <wrl/client.h>

#include <algorithm>
#include <cwctype>
#include <memory>

namespace pulse::office {
namespace {

using Microsoft::WRL::ComPtr;

class ShellApartment {
public:
    ShellApartment() : status_(CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE)) {}
    ~ShellApartment() { if (SUCCEEDED(status_)) CoUninitialize(); }
    ShellApartment(const ShellApartment&) = delete;
    ShellApartment& operator=(const ShellApartment&) = delete;
    HRESULT status() const { return status_ == RPC_E_CHANGED_MODE ? S_OK : status_; }

private:
    HRESULT status_;
};

struct FreeShellText {
    void operator()(wchar_t* text) const { CoTaskMemFree(text); }
};
using ShellText = std::unique_ptr<wchar_t, FreeShellText>;

std::wstring NormalizeExtension(std::wstring_view input) {
    while (!input.empty() && std::iswspace(input.front())) input.remove_prefix(1);
    while (!input.empty() && std::iswspace(input.back())) input.remove_suffix(1);
    if (!input.empty() && input.front() == L'.') input.remove_prefix(1);
    if (input.empty() || input.size() > 254 || std::ranges::any_of(input, [](wchar_t c) {
            return c < 32 || std::wstring_view(L".\\/:*?\"<>|").find(c) != std::wstring_view::npos;
        })) {
        return {};
    }
    std::wstring extension(1, L'.');
    for (wchar_t c : input) {
        extension.push_back(c >= L'A' && c <= L'Z' ? static_cast<wchar_t>(c + (L'a' - L'A')) : c);
    }
    return extension;
}

int CompareExtensions(const std::wstring& a, const std::wstring& b) {
    return CompareStringOrdinal(a.c_str(), -1, b.c_str(), -1, TRUE);
}

LSTATUS EnumExtensions(HKEY key, std::vector<std::wstring>& extensions) {
    for (DWORD index = 0;; ++index) {
        wchar_t name[256]{};
        DWORD length = ARRAYSIZE(name);
        const auto status = RegEnumKeyExW(key, index, name, &length, nullptr, nullptr, nullptr, nullptr);
        if (status == ERROR_NO_MORE_ITEMS) return ERROR_SUCCESS;
        if (status != ERROR_SUCCESS) return status;
        if (!length || name[0] != L'.') continue;
        auto extension = NormalizeExtension(std::wstring_view(name, length));
        if (!extension.empty()) extensions.push_back(std::move(extension));
    }
}

bool IsFullPath(std::wstring_view text) {
    const auto slash = [](wchar_t c) { return c == L'\\' || c == L'/'; };
    return text.starts_with(L"\\\\") || text.starts_with(L"//") ||
        (text.size() > 3 && ((text[0] >= L'A' && text[0] <= L'Z') || (text[0] >= L'a' && text[0] <= L'z')) &&
         text[1] == L':' && slash(text[2]));
}

bool IsPackagedAppId(std::wstring_view text) {
    const auto separator = text.find(L'!');
    return separator != std::wstring_view::npos && separator > 0 && separator + 1 < text.size() &&
        text.find_first_of(L"\\/:") == std::wstring_view::npos;
}

HRESULT ReadAssocString(const std::wstring& extension, ASSOCSTR property, std::wstring& value) {
    constexpr auto flags = static_cast<ASSOCF>(ASSOCF_INIT_IGNOREUNKNOWN | ASSOCF_NOTRUNCATE | ASSOCF_NOFIXUPS);
    DWORD capacity = 0;
    auto status = AssocQueryStringW(flags, property, extension.c_str(), nullptr, nullptr, &capacity);
    if (FAILED(status)) return status;
    if (!capacity) return HRESULT_FROM_WIN32(ERROR_NOT_FOUND);
    std::wstring buffer(capacity, L'\0');
    status = AssocQueryStringW(flags, property, extension.c_str(), nullptr, buffer.data(), &capacity);
    if (status != S_OK) return FAILED(status) ? status : E_UNEXPECTED;
    const auto end = buffer.find(L'\0');
    if (end == std::wstring::npos) return E_UNEXPECTED;
    buffer.resize(end);
    value = std::move(buffer);
    return value.empty() ? HRESULT_FROM_WIN32(ERROR_NOT_FOUND) : S_OK;
}

AssociationApp ReadDefault(const std::wstring& extension) {
    AssociationApp app;
    app.error = ops::archive_open::CurrentDefault(extension.c_str(), app.id);
    if (FAILED(app.error)) return app;
    if (app.id.empty()) {
        app.error = HRESULT_FROM_WIN32(ERROR_NO_ASSOCIATION);
        return app;
    }

    // The extension keeps the Shell in the context of the effective association,
    // including per-app aliases such as Applications\editor.exe.
    const auto name_status = ReadAssocString(extension, ASSOCSTR_FRIENDLYAPPNAME, app.display_name);
    const auto path_status = ReadAssocString(extension, ASSOCSTR_EXECUTABLE, app.executable);
    const auto id_status = ReadAssocString(extension, ASSOCSTR_APPID, app.app_user_model_id);
    if (!IsFullPath(app.executable)) app.executable.clear();
    if (app.display_name.empty()) app.display_name = app.id;
    for (const auto status : {name_status, path_status, id_status}) {
        if (status == E_ACCESSDENIED) app.error = status;
    }
    return app;
}

AssociationApp ReadHandler(IAssocHandler& handler) {
    AssociationApp app;
    PWSTR id = nullptr;
    PWSTR name = nullptr;
    const auto id_status = handler.GetName(&id);
    const ShellText scoped_id(id);
    const auto name_status = handler.GetUIName(&name);
    const ShellText scoped_name(name);
    if (SUCCEEDED(id_status) && id) app.id = id;
    if (SUCCEEDED(name_status) && name) app.display_name = name;
    if (app.display_name.empty()) {
        const auto separator = app.id.find_last_of(L"\\/");
        app.display_name = app.id.substr(separator == std::wstring::npos ? 0 : separator + 1);
    }
    if (IsFullPath(app.id)) app.executable = app.id;
    else if (IsPackagedAppId(app.id)) app.app_user_model_id = app.id;
    const auto recommended = handler.IsRecommended();
    app.recommended = recommended == S_OK;
    for (const auto status : {id_status, name_status, recommended}) {
        if (FAILED(status) && SUCCEEDED(app.error)) app.error = status;
    }
    return app;
}

HRESULT ReadHandlers(const std::wstring& extension, std::vector<AssociationApp>& apps) {
    ComPtr<IEnumAssocHandlers> handlers;
    auto status = SHAssocEnumHandlers(extension.c_str(), ASSOC_FILTER_NONE, handlers.GetAddressOf());
    if (FAILED(status)) return status;
    if (!handlers) return E_UNEXPECTED;
    HRESULT incomplete = S_OK;
    for (;;) {
        ULONG count = 0;
        ComPtr<IAssocHandler> handler;
        status = handlers->Next(1, handler.GetAddressOf(), &count);
        if (status == S_FALSE) return incomplete;
        if (FAILED(status)) return status;
        if (count != 1 || !handler) return E_UNEXPECTED;
        auto app = ReadHandler(*handler.Get());
        if (!app.display_name.empty() || !app.id.empty()) {
            apps.push_back(std::move(app));
        } else if (SUCCEEDED(incomplete)) {
            incomplete = FAILED(app.error) ? app.error : E_UNEXPECTED;
        }
    }
}

} // namespace

bool IsMissingAssociationExecutable(const std::wstring& executable) {
    if (!IsFullPath(executable) || executable[1] != L':' ||
        GetDriveTypeW(executable.substr(0, 3).c_str()) != DRIVE_FIXED) return false;
    if (GetFileAttributesW(executable.c_str()) != INVALID_FILE_ATTRIBUTES) return false;
    const auto error = GetLastError();
    return error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND;
}

FileAssociationExtensions ListFileAssociationExtensions() {
    FileAssociationExtensions result;
    auto status = EnumExtensions(HKEY_CLASSES_ROOT, result.extensions);
    if (status != ERROR_SUCCESS) result.error = HRESULT_FROM_WIN32(status);

    HKEY extension_key = nullptr;
    status = RegOpenKeyExW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Explorer\\FileExts",
                          0, KEY_ENUMERATE_SUB_KEYS, &extension_key);
    if (status == ERROR_SUCCESS) {
        const std::unique_ptr<std::remove_pointer_t<HKEY>, decltype(&RegCloseKey)> scoped_key(extension_key, RegCloseKey);
        status = EnumExtensions(extension_key, result.extensions);
    }
    if (status != ERROR_SUCCESS && status != ERROR_FILE_NOT_FOUND && SUCCEEDED(result.error)) {
        result.error = HRESULT_FROM_WIN32(status);
    }
    std::ranges::sort(result.extensions, [](const auto& a, const auto& b) {
        return CompareExtensions(a, b) == CSTR_LESS_THAN;
    });
    const auto duplicates = std::ranges::unique(result.extensions, [](const auto& a, const auto& b) {
        return CompareExtensions(a, b) == CSTR_EQUAL;
    });
    result.extensions.erase(duplicates.begin(), duplicates.end());
    return result;
}

FileAssociations QueryFileAssociations(std::wstring_view extension) {
    FileAssociations result;
    result.extension = NormalizeExtension(extension);
    if (result.extension.empty()) {
        result.error = E_INVALIDARG;
        return result;
    }
    const ShellApartment apartment;
    result.error = apartment.status();
    if (FAILED(result.error)) return result;
    result.default_app = ReadDefault(result.extension);
    result.handlers_error = ReadHandlers(result.extension, result.apps);
    return result;
}

HRESULT OpenDefaultAppsSettings(HWND owner) {
    const ShellApartment apartment;
    if (FAILED(apartment.status())) return apartment.status();
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
    info.hwnd = owner;
    info.lpVerb = L"open";
    info.lpFile = L"ms-settings:defaultapps";
    info.nShow = SW_SHOWNORMAL;
    if (ShellExecuteExW(&info)) return S_OK;
    const auto error = GetLastError();
    const auto status = error ? HRESULT_FROM_WIN32(error) : E_FAIL;
    if (!ops::archive_open::MissingAssociation(status)) return status;

    // Windows 8.1 exposes file associations through the Control Panel.
    ComPtr<IOpenControlPanel> panel;
    const auto opened = CoCreateInstance(__uuidof(OpenControlPanel), nullptr, CLSCTX_INPROC_SERVER,
                                         IID_PPV_ARGS(panel.GetAddressOf()));
    return SUCCEEDED(opened) ? panel->Open(L"Microsoft.DefaultPrograms", L"pageFileAssoc", nullptr) : opened;
}

} // namespace pulse::office
