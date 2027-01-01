#include "bmj2534_compat05.h"
#include "bmj2534_timing.h"
#include "bmj2534_isotp.h"
#include <algorithm>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <cstring>
#include <string>
#include <vector>

// Presence identifies an endpoint that marks synchronous raw writes.
extern "C" __declspec(dllexport) void __cdecl BMJ2534MarksExclusiveV1() {}

namespace {
using U=unsigned long;
using bmj::Message05;
using bmj::Resources05;
constexpr U iso05=bmj::ISO15765_LOGICAL;
constexpr U addressFlags=CAN_29BIT_ID|ISO15765_ADDR_TYPE;
constexpr U busOn=0x0f, linkError=0x20, txSuccess=0x08, txFailure=0x200;
constexpr size_t queueLimit=256;

using Connect05=long (WINAPI*)(U,U,U,U,Resources05,U*);
using Queue05=long (WINAPI*)(U,Message05*,U*);
using Read05=long (WINAPI*)(U,Message05*,U*,U);
using Filter05=long (WINAPI*)(U,U,Message05*,Message05*,U*);
using Periodic05=long (WINAPI*)(U,Message05*,U*,U);
using Ioctl05=decltype(&PassThruIoctl);

template<class Fn> Fn entry(HMODULE module,const char* name) {
    return reinterpret_cast<Fn>(GetProcAddress(module,name));
}
struct Conversation {
    U id;
    PASSTHRU_MSG remote;
};
struct Completion {
    PASSTHRU_MSG message;
    bool wait=false, ready=false;
    long status=ERR_TIMEOUT;
};
struct PeriodicRequest { U target, handle; PASSTHRU_MSG message; };
struct Channel {
    U physical=0, owner=0, protocol=0, flags=0, nominal=0, dataRate=0, loopback=0;
    U unfiltered=0;
    U pendingDisconnect=0, prepared=0;
    U nextHandle=1;
    bool closed=false, linkDown=false, overflow=false;
    std::mutex mutex;
    std::map<U,Conversation> conversations;
    std::map<U,PeriodicRequest> periodic;
    std::map<U,U> pendingPhysicalConfig;
    std::map<U,U> isoSettings;
    std::map<U,Completion> pending;
    std::deque<PASSTHRU_MSG> received;
};
struct Channels {
    std::mutex mutex;
    U next=0x80000000;
    std::map<U,std::shared_ptr<Channel>> values;
};
Channels& channels() { static Channels* state=new Channels; return *state; }
std::shared_ptr<Channel> channel(U id) {
    auto& state=channels();
    std::lock_guard<std::mutex> lock(state.mutex);
    auto found=state.values.find(id);
    return found==state.values.end() ? nullptr : found->second;
}
bool gm(U protocol) { return protocol==CAN_FD_PS || protocol==ISO15765_FD_PS; }
bool fd(U protocol) { return gm(protocol) || protocol==FD_CAN_PS || protocol==FD_ISO15765_PS; }
bool iso(U protocol) { return protocol==ISO15765 || protocol==ISO15765_PS || protocol==ISO15765_FD_PS || protocol==FD_ISO15765_PS; }
U physicalProtocol(U protocol) { return fd(protocol) ? FD_CAN_PS : CAN; }
U messageProtocol(U protocol) { return iso(protocol) ? iso05 : physicalProtocol(protocol); }
U to05Flags(U protocol,U flags) {
    if(!gm(protocol)) return flags;
    U result=flags&~(CAN_FD_FORMAT|CAN_FD_BRS|CAN_FD_ESI);
    if(flags&CAN_FD_FORMAT) result|=FD_CAN_FORMAT;
    if(flags&CAN_FD_BRS) result|=FD_CAN_BRS;
    if(flags&CAN_FD_ESI) result|=FD_CAN_ESI;
    return result;
}
U from05Flags(U protocol,U flags) {
    if(!gm(protocol)) return flags;
    U result=flags&~(FD_CAN_FORMAT|FD_CAN_BRS|FD_CAN_ESI);
    if(flags&FD_CAN_FORMAT) result|=CAN_FD_FORMAT;
    if(flags&FD_CAN_BRS) result|=CAN_FD_BRS;
    if(flags&FD_CAN_ESI) result|=CAN_FD_ESI;
    return result;
}
Message05 to05(PASSTHRU_MSG& message,U protocol,U handle=0) {
    return {messageProtocol(protocol),handle,0,to05Flags(protocol,message.TxFlags),
            0,message.DataSize,message.ExtraDataIndex,message.Data,sizeof(message.Data)};
}
void pushReceived(Channel& ch,const PASSTHRU_MSG& message) {
    if(ch.received.size()<queueLimit) ch.received.push_back(message);
    else ch.overflow=true;
}
long connectPhysical(HMODULE module,Channel& ch) {
    if(ch.physical) return STATUS_NOERROR;
    if(fd(ch.protocol) && !ch.dataRate) return ERR_INVALID_IOCTL_VALUE;
    U pins[]={6,14,ch.dataRate};
    return entry<Connect05>(module,"PassThruConnect")(ch.owner,physicalProtocol(ch.protocol),ch.flags,ch.nominal,
                                                     {1,fd(ch.protocol) ? 3u : 2u,pins},&ch.physical);
}
void indicate(Channel& ch,const PASSTHRU_MSG& sent,const Message05& message) {
    PASSTHRU_MSG indication=sent;
    indication.Timestamp=message.timestamp;
    indication.RxStatus=TX_MSG_TYPE|from05Flags(ch.protocol,message.flags);
    indication.RxStatus|=sent.TxFlags&(addressFlags|CAN_FD_FORMAT|CAN_FD_BRS|FD_CAN_FORMAT|FD_CAN_BRS);
    indication.TxFlags=0;
    if(iso(ch.protocol)) {
        auto alert=indication;
        alert.RxStatus|=TX_INDICATION;
        alert.DataSize=4+((alert.RxStatus&ISO15765_ADDR_TYPE)!=0);
        alert.ExtraDataIndex=0;
        pushReceived(ch,alert);
    }
    if(ch.loopback) {
        indication.ExtraDataIndex=indication.DataSize;
        pushReceived(ch,indication);
    }
}
U nextHandle(Channel& ch) {
    U handle;
    do {
        handle=ch.nextHandle++;
    } while(!handle || ch.pending.count(handle) || std::any_of(ch.periodic.begin(),ch.periodic.end(),
            [handle](const auto& item){ return item.second.handle==handle; }));
    return handle;
}
void complete(Channel& ch,const Message05& message) {
    if(!message.handle) return;
    const bool succeeded=(message.status&txSuccess)!=0;
    auto found=ch.pending.find(message.handle);
    if(found==ch.pending.end()) {
        if(succeeded) for(const auto& item:ch.periodic) if(item.second.handle==message.handle) {
            indicate(ch,item.second.message,message);
            break;
        }
        return;
    }
    auto& pending=found->second;
    if(pending.ready) return;
    pending.status=succeeded ? STATUS_NOERROR : ERR_TIMEOUT;
    pending.ready=true;
    if(succeeded) indicate(ch,pending.message,message);
    if(!pending.wait) ch.pending.erase(found);
}
long drainChannel(HMODULE module,Channel& ch,unsigned limit=32) {
    const auto read=entry<Read05>(module,"PassThruReadMsgs");
    for(unsigned i=0;i<limit;++i) {
        PASSTHRU_MSG message{};
        Message05 next{0,0,0,0,0,0,0,message.Data,sizeof(message.Data)};
        U count=1;
        const long result=read(ch.physical,&next,&count,0);
        if(result==ERR_BUFFER_OVERFLOW) ch.overflow=true;
        else if(result==ERR_BUFFER_EMPTY) break;
        else if(result) return result;
        if(!count) continue;
        if(next.status&(txSuccess|txFailure)) { complete(ch,next); continue; }
        if(next.status&linkError) {
            // The 05.00 backend broadcasts LINK_DOWN to every logical child.
            // One physical port owns both the recovery and the GM indication.
            if(next.protocol!=iso05 && next.length==4 && next.data[0]==0 && next.data[1]==0 &&
               next.data[2]==0 && next.data[3]==1) {
                ch.linkDown=true;
                if(gm(ch.protocol)) {
                    message.ProtocolID=ch.protocol; message.RxStatus=ERROR_IND;
                    message.Timestamp=next.timestamp; message.DataSize=4; message.Data[3]=2;
                    pushReceived(ch,message);
                }
            }
            continue;
        }
        if(iso(ch.protocol) && next.protocol!=iso05) continue;
        message.ProtocolID=ch.protocol;
        message.RxStatus=from05Flags(ch.protocol,next.status&~((gm(ch.protocol) && next.protocol!=iso05) ? 0x50u : 0x40u));
        message.Timestamp=next.timestamp;
        message.DataSize=next.length;
        message.ExtraDataIndex=next.extra;
        pushReceived(ch,message);
    }
    return STATUS_NOERROR;
}
long drain(HMODULE module,Channel& ch) {
    if(ch.closed) return ERR_INVALID_CHANNEL_ID;
    if(!ch.physical) return ERR_CHANNEL_IN_USE;
    long result=drainChannel(module,ch);
    if(result) return result;
    if(ch.linkDown) {
        result=entry<Ioctl05>(module,"PassThruIoctl")(ch.physical,busOn,nullptr,nullptr);
        if(!result) ch.linkDown=false;
    }
    return result;
}

long open(HMODULE module,void* name,U* id) {
    const auto openNative=entry<decltype(&PassThruOpen)>(module,"PassThruOpen");
    if(!name) {
        char configured[]="J2534-2:";
        return openNative(configured,id);
    }
    const auto selector=static_cast<const char*>(name);
    if(!strncmp(selector,"J2534-2:",8) || !strncmp(selector,"J2534-1:",8)) return openNative(name,id);
    if(!*selector) return ERR_FAILED;
    std::string translated="J2534-2:";
    translated+=selector;
    return openNative(const_cast<char*>(translated.c_str()),id);
}
long close(HMODULE module,U owner) {
    std::shared_ptr<Channel> active;
    U id=0;
    auto& state=channels();
    {
        std::lock_guard<std::mutex> lock(state.mutex);
        for(const auto& item:state.values) if(item.second->owner==owner) {
            id=item.first;
            active=item.second;
            break;
        }
    }
    if(!active) return entry<decltype(&PassThruClose)>(module,"PassThruClose")(owner);
    std::lock_guard<std::mutex> lock(active->mutex);
    const long result=entry<decltype(&PassThruClose)>(module,"PassThruClose")(owner);
    active->closed=true;
    std::lock_guard<std::mutex> stateLock(state.mutex);
    state.values.erase(id);
    return result;
}
long connect(HMODULE module,U owner,U protocol,U flags,U rate,U* id) {
    if(!id) return ERR_NULL_PARAMETER;
    *id=0;
    if(!iso(protocol) && protocol!=CAN && protocol!=CAN_PS && !fd(protocol)) return ERR_INVALID_PROTOCOL_ID;
    if(flags&~(CAN_29BIT_ID|CAN_ID_BOTH)) return ERR_INVALID_FLAGS;
    if(rate<1000 || rate%1000 || rate/1000>65535) return ERR_INVALID_BAUDRATE;
    auto active=std::make_shared<Channel>();
    active->owner=owner; active->protocol=protocol; active->flags=flags; active->nominal=rate;
    active->dataRate=gm(protocol) ? rate*10 : 0;
    if(iso(protocol)) {
        active->isoSettings.emplace(ISO15765_WFT_MAX,0);
        if(gm(protocol)) {
            active->isoSettings.emplace(0x2b,0xcc);
            active->isoSettings.emplace(0x2f,150000);
        }
    }
    auto& state=channels();
    std::lock_guard<std::mutex> lock(state.mutex);
    for(const auto& item:state.values) if(item.second->owner==owner) return ERR_CHANNEL_IN_USE;
    if(state.next==0xffffffffu) return ERR_EXCEEDED_LIMIT;
    const U handle=state.next++;
    state.values.emplace(handle,active);
    long result;
    if(protocol!=CAN && protocol!=ISO15765) {
        char firmware[80]{}, driver[80]{}, api[80]{};
        result=entry<decltype(&PassThruReadVersion)>(module,"PassThruReadVersion")(owner,firmware,driver,api);
    } else result=connectPhysical(module,*active);
    if(result) { state.values.erase(handle); return result; }
    *id=handle;
    return STATUS_NOERROR;
}
long disconnect(HMODULE module,U id) {
    const auto active=channel(id);
    if(!active) return ERR_INVALID_CHANNEL_ID;
    std::lock_guard<std::mutex> lock(active->mutex);
    if(active->closed) return ERR_INVALID_CHANNEL_ID;
    const U port=active->physical ? active->physical : (active->prepared ? active->prepared : active->pendingDisconnect);
    if(port) {
        const long result=entry<decltype(&PassThruDisconnect)>(module,"PassThruDisconnect")(port);
        if(result) return result;
    }
    active->closed=true;
    auto& state=channels();
    std::lock_guard<std::mutex> stateLock(state.mutex);
    state.values.erase(id);
    return STATUS_NOERROR;
}
long read(HMODULE module,U id,PASSTHRU_MSG* messages,U* count,U timeout) {
    if(!count || !messages) return ERR_NULL_PARAMETER;
    const U requested=*count;
    *count=0;
    const auto active=channel(id);
    if(!active) return ERR_INVALID_CHANNEL_ID;
    const auto start=GetTickCount64();
    std::unique_lock<std::mutex> lock(active->mutex);
    do {
        const long result=drain(module,*active);
        while(*count<requested && !active->received.empty()) {
            messages[(*count)++]=active->received.front();
            active->received.pop_front();
        }
        if(active->overflow) { active->overflow=false; return ERR_BUFFER_OVERFLOW; }
        if(result) return result;
        if(*count==requested || (!timeout && *count)) return STATUS_NOERROR;
        if(GetTickCount64()-start>=timeout) return *count ? ERR_TIMEOUT : ERR_BUFFER_EMPTY;
        lock.unlock(); Sleep(1); lock.lock();
    } while(true);
}
U destination(const Channel& active,const PASSTHRU_MSG& message) {
    if(!iso(active.protocol)) return active.physical;
    const U width=4+((message.TxFlags&ISO15765_ADDR_TYPE)!=0);
    if(message.DataSize<=width) return 0;
    for(const auto& item:active.conversations) {
        const auto& remote=item.second.remote;
        if((remote.TxFlags&addressFlags)==(message.TxFlags&addressFlags) && !memcmp(remote.Data,message.Data,width))
            return item.second.id;
    }
    return 0;
}
long connectLogical(HMODULE module,const Channel& ch,bmj::Iso15765Descriptor& descriptor,U& output,U options) {
    std::vector<SCONFIG> properties;
    for(const auto& setting:ch.isoSettings) properties.push_back({setting.first,setting.second});
    U child=0;
    using CompatConnect=long (WINAPI*)(U,const bmj::Iso15765Descriptor*,U,U*);
    const auto connect=entry<CompatConnect>(module,"BMJ2534ConnectCompatIsoV1");
    long result=connect(ch.physical,&descriptor,options,&child);
    if(result) return result==0x27 ? ERR_INVALID_MSG : result;
    if(!properties.empty()) {
        SCONFIG_LIST list{static_cast<U>(properties.size()),properties.data()};
        result=entry<Ioctl05>(module,"PassThruIoctl")(child,SET_CONFIG,&list,nullptr);
        if(result) {
            entry<decltype(&PassThruDisconnect)>(module,"PassThruLogicalDisconnect")(child);
            return result;
        }
    }
    output=child;
    return STATUS_NOERROR;
}
long transmitChannel(HMODULE module,Channel& active,const PASSTHRU_MSG& message,U& target,bool periodic=false) {
    target=(periodic && iso(active.protocol)) ? 0 : destination(active,message);
    if(target) return STATUS_NOERROR;
    if(!iso(active.protocol)) return ERR_CHANNEL_IN_USE;
    const U width=4+((message.TxFlags&ISO15765_ADDR_TYPE)!=0);
    if(message.DataSize<=width) return ERR_INVALID_MSG;
    if(!active.unfiltered) {
        bmj::Iso15765Descriptor descriptor{};
        descriptor.localFlags=message.TxFlags&addressFlags;
        descriptor.remoteFlags=to05Flags(active.protocol,message.TxFlags);
        memcpy(descriptor.localAddress,message.Data,width);
        memcpy(descriptor.remoteAddress,message.Data,width);
        const long result=connectLogical(module,active,descriptor,active.unfiltered,bmj::TransmitOnly);
        if(result) return result;
    }
    target=active.unfiltered;
    return STATUS_NOERROR;
}
long write(HMODULE module,U id,PASSTHRU_MSG* messages,U* count,U timeout) {
    if(!count || !messages) return ERR_NULL_PARAMETER;
    const U requested=*count;
    *count=0;
    const auto active=channel(id);
    if(!active) return ERR_INVALID_CHANNEL_ID;
    auto queue=timeout && !iso(active->protocol) ? entry<Queue05>(module,"BMJ2534QueueExclusiveV1") : nullptr;
    if(!queue) queue=entry<Queue05>(module,"PassThruQueueMsgs");
    const auto start=GetTickCount64();
    std::unique_lock<std::mutex> lock(active->mutex);
    for(U i=0;i<requested;++i) {
        if(timeout && GetTickCount64()-start>=timeout) return ERR_TIMEOUT;
        const long before=drain(module,*active);
        if(before) return before;
        auto& message=messages[i];
        if(message.ProtocolID!=active->protocol) return ERR_MSG_PROTOCOL_ID;
        U target=0;
        const long routed=transmitChannel(module,*active,message,target);
        if(routed) return routed;
        const bool confirm=timeout || active->loopback || iso(active->protocol);
        if(confirm && active->pending.size()>=queueLimit) return ERR_BUFFER_FULL;
        const U handle=confirm ? nextHandle(*active) : 0;
        auto translated=to05(message,active->protocol,handle);
        if(confirm) {
            Completion completion{};
            completion.message=message; completion.wait=timeout!=0;
            active->pending.emplace(handle,completion);
        }
        U queued=1;
        const long result=queue(target,&translated,&queued);
        if(result || !queued) {
            active->pending.erase(handle);
            return result==0x17 ? ERR_NO_FLOW_CONTROL : (result ? result : ERR_BUFFER_FULL);
        }
        if(!timeout) { ++*count; continue; }
        do {
            const long observed=drain(module,*active);
            auto& pending=active->pending.at(handle);
            if(pending.ready) {
                const long confirmed=pending.status;
                active->pending.erase(handle);
                if(confirmed) return confirmed;
                ++*count;
                break;
            }
            if(observed || GetTickCount64()-start>=timeout) {
                const auto cancel=entry<decltype(&PassThruStopPeriodicMsg)>(module,"BMJ2534CancelMessageV1");
                const long cancelled=cancel(target,handle);
                if(!cancelled) drain(module,*active);
                const bool acknowledged=pending.ready && pending.status==STATUS_NOERROR;
                active->pending.erase(handle);
                if(acknowledged) { ++*count; break; }
                if(cancelled) return cancelled;
                return observed ? observed : ERR_TIMEOUT;
            }
            lock.unlock(); Sleep(1); lock.lock();
        } while(true);
    }
    return STATUS_NOERROR;
}
long startFilter(HMODULE module,U id,U type,PASSTHRU_MSG* mask,PASSTHRU_MSG* pattern,PASSTHRU_MSG* flow,U* output) {
    if(!output || !mask || !pattern) return ERR_NULL_PARAMETER;
    *output=0;
    const auto active=channel(id);
    if(!active) return ERR_INVALID_CHANNEL_ID;
    std::lock_guard<std::mutex> lock(active->mutex);
    if(active->closed) return ERR_INVALID_CHANNEL_ID;
    if(!active->physical) return ERR_CHANNEL_IN_USE;
    if(mask->ProtocolID!=active->protocol || pattern->ProtocolID!=active->protocol) return ERR_MSG_PROTOCOL_ID;
    if(!iso(active->protocol)) {
        if(flow) return ERR_INVALID_MSG;
        auto m=to05(*mask,active->protocol), p=to05(*pattern,active->protocol);
        return entry<Filter05>(module,"PassThruStartMsgFilter")(active->physical,type,&m,&p,output);
    }
    if(type!=FLOW_CONTROL_FILTER) return ERR_NOT_SUPPORTED;
    U options=bmj::LegacyFlowFilter | (gm(active->protocol) ? bmj::GmIndications : 0);
    if(!flow) {
        if(!gm(active->protocol)) return ERR_NULL_PARAMETER;
        options|=bmj::ReceiveOnly;
        flow=pattern;
    }
    if(flow->ProtocolID!=active->protocol) return ERR_MSG_PROTOCOL_ID;
    const U width=4+((pattern->TxFlags&ISO15765_ADDR_TYPE)!=0);
    if(mask->DataSize!=width || pattern->DataSize!=width || flow->DataSize!=width ||
       mask->TxFlags!=pattern->TxFlags || (pattern->TxFlags&~(addressFlags|ISO15765_FRAME_PAD))) return ERR_INVALID_MSG;
    if((pattern->TxFlags&CAN_29BIT_ID) && mask->Data[0]==0xe3) options|=bmj::IgnoreRxPriority;
    for(U i=(options&bmj::IgnoreRxPriority) ? 1 : 0;i<width;++i)
        if(mask->Data[i]!=0xff) return ERR_INVALID_MSG;
    bmj::Iso15765Descriptor descriptor{};
    descriptor.localFlags=pattern->TxFlags;
    descriptor.remoteFlags=to05Flags(active->protocol,flow->TxFlags);
    memcpy(descriptor.localAddress,pattern->Data,width);
    memcpy(descriptor.remoteAddress,flow->Data,width);
    U child=0;
    const long result=connectLogical(module,*active,descriptor,child,options);
    if(result) return result;
    try { active->conversations.emplace(child,Conversation{child,*flow}); }
    catch(...) {
        entry<decltype(&PassThruDisconnect)>(module,"PassThruLogicalDisconnect")(child);
        throw;
    }
    *output=child;
    return STATUS_NOERROR;
}
long stopFilter(HMODULE module,U id,U filter) {
    const auto active=channel(id);
    if(!active) return ERR_INVALID_CHANNEL_ID;
    std::lock_guard<std::mutex> lock(active->mutex);
    if(active->closed) return ERR_INVALID_CHANNEL_ID;
    if(!iso(active->protocol))
        return entry<decltype(&PassThruStopMsgFilter)>(module,"PassThruStopMsgFilter")(active->physical,filter);
    const auto found=active->conversations.find(filter);
    if(found==active->conversations.end()) return ERR_INVALID_FILTER_ID;
    const long result=entry<decltype(&PassThruDisconnect)>(module,"PassThruLogicalDisconnect")(found->second.id);
    if(!result) active->conversations.erase(found);
    return result;
}
long version(HMODULE module,U device,char* firmware,char* dll,char* api) {
    const long result=entry<decltype(&PassThruReadVersion)>(module,"PassThruReadVersion")(device,firmware,dll,api);
    if(!result) memcpy(api,"04.04",6);
    return result;
}
long voltage(HMODULE,U,U,U) { return ERR_NOT_SUPPORTED; }
long timing(HMODULE module,uint32_t id,uint32_t phases,ProviderCanTimingV1* values) {
    const auto active=channel(id);
    if(!active) return ERR_INVALID_CHANNEL_ID;
    std::lock_guard<std::mutex> lock(active->mutex);
    using NativeTiming=int32_t (WINAPI*)(uint32_t,uint32_t,ProviderCanTimingV1*);
    const auto configure=entry<NativeTiming>(module,"J2534ExtConfigureCanTimingV1");
    if(active->closed) return ERR_INVALID_CHANNEL_ID;
    if(active->physical) return configure(active->physical,phases,values);
    if(!fd(active->protocol) || !active->dataRate || active->pendingDisconnect) return ERR_CHANNEL_IN_USE;
    if(!active->prepared) {
        using Prepare=long (WINAPI*)(U,U,U,U,U*);
        const auto prepare=entry<Prepare>(module,"BMJ2534PreparePortV1");
        const long result=prepare(active->owner,active->flags,active->nominal,active->dataRate,&active->prepared);
        if(result) return result;
    }
    return configure(active->prepared,phases,values);
}
long periodic(HMODULE module,U id,PASSTHRU_MSG* message,U* output,U interval) {
    if(!message || !output) return ERR_NULL_PARAMETER;
    const auto active=channel(id);
    if(!active) return ERR_INVALID_CHANNEL_ID;
    std::lock_guard<std::mutex> lock(active->mutex);
    if(active->closed) return ERR_INVALID_CHANNEL_ID;
    if(message->ProtocolID!=active->protocol) return ERR_MSG_PROTOCOL_ID;
    U target=0;
    const long routed=transmitChannel(module,*active,*message,target,true);
    if(routed) return routed;
    const U handle=nextHandle(*active);
    auto translated=to05(*message,active->protocol,handle);
    const long result=entry<Periodic05>(module,"PassThruStartPeriodicMsg")(target,&translated,output,interval);
    if(!result) active->periodic.emplace(*output,PeriodicRequest{target,handle,*message});
    return result;
}
long stopPeriodicRequest(HMODULE module,Channel& ch,std::map<U,PeriodicRequest>::iterator item) {
    const U id=item->first, target=item->second.target;
    const long result=entry<decltype(&PassThruStopPeriodicMsg)>(module,"PassThruStopPeriodicMsg")(target,id);
    if(result) return result;
    // The producer has stopped. Decode already queued confirmations while
    // the caller's original message is still available.
    const long drained=drainChannel(module,ch,queueLimit+1);
    ch.periodic.erase(item);
    return drained;
}
long stopPeriodic(HMODULE module,U id,U periodicId) {
    const auto active=channel(id);
    if(!active) return ERR_INVALID_CHANNEL_ID;
    std::lock_guard<std::mutex> lock(active->mutex);
    if(active->closed) return ERR_INVALID_CHANNEL_ID;
    const auto found=active->periodic.find(periodicId);
    if(found==active->periodic.end()) return ERR_INVALID_MSG_ID;
    return stopPeriodicRequest(module,*active,found);
}
long configure(HMODULE module,Channel& ch,SCONFIG_LIST* properties,bool set) {
    if(!properties || (properties->NumOfParams && !properties->ConfigPtr)) return ERR_NULL_PARAMETER;
    if(properties->NumOfParams>64) return ERR_EXCEEDED_LIMIT;
    U nominal=ch.nominal, data=ch.dataRate, loop=ch.loopback;
    auto settings=ch.isoSettings;
    auto pendingPhysical=ch.pendingPhysicalConfig;
    bool requestPins=false;
    std::vector<SCONFIG> physical;
    std::vector<SCONFIG> logical;
    for(U i=0;i<properties->NumOfParams;++i) {
        auto& item=properties->ConfigPtr[i];
        const U v=item.Value;
        if(item.Parameter==DATA_RATE || item.Parameter==FD_CAN_DATA_PHASE_RATE || item.Parameter==CAN_FD_DATA_PHASE_RATE) {
            const bool nominalRate=item.Parameter==DATA_RATE;
            if(!nominalRate && !fd(ch.protocol)) return ERR_NOT_SUPPORTED;
            auto& rate=nominalRate ? nominal : data;
            if(!set) { item.Value=rate; continue; }
            if(v<1000 || v%1000 || v/1000>65535) return ERR_INVALID_IOCTL_VALUE;
            rate=v;
            if(ch.physical || ch.prepared) physical.push_back({nominalRate ? DATA_RATE : FD_CAN_DATA_PHASE_RATE,v});
        } else if(item.Parameter==J1962_PINS) {
            if(!set) { item.Value=ch.physical ? 0x060e : 0; continue; }
            if(v!=0x060e) return ERR_PIN_INVALID;
            if(ch.physical && fd(ch.protocol)) return ERR_CHANNEL_IN_USE;
            requestPins=true;
        } else if(item.Parameter==LOOPBACK) {
            if(!set) { item.Value=loop; continue; }
            if(v>1) return ERR_INVALID_IOCTL_VALUE;
            loop=v;
        } else if(item.Parameter==BIT_SAMPLE_POINT || item.Parameter==HS_CAN_TERMINATION || item.Parameter==CAN_FD_TERMINATION) {
            const U parameter=item.Parameter==CAN_FD_TERMINATION ? HS_CAN_TERMINATION : item.Parameter;
            if(parameter==BIT_SAMPLE_POINT && fd(ch.protocol)) return ERR_NOT_SUPPORTED;
            if(item.Parameter==CAN_FD_TERMINATION && !gm(ch.protocol)) return ERR_NOT_SUPPORTED;
            if(set && ((item.Parameter==CAN_FD_TERMINATION && v>1) ||
                       (item.Parameter==HS_CAN_TERMINATION && v!=0 && v!=3) ||
                       (item.Parameter==BIT_SAMPLE_POINT && v>100))) return ERR_INVALID_IOCTL_VALUE;
            SCONFIG call{parameter,item.Parameter==CAN_FD_TERMINATION && v ? 3u : v};
            if(set) {
                if(ch.physical) physical.push_back(call);
                else pendingPhysical[parameter]=call.Value;
                continue;
            }
            if(ch.physical) {
                SCONFIG_LIST list{1,&call};
                const long result=entry<Ioctl05>(module,"PassThruIoctl")(ch.physical,GET_CONFIG,&list,nullptr);
                if(result) return result;
            } else {
                const auto saved=pendingPhysical.find(parameter);
                if(saved!=pendingPhysical.end()) call.Value=saved->second;
                else {
                    using GetDefault=long (WINAPI*)(U,SCONFIG*);
                    const auto getDefault=entry<GetDefault>(module,"BMJ2534GetPortDefaultV1");
                    if(!getDefault) return ERR_NOT_SUPPORTED; // Older queue-v1 backend.
                    const long result=getDefault(ch.owner,&call);
                    if(result) return result;
                }
            }
            item.Value=item.Parameter==CAN_FD_TERMINATION ? (call.Value!=0) : call.Value;
        } else if(item.Parameter==CAN_FD_TYPE && gm(ch.protocol)) {
            if(set && v) return ERR_NOT_SUPPORTED;
            if(!set) item.Value=0;
        } else if(iso(ch.protocol)) {
            U parameter=item.Parameter, fallback=0, maximum=255;
            switch(parameter) {
                case ISO15765_BS: case ISO15765_STMIN: case ISO15765_WFT_MAX: break;
                case BS_TX: case STMIN_TX: fallback=0xffff; maximum=0xffff; break;
                case ISO15765_PAD_VALUE: parameter=0x2b; fallback=gm(ch.protocol) ? 0xcc : 0; break;
                case N_CR_MAX: case N_CR_MAX_GM:
                    parameter=0x2f; fallback=gm(ch.protocol) ? 150000 : 1000000; maximum=0x7fffffff; break;
                case FD_ISO15765_TX_DATA_LENGTH: case CAN_FD_TC_DATA_LENGTH:
                    if(!fd(ch.protocol)) return ERR_NOT_SUPPORTED;
                    parameter=FD_ISO15765_TX_DATA_LENGTH; fallback=64; maximum=64; break;
                default: return ERR_NOT_SUPPORTED;
            }
            if(!set) {
                const auto found=settings.find(parameter);
                item.Value=found==settings.end() ? fallback : found->second;
                continue;
            }
            bool valid=v<=maximum;
            if(parameter==ISO15765_STMIN || parameter==STMIN_TX)
                valid=v<=127 || (v>=0xf1 && v<=0xf9) || (parameter==STMIN_TX && v==0xffff);
            if(parameter==BS_TX) valid=v<=255 || v==0xffff;
            if(parameter==0x2f) valid=valid && v!=0;
            if(parameter==FD_ISO15765_TX_DATA_LENGTH)
                valid=v==8 || v==12 || v==16 || v==20 || v==24 || v==32 || v==48 || v==64;
            if(!valid) return ERR_INVALID_IOCTL_VALUE;
            settings[parameter]=v;
            logical.push_back({parameter,v});
        } else return ERR_NOT_SUPPORTED;
    }
    if(!set) return STATUS_NOERROR;
    const auto ioctl=entry<Ioctl05>(module,"PassThruIoctl");
    if(!physical.empty() && !(requestPins && ch.prepared)) {
        SCONFIG_LIST list{static_cast<U>(physical.size()),physical.data()};
        const long result=ioctl(ch.physical ? ch.physical : ch.prepared,SET_CONFIG,&list,nullptr);
        if(result) return result;
    }
    if(!logical.empty()) {
        SCONFIG_LIST list{static_cast<U>(logical.size()),logical.data()};
        if(ch.unfiltered) {
            const long result=ioctl(ch.unfiltered,SET_CONFIG,&list,nullptr);
            if(result) return result;
        }
        for(const auto& item:ch.conversations) {
            const long result=ioctl(item.second.id,SET_CONFIG,&list,nullptr);
            if(result) return result;
        }
    }
    if(requestPins && ch.prepared) {
        for(const auto& setting:pendingPhysical) physical.push_back({setting.first,setting.second});
        physical.push_back({J1962_PINS,0x060e});
        SCONFIG_LIST list{static_cast<U>(physical.size()),physical.data()};
        using Activate=long (WINAPI*)(U,SCONFIG_LIST*);
        const long result=entry<Activate>(module,"BMJ2534ActivatePortV1")(ch.prepared,&list);
        if(result) return result;
        ch.physical=ch.prepared; ch.prepared=0;
        pendingPhysical.clear();
    } else if(requestPins && !ch.physical) {
        const auto disconnectNative=entry<decltype(&PassThruDisconnect)>(module,"PassThruDisconnect");
        if(ch.pendingDisconnect) {
            const long cleanup=disconnectNative(ch.pendingDisconnect);
            if(cleanup && cleanup!=ERR_INVALID_CHANNEL_ID) return cleanup;
            ch.pendingDisconnect=0;
        }
        const U oldNominal=ch.nominal, oldData=ch.dataRate;
        std::vector<SCONFIG> initial;
        for(const auto& item:pendingPhysical) initial.push_back({item.first,item.second});
        ch.nominal=nominal; ch.dataRate=data;
        long result=connectPhysical(module,ch);
        if(!result && !initial.empty()) {
            SCONFIG_LIST list{static_cast<U>(initial.size()),initial.data()};
            result=ioctl(ch.physical,SET_CONFIG,&list,nullptr);
            if(result) {
                const long cleanup=disconnectNative(ch.physical);
                if(cleanup && cleanup!=ERR_DEVICE_NOT_CONNECTED && cleanup!=ERR_INVALID_CHANNEL_ID) {
                    ch.pendingDisconnect=ch.physical;
                    result=cleanup;
                }
                ch.physical=0;
            }
        }
        if(result) {
            ch.nominal=oldNominal; ch.dataRate=oldData;
            return result;
        }
        pendingPhysical.clear();
    }
    ch.nominal=nominal; ch.dataRate=data; ch.loopback=loop;
    ch.isoSettings.swap(settings);
    ch.pendingPhysicalConfig.swap(pendingPhysical);
    return STATUS_NOERROR;
}
long capabilities(HMODULE module,U device,SPARAM_LIST* list) {
    if(!list || (list->NumOfParams && !list->ParamPtr)) return ERR_NULL_PARAMETER;
    if(list->NumOfParams>128) return ERR_EXCEEDED_LIMIT;
    SPARAM parameters[]={{1,0,0},{6,1,0},{0x4c,1,0}};
    SPARAM_LIST converted{3,parameters};
    const long result=entry<Ioctl05>(module,"PassThruIoctl")(device,GET_DEVICE_INFO,nullptr,&converted);
    if(result) return result;
    for(U i=0;i<list->NumOfParams;++i) {
        auto& item=list->ParamPtr[i];
        item.Supported=1;
        switch(item.Parameter) {
            case 1: item=parameters[0]; break;
            case 6: case 7: item.Value=parameters[1].Supported!=0; break;
            case 0x4c: case 0x4d: item.Value=parameters[2].Supported!=0; break;
            default: item.Supported=0; break;
        }
    }
    return STATUS_NOERROR;
}
long ioctl(HMODULE module,U id,U operation,void* input,void* output) {
    if(operation==GET_DEVICE_INFO) return capabilities(module,id,static_cast<SPARAM_LIST*>(input));
    const auto active=channel(id);
    if(!active) return ERR_INVALID_CHANNEL_ID;
    std::lock_guard<std::mutex> lock(active->mutex);
    if(active->closed) return ERR_INVALID_CHANNEL_ID;
    if(operation==GET_CONFIG || operation==SET_CONFIG)
        return configure(module,*active,static_cast<SCONFIG_LIST*>(input),operation==SET_CONFIG);
    const auto nativeIoctl=entry<Ioctl05>(module,"PassThruIoctl");
    if(operation==GET_PROTOCOL_INFO) {
        auto* list=static_cast<SPARAM_LIST*>(input);
        if(!list || (list->NumOfParams && !list->ParamPtr)) return ERR_NULL_PARAMETER;
        if(list->NumOfParams>128) return ERR_EXCEEDED_LIMIT;
        const U protocol=active->protocol;
        const bool logical=iso(protocol), flex=fd(protocol);
        U request=messageProtocol(protocol);
        const long result=nativeIoctl(active->owner,operation,&request,list);
        if(result) return result;
        for(U i=0;i<list->NumOfParams;++i) {
            auto& item=list->ParamPtr[i];
            item.Supported=1;
            switch(item.Parameter) {
                case 1: item.Value=static_cast<U>(queueLimit)*(logical ? 4128u : (flex ? 68u : 12u)); break;
                case 6: item.Value=logical ? (flex ? 66u : 11u) : (flex ? 68u : 12u); break;
                case 0x10: case 0x1b: item.Value=1; break;
                case 0x11: item.Value=0; break;
                case 0x12: item.Value=logical ? bmj::ISO_FLOW_FILTER_LIMIT : 0; break;
                case 0x13: item.Value=logical ? 255 : 0; break;
                case 0x6c: item.Supported=flex ? 1 : 0; item.Value=1; break;
                case 2: case 3: case 4: case 5: break;
                default: item.Supported=0; break;
            }
        }
        return STATUS_NOERROR;
    }
    if(!active->physical) return ERR_CHANNEL_IN_USE;
    if(operation==CLEAR_MSG_FILTERS && iso(active->protocol)) {
        const auto disconnect=entry<decltype(&PassThruDisconnect)>(module,"PassThruLogicalDisconnect");
        for(auto iter=active->conversations.begin();iter!=active->conversations.end();) {
            const long result=disconnect(iter->second.id);
            if(result) return result;
            iter=active->conversations.erase(iter);
        }
        return STATUS_NOERROR;
    }
    if(operation==CLEAR_PERIODIC_MSGS) {
        while(!active->periodic.empty()) {
            const long result=stopPeriodicRequest(module,*active,active->periodic.begin());
            if(result) return result;
        }
        return STATUS_NOERROR;
    }
    if(operation==CLEAR_RX_BUFFER || operation==CLEAR_TX_BUFFER) {
        if(operation==CLEAR_RX_BUFFER) {
            // Settle completed writes, including blocking callers, before
            // discarding the indications already visible to this 04.04 channel.
            const long result=drainChannel(module,*active,queueLimit+1);
            if(result) return result;
            active->received.clear();
            active->overflow=false;
        }
        for(const auto& conversation:active->conversations) {
            const long result=nativeIoctl(conversation.second.id,operation,input,output);
            if(result) return result;
        }
        if(active->unfiltered) {
            const long result=nativeIoctl(active->unfiltered,operation,input,output);
            if(result) return result;
        }
    }
    return nativeIoctl(active->physical,operation,input,output);
}
}

FARPROC bmj::compatibility05Function(size_t index) {
    const FARPROC functions[]={
        reinterpret_cast<FARPROC>(&open),reinterpret_cast<FARPROC>(&close),
        reinterpret_cast<FARPROC>(&connect),reinterpret_cast<FARPROC>(&disconnect),
        reinterpret_cast<FARPROC>(&read),reinterpret_cast<FARPROC>(&write),
        reinterpret_cast<FARPROC>(&periodic),reinterpret_cast<FARPROC>(&stopPeriodic),
        reinterpret_cast<FARPROC>(&startFilter),reinterpret_cast<FARPROC>(&stopFilter),
        reinterpret_cast<FARPROC>(&voltage),reinterpret_cast<FARPROC>(&version),
        nullptr,reinterpret_cast<FARPROC>(&ioctl),reinterpret_cast<FARPROC>(&timing)
    };
    return functions[index];
}
