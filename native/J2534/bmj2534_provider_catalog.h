#pragma once
#include <windows.h>
#include <string>
#include <vector>

namespace bmj {
enum class BackendStatus { Ready, WrongOwner, UnknownContract, MissingLibrary, WrongArchitecture, MissingExports, LoadFailed, RuntimeUnavailable };
struct InstalledBackend {
    std::wstring revision, library;
    unsigned long major=0, minor=0;
    BackendStatus status=BackendStatus::UnknownContract;
};
struct BackendCatalog {
    bool compatibilityInstalled=false;
    std::vector<InstalledBackend> entries;
    std::wstring preferred;
    const InstalledBackend* selected() const;
};
std::wstring adjacentRuntimeDirectory(const void* moduleAddress);
BackendCatalog installedBackends(const std::wstring& directory);
bool saveBackendRevision(const std::wstring& revision);
bool compatibleBackendExports(HMODULE module);
const char* backendStatusName(BackendStatus status);
}
