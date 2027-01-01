// Generic installed entry; all transport state stays in the shared standard core.
#include "bmj2534.h"
#include "bmj2534_timing.h"
#include "bmj2534_private.h"
#include "bmj2534_compat05.h"
#include "bmj2534_provider_catalog.h"
#include <intrin.h>
#include <cstdio>
#include <new>
#include <cstddef>
#include <cstdint>
#include <limits>
#ifndef _WIN64
#include <mutex>
#endif

namespace {
using U=unsigned long;
thread_local char lastError[80]="No error";
long fail(long code,const char* message) {
    strncpy_s(lastError,message,_TRUNCATE);
    return code;
}
#ifdef _WIN64
// Verified INCA x64 outer-list ABI; element and message layouts stay standard.
#pragma pack(push, 8)
struct IncaList { U count; void* data; };
#pragma pack(pop)
static_assert(sizeof(void*)==8 && sizeof(IncaList)==16 && offsetof(IncaList,data)==8,"INCA x64 ABI");
static_assert(sizeof(SCONFIG_LIST)==12 && offsetof(SCONFIG_LIST,ConfigPtr)==4,"Standard ABI retained");
static_assert(sizeof(SPARAM_LIST)==12 && offsetof(SPARAM_LIST,ParamPtr)==4,"Standard capabilities ABI");
static_assert(sizeof(PASSTHRU_MSG)==4152 && sizeof(SCONFIG)==8 && sizeof(SPARAM)==12,"Array elements unchanged");
// Only the optional INCA list adapter owns these extra memory checks.
// The caller still owns the lifetime of buffers throughout the call.
bool readIncaList(const void* input,IncaList* result) {
    __try { memcpy(result,input,sizeof(*result)); return true; }
    __except((GetExceptionCode()==EXCEPTION_ACCESS_VIOLATION || GetExceptionCode()==EXCEPTION_IN_PAGE_ERROR)
        ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) { return false; }
}
bool accessibleArray(const void* pointer,size_t bytes,bool write) {
    if(!bytes) return true;
    const uintptr_t start=reinterpret_cast<uintptr_t>(pointer);
    if(!start || bytes>std::numeric_limits<uintptr_t>::max()-start) return false;
    const uintptr_t finish=start+bytes;
    uintptr_t cursor=start;
    while(cursor<finish) {
        MEMORY_BASIC_INFORMATION info={};
        if(VirtualQuery(reinterpret_cast<const void*>(cursor),&info,sizeof(info))!=sizeof(info) ||
            info.State!=MEM_COMMIT || (info.Protect&(PAGE_NOACCESS|PAGE_GUARD))) return false;
        const DWORD protection=info.Protect&0xFF;
        const bool writable=protection==PAGE_READWRITE || protection==PAGE_WRITECOPY ||
            protection==PAGE_EXECUTE_READWRITE || protection==PAGE_EXECUTE_WRITECOPY;
        const bool readable=writable || protection==PAGE_READONLY || protection==PAGE_EXECUTE_READ;
        if(!readable || (write && !writable)) return false;
        const uintptr_t region=reinterpret_cast<uintptr_t>(info.BaseAddress);
        if(info.RegionSize>std::numeric_limits<uintptr_t>::max()-region) return false;
        const uintptr_t end=region+info.RegionSize;
        if(end<=cursor) return false;
        cursor=end<finish ? end : finish;
    }
    return true;
}
bool incaDefaultCaller(void* address) {
    char path[MAX_PATH]={};
    const char* name=bmj::detail::callerName(address,path);
    return name && _stricmp(name,"J2534OCD_DefaultPacking.dll")==0;
}
#endif
#ifndef _WIN64
// Presence-only capability for launchers inspecting the mapped image.
#pragma comment(linker,"/export:J2534ExtIncaSessionV1=_J2534ExtIncaSessionV1@0")
extern "C" DWORD WINAPI J2534ExtIncaSessionV1() { return 1; }

// Only the launcher-owned target can opt into the companion installed beside
// this endpoint. Never take a library path from a client or the environment.
enum class SessionRoute { Ordinary, Managed, Invalid };
SessionRoute sessionRoute() {
    wchar_t token[33]={};
    const DWORD length=GetEnvironmentVariableW(L"J2534_INCA_SESSION",token,_countof(token));
    const bool marked=length || GetLastError()!=ERROR_ENVVAR_NOT_FOUND;
    wchar_t key[64]={};
    swprintf_s(key,L"Local\\J2534.INCA.1.%lu",GetCurrentProcessId());
    HANDLE mapping=OpenFileMappingW(FILE_MAP_READ,FALSE,key);
    if(!mapping)
        return !marked && GetLastError()==ERROR_FILE_NOT_FOUND ? SessionRoute::Ordinary : SessionRoute::Invalid;
    const auto expected=static_cast<const char*>(MapViewOfFile(mapping,FILE_MAP_READ,0,0,32));
    bool valid=expected && length==32 && wcsspn(token,L"0123456789abcdef")==32;
    for(size_t i=0;valid && i<32;++i) valid=token[i]==expected[i];
    if(expected) UnmapViewOfFile(expected);
    CloseHandle(mapping);
    return valid ? SessionRoute::Managed : SessionRoute::Invalid;
}
SessionRoute route() {
    static const auto selected=sessionRoute();
    return selected;
}
#endif
struct ProviderSelection {
    std::wstring path;
    bool modern=false;
};
ProviderSelection providerSelection() {
    const auto directory=bmj::adjacentRuntimeDirectory(reinterpret_cast<const void*>(&PassThruOpen));
    if(directory.empty()) return {};
    ProviderSelection selected;
#ifndef _WIN64
    if(route()==SessionRoute::Managed) {
        selected.path=directory+L"J2534IncaBridge.dll";
        return selected;
    }
#endif
    const auto catalog=bmj::installedBackends(directory);
    if(catalog.compatibilityInstalled) {
        const auto* backend=catalog.selected();
        if(backend) { selected.path=backend->library; selected.modern=true; }
        return selected;
    }
#ifdef _WIN64
    selected.path=directory+L"BMJ2534.dll";
#else
    selected.path=directory+L"BMJ25332.dll";
#endif
    return selected;
}
const char* const exports[]={
    "PassThruOpen","PassThruClose","PassThruConnect","PassThruDisconnect",
    "PassThruReadMsgs","PassThruWriteMsgs","PassThruStartPeriodicMsg","PassThruStopPeriodicMsg",
    "PassThruStartMsgFilter","PassThruStopMsgFilter","PassThruSetProgrammingVoltage",
    "PassThruReadVersion","PassThruGetLastError","PassThruIoctl","J2534ExtConfigureCanTimingV1"
};
struct Core {
    HMODULE module=nullptr;
    bool modern=false;
    FARPROC functions[_countof(exports)]={};
    Core() {
#ifndef _WIN64
        if(route()==SessionRoute::Invalid) {
            fail(ERR_FAILED,"Invalid INCA session. Please restart INCA from the original launcher.");
            return;
        }
#endif
        static const ProviderSelection selection=providerSelection();
        if(selection.path.empty()) { fail(ERR_FAILED,"Invalid J2534 compatibility backend declaration"); return; }
        modern=selection.modern;
        module=LoadLibraryExW(selection.path.c_str(),nullptr,LOAD_WITH_ALTERED_SEARCH_PATH);
        if(!module) { fail(ERR_FAILED,"Cannot load the matching J2534 core beside this endpoint entry"); return; }
        if(modern) {
            if(!bmj::compatibleBackendExports(module)) {
                fail(ERR_FAILED,"The native J2534 core lacks a required compatibility export");
                FreeLibrary(module);
                module=nullptr;
            }
            return;
        }
        for(size_t i=0;i<_countof(exports);++i) {
            functions[i]=GetProcAddress(module,exports[i]);
            if(!functions[i] && i<14) {
                fail(ERR_FAILED,"The J2534 core is missing a standard export");
                FreeLibrary(module); module=nullptr; return;
            }
        }
    }
    ~Core() { if(module) FreeLibrary(module); }
    Core(const Core&)=delete;
    Core& operator=(const Core&)=delete;
};
#ifndef _WIN64
// A managed session has one device. Its bridge owns the handle table, so
// keep one module reference between successful Open and matching Close.
struct SessionModule {
    std::mutex mutex;
    HMODULE retained=nullptr;
};
SessionModule& sessionModule() {
    static SessionModule instance;
    return instance;
}
#endif
template<class T> struct CompatibilitySignature;
template<class Result,class... Args>
struct CompatibilitySignature<Result (WINAPI*)(Args...)> {
    using Function=Result (*)(HMODULE,Args...);
};
void compatibilityError(long result) {
    switch(result) {
        case ERR_TIMEOUT: fail(result,"The queued transmission timed out or failed"); break;
        case ERR_INVALID_CHANNEL_ID: fail(result,"The requested J2534 channel is closed or unknown"); break;
        case ERR_CHANNEL_IN_USE: fail(result,"The physical channel is already in use or still needs configuration"); break;
        case ERR_NO_FLOW_CONTROL: fail(result,"The segmented ISO 15765 request needs a matching flow-control filter"); break;
        case ERR_INVALID_IOCTL_VALUE: fail(result,"Invalid J2534 channel configuration value"); break;
        case ERR_INVALID_MSG: fail(result,"Invalid J2534 message or address format"); break;
        default: snprintf(lastError,sizeof(lastError),"J2534 compatibility call returned 0x%02lX",result); break;
    }
}
template<typename Function,typename... Args>
long forward(size_t index,Args... args) {
    try {
        Core core;
        if(!core.module) return ERR_FAILED;
        long result;
#ifndef _WIN64
        SessionModule* session=nullptr;
        std::unique_lock<std::mutex> lock;
        if(route()==SessionRoute::Managed && (index==0 || index==1)) {
            session=&sessionModule();
            lock=std::unique_lock<std::mutex>(session->mutex);
            if(index==0 && session->retained)
                return fail(ERR_FAILED,"The managed device is already open");
        }
#endif
        if(core.modern) {
            using Entry=typename CompatibilitySignature<Function>::Function;
            result=reinterpret_cast<Entry>(bmj::compatibility05Function(index))(core.module,args...);
            if(result) compatibilityError(result);
            return result;
        } else {
            if(!core.functions[index]) return fail(ERR_NOT_SUPPORTED,"The core does not support channel timing");
            result=reinterpret_cast<Function>(core.functions[index])(args...);
        }
#ifndef _WIN64
        if(session && result==STATUS_NOERROR) {
            if(index==0) {
                session->retained=core.module;
                core.module=nullptr;
            } else if(session->retained) {
                FreeLibrary(session->retained);
                session->retained=nullptr;
            }
        }
#endif
        if(result!=STATUS_NOERROR) {
            char message[80]={};
            if(reinterpret_cast<decltype(&PassThruGetLastError)>(core.functions[12])(message)==STATUS_NOERROR)
                strncpy_s(lastError,message,_TRUNCATE);
            else fail(result,"The J2534 core could not return its error detail");
        }
        return result;
    } catch(const std::bad_alloc&) { return fail(ERR_EXCEEDED_LIMIT,"Memory limit exceeded"); }
    catch(...) { return fail(ERR_FAILED,"Endpoint entry forwarding failed"); }
}
}

long WINAPI PassThruOpen(void* name,U* output) {
    try {
        if(!output) return fail(ERR_NULL_PARAMETER,"Missing device ID output");
        *output=0;
        // Selection belongs to the shared core/current-user configuration.
        // Preserve explicit client selectors; never derive identity from a DLL name.
        return forward<decltype(&PassThruOpen)>(0,name,output);
    } catch(const std::bad_alloc&) { return fail(ERR_EXCEEDED_LIMIT,"Memory limit exceeded"); }
    catch(...) { return fail(ERR_FAILED,"Endpoint entry open failed"); }
}
long WINAPI PassThruClose(U id) { return forward<decltype(&PassThruClose)>(1,id); }
long WINAPI PassThruConnect(U id,U protocol,U flags,U rate,U* output) { return forward<decltype(&PassThruConnect)>(2,id,protocol,flags,rate,output); }
long WINAPI PassThruDisconnect(U id) { return forward<decltype(&PassThruDisconnect)>(3,id); }
long WINAPI PassThruReadMsgs(U id,PASSTHRU_MSG* messages,U* count,U timeout) { return forward<decltype(&PassThruReadMsgs)>(4,id,messages,count,timeout); }
long WINAPI PassThruWriteMsgs(U id,PASSTHRU_MSG* messages,U* count,U timeout) { return forward<decltype(&PassThruWriteMsgs)>(5,id,messages,count,timeout); }
long WINAPI PassThruStartPeriodicMsg(U id,PASSTHRU_MSG* message,U* output,U interval) { return forward<decltype(&PassThruStartPeriodicMsg)>(6,id,message,output,interval); }
long WINAPI PassThruStopPeriodicMsg(U id,U message) { return forward<decltype(&PassThruStopPeriodicMsg)>(7,id,message); }
long WINAPI PassThruStartMsgFilter(U id,U type,PASSTHRU_MSG* mask,PASSTHRU_MSG* pattern,PASSTHRU_MSG* flow,U* output) { return forward<decltype(&PassThruStartMsgFilter)>(8,id,type,mask,pattern,flow,output); }
long WINAPI PassThruStopMsgFilter(U id,U filter) { return forward<decltype(&PassThruStopMsgFilter)>(9,id,filter); }
long WINAPI PassThruSetProgrammingVoltage(U id,U pin,U voltage) { return forward<decltype(&PassThruSetProgrammingVoltage)>(10,id,pin,voltage); }
long WINAPI PassThruReadVersion(U id,char* firmware,char* dll,char* api) { return forward<decltype(&PassThruReadVersion)>(11,id,firmware,dll,api); }
long WINAPI PassThruGetLastError(char* output) {
    if(!output) return ERR_NULL_PARAMETER;
    strcpy_s(output,80,lastError);
    return STATUS_NOERROR;
}
extern "C" int32_t WINAPI J2534ExtConfigureCanTimingV1(uint32_t id,uint32_t phases,ProviderCanTimingV1* timing) {
    return forward<decltype(&J2534ExtConfigureCanTimingV1)>(14,id,phases,timing);
}
long WINAPI PassThruIoctl(U id,U ioctl,void* input,void* output) {
#ifdef _WIN64
    const bool defaultPacking=incaDefaultCaller(_ReturnAddress());
    if(defaultPacking && input && (ioctl==GET_CONFIG || ioctl==SET_CONFIG)) {
        IncaList source={};
        if(!readIncaList(input,&source)) return fail(ERR_NULL_PARAMETER,"Unreadable INCA list header");
        if(source.count<=64 && !accessibleArray(source.data,static_cast<size_t>(source.count)*sizeof(SCONFIG),ioctl==GET_CONFIG))
            return fail(ERR_NULL_PARAMETER,"Inaccessible INCA list array");
        SCONFIG_LIST converted={source.count,static_cast<SCONFIG*>(source.data)};
        return forward<decltype(&PassThruIoctl)>(13,id,ioctl,&converted,output);
    }
    if(defaultPacking && input && (ioctl==GET_DEVICE_INFO || ioctl==GET_PROTOCOL_INFO)) {
        IncaList source={};
        if(!readIncaList(input,&source)) return fail(ERR_NULL_PARAMETER,"Unreadable INCA list header");
        if(source.count<=128 && !accessibleArray(source.data,static_cast<size_t>(source.count)*sizeof(SPARAM),true))
            return fail(ERR_NULL_PARAMETER,"Inaccessible INCA list array");
        SPARAM_LIST converted={source.count,static_cast<SPARAM*>(source.data)};
        return forward<decltype(&PassThruIoctl)>(13,id,ioctl,&converted,output);
    }
#endif
    // Standard callers/Win32 and unsupported IOCTLs retain core semantics.
    return forward<decltype(&PassThruIoctl)>(13,id,ioctl,input,output);
}
