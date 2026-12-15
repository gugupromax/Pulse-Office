#pragma once

#include <windows.h>

#include <string>
#include <string_view>
#include <vector>

namespace pulse::office {

struct AssociationApp {
    std::wstring id; // Effective ProgID for the default or the Shell handler name for a candidate.
    std::wstring display_name;
    std::wstring executable; // Full path when Windows reports a file-based executable.
    std::wstring app_user_model_id;
    bool recommended = false; // Windows' recommendation for this extension.
    HRESULT error = S_OK;
};

struct FileAssociations {
    std::wstring extension;
    AssociationApp default_app;
    std::vector<AssociationApp> apps;
    HRESULT error = S_OK; // Input or COM initialization.
    HRESULT handlers_error = S_OK; // Enumeration, including an incomplete list.
};

struct FileAssociationExtensions {
    std::vector<std::wstring> extensions;
    HRESULT error = S_OK;
};

// Read-only Windows registry and Shell queries. Run on an I/O worker.
FileAssociationExtensions ListFileAssociationExtensions();
FileAssociations QueryFileAssociations(std::wstring_view extension);
bool IsMissingAssociationExecutable(const std::wstring& executable);

// Opens the Windows UI where the user can choose a new default. Call in response
// to an explicit click. A successful HRESULT means the settings UI was launched.
HRESULT OpenDefaultAppsSettings(HWND owner = nullptr);

} // namespace pulse::office
