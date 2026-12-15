#include "../app/office_associations.h"

#include <cstdio>
#include <filesystem>
#include <fstream>

int wmain(int argc, wchar_t** argv) {
    if (argc != 2 || !std::filesystem::is_empty(argv[1])) return 2;
    const std::filesystem::path root(argv[1]);
    const auto present = root / L"present.exe";
    std::ofstream(present, std::ios::binary) << "fixture";
    using pulse::office::IsMissingAssociationExecutable;
    bool passed = true;
    const auto check = [&](bool ok, const char* test) {
        std::printf("[%s] %s\n", ok ? "PASS" : "FAIL", test);
        passed = passed && ok;
    };
    check(!IsMissingAssociationExecutable(present.native()), "existing local path is not flagged");
    check(IsMissingAssociationExecutable((root / L"missing.exe").native()), "missing local file is flagged");
    check(IsMissingAssociationExecutable((root / L"absent" / L"app.exe").native()), "missing local parent is flagged");
    check(!IsMissingAssociationExecutable(L"\\\\server\\share\\app.exe"), "UNC path is not probed or flagged");
    check(!IsMissingAssociationExecutable(L"Contoso.App_8932!App") &&
        !IsMissingAssociationExecutable(L"app.exe") && !IsMissingAssociationExecutable(L""),
        "absent path, app IDs and relative paths are not flagged");
    return passed ? 0 : 1;
}
