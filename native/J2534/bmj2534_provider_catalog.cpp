#include "bmj2534_provider_catalog.h"
#include <algorithm>
#include <cerrno>
#include <cwchar>
#include <utility>

namespace {
const wchar_t providerSuffix[]=L"\\BUSMUST - BMJ2534";
const wchar_t registryPrefix[]=L"PassThruSupport.";
const wchar_t preferenceKey[]=L"Software\\BUSMUST\\J2534";
const wchar_t preferenceValue[]=L"BackendRevision";
struct Key {
    HKEY handle=nullptr;
    ~Key() { if(handle) RegCloseKey(handle); }
    bool open(HKEY parent,const wchar_t* path,REGSAM access=KEY_READ) {
        return RegOpenKeyExW(parent,path,0,access,&handle)==ERROR_SUCCESS;
    }
    std::wstring read(const wchar_t* name) const {
        if(!handle) return {};
        DWORD bytes=0,type=0;
        if(RegQueryValueExW(handle,name,nullptr,&type,nullptr,&bytes)!=ERROR_SUCCESS || bytes>32768*sizeof(wchar_t) ||
           type!=REG_SZ || bytes%sizeof(wchar_t)) return {};
        std::vector<wchar_t> value(bytes/sizeof(wchar_t)+1);
        if(RegQueryValueExW(handle,name,nullptr,&type,reinterpret_cast<BYTE*>(value.data()),&bytes)!=ERROR_SUCCESS ||
           type!=REG_SZ || bytes%sizeof(wchar_t)) return {};
        return value.data();
    }
};
bool digit(wchar_t value) { return value>=L'0' && value<=L'9'; }
bool parseRevision(const std::wstring& input,unsigned long& major,unsigned long& minor) {
    if(input.empty() || !digit(input.front())) return false;
    wchar_t* end=nullptr;
    errno=0; major=wcstoul(input.c_str(),&end,10);
    if(errno==ERANGE || *end!=L'.' || !digit(end[1])) return false;
    errno=0; minor=wcstoul(end+1,&end,10);
    return errno!=ERANGE && !*end;
}
bool adjacentLibrary(const std::wstring& directory,const std::wstring& path) {
    if(path.size()<=directory.size()+4 || _wcsnicmp(directory.c_str(),path.c_str(),directory.size())) return false;
    const std::wstring leaf=path.substr(directory.size());
    return !_wcsicmp(leaf.c_str()+leaf.size()-4,L".dll") &&
           leaf.find_first_not_of(L"abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-")==std::wstring::npos;
}
bmj::BackendStatus inspectLibrary(const std::wstring& path) {
    using Status=bmj::BackendStatus;
    const DWORD attributes=GetFileAttributesW(path.c_str());
    if(attributes==INVALID_FILE_ATTRIBUTES || (attributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)))
        return Status::MissingLibrary;
    HMODULE module=LoadLibraryExW(path.c_str(),nullptr,LOAD_WITH_ALTERED_SEARCH_PATH);
    if(!module) return GetLastError()==ERROR_BAD_EXE_FORMAT ? Status::WrongArchitecture : Status::LoadFailed;
    auto status=Status::MissingExports;
    if(bmj::compatibleBackendExports(module)) {
        const auto check=reinterpret_cast<long (WINAPI*)()>(GetProcAddress(module,"BMJ2534CheckRuntimeV1"));
        status=check()==0 ? Status::Ready : Status::RuntimeUnavailable;
    }
    FreeLibrary(module);
    return status;
}
}

std::wstring bmj::adjacentRuntimeDirectory(const void* address) {
    HMODULE module=nullptr;
    wchar_t path[32768]{};
    if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS|GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(address),&module)) return {};
    const DWORD length=GetModuleFileNameW(module,path,_countof(path));
    if(!length || length>=_countof(path)) return {};
    const std::wstring file(path,length);
    return file.substr(0,file.find_last_of(L"\\/")+1);
}
const bmj::InstalledBackend* bmj::BackendCatalog::selected() const {
    const InstalledBackend* first=nullptr;
    for(const auto& backend:entries) {
        if(backend.status!=BackendStatus::Ready) continue;
        if(backend.revision==preferred) return &backend;
        if(!first) first=&backend;
    }
    return first;
}
bmj::BackendCatalog bmj::installedBackends(const std::wstring& directory) {
    BackendCatalog result;
    if(directory.empty()) return result;
    Key software;
    if(!software.open(HKEY_LOCAL_MACHINE,L"SOFTWARE")) return result;
    Key endpoint;
    const bool matches=endpoint.open(software.handle,(std::wstring(registryPrefix)+L"04.04"+providerSuffix).c_str()) &&
        !_wcsicmp(endpoint.read(L"FunctionLibrary").c_str(),(directory+L"BMJ2534Endpoint.dll").c_str());
    const auto owner=matches ? endpoint.read(L"BUSMUSTInstallationId") : std::wstring();
    result.compatibilityInstalled=matches && !endpoint.read(L"BUSMUSTBackend").empty();
    Key preference;
    if(preference.open(HKEY_CURRENT_USER,preferenceKey,KEY_READ|KEY_WOW64_64KEY))
        result.preferred=preference.read(preferenceValue);
    for(DWORD i=0;;++i) {
        wchar_t key[256]{};
        DWORD size=_countof(key);
        const LSTATUS status=RegEnumKeyExW(software.handle,i,key,&size,nullptr,nullptr,nullptr,nullptr);
        if(status!=ERROR_SUCCESS) break;
        if(_wcsnicmp(key,registryPrefix,_countof(registryPrefix)-1)) continue;
        InstalledBackend backend;
        backend.revision=key+_countof(registryPrefix)-1;
        if(!parseRevision(backend.revision,backend.major,backend.minor)) continue;
        Key candidate;
        if(!candidate.open(software.handle,(std::wstring(key)+providerSuffix).c_str())) continue;
        backend.library=candidate.read(L"FunctionLibrary");
        if(matches && !_wcsicmp(backend.library.c_str(),(directory+L"BMJ2534Endpoint.dll").c_str())) continue;
        const auto candidateOwner=candidate.read(L"BUSMUSTInstallationId");
        const bool owned=matches ? !owner.empty() && candidateOwner==owner :
            !candidateOwner.empty() && !_wcsicmp(candidate.read(L"ConfigApplication").c_str(),(directory+L"BMJ2534Config.exe").c_str());
        if(!owned || candidate.read(L"Vendor")!=L"BUSMUST")
            backend.status=BackendStatus::WrongOwner;
        else if(candidate.read(L"BUSMUSTAdapterContract")!=L"queue-v1") backend.status=BackendStatus::UnknownContract;
        else if(!adjacentLibrary(directory,backend.library)) backend.status=BackendStatus::MissingLibrary;
        else backend.status=inspectLibrary(backend.library);
        result.entries.push_back(std::move(backend));
    }
    std::sort(result.entries.begin(),result.entries.end(),[](const InstalledBackend& a,const InstalledBackend& b) {
        if(a.major!=b.major) return a.major>b.major;
        if(a.minor!=b.minor) return a.minor>b.minor;
        return a.revision<b.revision;
    });
    return result;
}
bool bmj::saveBackendRevision(const std::wstring& revision) {
    unsigned long major=0,minor=0;
    if(!revision.empty() && !parseRevision(revision,major,minor)) return false;
    Key preference;
    if(RegCreateKeyExW(HKEY_CURRENT_USER,preferenceKey,0,nullptr,0,KEY_SET_VALUE|KEY_WOW64_64KEY,
                       nullptr,&preference.handle,nullptr)!=ERROR_SUCCESS) return false;
    return RegSetValueExW(preference.handle,preferenceValue,0,REG_SZ,reinterpret_cast<const BYTE*>(revision.c_str()),
                          static_cast<DWORD>((revision.size()+1)*sizeof(wchar_t)))==ERROR_SUCCESS;
}
bool bmj::compatibleBackendExports(HMODULE module) {
    const char* const required[]={
        "PassThruOpen","PassThruClose","PassThruConnect","PassThruDisconnect",
        "PassThruLogicalConnect","PassThruLogicalDisconnect","PassThruReadMsgs","PassThruQueueMsgs",
        "PassThruStartMsgFilter","PassThruStopMsgFilter","PassThruStartPeriodicMsg","PassThruStopPeriodicMsg",
        "PassThruReadVersion","PassThruGetLastError","PassThruIoctl","BMJ2534CancelMessageV1","BMJ2534CheckRuntimeV1",
        "BMJ2534ConnectCompatIsoV1","J2534ExtConfigureCanTimingV1","BMJ2534PreparePortV1","BMJ2534ActivatePortV1"
    };
    for(const char* name:required) if(!GetProcAddress(module,name)) return false;
    return true;
}
const char* bmj::backendStatusName(BackendStatus status) {
    switch(status) {
        case BackendStatus::Ready: return "ready";
        case BackendStatus::WrongOwner: return "different_installation";
        case BackendStatus::UnknownContract: return "unsupported_adapter";
        case BackendStatus::MissingLibrary: return "missing_or_external_library";
        case BackendStatus::WrongArchitecture: return "wrong_architecture";
        case BackendStatus::MissingExports: return "missing_adapter_exports";
        case BackendStatus::LoadFailed: return "driver_load_failed";
        case BackendStatus::RuntimeUnavailable: return "driver_runtime_unavailable";
    }
    return "unavailable";
}
