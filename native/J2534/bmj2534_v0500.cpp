// SAE J2534 05.00 entry points. Both ABI shells use the same CAN transport.
#include "bmj2534_v0500.h"
#include "bmj2534_backend.h"
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <vector>

namespace {
using U=unsigned long;
using bmj::Resources05;
using bmj::Message05;
#pragma pack(push,1)
struct Device05 {
    char name[80];
    U available, compatibility, media, speed, quality, strength;
};
struct ResourceSupport05 { U protocol; Resources05 resources; U supported; };
#pragma pack(pop)
static_assert(sizeof(Device05)==104,"Device discovery ABI");
constexpr U resourceInfo=0x8010;
constexpr U busOn=0x0f, wiredMedia=2;
constexpr long bufferTooSmall=0x23;
constexpr long nullRequired=0x1c;
struct Port {
    Device05 device{};
    std::string identity;
};
std::mutex scanMutex;
std::vector<Port> scan;
size_t scanPosition=0;

long error(long code,const char* description) { return bmj::interfaceError(code,description); }
template<class F> long guarded(F f) {
    try { return f(); }
    catch(const std::bad_alloc&) { return error(ERR_EXCEEDED_LIMIT,"Not enough memory"); }
    catch(...) { return error(ERR_FAILED,"J2534 interface failure"); }
}

long enumerate(std::vector<Port>& result) {
    std::vector<BM_ChannelInfoTypeDef> ports;
    std::vector<std::string> busy;
    long status=bmj::enumeratePassThruPorts(ports,busy);
    if(status) return status;
    for(const auto& info:ports) {
        Port port;
        port.identity=bmj::identity(info);
        // Use the fixed hardware identity independently of display order and USB location.
        const int written=snprintf(port.device.name,sizeof(port.device.name),"BM %.*s CH%u [%s]",
            static_cast<int>(sizeof(info.sn)),info.sn,static_cast<unsigned>(info.port)+1,port.identity.c_str());
        if(written<0 || written>=static_cast<int>(sizeof(port.device.name)))
            return error(ERR_FAILED,"The channel name exceeds the standard device name limit");
        port.device.available=std::find(busy.begin(),busy.end(),port.identity)==busy.end() ? 1 : 2;
        port.device.compatibility=0; // The enumeration API does not qualify firmware compatibility.
        port.device.media=wiredMedia;
        port.device.quality=port.device.strength=0xffffffffUL;
        result.push_back(port);
    }
    std::sort(result.begin(),result.end(),[](const Port& a,const Port& b){return a.identity<b.identity;});
    return STATUS_NOERROR;
}

long importMessage(const Message05& source,PASSTHRU_MSG& target) {
    if(!source.data) return error(ERR_NULL_PARAMETER,"Missing message buffer");
    const size_t maximum=source.protocol==bmj::ISO15765_LOGICAL ? sizeof(target.Data) : 68;
    if(source.length>source.capacity || source.length>maximum)
        return error(ERR_INVALID_MSG,"Invalid message length");
    target.ProtocolID=source.protocol;
    target.TxFlags=source.flags;
    target.DataSize=source.length;
    target.ExtraDataIndex=source.extra;
    memcpy(target.Data,source.data,source.length);
    return STATUS_NOERROR;
}
bool pinsSupported(const Resources05& resources) {
    return resources.connector==1 && resources.count>=2 && resources.list &&
           resources.list[0]==6 && resources.list[1]==14;
}
long unsupported() { return error(ERR_NOT_SUPPORTED,"Not supported by the physical CAN profile"); }
} // namespace

extern "C" {
long WINAPI Scan05(U* count) {
    if(!count) return error(ERR_NULL_PARAMETER,"Missing device count");
    *count=0;
    return guarded([&]() -> long {
        std::lock_guard<std::mutex> lock(scanMutex);
        scan.clear(); scanPosition=0;
        std::vector<Port> next;
        const long result=enumerate(next);
        if(result) return result;
        scan.swap(next);
        *count=static_cast<U>(scan.size());
        return STATUS_NOERROR;
    });
}
long WINAPI Next05(Device05* output) {
    if(!output) return error(ERR_NULL_PARAMETER,"Missing device information buffer");
    return guarded([&]() -> long {
        std::lock_guard<std::mutex> lock(scanMutex);
        if(scanPosition>=scan.size()) return error(ERR_BUFFER_EMPTY,"End of scanned device list");
        *output=scan[scanPosition++].device;
        return STATUS_NOERROR;
    });
}
long WINAPI Open05(void* name,U* id) {
    if(!id) return error(ERR_NULL_PARAMETER,"Missing device ID output");
    *id=0;
    if(!name) return error(ERR_NULL_PARAMETER,"Missing device name");
    const char* selected=static_cast<const char*>(name);
    if(strncmp(selected,"J2534-2:",8)!=0 && strncmp(selected,"J2534-1:",8)!=0)
        return error(ERR_NOT_SUPPORTED,"Specify the J2534 API designation before the device name");
    selected+=8;
    if(!*selected) return PassThruOpen(nullptr,id);
    return guarded([&]() -> long {
        // Discovery clients open each reported name to query its resources.
        // Resolve the name from the last scan, then let the hardware open
        // validate presence and ownership without enumerating the bus twice.
        std::string identity;
        {
            std::lock_guard<std::mutex> lock(scanMutex);
            const auto match=std::find_if(scan.begin(),scan.end(),[&](const Port& p) {
                return strcmp(p.device.name,selected)==0 || p.identity==selected;
            });
            if(match!=scan.end()) identity=match->identity;
        }
        if(!identity.empty()) return PassThruOpen(const_cast<char*>(identity.c_str()),id);
        // Saved application names can also be opened before the first scan.
        std::vector<Port> ports;
        const long result=enumerate(ports);
        if(result) return result;
        for(auto& port:ports) {
            if(strcmp(port.device.name,selected)==0 || port.identity==selected)
                return PassThruOpen(const_cast<char*>(port.identity.c_str()),id);
        }
        return error(ERR_DEVICE_NOT_CONNECTED,"The requested named channel is absent");
    });
}
static long connectRaw(U device,U protocol,U flags,U rate,Resources05 resources,U* output,bool listenOnly) {
    if(!output) return error(ERR_NULL_PARAMETER,"Missing channel ID output");
    *output=0;
    if(protocol!=CAN && protocol!=FD_CAN_PS) return error(ERR_INVALID_PROTOCOL_ID,"Only raw CAN and FD CAN are supported");
    if(!resources.list) return error(ERR_NULL_PARAMETER,"Missing connector resources");
    const bool fd=protocol==FD_CAN_PS;
    if(resources.count!=(fd ? 3u : 2u) || !pinsSupported(resources))
        return error(ERR_PIN_INVALID,"Use pins 6 and 14 on the selected port");
    return bmj::connectPhysicalChannel(device,protocol,flags,rate,output,true,fd ? resources.list[2] : 0,false,listenOnly);
}
long WINAPI Connect05(U device,U protocol,U flags,U rate,Resources05 resources,U* output) {
    return connectRaw(device,protocol,flags,rate,resources,output,false);
}
// Optional vendor entry. The standard 05.00 flag set and Connect05 ABI remain unchanged.
extern "C" long WINAPI J2534ExtConnectListenOnlyV1(U device,U protocol,U flags,U rate,Resources05 resources,U* output) {
    return connectRaw(device,protocol,flags,rate,resources,output,true);
}
static long queue05(U channel,Message05* input,U* count,bool exclusiveWrite) {
    if(!count) return error(ERR_NULL_PARAMETER,"Missing message count");
    const U requested=*count; *count=0;
    if(!input) return error(ERR_NULL_PARAMETER,"Missing messages");
    for(U i=0;i<requested;++i) {
        PASSTHRU_MSG message{};
        long result=importMessage(input[i],message);
        if(result) return result;
        U written=1;
        result=bmj::queueMessage05(channel,message,input[i].handle,&written,exclusiveWrite);
        *count+=written;
        if(result) return result;
    }
    return STATUS_NOERROR;
}
long WINAPI Queue05(U channel,Message05* input,U* count) {
    return queue05(channel,input,count,false);
}
extern "C" long WINAPI BMJ2534QueueExclusiveV1(U channel,Message05* input,U* count) {
    return queue05(channel,input,count,true);
}
long WINAPI Read05(U channel,Message05* output,U* count,U timeout) {
    if(!count) return error(ERR_NULL_PARAMETER,"Missing message count");
    const U requested=*count; *count=0;
    if(!output) return error(ERR_NULL_PARAMETER,"Missing messages");
    bool overflow=false;
    const ULONGLONG start=GetTickCount64();
    for(U i=0;i<requested;++i) {
        auto& dest=output[i];
        if(!dest.data) return error(ERR_NULL_PARAMETER,"Missing receive buffer");
        PASSTHRU_MSG message{};
        U received=1;
        const ULONGLONG elapsed=GetTickCount64()-start;
        U handle=0;
        const long result=bmj::readMessage05(channel,message,handle,&received,elapsed<timeout ? timeout-static_cast<U>(elapsed) : 0,overflow);
        if(received) {
            // Status bits 4 and 5 differ between the revisions.
            dest.protocol=message.ProtocolID; dest.handle=handle;
            dest.status=message.RxStatus;
            if(message.ProtocolID!=bmj::ISO15765_LOGICAL && (dest.status&ERROR_IND))
                dest.status=(dest.status&~ERROR_IND)|0x20u;
            if(result==ERR_BUFFER_OVERFLOW) dest.status|=0x40u;
            if(message.DataSize>sizeof(message.Data)) return error(ERR_INVALID_MSG,"Invalid received length");
            dest.flags=message.TxFlags; dest.timestamp=message.Timestamp; dest.extra=message.ExtraDataIndex;
            dest.length=message.DataSize;
            memcpy(dest.data,message.Data,(std::min)(dest.capacity,dest.length));
            ++*count;
            if(dest.length>dest.capacity) return error(bufferTooSmall,"Receive buffer is too small");
        }
        // An empty follow-up poll must not replace the overflow in GetLastError.
        if(!timeout && received && result==ERR_BUFFER_OVERFLOW) {
            overflow=true;
            continue;
        }
        if(overflow && result==ERR_BUFFER_EMPTY) break;
        if(result==ERR_BUFFER_EMPTY && *count)
            return timeout ? error(ERR_TIMEOUT,"Timed out before the requested message count was available") : STATUS_NOERROR;
        if(result) return result;
        if(!received) break;
    }
    return overflow ? ERR_BUFFER_OVERFLOW : STATUS_NOERROR;
}
long WINAPI StartFilter05(U channel,U type,Message05* mask,Message05* pattern,U* id) {
    if(!mask || !pattern || !id) return error(ERR_NULL_PARAMETER,"Missing filter input or output");
    PASSTHRU_MSG m{},p{};
    long result=importMessage(*mask,m);
    if(!result) result=importMessage(*pattern,p);
    return result ? result : PassThruStartMsgFilter(channel,type,&m,&p,nullptr,id);
}
long WINAPI StartPeriodic05(U channel,Message05* source,U* id,U interval) {
    if(!source) return error(ERR_NULL_PARAMETER,"Missing periodic message");
    PASSTHRU_MSG message{};
    const long result=importMessage(*source,message);
    return result ? result : bmj::startPeriodicMessage05(channel,message,id,interval,source->handle);
}
long WINAPI StopPeriodic05(U channel,U id) { return bmj::stopPeriodicMessage05(channel,id); }
long WINAPI Version05(U device,char* firmware,char* library,char* api) {
    const long result=PassThruReadVersion(device,firmware,library,api);
    if(!result) strcpy_s(api,80,"05.00");
    return result;
}
long WINAPI Ioctl05(U target,U function,void* input,void* output) {
    if(function==busOn) {
        if(input || output) return error(nullRequired,"BUS_ON takes no input or output");
        return guarded([&]{ return bmj::busOn(target); });
    }
    if(function==resourceInfo) {
        if(!input || !output) return error(ERR_NULL_PARAMETER,"Missing resource information");
        auto& description=*static_cast<ResourceSupport05*>(output);
        SPARAM capability={description.protocol==CAN ? 6u : 0x4cu,0,0};
        SPARAM_LIST query={1,&capability};
        const long result=PassThruIoctl(target,GET_DEVICE_INFO,&query,nullptr);
        if(result) return result;
        description.supported=*static_cast<U*>(input)==0 && (description.protocol==CAN || description.protocol==FD_CAN_PS) &&
            description.resources.count==2 && pinsSupported(description.resources) && capability.Supported && capability.Value;
        return STATUS_NOERROR;
    }
    if(function==GET_DEVICE_INFO || function==GET_PROTOCOL_INFO) {
        if(!output || (function==GET_PROTOCOL_INFO && !input))
            return error(ERR_NULL_PARAMETER,"Missing capability query");
        auto& list=*static_cast<SPARAM_LIST*>(output);
        if(list.NumOfParams && !list.ParamPtr) return error(ERR_NULL_PARAMETER,"Missing capability parameters");
        if(list.NumOfParams>128) return error(ERR_EXCEEDED_LIMIT,"Too many capability parameters");
        const U protocol=function==GET_PROTOCOL_INFO ? *static_cast<U*>(input) : 0;
        SPARAM native[]={{6,0,0},{0x4c,0,0},{1,0,0}};
        SPARAM_LIST capabilities={3,native};
        const long result=PassThruIoctl(target,GET_DEVICE_INFO,&capabilities,nullptr);
        if(result) return result;
        const bool logical=protocol==bmj::ISO15765_LOGICAL;
        if(function==GET_PROTOCOL_INFO && !logical && protocol!=CAN && (protocol!=FD_CAN_PS || !native[1].Value))
            return error(ERR_INVALID_PROTOCOL_ID,"Unsupported physical protocol");
        for(U i=0;i<list.NumOfParams;++i) {
            auto& item=list.ParamPtr[i];
            item.Supported=0;
            if(function==GET_DEVICE_INFO) {
                if(item.Parameter==1) { item=native[2]; continue; }
                const bool present=item.Parameter==6 || item.Parameter==7 || (item.Parameter==0x4c && native[1].Value);
                if(present && (item.Value==1 || item.Value==0x10000u)) {
                    item.Supported=1;
                    item.Value=0x10000u | (item.Value==1 ? 1u : 0u);
                }
            } else {
                switch(item.Parameter) {
                    case 2: case 3: item.Value=logical ? 0 : 10; break;
                    case 4: item.Value=logical ? 5 : (protocol==FD_CAN_PS ? 68u : 12u); break;
                    case 6: item.Value=logical ? (native[1].Value ? 66u : 11u) : (protocol==FD_CAN_PS ? 68u : 12u); break;
                    case 5: item.Value=10; break;
                    default: continue;
                }
                item.Supported=1;
            }
        }
        return STATUS_NOERROR;
    }
    if(function==GET_CONFIG || function==SET_CONFIG || function==CLEAR_RX_BUFFER ||
       function==CLEAR_TX_BUFFER || function==CLEAR_MSG_FILTERS || function==CLEAR_PERIODIC_MSGS) {
        bool handled=false;
        const long result=bmj::logicalIoctl(target,function,static_cast<SCONFIG_LIST*>(input),handled);
        if(handled || result) return result;
    }
    if(function==GET_CONFIG || function==SET_CONFIG) {
        if(!input) return error(ERR_NULL_PARAMETER,"Missing channel configuration");
        auto& list=*static_cast<SCONFIG_LIST*>(input);
        if(list.NumOfParams && !list.ConfigPtr) return error(ERR_NULL_PARAMETER,"Missing channel parameters");
        if(list.NumOfParams>128) return error(ERR_EXCEEDED_LIMIT,"Too many channel parameters");
        std::array<SCONFIG,128> translated{};
        for(U i=0;i<list.NumOfParams;++i) {
            translated[i]=list.ConfigPtr[i];
            switch(translated[i].Parameter) {
                case 0x31: translated[i].Parameter=LOOPBACK; break;
                case DATA_RATE: case FD_CAN_DATA_PHASE_RATE: case HS_CAN_TERMINATION: case BIT_SAMPLE_POINT: break;
                default: return error(ERR_NOT_SUPPORTED,"Unsupported 05.00 channel parameter");
            }
        }
        SCONFIG_LIST converted{list.NumOfParams,translated.data()};
        const long result=PassThruIoctl(target,function,&converted,nullptr);
        if(!result && function==GET_CONFIG)
            for(U i=0;i<list.NumOfParams;++i) list.ConfigPtr[i].Value=translated[i].Value;
        return result;
    }
    if(function==CLEAR_TX_BUFFER || function==CLEAR_RX_BUFFER || function==CLEAR_MSG_FILTERS || function==CLEAR_PERIODIC_MSGS)
        return PassThruIoctl(target,function,input,output);
    return unsupported();
}
long WINAPI LogicalConnect05(U parent,U protocol,U flags,void* descriptor,U* output) {
    return bmj::connectLogicalChannel(parent,protocol,flags,static_cast<const bmj::Iso15765Descriptor*>(descriptor),output);
}
long WINAPI LogicalDisconnect05(U channel) { return bmj::disconnectLogicalChannel(channel); }
long WINAPI BMJ2534CheckRuntimeV1() {
    bmj::Api probe;
    const auto result=guarded([&] {
        std::string error;
        return probe.bindCompanion(error) ? STATUS_NOERROR : ERR_DEVICE_NOT_CONNECTED;
    });
    probe.unload();
    return result;
}
// The 04.04 timing ABI can be called before J1962_PINS is set. Keep this
// optional route off the bus until the compatibility caller activates pins.
long WINAPI BMJ2534PreparePortV1(U device,U flags,U nominal,U data,U* port) {
    return bmj::connectPhysicalChannel(device,FD_CAN_PS,flags,nominal,port,true,data,true);
}
long WINAPI BMJ2534ActivatePortV1(U port,SCONFIG_LIST* properties) {
    return PassThruIoctl(port,SET_CONFIG,properties,nullptr);
}
long WINAPI BMJ2534ConnectCompatIsoV1(U parent,const bmj::Iso15765Descriptor* descriptor,U options,U* output) {
    if(options & ~(bmj::IgnoreRxPriority|bmj::ReceiveOnly|bmj::GmIndications|bmj::LegacyFlowFilter|bmj::TransmitOnly)) return ERR_INVALID_FLAGS;
    return bmj::connectLogicalChannel(parent,bmj::ISO15765_LOGICAL,1,descriptor,output,options);
}
long WINAPI BMJ2534CancelMessageV1(U channel,U handle) { return bmj::cancelMessage05(channel,handle); }
long WINAPI Voltage05(U,Resources05,U) { return unsupported(); }
long WINAPI Select05(void*,U,U) { return unsupported(); }
}
