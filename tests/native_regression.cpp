// SPDX-License-Identifier: Apache-2.0
// Software regression only. It never loads an installed BMAPI or opens USB.
#include "bmj2534.h"
#include "bmj2534_backend.h"
#include "bmj2534_version.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>
#include <thread>
#include <functional>

namespace {
unsigned checks=0;
void check(bool ok,const char* name) {
    ++checks;printf("%s %s\n",ok?"PASS":"FAIL",name);
    if(!ok)throw std::runtime_error(name);
}
template<class T> T symbol(HMODULE module,const char* name) {
    auto result=reinterpret_cast<T>(GetProcAddress(module,name));
    if(!result)throw std::runtime_error(std::string("Missing export: ")+name);
    return result;
}
struct Isolation {
    HKEY root=nullptr;bool overridden=false;std::wstring name;
    Isolation() {
        name=L"Software\\BUSMUST\\J2534Regression\\"+std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(GetTickCount());
        check(RegCreateKeyExW(HKEY_CURRENT_USER,name.c_str(),0,nullptr,0,KEY_ALL_ACCESS|KEY_WOW64_64KEY,nullptr,&root,nullptr)==ERROR_SUCCESS,"create isolated registry root");
        check(RegOverridePredefKey(HKEY_CURRENT_USER,root)==ERROR_SUCCESS,"redirect this process HKCU only");overridden=true;
    }
    ~Isolation() {
        if(overridden)RegOverridePredefKey(HKEY_CURRENT_USER,nullptr);
        if(root)RegCloseKey(root);
        RegDeleteTreeW(HKEY_CURRENT_USER,name.c_str());
    }
};
const wchar_t* keyName=L"Software\\BUSMUST\\J2534";
void reset(const char* record=nullptr,const char* valueName="Selection",DWORD type=REG_SZ) {
    RegDeleteTreeW(HKEY_CURRENT_USER,keyName);HKEY key=nullptr;
    check(RegCreateKeyExW(HKEY_CURRENT_USER,keyName,0,nullptr,0,KEY_ALL_ACCESS|KEY_WOW64_64KEY,nullptr,&key,nullptr)==ERROR_SUCCESS,"create isolated selection key");
    if(record)check(RegSetValueExA(key,valueName,0,type,reinterpret_cast<const BYTE*>(record),static_cast<DWORD>(strlen(record)+1))==ERROR_SUCCESS,"set controlled selection input");
    RegCloseKey(key);
}
bool selectionAbsent() {
    HKEY key=nullptr;const auto opened=RegOpenKeyExW(HKEY_CURRENT_USER,keyName,0,KEY_QUERY_VALUE|KEY_WOW64_64KEY,&key);
    if(opened==ERROR_FILE_NOT_FOUND)return true;
    if(opened!=ERROR_SUCCESS)return false;
    const auto result=RegQueryValueExA(key,"Selection",nullptr,nullptr,nullptr,nullptr);RegCloseKey(key);return result==ERROR_FILE_NOT_FOUND;
}
std::string identity(unsigned bias=0,unsigned port=0) {
    BM_ChannelInfoTypeDef info={};memcpy(info.uid,"TESTDEVICE01",12);info.uid[11]+=static_cast<unsigned char>(bias);info.port=static_cast<unsigned short>(port);return bmj::identity(info);
}
void checkPe(const std::wstring& path) {
    DWORD ignored=0;const auto size=GetFileVersionInfoSizeW(path.c_str(),&ignored);check(size!=0,"PE version resource exists");
    std::vector<BYTE> bytes(size);check(GetFileVersionInfoW(path.c_str(),0,size,bytes.data())!=FALSE,"read PE version");
    VS_FIXEDFILEINFO* info=nullptr;UINT length=0;
    check(VerQueryValueW(bytes.data(),L"\\",reinterpret_cast<void**>(&info),&length)!=FALSE && length>=sizeof(*info),"PE fixed version block");
    unsigned a=0,b=0,c=0,d=0;check(sscanf_s(BMJ_FILEVERSION_STRING,"%u.%u.%u.%u",&a,&b,&c,&d)==4,"expected human version has four components");
    check(info->dwFileVersionMS==static_cast<DWORD>(MAKELONG(b,a)) && info->dwFileVersionLS==static_cast<DWORD>(MAKELONG(d,c)) && info->dwProductVersionMS==static_cast<DWORD>(MAKELONG(b,a)) && info->dwProductVersionLS==static_cast<DWORD>(MAKELONG(d,c)),"PE FileVersion/ProductVersion match independent product authority");
}
struct Client {
    HMODULE mock=nullptr,core=nullptr,endpoint=nullptr;std::vector<unsigned long> devices,channels;
    decltype(&PassThruOpen) open=nullptr;decltype(&PassThruClose) close=nullptr;decltype(&PassThruConnect) connect=nullptr;
    decltype(&PassThruDisconnect) disconnect=nullptr;decltype(&PassThruIoctl) ioctl=nullptr;
    decltype(&PassThruWriteMsgs) write=nullptr;decltype(&PassThruReadVersion) version=nullptr;
    void (__cdecl* topology)(int,int,int)=nullptr;void (__cdecl* set)(int,int)=nullptr;void (__cdecl* fault)(int,int)=nullptr;
    void (__cdecl* ack)(int)=nullptr;void (__cdecl* replayFirstAck)(int)=nullptr;
    unsigned (__cdecl* stats)(int)=nullptr;unsigned (__cdecl* review)(int)=nullptr;
    Client(const std::wstring& folder) {
        mock=LoadLibraryExW((folder+L"BMAPI.dll").c_str(),nullptr,LOAD_WITH_ALTERED_SEARCH_PATH);
        check(mock!=nullptr,"load adjacent explicit test double");
        topology=symbol<decltype(topology)>(mock,"MockTopology");set=symbol<decltype(set)>(mock,"MockSet");
        fault=symbol<decltype(fault)>(mock,"MockFault");stats=symbol<decltype(stats)>(mock,"MockStats");review=symbol<decltype(review)>(mock,"MockReviewStats");
        ack=symbol<decltype(ack)>(mock,"MockAck");replayFirstAck=symbol<decltype(replayFirstAck)>(mock,"MockReplayFirstAck");
        // Refuse a real BMAPI before the provider can be loaded.
        const auto file=folder+(sizeof(void*)==8?L"BMJ2534.dll":L"BMJ25332.dll");
        core=LoadLibraryExW(file.c_str(),nullptr,LOAD_WITH_ALTERED_SEARCH_PATH);check(core!=nullptr,"load matching Release provider");
        endpoint=LoadLibraryExW((folder+L"BMJ2534Endpoint.dll").c_str(),nullptr,LOAD_WITH_ALTERED_SEARCH_PATH);check(endpoint!=nullptr,"load generic endpoint");
        const char* names[]={"PassThruOpen","PassThruClose","PassThruConnect","PassThruDisconnect","PassThruReadMsgs","PassThruWriteMsgs","PassThruStartPeriodicMsg","PassThruStopPeriodicMsg","PassThruStartMsgFilter","PassThruStopMsgFilter","PassThruSetProgrammingVoltage","PassThruReadVersion","PassThruGetLastError","PassThruIoctl"};
        for(WORD i=0;i<_countof(names);++i) {
            const auto entry=GetProcAddress(core,names[i]);
            check(entry && entry==GetProcAddress(core,MAKEINTRESOURCEA(i+1)) &&
                  GetProcAddress(endpoint,names[i]),names[i]);
        }
#define BIND(member,name) member=symbol<decltype(member)>(core,name)
        BIND(open,"PassThruOpen");BIND(close,"PassThruClose");BIND(connect,"PassThruConnect");BIND(disconnect,"PassThruDisconnect");BIND(ioctl,"PassThruIoctl");BIND(write,"PassThruWriteMsgs");BIND(version,"PassThruReadVersion");
#undef BIND
        checkPe(file);checkPe(folder+L"BMJ2534Endpoint.dll");checkPe(folder+L"BMJ2534Config.exe");
    }
    ~Client() {clean();if(endpoint)FreeLibrary(endpoint);if(core)FreeLibrary(core);if(mock)FreeLibrary(mock);}
    void clean() {for(auto ch:channels)disconnect(ch);channels.clear();for(auto dev:devices)close(dev);devices.clear();}
    long opened(unsigned long& id,const char* selector=nullptr) {id=0;const auto result=open(const_cast<char*>(selector),&id);if(!result)devices.push_back(id);return result;}
    unsigned long connected(unsigned long id,unsigned long protocol=CAN) {unsigned long ch=0;check(connect(id,protocol,0,500000,&ch)==0,"connect");channels.push_back(ch);return ch;}
    long config(unsigned long ch,unsigned long parameter,unsigned long value,bool save=true,unsigned long* actual=nullptr) {
        SCONFIG item={parameter,value};SCONFIG_LIST list={1,&item};const auto result=ioctl(ch,save?SET_CONFIG:GET_CONFIG,&list,nullptr);if(actual)*actual=item.Value;return result;
    }
    bool sent(unsigned long ch) {PASSTHRU_MSG m={};m.ProtocolID=CAN;m.DataSize=12;const BYTE payload[]={0,0,4,0x30,0,1,2,3,4,5,6,7};memcpy(m.Data,payload,sizeof(payload));unsigned long n=1;return write(ch,&m,&n,1500)==0 && n==1;}
};
bool wait(const std::function<bool()>& predicate) {const auto start=GetTickCount();do {if(predicate())return true;Sleep(10);}while(static_cast<DWORD>(GetTickCount()-start)<2500);return false;}
// Declare the client-side wire shapes independently of the provider.
#pragma pack(push,1)
struct Timing { uint32_t size,version,nominalRate,dataRate,nominalSample,dataSample; };
using ConfigureTiming=int32_t(WINAPI*)(uint32_t,uint32_t,Timing*);
struct ScanDevice { char name[80]; unsigned long properties[6]; };
struct Resources { unsigned long connector, count; unsigned long* pins; };
struct Support { unsigned long protocol; Resources resources; unsigned long supported; };
struct Message {
    unsigned long protocol, handle, status, flags, timestamp, length, extra;
    unsigned char* data; unsigned long capacity;
};
#pragma pack(pop)
void revision05Cases(Client& c,const std::wstring& folder) {
    using U=unsigned long;
    const auto provider=LoadLibraryExW((folder+(sizeof(void*)==8 ? L"BMJ2534V0500_64.dll" : L"BMJ2534V0500_32.dll")).c_str(),nullptr,LOAD_WITH_ALTERED_SEARCH_PATH);
    check(provider!=nullptr,"load 05.00 beside both 04.04 profiles");
    const char* names[]={"PassThruOpen","PassThruClose","PassThruConnect","PassThruDisconnect","PassThruReadMsgs",
        nullptr,"PassThruStartPeriodicMsg","PassThruStopPeriodicMsg","PassThruStartMsgFilter","PassThruStopMsgFilter",
        "PassThruSetProgrammingVoltage","PassThruReadVersion","PassThruGetLastError","PassThruIoctl","PassThruQueueMsgs",
        "PassThruScanForDevices","PassThruGetNextDevice","PassThruLogicalConnect","PassThruLogicalDisconnect","PassThruSelect"};
    for(WORD i=0;i<20;++i) {
        if(names[i]) check(GetProcAddress(provider,names[i]) && GetProcAddress(provider,names[i])==
                           GetProcAddress(provider,MAKEINTRESOURCEA(i+1)),"05.00 public name matches SAE ordinal");
    }
    const auto scan=symbol<long(WINAPI*)(U*)>(provider,names[15]);
    const auto next=symbol<long(WINAPI*)(ScanDevice*)>(provider,names[16]);
    const auto open=symbol<decltype(&PassThruOpen)>(provider,names[0]);
    const auto close=symbol<decltype(&PassThruClose)>(provider,names[1]);
    const auto connect=symbol<long(WINAPI*)(U,U,U,U,Resources,U*)>(provider,names[2]);
    const auto disconnect=symbol<decltype(&PassThruDisconnect)>(provider,names[3]);
    const auto version=symbol<decltype(&PassThruReadVersion)>(provider,names[11]);
    const auto ioctl=symbol<decltype(&PassThruIoctl)>(provider,names[13]);
    const auto queue=symbol<long(WINAPI*)(U,Message*,U*)>(provider,names[14]);
    const auto read=symbol<long(WINAPI*)(U,Message*,U*,U)>(provider,names[4]);
    const auto timing=symbol<ConfigureTiming>(provider,"J2534ExtConfigureCanTimingV1");
    U n=0,id=0;
    check(open(nullptr,&id)==ERR_NULL_PARAMETER && !id,"05.00 requires a device designation");
    c.topology(2,2,0);
    for(int closeLegacyFirst=0;closeLegacyFirst<2;++closeLegacyFirst) {
        U legacy=0,modern=0;
        check(c.open(const_cast<char*>(identity(0,0).c_str()),&legacy)==0,"open legacy device before modern scan");
        check(scan(&n)==0 && n==4,"05.00 scan shares live 04.04 runtime");
        std::string other;
        for(U i=0;i<n;++i) {
            ScanDevice d{};check(next(&d)==0,"read mixed-version scan");
            const bool otherDevice=std::string(d.name).find("10127")!=std::string::npos;
            check(d.properties[0]==(otherDevice ? 1u : 2u),"scan availability matches physical adapter ownership");
            if(otherDevice) other=std::string("J2534-2:")+d.name;
        }
        check(!other.empty() && open(const_cast<char*>(other.c_str()),&modern)==0,"open second device through 05.00");
        if(closeLegacyFirst) {
            check(c.close(legacy)==0 && scan(&n)==0 && n==4,"05.00 survives legacy close");
            check(close(modern)==0,"last modern close");
        } else {
            check(close(modern)==0,"close modern while legacy active");
            U ch=0;check(c.connect(legacy,CAN,0,500000,&ch)==0 && c.sent(ch),"legacy traffic survives modern close");
            check(c.disconnect(ch)==0 && c.close(legacy)==0,"last legacy close");
        }
    }
    c.topology(1,4,0);
    check(scan(&n)==0 && n==4,"scan four native physical ports");
    std::vector<std::string> selectors;
    for(U i=0;i<n;++i) {
        ScanDevice d{};check(next(&d)==0 && d.properties[0]==1,"scan returns available port");
        check(d.properties[2]==2,"local hardware reports wired discovery media");
        selectors.emplace_back(std::string("J2534-2:")+d.name);
    }
    ScanDevice empty{};check(next(&empty)==ERR_BUFFER_EMPTY,"enumeration ends explicitly");
    std::vector<U> devices,channels;
    U pins[]={6,14,2000000};
    c.topology(1,4,1);
    for(const auto& selector:selectors) {
        U dev=0,ch=0;
        const auto enumerationCount=c.stats(90);
        check(open(const_cast<char*>(selector.c_str()),&dev)==0,"saved name reopens after hardware reorder");
        check(c.stats(90)==enumerationCount+1,"named open validates live hardware without a second scan");
        U duplicate=0;
        check(open(const_cast<char*>(selector.c_str()),&duplicate)==ERR_DEVICE_IN_USE && duplicate==0 &&
              c.stats(90)==enumerationCount+1,"duplicate named open reports busy without rescanning a leased device");
        devices.push_back(dev);
        char fw[80]{},dll[80]{},api[80]{};
        check(version(dev,fw,dll,api)==0 && strcmp(api,"05.00")==0,"native version identifies 05.00");
        SPARAM parameter{0x4c,1,0}; SPARAM_LIST list{1,&parameter};
        check(ioctl(dev,GET_DEVICE_INFO,nullptr,&list)==0 && parameter.Supported==1 &&
              parameter.Value==0x10001,"J1962 FD capability uses the output parameter list");
        parameter={1,0,0};
        check(ioctl(dev,GET_DEVICE_INFO,nullptr,&list)==0 && parameter.Supported==1 && parameter.Value==10126,
              "all named ports report the physical serial printed on the unit");
        parameter={0x4c,0x10000u,0};
        check(ioctl(dev,GET_DEVICE_INFO,nullptr,&list)==0 && parameter.Supported==1 &&
              parameter.Value==0x10000u,"whole-device query reports simultaneous FD channel count");
        U protocol=FD_CAN_PS;parameter={2,0,0};
        check(ioctl(dev,GET_PROTOCOL_INFO,&protocol,&list)==0 && parameter.Supported==1 &&
              parameter.Value==10,"protocol capabilities queried on device before Connect");
        Support support{FD_CAN_PS,{1,2,pins},0}; U usage=0;
        check(ioctl(dev,0x8010,&usage,&support)==0 && support.supported==1,"FD resources are discoverable");
        if(devices.size()==1) {
            U invalidPins[]={6,14,1234567};
            c.fault(1,BM_ERROR_BUSTIMEOUT);
            const auto rejected=connect(dev,FD_CAN_PS,0,500000,{1,3,invalidPins},&ch);
            c.fault(1,0);
            check(rejected==ERR_INVALID_BAUDRATE && ch==0,"invalid FD rate leaves no published channel");
        }
        check(connect(dev,FD_CAN_PS,0,500000,{1,3,pins},&ch)==0,"connect named physical FD port");
        SCONFIG echo{0x31,42}; SCONFIG_LIST config{1,&echo};
        check(ioctl(ch,GET_CONFIG,&config,nullptr)==0 && echo.Value==0,"read 05.00 physical echo setting");
        echo.Parameter=0x17;
        check(ioctl(ch,GET_CONFIG,&config,nullptr)==ERR_NOT_SUPPORTED,"reserved 04.04 sampling field rejected");
        Timing requested{sizeof(Timing),1,500000,2000000,static_cast<uint32_t>(80-devices.size()),75};
        check(timing(ch,3,&requested)==0 && requested.nominalSample==80-devices.size() &&
              requested.dataSample==75,"05.00 sets both sample points per physical port");
        channels.push_back(ch);
    }
    for(U i=0;i<channels.size();++i) {
        Timing actual{sizeof(Timing),1};
        check(timing(channels[i],0,&actual)==0 && actual.nominalSample==79-i && actual.dataSample==75,
              "independent hardware readback after configuring every port");
        if(i==0) {
            SCONFIG rates[]={{DATA_RATE,250000},{FD_CAN_DATA_PHASE_RATE,0}};
            SCONFIG_LIST config{2,rates};
            check(ioctl(channels[i],SET_CONFIG,&config,nullptr)==ERR_INVALID_IOCTL_VALUE,
                  "05.00 rejects a zero data phase rate on the connected FD channel");
            check(ioctl(channels[i],GET_CONFIG,&config,nullptr)==0 &&
                  rates[0].Value==500000 && rates[1].Value==2000000,
                  "rejected rate change preserves both bit rates before the next transmission");
        }
        unsigned char data[]={0,0,5,0x23,1,2,3,4};
        Message m{FD_CAN_PS,i+100u,0,FD_CAN_FORMAT|FD_CAN_BRS,0,sizeof(data),0,data,sizeof(data)};
        n=1;check(queue(channels[i],&m,&n)==0 && n==1,"queue with a nonzero completion handle");
        n=1;check(read(channels[i],&m,&n,2000)==0 && n==1 && m.handle==i+100u && m.status==8 &&
                  m.length==0 && m.extra==0,"read correlated TxDone after transport ACK");
    }
    {
        unsigned char data[]={0,0,5,0x23,1};
        Message pending[2]={{FD_CAN_PS,81,0,0,0,sizeof(data),0,data,sizeof(data)},
                            {FD_CAN_PS,82,0,0,0,sizeof(data),0,data,sizeof(data)}};
        c.set(1,1);
        n=2;check(queue(channels.front(),pending,&n)==0 && n==2 && wait([&]{return c.stats(5)==2;}),
                  "submit both raw frames before either ACK");
        const auto cancel=symbol<long(WINAPI*)(U,U)>(provider,"BMJ2534CancelMessageV1");
        check(cancel(channels.front(),81)==ERR_CHANNEL_IN_USE && cancel(channels.front(),82)==ERR_CHANNEL_IN_USE &&
              c.stats(5)==2,"individual cancellation cannot stop an unrelated pending frame");
        c.fault(28,1);
        check(wait([&]{return !c.stats(6);}),"consume the second ACK and its duplicate");
        check(!cancel(channels.front(),82) && c.stats(5)==1,
              "cancelling a completed handle is a no-op and cannot retract its ACK");
        unsigned char buffers[3][68]{};
        Message received[3]{};
        for(U i=0;i<3;++i) { received[i].data=buffers[i];received[i].capacity=sizeof(buffers[i]); }
        n=1;check(read(channels.front(),received,&n,20)==ERR_BUFFER_EMPTY && !n,
                  "withhold the second completion until the head resolves");
        c.ack(0);c.set(1,0);
        n=3;check(read(channels.front(),received,&n,250)==ERR_TIMEOUT && n==2 &&
                  received[0].handle==81 && received[1].handle==82,"partial blocking read preserves both completions and reports timeout");
        n=3;check(read(channels.front(),received,&n,20)==ERR_BUFFER_EMPTY && n==0,"empty blocking read returns no messages");
        c.set(1,1);n=1;
        check(!queue(channels.front(),pending,&n) && wait([&]{return c.stats(5)==1;}),"hold head for a failed second submission");
        const auto rejected=c.review(7);c.fault(6,BM_ERROR_ILLPARAMVAL);n=1;
        check(!queue(channels.front(),pending+1,&n) && wait([&]{return c.review(7)>rejected;}),"second native submission rejected");
        c.fault(6,0);c.ack(0);c.set(1,0);n=2;
        check(!read(channels.front(),received,&n,500) && n==2 && received[0].handle==81 && received[0].status==8 &&
              received[1].handle==82 && received[1].status==0x200,"deliver head success then the unsubmitted failure exactly once");
        // The middle completion must neither hide the last outstanding write
        // nor let cancellation retract its own result.
        c.set(1,1);n=2;
        check(!queue(channels.front(),pending,&n) && n==2 && wait([&]{return c.stats(5)==2;}),"hold two writes for cancellation");
        c.fault(28,1);
        check(wait([&]{return !c.stats(6);}),"consume duplicate middle ACK");
        Message third=pending[0];third.handle=83;n=1;
        check(!queue(channels.front(),&third,&n) && wait([&]{return c.stats(5)==2;}),"submit after the resolved middle");
        const auto clears=c.stats(4);
        check(cancel(channels.front(),81)==ERR_CHANNEL_IN_USE && !cancel(channels.front(),82) &&
              cancel(channels.front(),83)==ERR_CHANNEL_IN_USE && c.stats(4)==clears && c.stats(5)==2,
              "a completed follower cannot hide a later hardware owner");
        c.ack(0);n=3;
        check(!read(channels.front(),received,&n,500) && n==3 && received[0].handle==81 &&
              received[1].handle==82 && received[2].handle==83 && received[0].status==8 &&
              received[1].status==8 && received[2].status==8,"deliver all three confirmations in order");

        n=2;
        check(!queue(channels.front(),pending,&n) && wait([&]{return c.stats(5)==2;}),"hold ordered prefix");
        const auto failures=c.review(7);c.fault(6,BM_ERROR_ILLPARAMVAL);n=1;
        check(!queue(channels.front(),&third,&n) && wait([&]{return c.review(7)>failures;}),"reject third native write");
        c.fault(6,0);Message fourth=third;fourth.handle=84;n=1;
        check(!queue(channels.front(),&fourth,&n),"queue after the failed follower");
        n=1;
        check(read(channels.front(),received,&n,50)==ERR_BUFFER_EMPTY && !n &&
              c.stats(5)==2 && c.review(7)==failures+1,"failed follower blocks later submissions without retry");
        c.set(1,0);c.ack(0);n=3;
        check(!read(channels.front(),received,&n,500) && n==3 && received[0].handle==81 &&
              received[1].handle==82 && received[2].handle==83 && received[0].status==8 &&
              received[1].status==8 && received[2].status==0x200,"deliver failure only after both prior successes");
        n=1;
        check(!read(channels.front(),received,&n,500) && n==1 && received[0].handle==84 &&
              received[0].status==8,"resume after ordered failure");
    }
    const auto periodic=symbol<long(WINAPI*)(U,Message*,U*,U)>(provider,names[6]);
    const auto stop=symbol<decltype(&PassThruStopPeriodicMsg)>(provider,names[7]);
    unsigned char periodicData[]={0,0,5,0x23,1};
    Message periodicMsg{FD_CAN_PS,77,0,0,0,sizeof(periodicData),0,periodicData,sizeof(periodicData)};
    U periodicId=0;
    check(periodic(channels.front(),&periodicMsg,&periodicId,200)==0,"start periodic with a completion handle");
    for(int i=0;i<2;++i) {
        n=1; check(read(channels.front(),&periodicMsg,&n,1000)==0 && n==1 && periodicMsg.handle==77 &&
                   periodicMsg.status==8,"periodic TxDone is correlated with hardware ACK");
    }
    check(stop(channels.front(),periodicId)==0,"stop named periodic message");
    const auto filter=symbol<long(WINAPI*)(U,U,Message*,Message*,U*)>(provider,names[8]);
    const auto inject=symbol<void(__cdecl*)(int,uint32_t,unsigned,const unsigned char*,unsigned)>(c.mock,"MockInject");
    unsigned char idBytes[]={0,0,6,0x31}, maskBytes[]={0xff,0xff,0xff,0xff};
    Message pattern{FD_CAN_PS,0,0,0,0,4,0,idBytes,4},mask=pattern;
    mask.data=maskBytes;
    U receiveFilter=0;
    check(filter(channels.front(),PASS_FILTER,&mask,&pattern,&receiveFilter)==0,"install one RX filter across both cancellations");
    for(U initial : {0u,511u}) {
        unsigned char data[]={0,0,5,0x23,1};
        Message tx{FD_CAN_PS,1,0,0,0,sizeof(data),0,data,sizeof(data)};
        const auto send=[&](U handle){tx.handle=handle;U count=1;return queue(channels.front(),&tx,&count);};
        const auto before=c.stats(2);
        for(U i=1;i<=initial;++i) check(!send(i),"reserve one result per accepted frame");
        check(wait([&]{return c.stats(2)==before+initial;}),"drain native writes before status stall");
        c.fault(29,36);
        check(wait([&]{return c.review(6)==1;}),"enter the status query with the channel locked");
        for(unsigned char i=0;i<36;++i) inject(0,0x631,0,&i,1);
        const auto start=GetTickCount64();
        const U accepted=initial ? 512 : 36;
        for(U i=initial+1;i<=accepted;++i) check(!send(i),"queue after the status stall");
        if(initial) {
            check(send(513)==ERR_BUFFER_FULL,"unread results block the 513th receipt");
            check(!send(0),"an untracked frame still has transmit capacity");
        }
        U done=0,rx=0;
        while(done<accepted || rx<36) {
            unsigned char payload[68]={};Message event{};event.data=payload;event.capacity=sizeof(payload);
            U count=1;
            check(!read(channels.front(),&event,&count,500) && count==1,"drain after status stall");
            if(event.handle) check(event.status==8 && event.handle==++done,"each completion arrives once in order");
            else check(!event.status && event.length==5 && payload[4]==rx++,"each peer frame survives the stall");
        }
        printf("status stall initial=%lu completed=%lu received=%lu elapsed=%llu ms\n",initial,done,rx,GetTickCount64()-start);
    }
    c.set(1,1);
    for(unsigned i=0;i<=256;++i) {
        unsigned char payload[]={0,0,5,0x23,1};
        Message raw{FD_CAN_PS,0,0,0,0,sizeof(payload),0,payload,sizeof(payload)};
        Message pair[]={raw,raw};
        n=2;
        check(!queue(channels.front(),pair,&n) && n==2 && wait([&]{return c.stats(5)==2;}),
              "a stopped and drained 05.00 port retains both slots across tag wrap");
        check(!ioctl(channels.front(),CLEAR_TX_BUFFER,nullptr,nullptr),"clear both outstanding 05.00 frames");
    }
    c.set(1,0);
    unsigned char boundary[65]={};
    for(unsigned i=0;i<sizeof(boundary);++i) boundary[i]=static_cast<unsigned char>(i+1);
    for(unsigned size : {0u,8u,64u}) {
        if(size==64) inject(0,0x631,FD_CAN_FORMAT,boundary,65);
        inject(0,0x631,FD_CAN_FORMAT,boundary,size);
        unsigned char payload[68]={};
        Message rx{}; rx.data=payload; rx.capacity=sizeof(payload);
        U received=1;
        check(read(channels.front(),&rx,&received,500)==0 && received==1 && rx.length==4+size &&
              memcmp(payload,idBytes,4)==0 && memcmp(payload+4,boundary,size)==0,
              "receive valid FD payloads in order without an oversized frame");
    }
    unsigned char nextNumber=1;
    const auto receiveNumberedFrames=[&]() {
        const auto first=nextNumber;
        for(unsigned i=0;i<3;++i) {
            inject(0,0x631,0,&nextNumber,1);
            ++nextNumber;
        }
        for(unsigned i=0;i<3;++i) {
            unsigned char payload[5]={};
            Message rx{}; rx.data=payload; rx.capacity=sizeof(payload);
            U count=1;
            check(read(channels.front(),&rx,&count,500)==0 && count==1 && rx.status==0 &&
                  rx.length==sizeof(payload) && memcmp(payload,idBytes,4)==0 && payload[4]==first+i,
                  "read the next peer payload number on the original channel and filter");
        }
    };
    receiveNumberedFrames();
    c.set(1,1);
    unsigned char data[]={0,0,5,0x23,1,2,3,4};
    Message m{FD_CAN_PS,888,0,FD_CAN_FORMAT|FD_CAN_BRS,0,sizeof(data),0,data,sizeof(data)};
    {
        Message batch[17];
        for(U i=0;i<17;++i) { batch[i]=m;batch[i].handle=9000+i; }
        n=17;
        check(queue(channels.front(),batch,&n)==0 && n==17 && wait([&]{return c.stats(5)==16;}),
              "hold a full hardware window and one queued request");
        const auto clears=c.stats(4);
        c.fault(30,1); // First poll empty, then the controller publishes the submitted ACKs.
        check(!ioctl(channels.front(),CLEAR_TX_BUFFER,nullptr,nullptr) && c.stats(4)==clears,
              "drain confirmed transmissions without revoking their ACKs");
        for(U i=0;i<17;++i) {
            Message result=m;n=1;
            check(!read(channels.front(),&result,&n,500) && n==1 && result.handle==9000+i &&
                  result.status==(i<16?8u:0x200u),"only the unsent request is cancelled");
        }
    }
    n=1;check(queue(channels.front(),&m,&n)==0 && n==1,"queue held frame");
    check(wait([&]{return c.stats(5)>0;}),"mock holds physical ACK");
    c.fault(9,1); // The controller mailbox can outlive a successful queue clear.
    check(ioctl(channels.front(),CLEAR_TX_BUFFER,nullptr,nullptr)==0 && c.stats(5)==0,"cancel a pending physical transmission");
    n=1;check(read(channels.front(),&m,&n,1000)==0 && n==1 && m.handle==888 &&
              m.status==0x200 && m.length==0,"read correlated TxFailed after cancellation");
    receiveNumberedFrames();
    c.set(1,0);
    const auto affected=channels.front();
    c.set(1,1);
    m.handle=887; m.length=sizeof(data);
    n=1;check(queue(affected,&m,&n)==0 && wait([&]{return c.stats(5)==1;}),"hold a frame until the clear control transfer");
    c.fault(10,1); c.fault(12,600);
    check(ioctl(affected,CLEAR_TX_BUFFER,nullptr,nullptr)==0,"clear after the peer acknowledged the frame");
    n=1;check(read(affected,&m,&n,1000)==0 && n==1 && m.handle==887 && m.status==8,
              "the final hardware ACK behind 600 received records retains its successful completion");
    // Let the synchronous caller observe bus-off before the worker's next poll.
    m.handle=891; m.length=sizeof(data);
    n=1;check(queue(affected,&m,&n)==0 && wait([&]{return c.stats(5)==1;}),"hold the submitted frame before BUS_ON");
    c.fault(6,BM_ERROR_QXMTFULL); // Keep 892 unsubmitted even with a second slot available.
    m.handle=892;
    n=1;check(queue(affected,&m,&n)==0 && n==1,"queue the next request behind the interrupted frame");
    c.fault(2,BM_ERROR_CONFIG); c.fault(11,1);
    check(ioctl(affected,0x0f,nullptr,nullptr)==0x21 && c.review(4)==BM_CAN_OFF_MODE,
          "synchronous discovery of bus-off parks the failed recovery");
    n=1;check(read(affected,&m,&n,500)==0 && m.status==0x20,"the early BUS_ON publishes link-down");
    n=1;check(read(affected,&m,&n,500)==0 && m.handle==891 && m.status==0x200,"only the interrupted request fails");
    const auto heldWrites=c.stats(2);
    n=1;check(read(affected,&m,&n,200)==ERR_BUFFER_EMPTY && c.stats(2)==heldWrites,"unsent work stays queued while recovery is pending");
    c.set(1,0); c.fault(2,0);
    c.fault(6,0);
    check(ioctl(affected,0x0f,nullptr,nullptr)==0,"retry recovers the same port");
    n=1;check(read(affected,&m,&n,500)==0 && m.handle==892 && m.status==8,"preserved work completes after the retry");
    c.set(1,1);
    m.handle=893; m.length=sizeof(data);
    n=1;check(queue(affected,&m,&n)==0 && wait([&]{return c.stats(5)==1;}),"hold a frame while the worker has not observed bus-off");
    c.fault(11,1);
    check(ioctl(affected,CLEAR_TX_BUFFER,nullptr,nullptr)==0 && c.review(4)==BM_CAN_OFF_MODE,
          "a TX clear that first detects bus-off leaves the controller offline");
    n=1;check(read(affected,&m,&n,500)==0 && m.status==0x20,"the clearing caller publishes link-down");
    n=1;check(read(affected,&m,&n,500)==0 && m.handle==893 && m.status==0x200,"clearing the held frame reports its failure exactly once");
    check(ioctl(affected,0x0f,nullptr,nullptr)==0,"BUS_ON explicitly restores the cleared port");
    receiveNumberedFrames();
    m.handle=889; m.length=sizeof(data);
    c.set(1,1); c.fault(8,1);
    n=1;check(queue(affected,&m,&n)==0 && n==1,"submit the frame before the peer stops acknowledging");
    n=1;check(read(affected,&m,&n,2000)==0 && n==1 && m.handle==889 && m.status==0x200 &&
              c.stats(5)==0,"transmit-passive timeout retires the controller mailbox before TX_FAILED");
    receiveNumberedFrames();
    c.fault(8,0); c.set(1,0);
    m.handle=890; m.length=sizeof(data);
    n=1;check(queue(affected,&m,&n)==0 && n==1,"queue new traffic after the passive timeout");
    n=1;check(read(affected,&m,&n,1000)==0 && n==1 && m.handle==890 && m.status==8,
              "the new frame completes on the original channel");
    auto attempts=c.review(1);
    check(ioctl(affected,0x0f,&n,nullptr)==0x1c && ioctl(affected,0x0f,nullptr,&n)==0x1c,
          "BUS_ON requires null input and output");
    check((c.review(4)&BM_CAN_DISABLE_AUTO_BUSOFF_RECOVERY)!=0,"05.00 disables controller automatic bus-off recovery");
    check(ioctl(affected,0x0f,nullptr,nullptr)==0 && c.review(1)==attempts,"BUS_ON on a healthy port has no effect");
    c.fault(16,1);c.fault(2,BM_ERROR_BUSTIMEOUT);c.fault(3,1);
    n=1;check(read(affected,&m,&n,1000)==0 && m.status==0x20,"observe link-down before a failed legacy reset");
    c.set(3,1);
    check(ioctl(affected,0x0f,nullptr,nullptr)==0x21 && c.review(4)==BM_CAN_INTERNAL_LOOPBACK_MODE,
        "failed reset and failed stop leave link-down latched");
    c.fault(3,0);c.fault(2,0);c.fault(16,0);
    check(ioctl(affected,0x0f,nullptr,nullptr)==0x21 && c.review(4)==BM_CAN_OFF_MODE,
        "BUS_ON rejects loopback despite a cleared TXBO");
    check(ioctl(affected,0x0f,nullptr,nullptr)==0,"explicit BUS_ON verifies the restarted physical port");
    attempts=c.review(1);
    c.set(1,1);
    m.protocol=FD_CAN_PS; m.flags=0; m.handle=899; m.length=m.capacity=sizeof(data); m.extra=0;
    n=1;check(queue(affected,&m,&n)==0 && n==1 && wait([&]{return c.stats(5)==1;}),
              "an in-flight transmission is waiting for ACK before bus-off");
    const auto clears=c.stats(4);
    c.fault(3,1);
    n=1;check(read(affected,&m,&n,1500)==0 && n==1 && m.status==0x200 && m.handle==899 &&
              c.stats(4)==clears+1 && c.stats(5)==0 && c.review(4)==BM_CAN_OFF_MODE,
              "bus-off discards the mailbox and holds the affected port offline until BUS_ON");
    c.set(1,0);
    n=1;check(read(affected,&m,&n,1500)==0 && n==1 && m.status==0x20 && m.length==4 &&
              m.data[0]==0 && m.data[1]==0 && m.data[2]==0 && m.data[3]==1,"05.00 delivers LINK_DOWN on the affected port");
    SCONFIG setting{DATA_RATE,500000}; SCONFIG_LIST settings{1,&setting};
    check(ioctl(affected,SET_CONFIG,&settings,nullptr)==ERR_CHANNEL_IN_USE && c.review(4)==BM_CAN_OFF_MODE,
          "a timing write cannot reactivate a port held offline for BUS_ON");
    const auto writes=c.stats(2);
    m.protocol=FD_CAN_PS;m.flags=0;m.handle=901;m.length=m.capacity=sizeof(data);m.extra=0;m.data[3]=0x23;
    n=1;check(queue(affected,&m,&n)==0 && n==1,"05.00 accepts queued messages while bus-off");
    check(ioctl(channels[1],0x0f,nullptr,nullptr)==0 && c.review(1)==attempts,"other port stays bus-on");
    n=1;check(read(affected,&m,&n,350)==ERR_BUFFER_EMPTY && n==0 && c.stats(2)==writes &&
              c.review(1)==attempts,"no automatic recovery, repeated indication or physical write while bus-off");
    periodicMsg.length=sizeof(periodicData);periodicMsg.handle=902;
    check(periodic(affected,&periodicMsg,&periodicId,200)==0,"schedule a periodic message while bus-off");
    c.set(3,1);
    check(ioctl(affected,0x0f,nullptr,nullptr)==0x21 && c.review(4)==BM_CAN_OFF_MODE &&
          c.review(1)==attempts,"a failed port restart leaves the mailbox stopped for the next BUS_ON");
    c.fault(4,1);
    check(ioctl(affected,0x0f,nullptr,nullptr)==0x21 && c.review(1)==attempts+1 && c.review(4)==BM_CAN_OFF_MODE,
          "failed recovery restores the offline mode before BUS_ON returns");
    c.fault(4,0);
    check(ioctl(affected,0x0f,nullptr,nullptr)==0 && c.review(1)==attempts+2,"repeat BUS_ON restores the same channel");
    n=1;check(read(affected,&m,&n,1000)==0 && n==1 && m.handle==901 && m.status==8,
              "queued traffic completes after recovery without reconnect");
    n=1;check(read(affected,&m,&n,1000)==0 && n==1 && m.handle==902 && m.status==8 &&
              stop(affected,periodicId)==0,"periodic transmission resumes on its existing ID");
    c.set(1,1);
    m.protocol=FD_CAN_PS; m.flags=0; m.handle=903; m.length=m.capacity=sizeof(data); m.extra=0;
    n=1;check(queue(affected,&m,&n)==0 && n==1 && wait([&]{return c.stats(5)==1;}),
              "hold an outstanding transmission for a failed native cancellation");
    c.fault(1,BM_ERROR_QXMTFULL);
    c.fault(3,1);
    n=1;check(read(affected,&m,&n,1500)==0 && m.status==0x20,"link-down is reported even if cancellation fails");
    n=1;check(read(affected,&m,&n,1200)==ERR_BUFFER_EMPTY && n==0 && c.stats(5)==1 &&
              ioctl(affected,0x0f,nullptr,nullptr)==0x21,
              "failed cancellation retains the native request and prevents premature recovery");
    c.fault(1,0);
    check(ioctl(affected,0x0f,nullptr,nullptr)==0 && c.stats(5)==0,"recovery retries native cancellation");
    n=1;check(read(affected,&m,&n,500)==0 && n==1 && m.status==0x200 && m.handle==903,
              "the cancelled request receives one failure on its own channel");
    // A runtime can reject directional clear even on current firmware.
    m.handle=904; m.length=sizeof(data); c.fault(1,BM_ERROR_ILLOPERATION);
    n=1;check(queue(affected,&m,&n)==0 && wait([&]{return c.stats(5)==1;}),"submit a frame before a full port clear");
    const auto fullClears=c.review(2);
    check(ioctl(affected,CLEAR_TX_BUFFER,nullptr,nullptr)==0 && c.review(2)==fullClears+1 &&
          c.stats(5)==0,"a stopped current port can retire its pending TX with full clear");
    n=1;check(read(affected,&m,&n,500)==0 && m.handle==904 && m.status==0x200,"full clear retires only the affected submission");

    check(disconnect(affected)==0 && close(devices.front())==0,"release the current-firmware fixture");
    c.fault(15,1); c.fault(13,1);
    check(open(const_cast<char*>(selectors.front().c_str()),&devices.front())==0 &&
          connect(devices.front(),FD_CAN_PS,0,500000,{1,3,pins},&channels.front())==0,"open a pre-2.4.12 port");
    const U legacy=channels.front();
    const auto priorFailedReads=c.review(5);
    c.fault(5,BM_ERROR_ILLOPERATION);
    check(wait([&]{return c.review(5)>priorFailedReads;}) && ioctl(legacy,0x0f,nullptr,nullptr)==0x21,
          "a failed controller status query is visible on the live channel");
    c.fault(5,0);
    check(ioctl(legacy,0x0f,nullptr,nullptr)==0,"a later request can read the controller on the same handle");
    m.handle=905; m.length=sizeof(data);
    n=1;check(queue(legacy,&m,&n)==0 && wait([&]{return c.stats(5)==1;}),"submit the legacy port frame before bus-off");
    const auto recoveries=c.review(1);
    c.fault(3,1);
    n=1;check(read(legacy,&m,&n,1500)==0 && m.status==0x20,"the legacy port reports LINK_DOWN");
    n=1;check(read(legacy,&m,&n,200)==ERR_BUFFER_EMPTY && !n && c.stats(5)==1 &&
              c.review(1)==recoveries && c.review(4)==BM_CAN_OFF_MODE,"LINK_DOWN alone cannot initiate native recovery");
    c.fault(2,BM_ERROR_BUSTIMEOUT);c.fault(16,1);c.set(3,1);
    check(ioctl(legacy,0x0f,nullptr,nullptr)==0x21 && c.review(4)==BM_CAN_INTERNAL_LOOPBACK_MODE && c.stats(5)==1,
          "failed legacy retirement and stop expose an untrusted loopback mailbox");
    c.ack(0);
    n=1;check(read(legacy,&m,&n,200)==ERR_BUFFER_EMPTY && !n,
        "05.00 never publishes a loopback confirmation for the pre-fault handle");
    c.fault(16,0);
    c.set(1,0); m.handle=906; m.length=sizeof(data);
    n=1;check(queue(channels[1],&m,&n)==0 && n==1,"the sibling accepts traffic while the legacy port is stopped");
    n=1;check(read(channels[1],&m,&n,500)==0 && m.status==8 && m.handle==906,"the sibling receives its own TX completion");
    c.fault(2,0);
    check(ioctl(legacy,0x0f,nullptr,nullptr)==0 && c.stats(5)==0 && c.review(1)==recoveries+2,
          "BUS_ON retires the old frame on the same handle with one successful native recovery");
    n=1;check(read(legacy,&m,&n,500)==0 && m.handle==905 && m.status==0x200,"the retired old frame is reported failed once");
    m.handle=907; m.length=sizeof(data);
    n=1;check(queue(legacy,&m,&n)==0 && n==1,"submit a fresh frame on the original channel");
    n=1;check(read(legacy,&m,&n,500)==0 && m.status==8 && m.handle==907,"only the fresh transmission completes successfully");
    c.set(1,1);
    m.handle=908; m.length=sizeof(data);
    n=1;check(queue(legacy,&m,&n)==0 && wait([&]{return c.stats(5)==1;}),"hold an unconfirmed frame during disconnect");
    c.fault(2,BM_ERROR_CONFIG);
    check(disconnect(legacy)!=0 && c.stats(5)==1 && c.review(4)==BM_CAN_OFF_MODE,"failed disconnect preserves a retryable stopped channel");
    c.fault(2,0);
    check(disconnect(legacy)==0 && c.stats(5)==0 &&
          connect(devices.front(),FD_CAN_PS,0,500000,{1,3,pins},&channels.front())==0,
          "disconnect retires the frame before reconnecting on the original device");
    c.set(1,1); c.fault(14,1);
    m.length=sizeof(data); m.handle=908;
    n=1;check(queue(channels.front(),&m,&n)==0 && wait([&]{return c.stats(5)==1;}),"submit a frame whose ACK arrives during disconnect");
    check(disconnect(channels.front())==0 && c.stats(5)==0 &&
          connect(devices.front(),FD_CAN_PS,0,500000,{1,3,pins},&channels.front())==0,
          "a final hardware ACK permits legacy reconnect on the original handle");
    c.fault(14,1);
    m.length=sizeof(data); m.handle=909;
    n=1;check(queue(channels.front(),&m,&n)==0 && wait([&]{return c.stats(5)==1;}),"hold the final ACK until explicit TX clear stops the port");
    check(ioctl(channels.front(),CLEAR_TX_BUFFER,nullptr,nullptr)==0,"explicit clear recognizes a final ACK despite unsupported directional purge");
    n=1;check(read(channels.front(),&m,&n,500)==0 && m.status==8 && m.handle==909,
              "the acknowledged legacy frame completes once and the port stays usable");
    c.set(1,0); c.fault(13,1); c.fault(3,1);
    n=1;check(read(channels.front(),&m,&n,1000)==0 && m.status==0x20,"observe bus-off without an in-flight legacy frame");
    check(ioctl(channels.front(),0x0f,nullptr,nullptr)==0,"restore the port through legacy loopback recovery");
    // Exercise every 8-bit hardware sequence after recovery, including the
    // synchronous recovery writer's sequence. Each completion must reach Read.
    for(U batch=0;batch<16;++batch) {
        Message frames[16]{};
        for(U i=0;i<16;++i)
            frames[i]={FD_CAN_PS,1000+16*batch+i,0,0,0,sizeof(data),0,data,sizeof(data)};
        n=16;check(queue(channels.front(),frames,&n)==0 && n==16,"queue a batch after legacy recovery");
        n=16;check(read(channels.front(),frames,&n,1500)==0 && n==16,"all recovered frames return hardware completions");
        for(U i=0;i<16;++i) check(frames[i].status==8 && frames[i].handle==1000+16*batch+i,
                                  "recovered ACK is correlated with its original handle");
    }
    c.fault(13,0); c.fault(15,0); c.fault(1,0); c.fault(9,0);
    for(auto ch:channels)check(disconnect(ch)==0,"disconnect named port");
    for(auto dev:devices)check(close(dev)==0,"close named device");
    c.topology(1,1,0);c.fault(7,1);
    U classicDev=0,classicChannel=0;ScanDevice classicInfo{};
    check(scan(&n)==0 && n==1 && next(&classicInfo)==0,"discover a Classic-only 05.00 device");
    const auto classicSelector=std::string("J2534-2:")+classicInfo.name;
    check(open(const_cast<char*>(classicSelector.c_str()),&classicDev)==0 &&
        connect(classicDev,CAN,0,500000,{1,2,pins},&classicChannel)==0,
        "connect 05.00 physical Classic CAN");
    c.fault(3,1);
    n=1;check(read(classicChannel,&m,&n,1000)==0 && m.status==0x20,"Classic-only device reports LINK_DOWN");
    c.fault(3,0);
    check(ioctl(classicChannel,0x0f,nullptr,nullptr)==STATUS_NOERROR &&
        c.review(4)==(BM_CAN_CLASSIC_MODE|BM_CAN_DISABLE_AUTO_BUSOFF_RECOVERY),
        "BUS_ON accepts the physical Classic mode with the manual-recovery flag");
    check(disconnect(classicChannel)==0 && close(classicDev)==0,"release Classic-only 05.00 device");
    c.fault(7,0);
    // Legacy X1: the worker can stop the port before Disconnect. In that case
    // reset the clock on mode changes as well as replacement of the handle.
    for(int scenario : {0,1,2,3,4}) {
        const bool workerFirst=scenario==1;
        c.fault(26,workerFirst);
        c.fault(23,1); c.fault(15,1); c.fault(1,BM_ERROR_ILLOPERATION);
        check(open(const_cast<char*>(classicSelector.c_str()),&classicDev)==0 &&
              connect(classicDev,CAN,0,500000,{1,2,pins},&channels.front())==0,"connect legacy X1 before disconnect");
        const U x1=channels.front();
        mask.protocol=pattern.protocol=CAN;
        check(filter(x1,PASS_FILTER,&mask,&pattern,&receiveFilter)==0,"keep the original X1 receive filter");
        const auto timedFrame=[&](int tick,unsigned char marker) {
            c.fault(22,tick);
            inject(0,0x631,0,&marker,1);
            unsigned char bytes[5]={};
            Message frame{}; frame.data=bytes; frame.capacity=sizeof(bytes);
            U count=1;
            check(read(x1,&frame,&count,500)==0 && count==1 && !frame.status &&
                  frame.length==sizeof(bytes) && !memcmp(bytes,idBytes,4) && bytes[4]==marker,
                  "read marked X1 frame through the original filter");
            return frame.timestamp;
        };
        const auto before=timedFrame(20091422,0xa1);
        if(scenario>=2) {
            // No submission and no LINK_DOWN. Only the full clear in configuration mode fails.
            const bool resetClock=scenario>=3;
            check(c.stats(5)==0,"idle X1 has no pending transmission");
            c.fault(22,20191422);
            c.fault(27,resetClock ? 2 : 1);
            const auto closeResult=disconnect(x1);
            const auto modeOnError=c.review(4);
            const auto idleWrites=c.stats(2);
            if(scenario==4) {
                unsigned char bytes[]={0,0,6,0x31,0xae};
                Message queued{CAN,99,0,0,0,sizeof(bytes),0,bytes,sizeof(bytes)};
                n=1;check(queue(x1,&queued,&n)==0 && n==1,"queue after idle disconnect timeout");
                c.fault(24,2);
                check(ioctl(x1,0x0f,nullptr,nullptr)==0x21 && c.review(4)==BM_CAN_CONFIGURATION_MODE,
                      "a failed activation clock read parks the idle X1 again");
                n=1;check(read(x1,&m,&n,50)==ERR_BUFFER_EMPTY && !n && c.stats(2)==idleWrites,
                          "no write escapes before a successful BUS_ON retry");
            }
            const auto recovery=ioctl(x1,0x0f,nullptr,nullptr);
            if(scenario==4) {
                n=1;check(read(x1,&m,&n,500)==0 && m.status==8 && m.handle==99 && c.stats(2)==idleWrites+1,
                          "the BUS_ON retry releases the queued X1 request once");
            }
            c.fault(27,0);
            const auto nextRx=timedFrame(20291422,0xb2);
            const auto laterRx=timedFrame(20293172,0xb3);
            printf("EDGE reset=%d before=%lu disconnect=%ld stoppedMode=%lu busOn=%ld after=%lu later=%lu\n",
                int(resetClock),before,closeResult,modeOnError,recovery,nextRx,laterRx);
            fflush(stdout);
            check(closeResult==ERR_TIMEOUT && modeOnError==BM_CAN_CONFIGURATION_MODE && recovery==0 &&
                  laterRx-nextRx==1750,"idle disconnect timeout kept channel and filter");
            if(resetClock) c.fault(24,2); // Both timestamp reads are busy on the final idle close.
            check(disconnect(x1)==0 && close(classicDev)==0,"close original idle channel");
            c.fault(24,0);
            c.fault(1,0); c.fault(15,0); c.fault(23,0); c.fault(22,0);
            check(before==20091422 && nextRx>=before+200000,"idle X1 time continues after a failed disconnect and BUS_ON");
            continue;
        }
        unsigned char tag[]={0,0,6,0x32,0x41};
        Message interrupted{CAN,910,0,0,0,sizeof(tag),0,tag,sizeof(tag)};
        c.set(1,1); n=1;
        check(queue(x1,&interrupted,&n)==0 && wait([&]{return c.stats(5)==1;}),"X1 submitted before disconnect");
        const auto submissions=c.stats(2);
        c.fault(2,BM_ERROR_BUSTIMEOUT);
        c.fault(22,21091422); // one second on the old hardware clock before the first stop
        const auto start=std::chrono::steady_clock::now();
        const auto pendingDisconnect=[&] {
            check(disconnect(x1)==ERR_TIMEOUT && c.stats(5)==1,"first disconnect reports legacy retirement timeout");
        };
        if(!workerFirst) pendingDisconnect();
        c.fault(3,1);
        n=1;check(read(x1,&m,&n,1000)==0 && m.status==0x20,"observe X1 LINK_DOWN");
        const auto down=m.timestamp;
        if(workerFirst) pendingDisconnect();
        c.fault(3,0); c.set(1,0);
        c.fault(25,60);       // opening takes time and resets the port clock
        check(ioctl(x1,0x0f,nullptr,nullptr)==0 && !c.stats(5),"BUS_ON clears a persistently timed out X1 submission");
        const auto recoveryUs=static_cast<U>(std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now()-start).count());
        n=1;check(read(x1,&m,&n,500)==0 && m.status==0x200 && m.handle==910,"fail the interrupted handle exactly once");
        const auto failed=m.timestamp;
        const auto after=timedFrame(21383530,0xa2);
        const auto later=timedFrame(21385280,0xa3);
        printf("X1 before=%lu after=%lu next=%lu recovery=%lu us\n",before,after,later,recoveryUs);
        check(before==20091422 && after-before>=1292108+45000 &&
              after-before<=1292108+recoveryUs+1000,
              "X1 time includes the old clock advance, native reopen and new clock advance");
        check(before+1000000<=down && down<=failed && failed<=after,"LINK_DOWN and TX_FAILED stay on the X1 channel clock");
        check(later-after==1750,"X1 timestamps preserve the hardware interval after BUS_ON");
        c.fault(25,0);
        c.ack(0);
        receiveNumberedFrames();
        tag[4]=0x42; interrupted.handle=911; n=1;
        check(queue(x1,&interrupted,&n)==0,"send fresh X1 data on the original channel");
        n=1;check(read(x1,&m,&n,500)==0 && m.status==8 && m.handle==911 && m.timestamp==later && c.stats(2)==submissions+1,
                  "only the new X1 message is submitted and acknowledged after BUS_ON");

        // Exercise the two cases that do not require another native reopen.
        // The final ACK can race OFF, or a direct recovery can reset the clock.
        c.fault(22,21585280);
        if(workerFirst) {
            c.set(1,1); c.fault(14,1); interrupted.handle=912; n=1;
            check(queue(x1,&interrupted,&n)==0 && wait([&]{return c.stats(5)==1;}),"hold X1 until its last OFF ACK");
        } else c.fault(21,1);
        c.fault(3,1);
        if(workerFirst) {
            n=1;check(read(x1,&m,&n,500)==0 && m.status==8 && m.handle==912 && m.timestamp>=later+200000,
                      "the final X1 ACK during OFF stays on the channel clock");
        }
        n=1;check(read(x1,&m,&n,500)==0 && m.status==0x20 && m.timestamp>=later+200000,"X1 reports the next LINK_DOWN");
        const auto lastDown=m.timestamp;
        check(ioctl(x1,0x0f,nullptr,nullptr)==0x21,"direct X1 recovery times out without a pending submission");
        c.fault(21,0); c.fault(2,0); c.fault(3,0); c.set(1,0);
        check(ioctl(x1,0x0f,nullptr,nullptr)==0 && timedFrame(21785280,0xa4)>=lastDown+200000,
              "BUS_ON retry retains X1 time after recovery itself resets the clock");
        check(disconnect(x1)==0 && close(classicDev)==0,"release the original X1 handles");
        c.fault(1,0); c.fault(15,0); c.fault(23,0); c.fault(22,0);
    }
    c.fault(26,0);

    check(c.stats(0)==0,"zero hardware handles after 05.00 teardown");
    FreeLibrary(provider);
}
void busOffIsolation(Client& c) {
    c.topology(1,2,0);
    unsigned long device=0,sibling=0;
    check(c.opened(device,identity().c_str())==0 && c.opened(sibling,identity(0,1).c_str())==0,"open independent ports of the same device");
    const auto channel=c.connected(device),healthy=c.connected(sibling);
    PASSTHRU_MSG oldFrame={};oldFrame.ProtocolID=CAN;oldFrame.DataSize=5;oldFrame.Data[3]=0x30;oldFrame.Data[4]=0xA1;
    c.set(1,1);
    unsigned long count=1;
    check(c.write(channel,&oldFrame,&count,0)==0 && count==1,"queue distinct old frame without claiming completion");
    check(wait([&]{return c.stats(5)==1;}),"old frame is pending in the native queue");
    const auto attempts=c.review(1),writes=c.stats(2);
    c.fault(4,1);c.fault(3,1);
    check(wait([&]{return c.review(1)==attempts+1;}),"recover the selected port with an in-flight frame");
    PASSTHRU_MSG newFrame=oldFrame;newFrame.Data[4]=0xB2;
    count=1;
    check(c.write(channel,&newFrame,&count,800)==ERR_TIMEOUT && count==0 && c.stats(2)==writes && c.stats(5)==0,
        "persistent fault cancels old and verification-period work without a native send");
    c.set(1,0);
    check(c.sent(healthy),"sibling port still has confirmed transmission during persistent fault");
    check(c.review(1)==attempts+1,"healthy sibling sends without its own recovery");
    c.fault(3,0);c.fault(4,0);
    check(wait([&]{unsigned long n=1;return c.write(channel,&newFrame,&n,0)==0 && n==1;}),"status clear admits a new request on the original port");
    check(wait([&]{return c.stats(2)==writes+2;}),"only the healthy sibling request and the new marker reach BMAPI");

    c.set(1,1);
    newFrame.Data[4]=0xC3;
    std::atomic<bool> completed{false};
    long result=ERR_FAILED;count=1;
    std::thread writer([&]{result=c.write(channel,&newFrame,&count,1500);completed=true;});
    const bool newPending=wait([&]{return c.stats(5)==1 || completed.load();}) && !completed;
    c.replayFirstAck(0);
    const bool staleAckRead=wait([&]{return c.stats(6)==0;});
    const bool staleAckIgnored=WaitForSingleObject(writer.native_handle(),100)==WAIT_TIMEOUT;
    c.ack(0);writer.join();
    c.set(1,0);
    check(newPending && staleAckRead && staleAckIgnored && result==STATUS_NOERROR && count==1,
        "old confirmation cannot complete the distinct new frame before its own ACK");
    check(c.stats(2)==writes+3,"recovery never resubmits the cancelled old frames");
    c.clean();
}
void failedRecoveryKeepsSubmission(Client& c,unsigned long protocol,bool lateBusOff=false) {
    unsigned long device=0;
    check(c.opened(device,identity().c_str())==0,"open failed-reset fixture");
    const auto channel=c.connected(device,protocol);
    PASSTHRU_MSG frame={};frame.ProtocolID=protocol;frame.DataSize=5;frame.Data[3]=0x30;frame.Data[4]=0xD1;
    c.set(1,1);
    unsigned long count=1;
    long result=ERR_FAILED;
    std::thread writer([&]{result=c.write(channel,&frame,&count,3000);});
    const auto attempts=c.review(1);
    const bool submitted=wait([&]{return c.stats(5)==1;});
    // A controller may first report TXBO after the raw transmit watchdog is already due.
    if(lateBusOff) Sleep(1250);
    c.fault(2,BM_ERROR_BUSTIMEOUT);c.fault(3,1);
    const bool failedReset=wait([&]{return c.review(1)==attempts+1;});
    // Raw CAN also has a one-second transmit-fault timeout. A failed recovery still owns its submission.
    const DWORD ackDelay=protocol==CAN && !lateBusOff ? 1250 : 100;
    const bool pendingOwned=WaitForSingleObject(writer.native_handle(),ackDelay)==WAIT_TIMEOUT && c.stats(5)==1;
    c.fault(3,0);
    c.ack(0);writer.join();
    check(submitted && failedReset && pendingOwned,"native reset failure leaves the accepted frame pending instead of cancelling it");
    check(result==STATUS_NOERROR && count==1,"a real late ACK completes only the already accepted frame");
    c.set(1,0);c.fault(2,0);
    frame.Data[4]=0xD2;count=1;
    check(wait([&]{count=1;return c.write(channel,&frame,&count,300)==STATUS_NOERROR && count==1;}),
        "a verified normal port accepts a fresh frame after the earlier submission actually completes");
    c.clean();
}
void interruptedLegacyCompletion(Client& c,bool loopback,bool missingAck=false) {
    unsigned long device=0;
    check(c.opened(device,identity().c_str())==0,"open legacy pending-TX fixture");
    const auto channel=c.connected(device);
    PASSTHRU_MSG msg={};msg.ProtocolID=CAN;msg.DataSize=5;msg.Data[3]=0x51;msg.Data[4]=0xAC;
    c.set(1,1);
    unsigned long count=1;long result=ERR_FAILED;
    std::thread writer([&]{result=c.write(channel,&msg,&count,3000);});
    const auto attempts=c.review(1);
    const bool submitted=wait([&]{return c.stats(5)==1;});
    c.fault(13,1);c.fault(16,loopback ? 1 : 0);c.fault(2,BM_ERROR_BUSTIMEOUT);c.fault(3,1);
    const bool failed=wait([&]{return c.review(1)>attempts;});
    unsigned long rate=0;
    const bool handled=c.config(channel,DATA_RATE,0,false,&rate)==STATUS_NOERROR;
    c.fault(3,0);
    if(!missingAck) c.ack(0);
    c.fault(2,0);
    writer.join();
    check(submitted && failed && handled,"native recovery interrupted an accepted legacy transmission");
    if(missingAck) {
        check(result!=STATUS_NOERROR && count==0 && c.review(1)>=attempts+2,"successful retry retires an unconfirmed original frame");
        c.set(1,0);
        check(wait([&]{return c.sent(channel);}),"a missing old ACK does not wedge fresh sends after confirmed recovery");
    } else if(loopback) check(result!=STATUS_NOERROR && count==0,"an internal loopback ACK cannot complete the original physical write");
    else check(result==STATUS_NOERROR && count==1,"a legacy synchronous listener releases the physical ACK to its owner");
    c.fault(13,0);c.fault(16,0);c.set(1,0);c.clean();
}
void recoverAfterClearingInterruptedTx(Client& c,bool unsupported,bool loopback) {
    if(unsupported) c.fault(23,1);
    unsigned long device=0;
    check(c.opened(device,identity().c_str())==0,"open explicit clear/reconfigure fixture");
    const auto channel=c.connected(device);
    PASSTHRU_MSG msg={};msg.ProtocolID=CAN;msg.DataSize=5;msg.Data[3]=0x52;
    c.set(1,1);
    unsigned long count=1;long result=ERR_FAILED;
    std::thread writer([&]{result=c.write(channel,&msg,&count,3500);});
    const auto attempts=c.review(1);
    const bool submitted=wait([&]{return c.stats(5)==1;});
    c.fault(16,loopback ? 1 : 0);c.fault(2,BM_ERROR_BUSTIMEOUT);c.fault(3,1);
    const bool failed=wait([&]{return c.review(1)>attempts;});
    c.fault(3,0);
    if(unsupported) c.fault(1,BM_ERROR_ILLOPERATION);
    const long cleared=c.ioctl(channel,CLEAR_TX_BUFFER,nullptr,nullptr);
    const bool mailboxRetained=c.stats(5)==1;
    const auto previousMode=c.review(4);
    const long configured=c.config(channel,DATA_RATE,500000);
    const auto timing=symbol<ConfigureTiming>(c.core,"J2534ExtConfigureCanTimingV1");
    Timing settings{sizeof(Timing),1,500000,500000,75,80};
    const auto timingResult=timing(channel,1,&settings);
    writer.join();
    check(timingResult==ERR_CHANNEL_IN_USE && c.review(4)==previousMode,
        "the optional timing API cannot enable a port with an unretired mailbox");
    check((!unsupported || mailboxRetained) && submitted && failed && cleared==STATUS_NOERROR && configured==ERR_CHANNEL_IN_USE &&
        c.review(4)==previousMode && result!=STATUS_NOERROR && count==0,"clearing an uncertain write never completes it as physical TX");
    c.fault(16,0);
    const bool retried=wait([&]{return c.review(1)>=attempts+2;});
    const auto writes=c.stats(2);
    unsigned long probeCount=1;
    const long gated=c.write(channel,&msg,&probeCount,0);
    check(retried && gated==ERR_TIMEOUT && probeCount==0 && c.stats(2)==writes,
        "a second failed reset cannot release the uncertain port after the software queue is cleared");
    c.fault(2,0);c.set(1,0);
    check(wait([&]{return c.review(1)>attempts+2;}) && c.stats(5)==0,
        "the next successful native reset retires the old mailbox");
    check(c.config(channel,DATA_RATE,500000)==STATUS_NOERROR && wait([&]{return c.sent(channel);}),
        "the original channel can be reconfigured and send after hardware retirement");
    c.fault(1,0);c.clean();c.fault(23,0);
}
void lateAckAfterLocalClear(Client& c,bool loopback) {
    c.fault(23,1);
    unsigned long device=0;
    check(c.opened(device,identity().c_str())==0,"open late physical confirmation fixture");
    const auto channel=c.connected(device);
    check(c.sent(channel),"obtain a distinct earlier sequence");
    PASSTHRU_MSG msg={};msg.ProtocolID=CAN;msg.DataSize=5;msg.Data[3]=0x53;msg.Data[4]=0xA1;
    c.set(1,1);
    unsigned long count=1;long result=ERR_FAILED;
    std::thread writer([&]{result=c.write(channel,&msg,&count,3500);});
    const auto attempts=c.review(1);
    const bool submitted=wait([&]{return c.stats(5)==1;});
    c.fault(16,loopback ? 1 : 0);c.fault(2,BM_ERROR_BUSTIMEOUT);c.fault(3,1);
    const bool failed=wait([&]{return c.review(1)>attempts;});
    c.fault(3,0);c.fault(1,BM_ERROR_ILLOPERATION);
    const auto cleared=c.ioctl(channel,CLEAR_TX_BUFFER,nullptr,nullptr);
    writer.join();
    check(submitted && failed && cleared==STATUS_NOERROR && result==ERR_TIMEOUT && count==0 && c.stats(5)==1,
        "local clear terminates the caller while the old physical submission remains outstanding");
    c.replayFirstAck(0);
    const bool retried=wait([&]{return c.review(1)>=attempts+2;});
    const auto before=c.stats(2);
    count=1;
    check(retried && c.write(channel,&msg,&count,0)==ERR_TIMEOUT && !count && c.stats(2)==before,
        "an unrelated ACK cannot release the retained sequence");
    c.ack(0);c.set(1,0);
    if(loopback) {
        const bool stillRecovering=wait([&]{return c.review(1)>=attempts+3;});
        count=1;
        check(stillRecovering && c.write(channel,&msg,&count,0)==ERR_TIMEOUT && !count && c.stats(2)==before,
            "a matching loopback ACK cannot retire a locally cleared frame");
    } else {
        check(wait([&]{return c.sent(channel);}) && c.stats(2)==before+1,
            "a trusted late ACK retires the cancelled frame without a successful reset or a second completion");
    }
    c.fault(16,0);c.fault(1,0);c.fault(2,0);c.clean();c.fault(23,0);
}
void passiveRetirementKeepsQueue(Client& c) {
    c.fault(15,1);c.fault(23,1);
    unsigned long device=0;
    check(c.opened(device,identity().c_str())==0,"open legacy passive queue fixture");
    const auto channel=c.connected(device);
    PASSTHRU_MSG first={};first.ProtocolID=CAN;first.DataSize=5;first.Data[3]=0x61;
    auto second=first;second.Data[4]=0xB2;
    c.fault(1,BM_ERROR_ILLOPERATION);c.fault(8,1);c.fault(2,BM_ERROR_BUSTIMEOUT);c.set(1,1);
    const auto attempts=c.review(1),before=c.stats(2);
    unsigned long n=1;
    check(c.write(channel,&first,&n,0)==STATUS_NOERROR && wait([&]{return c.stats(5)==1;}),
        "submit one frame before a passive timeout");
    n=1;long result=ERR_FAILED;
    std::thread waiting([&]{result=c.write(channel,&second,&n,6000);});
    const bool failed=wait([&]{return c.review(1)>attempts;});
    const auto writesWhileStopped=c.stats(2);
    c.fault(8,0);c.fault(2,0);c.set(1,0);
    waiting.join();
    check(failed && writesWhileStopped==before+1 && result==STATUS_NOERROR && n==1 && c.stats(2)==before+2,
        "unsent queued frame completes exactly once after passive retirement retry");
    c.fault(1,0);c.fault(15,0);c.clean();c.fault(23,0);
}
void checkRecoveredRx(Client& c,unsigned long channel) {
    const auto filter=symbol<decltype(&PassThruStartMsgFilter)>(c.core,"PassThruStartMsgFilter");
    const auto read=symbol<decltype(&PassThruReadMsgs)>(c.core,"PassThruReadMsgs");
    const auto inject=symbol<void(__cdecl*)(int,uint32_t,unsigned,const unsigned char*,unsigned)>(c.mock,"MockInject");
    PASSTHRU_MSG mask={};mask.ProtocolID=CAN;mask.DataSize=4;mask.Data[2]=7;mask.Data[3]=0xFF;
    PASSTHRU_MSG pattern=mask;pattern.Data[2]=6;pattern.Data[3]=0x72;unsigned long filterId=0;
    check(filter(channel,PASS_FILTER,&mask,&pattern,nullptr,&filterId)==STATUS_NOERROR,"install exact post-recovery RX filter");
    const unsigned char marker[]={0xAC,0x51};inject(0,0x672,0,marker,sizeof(marker));
    PASSTHRU_MSG received={};unsigned long count=1;
    check(read(channel,&received,&count,500)==STATUS_NOERROR && count==1 && received.DataSize==6 &&
          received.Data[2]==6 && received.Data[3]==0x72 && memcmp(received.Data+4,marker,sizeof(marker))==0,
          "read a fresh incoming marker after recovery on the original channel");
}
void recoveryAckProvenance(Client& c) {
    unsigned long device=0;
    check(c.opened(device,identity().c_str())==0,"open recovery ACK provenance fixture");
    const auto channel=c.connected(device);
    PASSTHRU_MSG old={};old.ProtocolID=CAN;old.DataSize=5;old.Data[2]=1;old.Data[3]=1;old.Data[4]=0x11;
    bool wrapped=true;
    for(unsigned i=0;i<256 && wrapped;++i) {
        unsigned long n=1;wrapped=c.write(channel,&old,&n,500)==STATUS_NOERROR && n==1;
    }
    check(wrapped,"advance the native sequence through one full cycle");
    c.fault(22,-16); // 0xfffffff0 on the device microsecond counter
    PASSTHRU_MSG frame={};frame.ProtocolID=CAN;frame.DataSize=6;frame.Data[2]=5;frame.Data[3]=0xA1;frame.Data[4]=0xAA;frame.Data[5]=0x51;
    c.set(1,1);
    unsigned long count=1;long result=ERR_FAILED;
    std::thread writer([&]{result=c.write(channel,&frame,&count,3500);});
    const auto attempts=c.review(1);
    const bool submitted=wait([&]{return c.stats(5)==1;});
    c.fault(20,1);c.fault(2,BM_ERROR_BUSTIMEOUT);c.fault(3,1);
    const bool failed=wait([&]{return c.review(1)>attempts;});
    unsigned long actual=0;const bool handled=c.config(channel,DATA_RATE,0,false,&actual)==STATUS_NOERROR;
    c.fault(3,0);c.fault(20,0);
    const bool rejectedInRecovery=WaitForSingleObject(writer.native_handle(),100)==WAIT_TIMEOUT;
    c.fault(22,-8);
    c.replayFirstAck(0);
    const bool rejectedOtherFrame=WaitForSingleObject(writer.native_handle(),100)==WAIT_TIMEOUT && c.stats(5)==1;
    c.fault(22,48);c.ack(0);c.fault(22,64);writer.join();
    c.fault(22,0);
    check(submitted && failed && handled && rejectedInRecovery && rejectedOtherFrame &&
          result==STATUS_NOERROR && count==1 && c.stats(5)==0,
          "only the matching physical event after verified NORMAL completes the interrupted write across a natural timestamp wrap");
    c.set(1,0);c.fault(2,0);
    check(wait([&]{return c.sent(channel);}),"send a fresh frame after resolving the interrupted ACK");
    checkRecoveredRx(c,channel);
    c.clean();
}
void periodicRawWindow(Client& c) {
    unsigned long device=0,periodicId=0;
    check(!c.opened(device,identity().c_str()),"open raw heartbeat window");
    const auto ch=c.connected(device);
    const auto start=symbol<decltype(&PassThruStartPeriodicMsg)>(c.core,"PassThruStartPeriodicMsg");
    const auto stop=symbol<decltype(&PassThruStopPeriodicMsg)>(c.core,"PassThruStopPeriodicMsg");
    PASSTHRU_MSG heartbeat={},frames[16]={};
    heartbeat.ProtocolID=CAN; heartbeat.DataSize=5; heartbeat.Data[3]=0x60;
    for(auto& frame:frames) { frame=heartbeat; frame.Data[3]=0x61; }
    const auto clears=c.stats(4);
    c.set(1,1);
    check(!start(ch,&heartbeat,&periodicId,10000) && wait([&]{return c.stats(5)==1;}),"hold one heartbeat");
    unsigned long count=16;
    check(!c.write(ch,frames,&count,0) && count==16,"accept ordinary frames behind a heartbeat");
    c.fault(31,0);
    check(wait([&]{return c.review(31)>=2;}) && c.stats(5)==1,"keep the actual heartbeat exclusive");
    c.ack(0);
    check(wait([&]{return c.stats(5)==16;}),"fill the ordinary window between heartbeats");
    check(!stop(ch,periodicId) && c.stats(4)==clears && c.stats(5)==16,"stop heartbeat without disturbing the ordinary window");
    c.set(1,0); c.ack(0);
    check(c.sent(ch),"send after draining the ordinary window");
    c.clean();
}
void periodicRawLoss(Client& c,bool losePeriodic) {
    unsigned long device=0,periodicId=0;
    check(!c.opened(device,identity().c_str()),"open raw loss with periodic traffic");
    const auto ch=c.connected(device);
    const auto start=symbol<decltype(&PassThruStartPeriodicMsg)>(c.core,"PassThruStartPeriodicMsg");
    const auto stop=symbol<decltype(&PassThruStopPeriodicMsg)>(c.core,"PassThruStopPeriodicMsg");
    PASSTHRU_MSG msg={}; msg.ProtocolID=CAN; msg.DataSize=5; msg.Data[2]=5; msg.Data[3]=0x60;
    const auto writes=c.stats(2),clears=c.stats(4);
    c.fault(31,0); c.set(1,losePeriodic);
    check(!start(ch,&msg,&periodicId,10000) && wait([&]{return c.stats(2)==writes+1;}),"submit first heartbeat");
    if(!losePeriodic) {
        c.set(1,1);
        msg.Data[3]=0x61;
        unsigned long count=1;
        check(!c.write(ch,&msg,&count,0) && count==1,"accept ordinary frame with heartbeat enabled");
    }
    check(wait([&]{return c.stats(5)==1 && c.review(31)>=2;}),"sample loss with periodic task configured");
    const auto held=c.stats(2);
    c.set(1,0);
    c.fault(31,1);
    check(c.sent(ch) && c.stats(2)==held+1,"release only the lost frame without resending it");
    c.ack(0);
    check(!stop(ch,periodicId) && c.stats(4)==clears,"stop heartbeat without clearing ordinary traffic");
    check(c.sent(ch) && c.stats(2)==held+2,"new traffic continues after stopping heartbeat");
    c.fault(31,0); c.clean();
}
void lostRawWindow(Client& c,unsigned missing) {
    unsigned long device=0;
    check(!c.opened(device,identity().c_str()),"open raw loss fixture");
    const auto ch=c.connected(device);
    PASSTHRU_MSG frames[17]={};
    for(unsigned i=0;i<17;++i) {
        frames[i].ProtocolID=CAN; frames[i].DataSize=5; frames[i].Data[3]=0x31;
        frames[i].Data[4]=static_cast<unsigned char>(i);
    }
    c.fault(31,0); c.set(1,1);
    const auto writes=c.stats(2),clears=c.stats(4);
    unsigned long count=17;
    check(!c.write(ch,frames,&count,0) && count==17 && wait([&]{return c.stats(5)==16;}),"hold sixteen and queue one");
    if(missing==1) for(int i=0;i<15;++i) c.fault(28,0);
    check(wait([&]{return c.review(31)>=2;}),"observe a stable baseline before changing the counter");
    c.fault(31,17);
    check(wait([&]{return c.review(31)>=2;}) && c.stats(2)==writes+16,"excess loss and delay cannot release the head");
    c.fault(31,17+missing);
    if(missing==9) {
        check(wait([&]{return c.review(31)>=2;}) && c.stats(2)==writes+16,"partial loss cannot cancel unconfirmed siblings");
        const auto samples=c.review(31);
        c.fault(32,1);
        check(wait([&]{return c.review(31)>=samples+2;}) && c.stats(5)==15 && c.stats(2)==writes+16,
              "head ACK creates a vacancy but partial loss prevents refill");
        for(int i=0;i<6;++i) c.fault(28,0);
    }
    check(wait([&]{return c.stats(2)==writes+17;}) && c.stats(4)==clears,"lost batch releases the next write without clearing TX");
    c.ack(0);c.set(1,0);
    check(c.sent(ch) && c.stats(2)==writes+18,"accept late ACKs without retransmission");
    c.fault(31,0); c.clean();
}
void recoveryWithResolvedMiddle(Client& c) {
    unsigned long device=0;
    check(!c.opened(device,identity().c_str()),"open recovery prefix fixture");
    const auto ch=c.connected(device);
    PASSTHRU_MSG frames[3]={};
    for(unsigned i=0;i<3;++i) {
        frames[i].ProtocolID=CAN;frames[i].DataSize=5;frames[i].Data[3]=0x31;
        frames[i].Data[4]=static_cast<unsigned char>(i);
    }
    c.set(1,1);c.fault(22,1000000);
    unsigned long count=2;
    check(!c.write(ch,frames,&count,0) && count==2 && wait([&]{return c.stats(5)==2;}),"hold recovery prefix");
    c.fault(28,0);
    check(wait([&]{return !c.stats(6);}),"resolve middle before interruption");
    count=1;long result=ERR_FAILED;
    std::thread writer([&]{result=c.write(ch,frames+2,&count,3000);});
    const bool submitted=wait([&]{return c.stats(5)==2;});
    const auto attempts=c.review(1);
    c.fault(2,BM_ERROR_BUSTIMEOUT);c.fault(3,1);
    const bool failed=wait([&]{return c.review(1)>attempts;});
    c.fault(3,0);
    // Retire the head and its confirmed follower. A stale ACK for the
    // remaining job must still be checked against the recovery clock.
    c.fault(22,1000010);c.replayFirstAck(0);
    const bool drained=wait([&]{return !c.stats(6);});
    c.fault(22,999990);c.ack(0);c.fault(22,1000020);
    const bool blocked=wait([&]{return !c.stats(6);}) && WaitForSingleObject(writer.native_handle(),50)==WAIT_TIMEOUT;
    c.fault(2,0);c.fault(22,0);c.set(1,0);
    writer.join();
    check(submitted && failed && drained && blocked && result!=STATUS_NOERROR && !count,
          "promotion past a resolved middle keeps stale ACKs out");
    check(wait([&]{return c.sent(ch);}),"send again after interrupted prefix retirement");
    c.clean();
}
void recoveryClockRestartAndClassicMode(Client& c) {
    c.fault(7,1);
    unsigned long device=0;
    check(c.opened(device,identity().c_str())==0,"open a Classic-only recovery fixture");
    const auto channel=c.connected(device);
    check(c.review(4)==BM_CAN_CLASSIC_MODE,"Classic-only controller normalizes the physical mode");
    c.set(1,1);
    PASSTHRU_MSG frame={};frame.ProtocolID=CAN;frame.DataSize=5;frame.Data[2]=5;frame.Data[3]=0x61;frame.Data[4]=0x91;
    unsigned long count=1;long result=ERR_FAILED;
    std::thread writer([&]{result=c.write(channel,&frame,&count,3500);});
    const auto attempts=c.review(1);
    const bool submitted=wait([&]{return c.stats(5)==1;});
    c.fault(20,1);c.fault(21,1);c.fault(2,BM_ERROR_BUSTIMEOUT);c.fault(3,1);
    const bool failed=wait([&]{return c.review(1)>attempts;});
    unsigned long rate=0;const bool handled=c.config(channel,DATA_RATE,0,false,&rate)==STATUS_NOERROR;
    c.fault(20,0);c.fault(21,0);c.fault(3,0);
    const bool notConfirmed=WaitForSingleObject(writer.native_handle(),150)==WAIT_TIMEOUT && c.stats(5)==1;
    c.fault(2,0);writer.join();c.set(1,0);
    check(submitted && failed && handled && notConfirmed && result==ERR_TIMEOUT && count==0,
        "an identical ACK retained across a clock reset cannot report physical success");
    check(wait([&]{return c.sent(channel);}) && c.review(4)==BM_CAN_CLASSIC_MODE,
        "confirmed recovery re-arms a physical Classic-only channel");
    c.fault(7,0);c.clean();
}
void invalidRecoveryStatus(Client& c) {
    unsigned long device=0;
    check(c.opened(device,identity().c_str())==0,"open invalid status fixture");
    const auto channel=c.connected(device);
    const auto attempts=c.review(1);
    c.fault(3,1);
    check(wait([&]{return c.review(1)==attempts+1;}),"start status verification after recovery");
    c.fault(5,BM_ERROR_ILLPARAMVAL);
    const auto writes=c.stats(2);
    check(!c.sent(channel) && c.stats(2)==writes,"status error with an untouched output cannot arm native writes");
    c.fault(5,0);
    check(c.sent(channel),"valid status rearms the channel after the query error");
    c.clean();
}
void recoveryRequiresNormalMode(Client& c) {
    unsigned long device=0;
    check(c.opened(device,identity().c_str())==0,"open old-firmware rollback fixture");
    auto channel=c.connected(device);
    const auto attempts=c.review(1),writes=c.stats(2);
    c.fault(16,1);c.fault(2,BM_ERROR_BUSTIMEOUT);c.fault(3,1);
    check(wait([&]{return c.review(1)==attempts+1;}) && c.review(4)==BM_CAN_INTERNAL_LOOPBACK_MODE,
        "legacy reset fails after switching the controller to internal loopback");
    c.fault(2,0);
    check(wait([&]{return c.review(1)==attempts+2;}) && c.review(4)==BM_CAN_INTERNAL_LOOPBACK_MODE,
        "the second reset clears TXBO and reapplies the inherited loopback mode");
    Sleep(400);
    check(!c.sent(channel) && c.stats(2)==writes,"recovery cannot count a loopback ACK as a physical send");
    c.fault(16,0);
    check(c.config(channel,DATA_RATE,500000)==STATUS_NOERROR && wait([&]{return c.sent(channel);}),
        "a later explicit physical configuration re-enters verification after inherited loopback");
    c.clean();
    check(c.opened(device,identity().c_str())==0,"F3-style reinitialization opens the same physical port");
    channel=c.connected(device);
    check(c.review(4)==BM_CAN_NORMAL_MODE && c.sent(channel),"reinitialization restores normal CAN mode and confirmed transmission");
    c.clean();
}
enum class LastClear { Explicit, Passive, Retry };
void repeatedRawClear(Client& c,LastClear last) {
    unsigned long device=0;
    check(!c.opened(device,identity().c_str()),"open repeated 04.04 clear fixture");
    const auto ch=c.connected(device);
    PASSTHRU_MSG frame={};frame.ProtocolID=CAN;frame.DataSize=5;frame.Data[3]=0x31;
    std::vector<PASSTHRU_MSG> frames(512,frame);
    c.set(1,1);
    const auto oldTick=static_cast<uint32_t>(std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
    const unsigned cycles=last==LastClear::Explicit ? 16 : 15;
    for(unsigned cycle=0;cycle<cycles;++cycle) {
        unsigned long n=16;
        check(!c.write(ch,frames.data(),&n,0) && n==16 && wait([&]{return c.stats(5)==16;}),
              "submit a burst without returning its ACKs");
        // Fail any mode change at the tag rollover. A healthy explicit
        // TX clear must keep the controller online for reverse traffic.
        if(last==LastClear::Explicit && cycle+1==cycles) c.set(3,1);
        check(!c.ioctl(ch,CLEAR_TX_BUFFER,nullptr,nullptr) && !c.stats(5),"clear all submitted frames");
        c.set(3,0);
    }
    if(last!=LastClear::Explicit) {
        if(last==LastClear::Retry) c.fault(1,BM_ERROR_QXMTFULL);
        c.fault(8,1);
        unsigned long headCount=1,n=15;
        long head=STATUS_NOERROR;
        std::thread first([&]{head=c.write(ch,&frame,&headCount,3000);});
        const bool submitted=wait([&]{return c.stats(5)==1;}) && !c.write(ch,frames.data(),&n,0) &&
            n==15 && wait([&]{return c.stats(5)==16;});
        first.join();
        c.fault(8,0);c.fault(1,0);
        check(submitted && head && !headCount,"passive retirement fails the unconfirmed head");
        if(last==LastClear::Retry)
            check(!c.ioctl(ch,CLEAR_TX_BUFFER,nullptr,nullptr),"retry retires the last tags after failed TX clear");
        c.set(1,0);
        check(wait([&]{return c.sent(ch);}),"passive retirement restores the original channel");
        c.clean();return;
    }
    // Reuse the first tag with identical data. Replaying a saved ACK must
    // preserve its old device tick, not synthesize a fresh completion.
    unsigned long count=1;
    long result=ERR_FAILED;
    std::thread writer([&]{result=c.write(ch,&frame,&count,2000);});
    const bool pending=wait([&]{return c.stats(5)==1;});
    c.fault(22,oldTick);c.replayFirstAck(0);c.replayFirstAck(0);
    c.fault(22,0);
    const bool blocked=wait([&]{return !c.stats(6);}) &&
        WaitForSingleObject(writer.native_handle(),20)==WAIT_TIMEOUT;
    c.ack(0);writer.join();c.set(1,0);
    check(pending && blocked && !result && count==1,"only the fresh ACK completes a reused tag");
    count=512;
    check(!c.write(ch,frames.data(),&count,0) && count==512,"clear restores full queue capacity");
    check(c.sent(ch),"ordinary sends still complete on the original channel");
    c.clean();
}
void rawClearAfterSecondAck(Client& c) {
    unsigned long device=0;
    check(c.opened(device,identity().c_str())==0,"open raw clear fixture");
    const auto ch=c.connected(device);
    PASSTHRU_MSG a={};a.ProtocolID=CAN;a.DataSize=5;a.Data[3]=0x31;
    PASSTHRU_MSG b=a;b.Data[4]=1;
    c.set(1,1);
    unsigned long first=1,second=1;
    long head=ERR_FAILED,tail=ERR_FAILED;
    std::thread one([&]{head=c.write(ch,&a,&first,4000);});
    const bool submitted=wait([&]{return c.stats(5)==1;});
    std::thread two([&]{tail=c.write(ch,&b,&second,4000);});
    const bool both=wait([&]{return c.stats(5)==2;});
    c.fault(28,1);
    const bool drained=wait([&]{return c.stats(6)==0;});
    const auto cleared=c.ioctl(ch,CLEAR_TX_BUFFER,nullptr,nullptr);
    one.join();two.join();
    check(submitted && both && drained && !cleared && head==ERR_TIMEOUT && !first &&
          tail==STATUS_NOERROR && second==1,"04.04 clear preserves a confirmed successor");
    c.set(1,0);
    std::vector<PASSTHRU_MSG> wrap(254,a);
    unsigned long count=254;
    check(!c.write(ch,wrap.data(),&count,3000) && count==254,"advance to the cleared tag");
    c.set(1,1);count=1;
    std::thread next([&]{head=c.write(ch,&a,&count,2000);});
    const bool pending=wait([&]{return c.stats(5)==1;});
    c.replayFirstAck(0);
    const bool blocked=wait([&]{return !c.stats(6);}) && WaitForSingleObject(next.native_handle(),20)==WAIT_TIMEOUT;
    c.ack(0);next.join();
    check(pending && blocked && !head && count==1,"a cleared tag cannot complete a new frame at wrap");
    c.set(1,0);c.clean();
}
void deviceLossWhileWaitingForCapacity(Client& c) {
    unsigned long device=0;
    check(c.opened(device,identity().c_str())==0,"open full-queue disconnect fixture");
    const auto channel=c.connected(device);
    PASSTHRU_MSG frame={};frame.ProtocolID=CAN;frame.DataSize=5;frame.Data[3]=0x30;
    std::vector<PASSTHRU_MSG> batch(511,frame);
    unsigned long count=static_cast<unsigned long>(batch.size());
    c.set(1,1);
    check(c.write(channel,batch.data(),&count,0)==0 && count==511 && wait([&]{return c.stats(5)==16;}),
        "fill all 16 in-flight positions behind one ordered FIFO");
    count=1;
    check(c.write(channel,&frame,&count,0)==0 && count==1,"accept the 512th raw frame");
    count=1;
    check(c.write(channel,&frame,&count,0)==ERR_BUFFER_FULL && !count && c.stats(5)==16,
        "reject frame 513 including all in-flight frames");
    long result=ERR_FAILED;count=1;
    std::thread writer([&]{result=c.write(channel,&frame,&count,1500);});
    const bool waiting=WaitForSingleObject(writer.native_handle(),100)==WAIT_TIMEOUT;
    c.fault(2,BM_ERROR_ILLHW);c.fault(3,1);
    writer.join();
    check(waiting && result==ERR_DEVICE_NOT_CONNECTED && count==0,"capacity waiter reports native device loss before the recovery gate");
    c.fault(3,0);c.fault(2,0);c.set(1,0);c.clean();
}
void legacyRecoveryReleasesAsyncAck(Client& c) {
    unsigned long device=0;
    check(c.opened(device,identity().c_str())==0,"open legacy synchronous-listener fixture");
    c.connected(device);c.clean();
    check(c.opened(device,identity().c_str())==0,"reopen the selected port as INCA does during F3");
    c.fault(17,1);c.fault(1,BM_ERROR_QXMTFULL);c.fault(3,1);
    const auto attempts=c.review(1),clears=c.stats(4),writes=c.stats(2);
    const auto channel=c.connected(device);
    check(wait([&]{return c.review(1)==attempts+1;}),"legacy recovery registers its synchronous BMAPI listener");
    check(c.config(channel,DATA_RATE,500000)==STATUS_NOERROR,"reapply CAN settings while recovering as INCA does after Connect");
    check(!c.sent(channel) && c.stats(2)==writes,"SET_CONFIG leaves asynchronous submissions gated until listener cleanup");
    c.fault(1,0);
    check(c.config(channel,DATA_RATE,500000)==STATUS_NOERROR,"ordinary configuration remains available after a clear error");
    Sleep(1200); // Cross the former one-second automatic clear interval.
    check(c.stats(4)==clears && !c.sent(channel),"failed TX clear leaves the port gated without a background retry");
    check(c.ioctl(channel,CLEAR_TX_BUFFER,nullptr,nullptr)==STATUS_NOERROR && c.stats(4)==clears+1,
        "explicit TX clear retires the listener on the original channel");
    check(wait([&]{return c.sent(channel);}) && c.stats(2)==writes+1,"only the fresh frame receives an ACK after explicit clear");
    c.clean();
    c.fault(23,1);
    check(c.opened(device,identity().c_str())==0,"open port without directional TX clear");
    c.fault(1,BM_ERROR_ILLOPERATION);c.fault(3,1);
    const auto recoveries=c.review(1);
    const auto oldChannel=c.connected(device);
    check(wait([&]{return c.review(1)==recoveries+1;}),"legacy recovery ran on this port");
    check(wait([&]{return c.sent(oldChannel);}),"legacy recovery listener does not consume the first asynchronous ACK");
    c.fault(1,0);
    c.fault(17,0);c.clean();c.fault(23,0);
}
void samplingCases(Client& c) {
    c.topology(1,1,0);
    reset();
    unsigned long device=0,actual=0;
    check(c.opened(device)==0,"open default sampling fixture");
    auto channel=c.connected(device);
    check(c.stats(7)==75,"Classic CAN defaults to 75 percent");
    check(c.config(channel,BIT_SAMPLE_POINT,0,false,&actual)==0 && actual==75,"Classic GET reports default readback");
    c.clean();
    check(c.opened(device)==0,"open FD default fixture");
    channel=c.connected(device,CAN_FD_PS);
    check(c.stats(7)==75 && c.stats(8)==80,"FD defaults are nominal 75 and data 80");
    const auto timing=symbol<ConfigureTiming>(c.core,"J2534ExtConfigureCanTimingV1");
    check(c.config(channel,CAN_FD_DATA_PHASE_RATE,2000000)==0,"prepare 04.04 FD data rate");
    Timing record{sizeof(Timing),1,500000,2000000,80,1};
    c.set(6,1);
    check(timing(channel,1,&record)!=0 && c.stats(7)==75 && c.stats(8)==80,
          "nominal-only request rejects a changed data point and restores both phases");
    check(timing(channel,1,&record)==0 && record.nominalSample==80 && record.dataSample==80,
          "04.04 nominal-only preserves active data sampling");
    record.dataSample=75;
    check(timing(channel,2,&record)==0 && record.nominalSample==80 && record.dataSample==75,
          "04.04 data-only preserves nominal sampling");
    check(c.config(channel,J1962_PINS,0x060e)==0 && c.stats(7)==80 && c.stats(8)==75,
          "pin activation preserves application timing");
    c.set(6,1);record.dataSample=83;
    check(timing(channel,2,&record)!=0 && c.stats(7)==80 && c.stats(8)==75,
          "one percent data sampling discrepancy is rejected and rolled back");
    check(timing(channel,0,&record)==0 && record.nominalRate==500000 && record.dataRate==2000000 &&
          record.nominalSample==80 && record.dataSample==75,"query reports real timing after rollback");
    record.nominalSample=100;
    check(timing(channel,1,&record)!=0 && c.stats(7)==80,"out of range nominal point leaves hardware unchanged");
    c.clean();

    bmj::Selection selection;
    selection.mode=bmj::SelectionMode::Manual;
    selection.device=identity();
    selection.customSampling=true;
    selection.classicSampling=true;
    selection.nominalSample=65;
    selection.dataSample=85;
    check(bmj::saveSelection(selection),"save CAN and FD sampling snapshot");
    bmj::Selection restored;
    check(bmj::readSelection(restored)==bmj::SelectionStatus::Present && restored.classicSampling &&
        restored.nominalSample==65 && restored.dataSample==85,"read new sampling snapshot without swapping phases");
    const unsigned long protocols[]={CAN,ISO15765,CAN_FD_PS,FD_CAN_PS};
    for(auto protocol:protocols) {
        check(c.opened(device)==0,"open custom sampling fixture");
        channel=c.connected(device,protocol);
        check(c.stats(7)==65,"custom nominal sampling applies to CAN and FD");
        const bool fd=protocol==CAN_FD_PS || protocol==FD_CAN_PS;
        check(c.stats(8)==(fd?85u:80u),"custom data sampling applies only to FD");
        check(c.config(channel,HS_CAN_TERMINATION,3)==0 && c.stats(7)==65,"termination update preserves sampling");
        if(protocol==CAN) {
            check(c.config(channel,BIT_SAMPLE_POINT,0,false,&actual)==0 && actual==65,"Classic GET reports configured sampling");
            check(c.config(channel,BIT_SAMPLE_POINT,70)==0 && c.stats(7)==70,"explicit standard Classic setting still works");
            check(c.config(channel,BIT_SAMPLE_POINT,0,false,&actual)==0 && actual==70,"GET follows later Classic setting");
        }
        c.clean();
    }
    c.fault(7,1);
    check(c.opened(device)==0,"custom snapshot opens Classic-only channel");
    channel=c.connected(device);
    check(c.stats(7)==65,"Classic-only hardware receives custom sample point");
    c.clean();c.fault(7,0);

    reset(("v3;manual;"+identity()+";0;70;85").c_str());
    check(bmj::readSelection(restored)==bmj::SelectionStatus::Present && restored.customSampling &&
        !restored.classicSampling,"old FD-only snapshot retains its scope");
    check(c.opened(device)==0,"open legacy sampling as Classic");
    channel=c.connected(device);
    check(c.stats(7)==75,"old FD-only snapshot does not override Classic sampling");
    c.clean();
    check(c.opened(device)==0,"open legacy sampling as FD");
    channel=c.connected(device,CAN_FD_PS);
    check(c.stats(7)==70 && c.stats(8)==85,"legacy FD custom values remain unchanged");
    c.clean();
    reset(("v4;manual;"+identity()+";0;0;80").c_str());
    check(c.opened(device,identity().c_str())==ERR_FAILED && !device,"corrupt new sampling cannot be bypassed by explicit selector");
    reset();
}
void initialTimestampRetry(Client& c) {
    unsigned long device=0,channel=0;
    c.fault(23,1);
    check(c.opened(device,identity().c_str())==0,"open local Gen2 X1 timestamp fixture");
    c.fault(24,2);
    check(c.connect(device,CAN,0,500000,&channel)==ERR_NOT_SUPPORTED && !channel && c.review(4)==BM_CAN_OFF_MODE,
        "two consecutive timestamp failures roll back Connect");
    c.fault(24,1);
    check(c.sent(c.connected(device)),"transient Gen2 X1 timestamp failure retries on the original device");
    c.clean(); c.fault(23,0);
    check(c.opened(device,identity().c_str())==0,"open non-Gen2 X1 timestamp fixture");
    c.fault(24,1);
    channel=0;
    check(c.connect(device,CAN,0,500000,&channel)==ERR_NOT_SUPPORTED && !channel,
        "other devices retain the initial timestamp error");
    c.clean();
}
void cases(Client& c) {
    unsigned long d=0;bmj::Selection saved;
    reset();c.topology(0,1,0);check(c.opened(d)==ERR_DEVICE_NOT_CONNECTED && !d,"Auto with zero physical candidates rejects");
    c.topology(1,1,0);check(c.opened(d)==0,"Auto unique A opens with LIN/remote/virtual filtered");
    check(selectionAbsent(),"implicit Auto never commits a Manual UID");
    check(bmj::readSelection(saved)==bmj::SelectionStatus::Missing && saved.mode==bmj::SelectionMode::Auto && !saved.termination,"no config means Auto and termination Off");
    char f[80]={},v[80]={},a[80]={};check(c.version(d,f,v,a)==0 && strcmp(f,"3.2.6.1")==0 && strcmp(v,BMJ_FILEVERSION_STRING)==0 && strcmp(a,"04.04")==0,"ReadVersion firmware/product/API have separate responsibilities");
    auto ch=c.connected(d);check(c.review(3)==BM_TRESISTOR_DISABLED,"Auto default termination Off");
    check(c.config(ch,HS_CAN_TERMINATION,3)==0 && c.review(3)==BM_TRESISTOR_120,"standard termination 3 maps to 120 ohms");
    unsigned long actual=0;check(c.config(ch,HS_CAN_TERMINATION,0,false,&actual)==0 && actual==3,"standard termination GET returns 3");
    check(c.config(ch,HS_CAN_TERMINATION,1)!=0,"standard termination rejects nonstandard value 1");
    check(c.config(ch,HS_CAN_TERMINATION,0)==0 && c.review(3)==BM_TRESISTOR_DISABLED,"standard termination 0 maps Off");
    check(c.sent(ch),"normal write requires transport confirmation");c.clean();
    c.set(5,1);check(c.opened(d)==0,"Close A then unique B opens without configuration");check(selectionAbsent(),"B resolution still leaves Auto implicit");c.clean();c.set(5,0);
    c.topology(2,1,0);check(c.opened(d)==ERR_FAILED && !d,"Auto two single-channel devices rejects ambiguity");
    c.topology(1,4,0);check(c.opened(d)==ERR_FAILED && !d,"Auto one four-channel device rejects ambiguity");
    saved=bmj::Selection();saved.mode=bmj::SelectionMode::Manual;saved.device=identity();saved.termination=true;
    check(bmj::saveSelection(saved),"save one atomic versioned Manual record");
    c.topology(1,1,0);c.set(5,1);check(c.opened(d)==ERR_DEVICE_NOT_CONNECTED && !d,"Manual A absent with only B does not substitute");
    saved=bmj::Selection();saved.termination=true;check(bmj::saveSelection(saved),"explicitly return to Auto with its termination preference");
    check(c.opened(d)==0,"Auto B now available");ch=c.connected(d);check(c.review(3)==BM_TRESISTOR_120,"saved Auto termination applied");c.clean();c.set(5,0);
    reset((identity()+";3").c_str());check(bmj::readSelection(saved)==bmj::SelectionStatus::Present && saved.mode==bmj::SelectionMode::Manual && saved.device==identity() && saved.termination,"old Selection is interpreted as Manual");
    check(c.opened(d)==0,"legacy exact selection opens");c.clean();
    reset(identity().c_str(),"Device");check(bmj::readSelection(saved)==bmj::SelectionStatus::Present && saved.mode==bmj::SelectionMode::Manual && saved.device==identity(),"legacy Device is interpreted as Manual");
    for(const char* corrupt:{"garbage","v3;auto;0","v2;auto;3","v2;manual;","v2;manual;544553544445564943453031:00;1"}) {reset(corrupt);check(c.opened(d)==ERR_FAILED && !d,"corrupt record never becomes Auto");}
    check(c.opened(d,identity().c_str())==0,"explicit selector overrides damaged default");c.clean();
    reset("damaged","Selection",REG_BINARY);check(c.opened(d)==ERR_FAILED && !d,"wrong registry type rejected");
    reset("v2;auto;0");c.topology(1,2,0);check(c.opened(d,identity(0,1).c_str())==0,"explicit physical selector overrides ambiguous Auto");c.clean();
    c.topology(1,1,0);check(c.opened(d)==0,"Auto connection before disconnect");ch=c.connected(d);const auto count=c.stats(0);c.set(2,1);c.set(5,1);
    check(wait([&]{return !c.sent(ch);}),"active A transport loss rejects writes");check(c.stats(0)==count,"active Auto never opens replacement B");c.clean();c.set(2,0);check(c.opened(d)==0,"normal Close/Open may resolve B");c.clean();c.set(5,0);
    reset();unsigned long ids[2]={};long results[2]={};
    std::thread one([&]{results[0]=c.open(nullptr,&ids[0]);});std::thread two([&]{results[1]=c.open(nullptr,&ids[1]);});one.join();two.join();
    check((results[0]==0 && results[1]==ERR_DEVICE_IN_USE) || (results[1]==0 && results[0]==ERR_DEVICE_IN_USE),"concurrent Open has exactly one owner");
    for(auto id:ids)if(id)c.devices.push_back(id);check(selectionAbsent(),"concurrent Auto Open does not publish a Manual record");c.clean();
    check(c.opened(d)==0,"open cleanup/recovery fixture");ch=c.connected(d);
    check((c.review(4)&BM_CAN_DISABLE_AUTO_BUSOFF_RECOVERY)==0,"04.04 retains hardware automatic bus-off recovery");
    c.set(1,1);c.fault(8,1);
    const auto discarded=c.stats(4);
    check(!c.sent(ch) && c.stats(4)==discarded+1,"missing raw ACK after transmit-passive fails the affected job");
    c.fault(8,0);c.set(1,0);
    check(c.sent(ch),"later raw traffic uses the same channel after a lost hardware ACK");
    c.fault(9,1);c.set(1,1);c.fault(8,1);
    check(!c.sent(ch) && c.stats(5)==1 && c.review(4)==BM_CAN_NORMAL_MODE,
        "04.04 retained mailbox has no physical confirmation at caller timeout");
    c.ack(0);c.fault(8,0);c.fault(9,0);c.set(1,0);
    check(c.sent(ch),"fresh traffic on the original channel after the late confirmation");
    c.clean();
    c.fault(23,1);check(c.opened(d)==0,"open fixture without directional TX clear");ch=c.connected(d);
    c.fault(1,BM_ERROR_ILLOPERATION);check(c.ioctl(ch,CLEAR_RX_BUFFER,nullptr,nullptr)==0 && c.ioctl(ch,CLEAR_TX_BUFFER,nullptr,nullptr)==0,"old directional-clear unsupported falls back locally");check(c.sent(ch),"old-clear fallback retains a usable port");
    c.fault(1,0);c.clean();c.fault(23,0);
    check(c.opened(d)==0,"open cleanup/recovery fixture");ch=c.connected(d);
    c.fault(1,BM_ERROR_ILLOPERATION);check(c.ioctl(ch,CLEAR_TX_BUFFER,nullptr,nullptr)!=0,"supported TX clear propagates invalid operation");
    c.fault(1,0);check(c.ioctl(ch,CLEAR_TX_BUFFER,nullptr,nullptr)==0 && c.sent(ch),"failed clear can be retried on the original channel");
    c.fault(1,BM_ERROR_ILLPARAMVAL);check(c.ioctl(ch,CLEAR_TX_BUFFER,nullptr,nullptr)!=0,"real clear error propagates");c.fault(1,0);
    auto attempts=c.review(1);c.fault(3,1);check(wait([&]{return c.review(1)==attempts+1;}),"Bus-Off invokes native recovery");Sleep(300);check(c.review(1)==attempts+1,"one recovery attempt per episode");check(c.sent(ch),"positive ACK after recovery");
    attempts=c.review(1);c.fault(4,1);c.fault(3,1);
    check(wait([&]{return c.review(1)==attempts+1;}),"persistent Bus-Off first recovery attempt");
    Sleep(500);
    check(c.review(1)==attempts+1 && !c.sent(ch),"persistent Bus-Off rejects writes during backoff");
    c.fault(3,0);c.fault(4,0);
    check(wait([&]{return c.sent(ch);}),"cleared TXBO permits new writes on the original channel");
    check(c.review(1)==attempts+1,"clear status resumes without another reset");

    attempts=c.review(1);c.fault(4,1);c.fault(3,1);
    check(wait([&]{return c.review(1)==attempts+1;}),"new Bus-Off episode attempts recovery");
    Sleep(500);
    c.fault(4,0); // The peer is back, but the controller still needs an explicit reset.
    check(wait([&]{return c.review(1)==attempts+2;}),"TXBO persists until the recovery retry");
    check(wait([&]{return c.sent(ch);}),"retry restores writes on the original channel");
    checkRecoveredRx(c,ch);

    attempts=c.review(1);c.fault(2,BM_ERROR_BUSTIMEOUT);c.fault(3,1);
    check(wait([&]{return c.review(1)==attempts+1;}),"inject a native recovery failure");
    c.fault(3,0);
    check(wait([&]{return c.sent(ch);}) && c.review(1)==attempts+1,
        "a timed-out reset followed by verified normal timing allows original-handle transmission");
    c.fault(2,0);
    const auto clears=c.review(2);c.clean();check(c.review(2)==clears+1 && c.review(4)==BM_CAN_OFF_MODE,"Disconnect performs full clear and CAN-off");
    busOffIsolation(c);
    failedRecoveryKeepsSubmission(c,CAN);
    failedRecoveryKeepsSubmission(c,CAN,true);
    failedRecoveryKeepsSubmission(c,ISO15765);
    interruptedLegacyCompletion(c,false);
    interruptedLegacyCompletion(c,true);
    interruptedLegacyCompletion(c,false,true);
    recoverAfterClearingInterruptedTx(c,false,true);
    recoverAfterClearingInterruptedTx(c,true,true);
    recoverAfterClearingInterruptedTx(c,true,false);
    lateAckAfterLocalClear(c,false);
    lateAckAfterLocalClear(c,true);
    passiveRetirementKeepsQueue(c);
    recoveryAckProvenance(c);
    periodicRawWindow(c);
    for(bool losePeriodic : {false,true}) periodicRawLoss(c,losePeriodic);
    for(unsigned missing : {1u,9u,16u}) lostRawWindow(c,missing);
    recoveryWithResolvedMiddle(c);
    recoveryClockRestartAndClassicMode(c);
    invalidRecoveryStatus(c);
    recoveryRequiresNormalMode(c);
    rawClearAfterSecondAck(c);
    for(auto last:{LastClear::Explicit,LastClear::Passive,LastClear::Retry}) repeatedRawClear(c,last);
    deviceLossWhileWaitingForCapacity(c);
    legacyRecoveryReleasesAsyncAck(c);
    initialTimestampRetry(c);
    c.topology(2,32,0);check(c.opened(d,identity(1,31).c_str())==0,"enumeration grows to final 32-port device channel");c.clean();c.topology(2,32,1);check(c.opened(d,identity(1,31).c_str())==0,"physical identity survives enumeration reorder");c.clean();
    check(c.stats(0)==0 && c.stats(1)==0,"all test handles closed, no read after close");
}
}
void savedPortCases(Client& c,const std::wstring& folder,HKEY root) {
    const std::wstring provider=L"\\BUSMUST - BMJ2534";
    const auto endpoint=L"Software\\PassThruSupport.04.04"+provider;
    const auto backend=L"Software\\PassThruSupport.05.00"+provider;
    const auto library=sizeof(void*)==8 ? L"BMJ2534V0500_64.dll" : L"BMJ2534V0500_32.dll";
    auto put=[&](const std::wstring& key,const wchar_t* name,const std::wstring& value) {
        check(RegSetKeyValueW(root,key.c_str(),name,REG_SZ,value.c_str(),static_cast<DWORD>((value.size()+1)*sizeof(wchar_t)))==ERROR_SUCCESS,
              "register isolated compatibility provider");
    };
    put(endpoint,L"FunctionLibrary",folder+L"BMJ2534Endpoint.dll");
    put(endpoint,L"BUSMUSTInstallationId",L"test");
    put(endpoint,L"BUSMUSTBackend",library);
    put(backend,L"FunctionLibrary",folder+library);
    put(backend,L"BUSMUSTInstallationId",L"test");
    put(backend,L"Vendor",L"BUSMUST");
    put(backend,L"BUSMUSTAdapterContract",L"queue-v1");
    c.topology(1,1,0);
    reset(("v4;manual;"+identity()+";1;80;75").c_str());
    check(RegOverridePredefKey(HKEY_LOCAL_MACHINE,root)==ERROR_SUCCESS,"isolate compatibility discovery");
    unsigned long device=0;
    const auto result=symbol<decltype(c.open)>(c.endpoint,"PassThruOpen")(nullptr,&device);
    check(RegOverridePredefKey(HKEY_LOCAL_MACHINE,nullptr)==ERROR_SUCCESS,"restore machine registry");
    check(!result && GetModuleHandleW(library),"open saved port through the 05.00 adapter");
    reset("v2;auto;0"); // Changes after Open must not replace this device's defaults.
    const auto connect=symbol<decltype(c.connect)>(c.endpoint,"PassThruConnect");
    const auto ioctl=symbol<decltype(c.ioctl)>(c.endpoint,"PassThruIoctl");
    // A timed 04.04 call forwarded to 05.00 must never cancel its neighbour.
    const auto write=symbol<decltype(c.write)>(c.endpoint,"PassThruWriteMsgs");
    for(bool blockingFirst:{false,true}) {
        unsigned long ch=0,first=1,second=1;
        check(!connect(device,CAN,0,500000,&ch),"connect raw compatibility channel");
        PASSTHRU_MSG a={};a.ProtocolID=CAN;a.DataSize=5;a.Data[3]=0x31;
        auto b=a;b.Data[4]=1;
        c.set(1,1);
        const auto before=c.stats(2);
        long head=ERR_FAILED;
        std::thread writer([&]{head=write(ch,&a,&first,blockingFirst ? 300 : 0);});
        const bool pending=wait([&]{return c.stats(5)==1;});
        const auto tail=write(ch,&b,&second,blockingFirst ? 0 : 120);
        writer.join();
        check(pending && (blockingFirst ? head==ERR_TIMEOUT && !first && !tail && second==1
                                       : tail==ERR_TIMEOUT && !second && !head && first==1),
              "only the timed compatibility write expires");
        check(wait([&]{return c.stats(5)==1 && c.stats(2)==before+(blockingFirst ? 2u : 1u);}),
              "the unrelated async job survives without submitting a cancelled successor");
        c.set(1,0);c.ack(0);
        check(!symbol<decltype(c.disconnect)>(c.endpoint,"PassThruDisconnect")(ch),"disconnect after cancellation");
    }
    for(auto protocol:{CAN_PS,FD_CAN_PS,CAN_FD_PS,ISO15765_PS,FD_ISO15765_PS,ISO15765_FD_PS}) {
        unsigned long channel=0;
        check(!connect(device,protocol,0,500000,&channel),"connect before setting pins");
        SCONFIG item={HS_CAN_TERMINATION,0};
        SCONFIG_LIST list={1,&item};
        check(!ioctl(channel,GET_CONFIG,&list,nullptr) && item.Value==3,"first read returns saved 120 ohms");
        if(protocol==CAN_PS) {
            item={BIT_SAMPLE_POINT,0};
            check(!ioctl(channel,GET_CONFIG,&list,nullptr) && item.Value==80,"first read returns saved Classic sampling");
        }
        if(protocol==CAN_FD_PS || protocol==ISO15765_FD_PS) {
            item={CAN_FD_TERMINATION,0};
            check(!ioctl(channel,GET_CONFIG,&list,nullptr) && item.Value==1,"GM termination uses 0/1");
        }
        item={HS_CAN_TERMINATION,0};
        check(!ioctl(channel,SET_CONFIG,&list,nullptr),"defer termination override");
        item.Value=3;
        check(!ioctl(channel,GET_CONFIG,&list,nullptr) && !item.Value,"pending override wins before pins");
        check(!symbol<decltype(c.disconnect)>(c.endpoint,"PassThruDisconnect")(channel),"disconnect deferred port");
    }
    check(!symbol<decltype(c.close)>(c.endpoint,"PassThruClose")(device),"close compatibility device");
}
void missingCancelWriteCases(const std::wstring& folder) {
    Client client(folder);
    check(!GetProcAddress(client.mock,"BM_CancelWrite"),"legacy companion omits the cancellation export");
    client.topology(1,1,0);
    unsigned long device=0;
    check(client.opened(device,identity().c_str())==STATUS_NOERROR,"04.04 opens without the optional export");
    const auto channel=client.connected(device);
    check(client.sent(channel),"04.04 sends with the legacy companion");
    const auto attempts=client.review(1);
    client.fault(3,1);
    check(wait([&]{return client.review(1)>attempts;}) && client.sent(channel),
          "04.04 resumes on the original handle when directional clear succeeds");
    client.clean();

    const auto provider=LoadLibraryExW((folder+(sizeof(void*)==8 ? L"BMJ2534V0500_64.dll" : L"BMJ2534V0500_32.dll")).c_str(),
                                       nullptr,LOAD_WITH_ALTERED_SEARCH_PATH);
    check(provider!=nullptr,"load 05.00 with the legacy companion");
    const auto scan=symbol<long(WINAPI*)(unsigned long*)>(provider,"PassThruScanForDevices");
    unsigned long devices=0;
    check(scan(&devices)==ERR_DEVICE_NOT_CONNECTED && devices==0,"05.00 scan requires the cancellation export");
    char detail[256]={};
    const auto lastError=symbol<decltype(&PassThruGetLastError)>(provider,"PassThruGetLastError");
    check(lastError(detail)==STATUS_NOERROR && strstr(detail,"BM_CancelWrite"),"05.00 identifies the missing export");
    FreeLibrary(provider);
}

#ifndef _WIN64
// Each launch gets a fresh process because the endpoint caches its first route.
// B is an isolated second copy of the test provider with its own handle table.
void sessionCase(const std::wstring& folder,HKEY root,const std::wstring& mode) {
    const bool managed=mode==L"managed",invalid=mode==L"invalid";
    const char token[]="0123456789abcdef0123456789abcdef";
    SetEnvironmentVariableA("J2534_INCA_SESSION",managed?token:invalid?"expired":nullptr);
    HANDLE mapping=nullptr;
    if(managed) {
        const auto name=L"Local\\J2534.INCA.1."+std::to_wstring(GetCurrentProcessId());
        mapping=CreateFileMappingW(INVALID_HANDLE_VALUE,nullptr,PAGE_READWRITE,0,32,name.c_str());
        check(mapping && GetLastError()!=ERROR_ALREADY_EXISTS,"create private launch record");
        auto data=MapViewOfFile(mapping,FILE_MAP_WRITE,0,0,32);
        check(data!=nullptr,"map launch record");
        memcpy(data,token,32);
        UnmapViewOfFile(data);
    }
    Client c(folder);
    c.topology(1,1,0);
    reset(("v4;manual;"+identity()+";0;75;75").c_str());
    check(!RegOverridePredefKey(HKEY_LOCAL_MACHINE,root),"isolate installed backend catalog");
    unsigned long device=0;
    const auto result=symbol<decltype(c.open)>(c.endpoint,"PassThruOpen")(nullptr,&device);
    check(!RegOverridePredefKey(HKEY_LOCAL_MACHINE,nullptr),"restore backend catalog");
    if(invalid) {
        char error[80]={};
        check(result==ERR_FAILED && !device,"invalid session cannot fall back to A");
        check(!symbol<decltype(&PassThruGetLastError)>(c.endpoint,"PassThruGetLastError")(error) &&
            !strcmp(error,"Invalid INCA session. Please restart INCA from the original launcher."),"session recovery advice");
        return;
    }
    check(!result && device,"open route");
    for(int i=0;i<2;++i) {
        unsigned long channel=0;
        check(!symbol<decltype(c.connect)>(c.endpoint,"PassThruConnect")(device,CAN,0,500000,&channel),"connect route");
        char firmware[80]={},dll[80]={},api[80]={};
        auto provider=managed?GetModuleHandleW(L"J2534IncaBridge.dll"):c.core;
        check(provider && !symbol<decltype(c.version)>(provider,"PassThruReadVersion")(device,firmware,dll,api),
              "selected provider owns the device on first connection and reconnect");
        if(managed) check(c.version(device,firmware,dll,api)!=0,"A has no managed handle");
        check(!symbol<decltype(c.disconnect)>(c.endpoint,"PassThruDisconnect")(channel),"disconnect route");
    }
    check(!symbol<decltype(c.close)>(c.endpoint,"PassThruClose")(device),"close route");
    // The test provider's log writer retains its own reference until its queue drains.
    check(wait([] { return !GetModuleHandleW(L"J2534IncaBridge.dll"); }),"release managed provider");
    if(mapping) CloseHandle(mapping);
}
#endif

int wmain(int argc,wchar_t** argv) {
    try {
        wchar_t path[32768]={};const auto length=GetModuleFileNameW(nullptr,path,_countof(path));check(length && length<_countof(path),"resolve exact test runtime");
        const auto folder=std::wstring(path,length).substr(0,std::wstring(path,length).find_last_of(L"\\/")+1);
        const auto log=folder+L"test-local-appdata";CreateDirectoryW(log.c_str(),nullptr);SetEnvironmentVariableW(L"LOCALAPPDATA",log.c_str());
        Isolation registry;
#ifndef _WIN64
        if(argc==3 && !wcscmp(argv[1],L"--session")) {
            sessionCase(folder,registry.root,argv[2]);
            return 0;
        }
#endif
        {
            Client client(folder);cases(client);samplingCases(client);revision05Cases(client,folder);
            savedPortCases(client,folder,registry.root);
        }
        if(argc==2 && wcscmp(argv[1],L"--check-legacy-runtime")==0)
            missingCancelWriteCases(folder+L"without-cancel-write\\");
        printf("PASS %u checks; %u-bit mock-only regression; no hardware or INCA claim\n",checks,static_cast<unsigned>(sizeof(void*)*8));return 0;
    } catch(const std::exception& error) {fprintf(stderr,"FAIL after %u checks: %s\n",checks,error.what());return 1;}
}
