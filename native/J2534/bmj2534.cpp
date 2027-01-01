#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "bmj2534.h"
#include "bmj2534_timing.h"
#include "bmj2534_backend.h"
#include "bmj2534_isotp.h"
#include "bmj2534_private.h"
#include "bmj2534_log.h"
#include "bmj2534_version.h"
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <bitset>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <intrin.h>

namespace {
using Clock = std::chrono::steady_clock;
using U = unsigned long;
const size_t RX_LIMIT = 256, RAW_TX_LIMIT = 512, TX_LIMIT = 64, FILTER_LIMIT = 20, PERIODIC_LIMIT = 10;
thread_local char lastError[80] = "No error";
std::atomic<bool> traceEnabled{false};
std::atomic<unsigned> traceCount{0};
std::atomic<unsigned> readMetadataCount{0},writeMetadataCount{0};
void refreshTrace() {
    HKEY key=nullptr; DWORD value=0,bytes=sizeof(value),type=0;
    if(RegOpenKeyExW(HKEY_CURRENT_USER,L"Software\\BUSMUST\\J2534",0,KEY_QUERY_VALUE|KEY_WOW64_64KEY,&key)==ERROR_SUCCESS) {
        if(RegQueryValueExW(key,L"TraceEnabled",nullptr,&type,reinterpret_cast<BYTE*>(&value),&bytes)!=ERROR_SUCCESS || type!=REG_DWORD || bytes!=sizeof(value)) value=0;
        RegCloseKey(key);
    }
    traceEnabled=value==1;
}
void trace(const char* event,U a=0,U b=0,U c=0) {
    // File diagnostics are independent of optional debugger output. Keep
    // successful polling and per-message metadata out of the durable stream.
    if(strcmp(event,"ERROR") && strcmp(event,"GET_CONFIG") &&
       strcmp(event,"READ_REQUEST") && strcmp(event,"WRITE_METADATA") &&
       !(strcmp(event,"IOCTL")==0 && b==GET_CONFIG))
        bmj::diagnostic::event(event,a,b,c);
    if(!traceEnabled || traceCount.load()>=512 || traceCount.fetch_add(1)>=512) return;
    char line[256]={};
    snprintf(line,sizeof(line),"BMJ2534 pid=%lu %s a=0x%lX b=0x%lX c=0x%lX\n",GetCurrentProcessId(),event,a,b,c);
    OutputDebugStringA(line);
}
bool callerPacking(void* address,const char* operation) {
    char path[MAX_PATH]={};
    const char* name=bmj::detail::callerName(address,path);
    if(!name) return true;
    if(traceEnabled && traceCount.load()<512 && traceCount.fetch_add(1)<512) {
        char line[512]={};
        const unsigned packing=1;
        snprintf(line,sizeof(line),"BMJ2534 pid=%lu %s caller=%s packing=%u\n",GetCurrentProcessId(),operation,name,packing);
        OutputDebugStringA(line);
    }
    return bmj::detail::compatiblePacking(name);
}
long fail(long code, const char* text,bool record=true) {
    strncpy_s(lastError, text, _TRUNCATE);
    if(record) {bmj::diagnostic::error(code,text);trace("ERROR",static_cast<U>(code));}
    return code;
}
long nativeCode(BM_StatusTypeDef code) {
    if (code == BM_ERROR_OK) return STATUS_NOERROR;
    // Some legacy BMAPI handle errors are composite values, not independent bits.
    if (code == BM_ERROR_HWINUSE) return ERR_DEVICE_IN_USE;
    if (code == BM_ERROR_ILLHW || code == BM_ERROR_ILLCLIENT || code == BM_ERROR_ILLNET || code == BM_ERROR_NODRIVER || code == BM_ERROR_INITIALIZE) return ERR_DEVICE_NOT_CONNECTED;
    if (code & (BM_ERROR_QXMTFULL | BM_ERROR_XMTFULL)) return ERR_BUFFER_FULL;
    if (code & (BM_ERROR_BUSOFF | BM_ERROR_BUSTIMEOUT)) return ERR_TIMEOUT;
    if (code & BM_ERROR_QOVERRUN) return ERR_BUFFER_OVERFLOW;
    if (code & BM_ERROR_RESOURCE) return ERR_EXCEEDED_LIMIT;
    if (code & BM_ERROR_ILLOPERATION) return ERR_NOT_SUPPORTED;
    if (code & (BM_ERROR_ILLPARAMVAL | BM_ERROR_CONFIG)) return ERR_INVALID_IOCTL_VALUE;
    return ERR_FAILED;
}
long nativeFailure(BM_StatusTypeDef code, const char* operation) {
    char text[80] = {};
    snprintf(text, sizeof(text), "%s: BMAPI status 0x%lX", operation, static_cast<U>(code));
    return fail(nativeCode(code), text);
}
bool rawProtocol(U protocol) { return protocol == CAN || protocol == CAN_PS || protocol == FD_CAN_PS || protocol == CAN_FD_PS; }
bool isoProtocol(U protocol) { return protocol==ISO15765 || protocol==ISO15765_PS || protocol==FD_ISO15765_PS || protocol==ISO15765_FD_PS; }
bool fdProtocol(U protocol) { return protocol == FD_CAN_PS || protocol == CAN_FD_PS || protocol == FD_ISO15765_PS || protocol == ISO15765_FD_PS; }
bool physicalCanMode(U protocol,BM_CanModeTypeDef reported,bool manualRecovery=false) {
    const U mode=static_cast<U>(reported) & ~(manualRecovery ? static_cast<U>(BM_CAN_DISABLE_AUTO_BUSOFF_RECOVERY) : 0u);
    return mode==BM_CAN_NORMAL_MODE || (mode==BM_CAN_CLASSIC_MODE && !fdProtocol(protocol));
}
bool gmProtocol(U protocol) { return protocol == CAN_FD_PS || protocol == ISO15765_FD_PS; }
U fdFormat(U protocol) { return gmProtocol(protocol) ? CAN_FD_FORMAT : FD_CAN_FORMAT; }
U fdBrs(U protocol) { return gmProtocol(protocol) ? CAN_FD_BRS : FD_CAN_BRS; }
U fdEsi(U protocol) { return gmProtocol(protocol) ? CAN_FD_ESI : FD_CAN_ESI; }
const uint8_t lengths[] = {0,1,2,3,4,5,6,7,8,12,16,20,24,32,48,64};
int dlc(size_t bytes) {
    for (unsigned i=0; i<_countof(lengths); ++i) if (bytes==lengths[i]) return static_cast<int>(i);
    return -1;
}
uint32_t canId(const PASSTHRU_MSG& msg) {
    return static_cast<uint32_t>(msg.Data[0])<<24 | static_cast<uint32_t>(msg.Data[1])<<16 |
        static_cast<uint32_t>(msg.Data[2])<<8 | msg.Data[3];
}
void putId(PASSTHRU_MSG& msg, uint32_t id) {
    msg.Data[0]=static_cast<uint8_t>(id>>24); msg.Data[1]=static_cast<uint8_t>(id>>16);
    msg.Data[2]=static_cast<uint8_t>(id>>8); msg.Data[3]=static_cast<uint8_t>(id);
}
struct LogicalChannel;
struct Job {
    PASSTHRU_MSG message = {};
    U periodic = 0, messageHandle = 0;
    bool submitted = false, complete = false, transmitFault = false, sawTxPassive = false, sawRxPassive = false;
    bool firstAfterRecovery = false, receivedWhilePending = false;
    long result = STATUS_NOERROR;
    bool confirmed = false;
    bool exclusiveWrite = false; // Synchronous adapter cancellation can only stop the whole port.
    bool resolved() const { return confirmed || result!=STATUS_NOERROR; }
    uint32_t ackStamp = 0;
    std::shared_ptr<LogicalChannel> logicalWire;
    uint32_t flowDeadline = 0;
    bool flow = false;
};
struct ReceivedMessage { PASSTHRU_MSG message; U handle; bool reserved; };
struct Periodic { PASSTHRU_MSG message; U interval; Clock::time_point next; U handle; };
struct LogicalChannel {
    U protocol=ISO15765, transmitHandle=0, transmitPeriodic=0, compat=0;
    bool transmitting=false, overflow=false, disconnected=false;
    PASSTHRU_MSG local{}, remote{};
    bmj::IsoTransport transport;
    std::deque<ReceivedMessage> received, transmit;
    std::map<U,Periodic> periodic;
};
struct Filter { U type; PASSTHRU_MSG mask, pattern; };
enum class BusRecovery { Ready, Verifying, Backoff, ConfirmingTxClear, TxClearFailed, Failed, RetiringTx, RetiringLegacyTx };
enum class InterruptedTx { None, AwaitingAck, UntrustedAck };
struct Device;
struct ClockSample {
    uint32_t tick=0;
    Clock::time_point at{};
    ClockSample()=default;
    ClockSample(uint32_t tick,Clock::time_point at):tick(tick),at(at) {}
};
struct OldAckTimes {
    // Inclusive, non-overlapping device-clock intervals. Preserve actual
    // gaps between retirements so idle time does not consume the tag.
    std::map<uint32_t,uint32_t> intervals;
    void insert(uint32_t first,uint32_t last) {
        if(last<first) {
            insert(first,UINT32_MAX);
            first=0;
        }
        auto next=intervals.lower_bound(first);
        if(next!=intervals.begin()) {
            auto previous=std::prev(next);
            if(previous->second>=first) next=previous;
        }
        while(next!=intervals.end() && next->first<=last) {
            first=std::min(first,next->first);
            last=std::max(last,next->second);
            next=intervals.erase(next);
        }
        intervals.emplace_hint(next,first,last);
    }
    bool contains(uint32_t tick) const {
        const auto next=intervals.upper_bound(tick);
        return next!=intervals.begin() && std::prev(next)->second>=tick;
    }
    bool overlapsUpcoming(uint32_t tick) const {
        if(contains(tick)) return true;
        auto next=intervals.upper_bound(tick);
        if(next==intervals.end()) next=intervals.begin();
        return next!=intervals.end() && next->first-tick<2000000u;
    }
};
struct Gen2Retirement {
    ClockSample submission;
    uint32_t request=0;
    uint8_t tag=0;
};
struct SamplePoints {
    U nominal=0, data=0;
};
constexpr U defaultSamplePoint=75;
// The existing active job is always the head. Only a submitted ordinary
// raw frame may have a successor; never detach it from the channel lock.
struct RawSlot {
    std::shared_ptr<Job> job;
    BM_CanMessageTypeDef frame={};
    Clock::time_point submittedAt;
    uint8_t tag=0;
};
// The worker and cancellation paths share the channel lock. Reserve storage
// before a native write: a successful submission must always have an owner.
constexpr size_t rawDepth=16;
struct RawFollowers {
    RawSlot slots[rawDepth-1];
    size_t first=0, count=0;
    RawSlot& at(size_t i) { return slots[(first+i)%(rawDepth-1)]; }
    bool canAppend() const {
        // An explicit native failure waits behind earlier submissions. Never
        // send past it, including on the next worker iteration.
        return count<rawDepth-1 && (!count || slots[(first+count-1)%(rawDepth-1)].job->submitted);
    }
    RawSlot& next() { return at(count); }
    void pop() {
        at(0).job.reset();
        first=(first+1)%(rawDepth-1);
        --count;
    }
    RawSlot* byTag(uint8_t tag) {
        for(size_t i=0;i<count;++i) {
            auto& slot=at(i);
            if(slot.job->submitted && slot.tag==tag) return &slot;
        }
        return nullptr;
    }
    Job* byHandle(U handle) {
        for(size_t i=0;i<count;++i) {
            auto& job=at(i).job;
            if(job->messageHandle==handle) return job.get();
        }
        return nullptr;
    }
};
struct Channel {
    std::unique_ptr<void,decltype(&CloseHandle)> txWake{nullptr,CloseHandle};
    bool waitingForTx=false, legacyEndpoint=false;
    RawFollowers tail;
    U id=0, protocol=0, flags=0, rate=500000, dataRate=500000, loopback=0, pins=0, termination=0, samplePoint=defaultSamplePoint;
    SamplePoints fdSamples;
    uint8_t nextSequence=0;
    bool connected=false, stopped=false, overflow=false, busOffReported=false;
    BusRecovery recovery=BusRecovery::Ready;
    bool waitingForLegacyReset=false, legacyResetObserved=false;
    InterruptedTx interruptedTx=InterruptedTx::None;
    bool applicationRecovery=false, controllerStopped=false, listenOnly=false;
    uint32_t timestampOffset=0; // Map native ticks to this J2534 channel, modulo 2^32.
    Clock::time_point recoveryReadyAt={};
    std::mutex mutex;
    std::condition_variable changed;
    std::weak_ptr<Device> device;
    std::thread thread;
    std::deque<ReceivedMessage> received;
    // Ordinary raw 05.00 requests own a result slot from acceptance to read.
    // Keep completions in arrival order without charging them to RX capacity.
    size_t reservedResults=0, unreadResults=0;
    std::deque<std::shared_ptr<Job>> transmit;
    std::shared_ptr<Job> active;
    std::shared_ptr<Job> periodicActive;
    uint8_t activeSequence=0;
    BM_CanMessageTypeDef submittedFrame={};
    BM_BitrateTypeDef appliedTiming={};
    std::bitset<256> retiredSequences;
    ClockSample txClock={}, clearBoundary={};
    struct LossSample {
        uint64_t writes=0;
        uint32_t lost=0;
        bool partial=false;
    } lossSample;
    std::bitset<256> clearedSequences;
    ClockSample stoppedClock; // Public tick before the first X1 mode change, retained across retries.
    // A last ACK can arrive during OFF with a tick from the new epoch.
    // Only map the public event. Matching still uses the native timestamp.
    uint32_t publicTimestamp(uint32_t tick) const {
        if(stoppedClock.at==Clock::time_point{}) return tick+timestampOffset;
        const auto elapsed=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-stoppedClock.at);
        return stoppedClock.tick+static_cast<uint32_t>(elapsed.count());
    }
    Gen2Retirement gen2Retirement;
    bool gen2ResetRequestKnown=false, gen2ResetWhilePending=false;
    uint32_t gen2LastResetRequest=0;
    std::map<uint8_t, OldAckTimes> oldAckWindows;
    std::deque<std::pair<uint8_t,std::shared_ptr<Job>>> awaitingBufferedAck;
    bool retiredWhileTxPassive=false;
    uint32_t physicalAckAfter=0;
    Clock::time_point submittedAt, nextStatus;
    std::map<U,Filter> filters;
    std::map<U,Periodic> periodic;
    std::map<U,std::shared_ptr<LogicalChannel>> logical;
    U lastLogical=0;
    bmj::IsoTransport iso;
    bmj::IsoTransport periodicIso;
    bool wireSubmitted=false, periodicWire=false;
    U pendingGmErrors=0;
    uint32_t pendingGmErrorTimestamp=0;
    uint64_t nativeReads=0,nativeWrites=0,completedJobs=0,failedJobs=0;
    U lastNativeError=0;
    Clock::time_point nextHealth={};
    bool transmitFull(bool periodicWrite) const {
        if(rawProtocol(protocol))
            return transmit.size()+bool(active)+tail.count+awaitingBufferedAck.size()>=RAW_TX_LIMIT;
        return transmit.size()+(!periodicWrite && active ? 1 : 0)>=TX_LIMIT;
    }
    bool nativeTxPending() const { return isoProtocol(protocol) ? wireSubmitted : active && active->submitted; }
    bool retiringTx() const { return recovery==BusRecovery::RetiringTx || recovery==BusRecovery::RetiringLegacyTx; }
    bool recoveryBlocksWrites() const {
        return waitingForLegacyReset || (gen2ResetWhilePending && nativeTxPending()) ||
            (recovery!=BusRecovery::Ready && recovery!=BusRecovery::Verifying);
    }
};
struct Device {
    U id=0;
    BM_ChannelInfoTypeDef info={};
    BM_CanModeTypeDef idleMode() const {
#ifdef BMJ2534_API_0500
        // Sleeping the Gen 2 X1-PRO can set TXBO on the next transition to normal.
        if(info.vid==0x0810 && info.pid==0xF112) return BM_CAN_CONFIGURATION_MODE;
#endif
        return BM_CAN_OFF_MODE;
    }
    BM_ChannelHandle handle=nullptr;
    bool defaultTermination=false;
    bool customSampling=false, classicSampling=false;
    U nominalSample=75,dataSample=80;
    HMODULE selfReference=nullptr;
    std::atomic<bool> closing{false}, lost{false};
    std::mutex mutex;
    std::shared_ptr<Channel> channel;
    // A named kernel object is a process-lifetime lease, not a thread-owned
    // mutex. Ports of one physical device share it inside this provider.
    struct Lease { HANDLE handle=nullptr; ~Lease() { if(handle) CloseHandle(handle); } };
    std::shared_ptr<Lease> lease;
    bmj::diagnostic::Session diagnostics;
};
uint32_t firmwareCode(const BM_ChannelInfoTypeDef& info) {
    return static_cast<uint32_t>(info.version[0])<<24 | static_cast<uint32_t>(info.version[1])<<16 |
        static_cast<uint32_t>(info.version[2])<<8 | info.version[3];
}
bool localGen2X1(const BM_ChannelInfoTypeDef& info) {
    return info.version[0]==2 && (info.pid&0xFFu)==0x12u &&
        !(info.cap&(BM_REMOTE_CAP|BM_VIRTUAL_CAP));
}
bool localGen3(const Device& owner) {
    return owner.info.version[0]>=3 && !(owner.info.cap & (BM_REMOTE_CAP|BM_VIRTUAL_CAP));
}
bool supportsDirectionalTxClear(const Device& owner) {
    const auto& info=owner.info;
    // Match BM_ClearBufferEx's capability cutoffs for the port opened by 04.04.
    // Its invalid-operation result alone cannot distinguish a USB failure.
    return !localGen2X1(info) && firmwareCode(info)>=0x02040C00u;
}
struct State {
    std::mutex mutex;
    bmj::Api api;
    U nextId=1;
    std::map<U,std::shared_ptr<Device>> devices;
    std::map<U,std::shared_ptr<Channel>> channels;
    std::map<U,std::weak_ptr<Channel>> logicalParents;
};
State*& stateSlot() { static State* instance=nullptr; return instance; }
State& state() {
    // Lifetime is explicit through PassThruClose, never a loader-lock destructor.
    static State* instance=(stateSlot()=new State);
    return *instance;
}
bool noDevices() {
    auto& value=state(); std::lock_guard<std::mutex> lock(value.mutex);
    return value.devices.empty();
}
struct UnusedApiCleanup {
    State& value;
    ~UnusedApiCleanup() { if(value.devices.empty()) value.api.unload(); }
};
U allocateId(State& value) {
    if (!value.nextId || value.nextId==0xFFFFFFFFUL) return 0;
    return value.nextId++;
}
std::shared_ptr<Device> device(U id) {
    auto& value=state(); std::lock_guard<std::mutex> lock(value.mutex);
    auto found=value.devices.find(id);
    return found==value.devices.end() ? nullptr : found->second;
}
std::shared_ptr<Channel> channel(U id) {
    auto& value=state(); std::lock_guard<std::mutex> lock(value.mutex);
    auto found=value.channels.find(id);
    return found==value.channels.end() ? nullptr : found->second;
}
std::shared_ptr<Channel> logicalParent(U id) {
    auto& value=state(); std::lock_guard<std::mutex> lock(value.mutex);
    auto found=value.logicalParents.find(id);
    return found==value.logicalParents.end() ? nullptr : found->second.lock();
}
long available(Channel& value, const std::shared_ptr<Device>& owner) {
    if (!owner || owner->lost) return fail(ERR_DEVICE_NOT_CONNECTED,"Device connection was lost; close and reopen");
    if (value.stopped || owner->closing) return fail(ERR_INVALID_CHANNEL_ID,"Channel is disconnected");
    return STATUS_NOERROR;
}
bool isLinkDown(const PASSTHRU_MSG& message,U linkStatus) {
    return !(message.ProtocolID==bmj::ISO15765_LOGICAL && linkStatus==ERROR_IND) &&
           message.RxStatus==linkStatus && message.DataSize==4 && canId(message)==1;
}
void queueNativeObservation(std::deque<ReceivedMessage>& received,bool& overflow,
                            const PASSTHRU_MSG& message,U handle,U linkStatus,size_t reserved=0) {
    if(received.size()-reserved>=RX_LIMIT) {
        const bool link=isLinkDown(message,linkStatus);
        if(!handle && !link) { overflow=true; return; }
        const auto data=std::find_if(received.begin(),received.end(),[=](const ReceivedMessage& item) {
            return !item.handle && !isLinkDown(item.message,linkStatus);
        });
        if(data!=received.end()) {
            received.erase(data);
            overflow=true;
        } else if(received.size()-reserved>RX_LIMIT) {
            // One extra control slot holds LINK_DOWN alongside the bridge's
            // bounded confirmations. For a direct client's repeated BUS_ON,
            // a later LINK_DOWN supersedes an unread one.
            if(!link) { overflow=true; return; }
            const auto previous=std::find_if(received.begin(),received.end(),[=](const ReceivedMessage& item) {
                return isLinkDown(item.message,linkStatus);
            });
            if(previous!=received.end()) received.erase(previous);
            else {
                // A later reserved result may follow the last replaceable control.
                auto last=received.end();
                do { --last; } while(last->reserved);
                received.erase(last);
                overflow=true;
            }
        }
    }
    received.push_back({message,handle,false});
}
void queueReceived(Channel& value, const PASSTHRU_MSG& msg, U handle = 0) {
    if(value.applicationRecovery) {
        queueNativeObservation(value.received,value.overflow,msg,handle,ERROR_IND,value.unreadResults);
        value.changed.notify_all();
        return;
    }
    if (value.received.size()==RX_LIMIT) {
        value.overflow=true;
        if(gmProtocol(value.protocol)) {
            const U code=msg.RxStatus==ERROR_IND && msg.DataSize==4 ? msg.Data[3] : 1;
            if(code>=1 && code<=4) value.pendingGmErrors|=1UL<<code;
            value.pendingGmErrorTimestamp=msg.Timestamp;
        }
        value.changed.notify_all(); return;
    }
    value.received.push_back({msg,handle,false});
    value.changed.notify_all();
}
void queueLogicalReceived(LogicalChannel& logical,const PASSTHRU_MSG& msg,U handle=0) {
    queueNativeObservation(logical.received,logical.overflow,msg,handle,0x20);
}
void clearReceiveData(std::deque<ReceivedMessage>& received,bool linkDown,U linkStatus) {
    // TX completions and LINK_DOWN describe transport state, not receive data.
    received.erase(std::remove_if(received.begin(),received.end(),[=](const ReceivedMessage& pending) {
        if(pending.handle) return false;
        return !linkDown || !isLinkDown(pending.message,linkStatus);
    }),received.end());
}
// A compatibility client reads one physical channel. Publish complete PDUs
// as the port consumes frames, so filter removal cannot drop or reorder them.
void publishLogicalRx(Channel& value,LogicalChannel& logical) {
    auto& transport=logical.transport;
    while(!transport.received.empty()) {
        auto message=transport.received.front();
        message.ProtocolID=bmj::ISO15765_LOGICAL;
        if(logical.compat) queueReceived(value,message);
        else queueLogicalReceived(logical,message);
        transport.received.pop_front();
        value.changed.notify_all();
    }
    if(transport.overflow) {
        (logical.compat ? value.overflow : logical.overflow)=true;
        transport.overflow=false;
        value.changed.notify_all();
    }
}
static uint32_t indicationTimestamp(const Channel& value) {
    if(value.stoppedClock.at!=Clock::time_point{}) return value.publicTimestamp(0);
    const auto owner=value.device.lock();
    uint32_t tick=0;
    if(!owner || !owner->handle || state().api.timestamp(owner->handle,&tick)!=BM_ERROR_OK) return 0;
    return value.publicTimestamp(tick);
}
void completeLogical(Channel& value,LogicalChannel& logical,U handle,long result,uint32_t stamp) {
    // A compatibility request owns its completion on the parent even after filter removal.
    if(!handle || (logical.disconnected && !logical.compat)) return;
    PASSTHRU_MSG indication{};
    indication.ProtocolID=bmj::ISO15765_LOGICAL;
    indication.RxStatus=result==STATUS_NOERROR ? 0x08u : 0x200u;
    indication.Timestamp=!stamp && result!=STATUS_NOERROR ? indicationTimestamp(value) : value.publicTimestamp(stamp);
    if(logical.compat) queueReceived(value,indication,handle);
    else queueLogicalReceived(logical,indication,handle);
    value.changed.notify_all();
}
void collectLogicalResult(Channel& value,LogicalChannel& logical) {
    long result;
    uint32_t stamp;
    if(logical.transport.result(result,stamp) && logical.transmitting) {
        completeLogical(value,logical,logical.transmitHandle,result,stamp);
        logical.transmitting=false;
    }
}
void cancelLogical(Channel& value,LogicalChannel& logical,long result) {
    if(logical.transmitting) completeLogical(value,logical,logical.transmitHandle,result,0);
    for(const auto& request:logical.transmit) completeLogical(value,logical,request.handle,result,0);
    logical.transmit.clear();
    logical.transmitting=false;
    logical.transmitPeriodic=0;
    logical.transport.clearTx();
    if(value.active && value.active->logicalWire.get()==&logical && !value.active->submitted)
        value.active.reset();
}
void abortLogicalTraffic(Channel& value,long result) {
    for(auto& entry:value.logical) {
        cancelLogical(value,*entry.second,result);
        entry.second->transport.clearRx();
    }
}
void gmError(Channel& value,U code,uint32_t timestamp) {
    if(!gmProtocol(value.protocol)) return;
    PASSTHRU_MSG indication={}; indication.ProtocolID=value.protocol; indication.RxStatus=ERROR_IND;
    indication.DataSize=4; indication.Timestamp=timestamp; putId(indication,code);
    queueReceived(value,indication);
}
bool matches(const Filter& filter, const PASSTHRU_MSG& msg) {
    if ((filter.pattern.TxFlags & CAN_29BIT_ID) != (msg.RxStatus & CAN_29BIT_ID)) return false;
    if (msg.DataSize<filter.pattern.DataSize) return false;
    for (U i=0; i<filter.pattern.DataSize; ++i) {
        if ((msg.Data[i]&filter.mask.Data[i]) != (filter.pattern.Data[i]&filter.mask.Data[i])) return false;
    }
    return true;
}
bool accepted(Channel& value, const PASSTHRU_MSG& msg) {
    bool pass=false;
    for (const auto& entry:value.filters) {
        if (matches(entry.second,msg)) {
            if (entry.second.type==BLOCK_FILTER) return false;
            if (entry.second.type==PASS_FILTER) pass=true;
        }
    }
    return pass;
}
void finish(Channel& value, const std::shared_ptr<Job>& job, long result, uint32_t stamp,
            const uint32_t* cancelledAt=nullptr) {
    if(result==STATUS_NOERROR)++value.completedJobs;else ++value.failedJobs;
    job->complete=true; job->result=result;
    if(auto logical=job->logicalWire) {
        // A clear/disconnect can leave the physical ACK outstanding while the
        // ISO transfer is already cancelled. That ACK still retires this Job.
        const auto* frame=logical->transport.front();
        if(!logical->disconnected && frame && frame->submitted) {
            if(result==STATUS_NOERROR) logical->transport.acknowledged(stamp);
            else logical->transport.failed(result);
            collectLogicalResult(value,*logical);
        }
        value.changed.notify_all();
        return;
    }
    if (job->messageHandle) {
        PASSTHRU_MSG indication{};
        indication.ProtocolID = value.protocol;
        indication.RxStatus = result == STATUS_NOERROR ? 0x08u : 0x200u;
        indication.Timestamp=cancelledAt ? *cancelledAt :
            (!stamp && result!=STATUS_NOERROR ? indicationTimestamp(value) : value.publicTimestamp(stamp));
        if(!job->periodic && rawProtocol(value.protocol)) {
            value.received.push_back({indication,job->messageHandle,true});
            ++value.unreadResults;
        } else queueReceived(value,indication,job->messageHandle);
    }
    if(result==STATUS_NOERROR && isoProtocol(value.protocol)) {
        PASSTHRU_MSG indication=job->message;
        indication.Timestamp=stamp;
        indication.RxStatus=TX_MSG_TYPE|TX_INDICATION|(indication.TxFlags&(CAN_29BIT_ID|ISO15765_ADDR_TYPE));
        if(fdProtocol(value.protocol) && (indication.TxFlags&fdFormat(value.protocol))) indication.RxStatus|=indication.TxFlags&(fdFormat(value.protocol)|fdBrs(value.protocol));
        indication.TxFlags=0; indication.DataSize=4+((indication.RxStatus&ISO15765_ADDR_TYPE)!=0); indication.ExtraDataIndex=0;
        queueReceived(value,indication);
    }
    if (result==STATUS_NOERROR && value.loopback) {
        PASSTHRU_MSG echo=job->message;
        echo.Timestamp=value.publicTimestamp(stamp); echo.RxStatus=TX_MSG_TYPE | (echo.TxFlags & (CAN_29BIT_ID|ISO15765_ADDR_TYPE));
        if (fdProtocol(value.protocol) && (echo.TxFlags&fdFormat(value.protocol))) echo.RxStatus |= echo.TxFlags & (fdFormat(value.protocol)|fdBrs(value.protocol));
        echo.TxFlags=0; echo.ExtraDataIndex=echo.DataSize;
        queueReceived(value,echo);
    }
    value.changed.notify_all();
}
void finishRaw(Channel& value,const std::shared_ptr<Job>& job,long fallback) {
    finish(value,job,job->resolved() ? job->result : fallback,job->ackStamp);
}
void finishBufferedAckWaiters(Channel& value,long result) {
    while(!value.awaitingBufferedAck.empty()) {
        const auto& job=value.awaitingBufferedAck.front().second;
        if(result==STATUS_NOERROR && !job->resolved()) break;
        finishRaw(value,job,result);
        value.awaitingBufferedAck.pop_front();
    }
}
void finishActive(Channel& value,long result,bool stoppedAndDrained=false) {
    if(value.active) finish(value,value.active,result,0);
    value.active.reset();
    while(value.tail.count) {
        auto& slot=value.tail.at(0);
        if(slot.job->submitted && !slot.job->resolved() && !stoppedAndDrained) {
            value.retiredSequences.set(slot.tag);
            if(value.interruptedTx==InterruptedTx::AwaitingAck)
                value.interruptedTx=InterruptedTx::UntrustedAck;
        }
        finishRaw(value,slot.job,result);
        value.tail.pop();
    }
}
void cancelQueuedTransmit(Channel& value,long result) {
    // Unsubmitted raw requests are cancelled together. Zero is a sampled
    // unavailable time, not a reason to poll the device for every handle.
    uint32_t stamp=0;
    const uint32_t* cancelledAt=nullptr;
    for(auto& job:value.transmit) {
        if(job->periodic) cancelledAt=nullptr;
        else if(!cancelledAt && job->messageHandle && rawProtocol(value.protocol)) {
            stamp=indicationTimestamp(value);
            cancelledAt=&stamp;
        }
        finish(value,job,result,0,cancelledAt);
    }
    value.transmit.clear();
}
void cancelTransmit(Channel& value,long result,bool includeQueued=true) {
    finishBufferedAckWaiters(value,result);
    value.iso.clearTx(); value.periodicIso.clearTx(); value.wireSubmitted=false; value.periodicWire=false;
    finishActive(value,result);
    if(value.periodicActive) finish(value,value.periodicActive,result,0);
    value.periodicActive.reset();
    if(includeQueued) cancelQueuedTransmit(value,result);
}
// Time comparisons are local to one short, observed interval. Persist the
// interval of possible old timestamps, not an expiring "newer than" threshold.
bool withinSample(const ClockSample& sample,uint32_t tick) {
    if(sample.at==Clock::time_point{}) return false;
    const auto us=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-sample.at).count();
    return us>=0 && us<0x40000000LL && tick-sample.tick<=static_cast<uint64_t>(us+us/100+5000);
}
bool supportsLegacyResetStatus(const Device& owner);
bool readGen2Stat(const Device& owner,uint16_t selector,uint32_t& value) {
    return state().api.control(owner.handle,0xf4,selector,owner.info.port,&value,sizeof(value))==BM_ERROR_OK;
}
bool readLegacyResetStatus(const Device& owner,uint32_t& request);

bool hostTxQueueEmpty(const Device& owner) {
    constexpr uint16_t hostTxQueue=0xb0;
    uint32_t queued=UINT32_MAX;
    // Only a supporting SDK rejects a short host-queue query locally.
    // Older firmware can return zero for an unknown selector.
    const auto control=state().api.control;
    return control && control(owner.handle,0xf4,hostTxQueue,owner.info.port,nullptr,0)==BM_ERROR_ILLPARAMVAL &&
        readGen2Stat(owner,hostTxQueue,queued) && queued==0;
}

Gen2Retirement sampleGen2Retirement(const Channel& value,const Device& owner) {
    if(!supportsLegacyResetStatus(owner) || !rawProtocol(value.protocol) ||
       !value.nativeTxPending() || value.txClock.at==Clock::time_point{}) return {};
    uint32_t request=UINT32_MAX;
    if(!hostTxQueueEmpty(owner) || !readGen2Stat(owner,0xe0,request)) return {};
    Gen2Retirement retirement;
    retirement.submission=value.txClock;
    retirement.request=request+1u;
    retirement.tag=value.activeSequence;
    return retirement;
}

void verifyGen2Retirement(Channel& value,const Device& owner) {
    const auto attempt=value.gen2Retirement;
    if(attempt.submission.at==Clock::time_point{}) return;
    if(!value.retiredSequences.test(attempt.tag) || Clock::now()-attempt.submission.at>=std::chrono::seconds(8)) {
        value.gen2Retirement={};
        return;
    }
    for(const auto& entry:value.awaitingBufferedAck) if(entry.first==attempt.tag) return;
    auto& api=state().api;
    uint32_t complete=0,cutoff=UINT32_MAX,verify=0;
    if(!readLegacyResetStatus(owner,complete) || complete!=attempt.request) return;
    // The additional counters must corroborate the completed phase and the
    // device clock is sampled before rechecking the request generation.
    constexpr uint16_t resetStates[] = {0xe1,0xe2,0xe3};
    for(const uint16_t id : resetStates) {
        uint32_t pending=UINT32_MAX;
        if(!readGen2Stat(owner,id,pending) || pending) return;
    }
    if(api.control(owner.handle,0xd5,0,owner.info.port,&cutoff,sizeof(cutoff))!=BM_ERROR_OK ||
       !withinSample(attempt.submission,cutoff) || !readLegacyResetStatus(owner,verify) || verify!=complete) return;
    value.oldAckWindows[attempt.tag].insert(attempt.submission.tick,cutoff);
    value.retiredSequences.reset(attempt.tag);
    value.txClock={};
    value.gen2Retirement={};
    // The port proved this reset complete; verify mode and timing in the same status poll.
    if(value.waitingForLegacyReset && value.recovery==BusRecovery::Verifying) value.recoveryReadyAt={};
    trace("GEN2_TX_RETIREMENT_PROVED",value.id,attempt.tag,complete);
}
bool selectRawTag(Channel& value,const Device& owner,uint8_t& selected) {
    auto& api=state().api;
    const auto now=Clock::now();
    const bool clockDue=!value.applicationRecovery && supportsLegacyResetStatus(owner) && (value.txClock.at==Clock::time_point{} ||
        now-value.txClock.at>=std::chrono::seconds(1));
    bool sampled=false;
    for(unsigned i=0;i<256;++i) {
        const uint8_t tag=value.nextSequence++;
        if(value.retiredSequences.test(tag) || (value.nativeTxPending() && tag==value.activeSequence) ||
           value.tail.byTag(tag)) continue;
        const auto old=value.oldAckWindows.find(tag);
        // A reused tag needs a fresh sample from this submission.
        if(!sampled && (clockDue || old!=value.oldAckWindows.end())) {
            uint32_t tick=0;
            value.txClock=api.timestamp(owner.handle,&tick)==BM_ERROR_OK ? ClockSample(tick,now) : ClockSample{};
            sampled=true;
        }
        if(old!=value.oldAckWindows.end() &&
           (value.txClock.at==Clock::time_point{} || old->second.overlapsUpcoming(value.txClock.tick))) continue;
        selected=tag;
        return true;
    }
    return false;
}
void recoverBus(Channel& value,const std::shared_ptr<Device>& owner) {
    // All native operations for this port run under Channel::mutex. Recovery
    // therefore has one owner and never affects another Device/Channel object.
    if(value.applicationRecovery) return;
    // A reset observed during this submission must finish before the driver requests another.
    if(value.gen2ResetWhilePending && value.nativeTxPending()) {
        uint32_t request=0;
        if(!readLegacyResetStatus(*owner,request)) return;
        value.gen2ResetWhilePending=false;
        value.waitingForLegacyReset=true;
        trace("GEN2_RETRY_RESET",value.id,value.activeSequence);
    }
    // Older controllers can reset their local timer when changing CAN mode. Sample
    // on both sides only if a previously submitted frame still needs a trustworthy ACK.
    const auto hostStart=Clock::now();
    uint32_t before=0;
    const bool hasClockSample=(value.nativeTxPending() || value.interruptedTx!=InterruptedTx::None) &&
        state().api.timestamp(owner->handle,&before)==BM_ERROR_OK;
    finishBufferedAckWaiters(value,ERR_TIMEOUT);
    const auto gen2Retirement=sampleGen2Retirement(value,*owner);
    const auto result=state().api.recoverBusOff(owner->handle);
    trace("BUSOFF_RECOVERY",value.id,static_cast<U>(result));
    if(result==BM_ERROR_OK) {
        if(gen2Retirement.submission.at!=Clock::time_point{}) value.gen2Retirement=gen2Retirement;
        // Recovery can return while the original hardware ACK is still queued.
        // Reserve its raw CAN tag before releasing the application job.
        if(rawProtocol(value.protocol) && (value.nativeTxPending() || value.interruptedTx!=InterruptedTx::None))
            value.retiredSequences.set(value.activeSequence);
        cancelTransmit(value,ERR_TIMEOUT,!value.waitingForLegacyReset);
        value.interruptedTx=InterruptedTx::None;
        value.recovery=BusRecovery::Verifying;
        value.recoveryReadyAt=Clock::now()+std::chrono::milliseconds(250);
    } else {
        const auto error=nativeCode(result);
        // A failed reset does not establish that the controller released its frame.
        // Let an actual ACK resolve the old submission while all new sends are gated.
        value.recovery=result==BM_ERROR_BUSTIMEOUT ? BusRecovery::Backoff : BusRecovery::Failed;
        if(value.nativeTxPending() || value.interruptedTx!=InterruptedTx::None) {
            // Only release the worker's synchronous listener. The async submission still belongs to its caller.
            BM_CanModeTypeDef mode=BM_CAN_OFF_MODE;
            auto& api=state().api;
            const bool normal=api.getMode(owner->handle,&mode)==BM_ERROR_OK &&
                physicalCanMode(value.protocol,mode);
            const bool sampled=hasClockSample && normal && api.timestamp(owner->handle,&value.physicalAckAfter)==BM_ERROR_OK;
            // If the timer restarted at zero inside the call, its new reading
            // cannot exceed the elapsed interval. Use a generous skew/rounding
            // allowance and decline ambiguous startup and counter-wrap samples.
            const uint64_t elapsedUs=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-hostStart).count();
            const uint64_t bound=2*elapsedUs+1000;
            const bool sameEpoch=sampled && before>bound && value.physicalAckAfter>=before &&
                value.physicalAckAfter-before<=bound;
            if(!sameEpoch) value.interruptedTx=InterruptedTx::UntrustedAck;
            else if(value.interruptedTx!=InterruptedTx::UntrustedAck) {
                const auto released=api.cancelWrite ? api.cancelWrite(owner->handle) : BM_ERROR_ILLOPERATION;
                value.interruptedTx=released==BM_ERROR_OK ? InterruptedTx::AwaitingAck : InterruptedTx::UntrustedAck;
            }
            if(!value.waitingForLegacyReset) cancelQueuedTransmit(value,error);
        } else {
            cancelTransmit(value,error,!value.waitingForLegacyReset);
        }
        value.recoveryReadyAt=Clock::now()+std::chrono::seconds(1);
        if(error==ERR_DEVICE_NOT_CONNECTED)owner->lost=true;
    }
    value.iso.clearRx(value.wireSubmitted && !value.periodicWire);
    value.periodicIso.clearRx(value.wireSubmitted && value.periodicWire);
    value.changed.notify_all();
}
void failTxClear(Channel& value,Device& owner,BM_StatusTypeDef status) {
    const long error=nativeCode(status);
    if(error==ERR_DEVICE_NOT_CONNECTED) owner.lost=true;
    if(rawProtocol(value.protocol) && (value.nativeTxPending() || value.interruptedTx!=InterruptedTx::None))
        value.retiredSequences.set(value.activeSequence);
    cancelTransmit(value,error);
    value.recovery=BusRecovery::TxClearFailed;
    value.changed.notify_all();
    trace("BUSOFF_RECOVERY_TX_CLEAR_FAILED",value.id,static_cast<U>(status));
}

BM_StatusTypeDef clearTxDirection(const Device& owner) {
    const auto result=state().api.clear(owner.handle,BM_TXQ_BUFFER);
    if(result==BM_ERROR_ILLOPERATION && !supportsDirectionalTxClear(owner)) return BM_ERROR_OK;
    return result;
}

bool supportsLegacyResetStatus(const Device& owner) {
    return state().api.control && localGen2X1(owner.info) && firmwareCode(owner.info)>=0x02060000u;
}

bool readLegacyResetStatus(const Device& owner,uint32_t& request) {
    // These Gen2 per-port statistics use the existing USB GET_STAT command.
    uint32_t before=0,phase=UINT32_MAX;
    return readGen2Stat(owner,0xe0,before) && readGen2Stat(owner,0xe4,phase) && phase==0 &&
        readGen2Stat(owner,0xe0,request) && before==request;
}

void updateBusRecovery(Channel& value,const std::shared_ptr<Device>& owner,bool busOff,bool configured,Clock::time_point now) {
    if(value.recovery==BusRecovery::TxClearFailed) return;
    // The Gen2 controller can report TXBO in configuration mode during its startup reset.
    // Let that reset finish before issuing another request or releasing queued writes.
    if(busOff && !configured && value.nativeWrites==0 && supportsLegacyResetStatus(*owner)) {
        uint32_t phase=0;
        if(readGen2Stat(*owner,0xe4,phase) && phase!=0) {
            value.recovery=BusRecovery::Verifying;
            return;
        }
    }
    if(configured && !busOff) verifyGen2Retirement(value,*owner);
    if(now<value.recoveryReadyAt) return;
    auto& api=state().api;
    if(value.waitingForLegacyReset) {
        uint32_t request=0;
        // Once the reset is idle, a continuing TXBO must reach normal bus-off recovery.
        if((!configured && !busOff) || !readLegacyResetStatus(*owner,request)) return;
        if(busOff && value.recovery==BusRecovery::ConfirmingTxClear) value.recovery=BusRecovery::Verifying;
    }
    if(busOff) {
        if(value.recovery==BusRecovery::Verifying) {
            value.recovery=BusRecovery::Backoff;
            value.recoveryReadyAt=now+std::chrono::seconds(1);
            cancelTransmit(value,ERR_TIMEOUT,!value.waitingForLegacyReset);
            trace("BUSOFF_PERSISTENT",value.id);
        } else {
            recoverBus(value,owner);
        }
    } else if(configured && value.interruptedTx!=InterruptedTx::None) {
        // Local queue removal cannot retire a hardware submission. A confirmed reset or
        // a trusted ACK for the original job must resolve it before sending another frame.
        recoverBus(value,owner);
    } else if(configured && (value.recovery==BusRecovery::Verifying || value.recovery==BusRecovery::Backoff ||
                            value.recovery==BusRecovery::ConfirmingTxClear)) {
        BM_CanModeTypeDef mode=BM_CAN_OFF_MODE;
        const auto result=state().api.getMode(owner->handle,&mode);
        if(result!=BM_ERROR_OK) {
            if(nativeCode(result)==ERR_DEVICE_NOT_CONNECTED) owner->lost=true;
            return;
        }
        // An old-firmware retry can succeed while restoring the loopback mode
        // left by the previous failed attempt. Its ACKs would not be on the bus.
        if(!physicalCanMode(value.protocol,mode)) {
            value.recovery=BusRecovery::Failed;
            value.recoveryReadyAt=now+std::chrono::seconds(1);
            cancelTransmit(value,ERR_TIMEOUT,!value.waitingForLegacyReset);
            trace("BUSOFF_RECOVERY_MODE_MISMATCH",value.id,static_cast<U>(mode));
            return;
        }
        BM_BitrateTypeDef rates={};
        const auto timing=api.getBitrate(owner->handle,&rates);
        if(timing!=BM_ERROR_OK || rates.nbitrate!=value.rate/1000 || rates.dbitrate!=value.dataRate/1000) {
            if(nativeCode(timing)==ERR_DEVICE_NOT_CONNECTED) owner->lost=true;
            value.recoveryReadyAt=now+std::chrono::seconds(1);
            return;
        }
        if(value.recovery!=BusRecovery::ConfirmingTxClear) {
            const bool directional=supportsDirectionalTxClear(*owner);
            auto cleared=api.clear(owner->handle,BM_TXQ_BUFFER);
            // Only a confirmed unsupported port uses the historical listener fallback.
            if(cleared==BM_ERROR_ILLOPERATION && !directional && api.cancelWrite)
                cleared=api.cancelWrite(owner->handle);
            if(cleared!=BM_ERROR_OK) {
                failTxClear(value,*owner,cleared);
                return;
            }
        }
        if(value.waitingForLegacyReset) {
            value.waitingForLegacyReset=false;
            value.legacyResetObserved=true;
        }
        value.recovery=BusRecovery::Ready;
        trace("BUSOFF_RECOVERED",value.id);
    }
}
BM_StatusTypeDef activateController(const Channel& value,const std::shared_ptr<Device>& owner) {
    if(value.listenOnly) {
        auto& api=state().api;
        BM_CanModeTypeDef actual=BM_CAN_OFF_MODE;
        auto result=api.mode(owner->handle,BM_CAN_LISTEN_ONLY_MODE);
        if(result==BM_ERROR_OK) result=api.getMode(owner->handle,&actual);
        bmj::diagnostic::event(owner->diagnostics,"LISTEN_ONLY_MODE",value.id,actual,result);
        if(result!=BM_ERROR_OK) return result;
        return actual==BM_CAN_LISTEN_ONLY_MODE ? BM_ERROR_OK : BM_ERROR_CONFIG;
    }
    const auto mode=value.applicationRecovery ? BM_CAN_DISABLE_AUTO_BUSOFF_RECOVERY : BM_CAN_NORMAL_MODE;
    const auto result=state().api.mode(owner->handle,mode);
    if(result!=BM_ERROR_OK || !value.applicationRecovery || !supportsLegacyResetStatus(*owner)) return result;
    // Gen2 can accept a write during activation and then lose its completion.
    const auto deadline=Clock::now()+std::chrono::milliseconds(250);
    // The mode request can return before the device starts reconfiguration.
    do {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        uint32_t phase=0;
        if(readGen2Stat(*owner,0xe4,phase) && phase==0) return BM_ERROR_OK;
    } while(Clock::now()<deadline);
    return BM_ERROR_BUSTIMEOUT;
}
BM_StatusTypeDef restartStoppedController(Channel& value,const std::shared_ptr<Device>& owner) {
    if(!value.controllerStopped) return BM_ERROR_OK;
    const auto result=activateController(value,owner);
    if(result==BM_ERROR_OK) value.controllerStopped=false;
    return result;
}
void receiveFrame(Channel& value,const BM_DataTypeDef& data);
void indicateLinkDown(Channel& value,const std::shared_ptr<Device>& owner);
BM_StatusTypeDef readControllerState(const std::shared_ptr<Device>& owner,BM_CanStatusInfoTypeDef& status) {
    const auto result=state().api.status(owner->handle,&status);
    return result & ~(BM_ERROR_ANYBUSERR | BM_ERROR_QXMTFULL) ? result : BM_ERROR_OK;
}
BM_StatusTypeDef readPendingCompletion(Channel& value,const std::shared_ptr<Device>& owner,bool drainStopped=false) {
    // Keep received frames and their order while looking for an already delivered ACK.
    // A running port may keep receiving indefinitely. Once stopped, the
    // remaining host queue is finite and can contain the last hardware ACK.
    for(size_t i=0;drainStopped || (value.active && value.active->submitted && (value.controllerStopped || i<RX_LIMIT));++i) {
        BM_DataTypeDef data={};
        const auto result=state().api.read(owner->handle,&data);
        if(result==BM_ERROR_QRCVEMPTY || result==BM_ERROR_BUSOFF) return BM_ERROR_OK;
        if(result!=BM_ERROR_OK) return result;
        ++value.nativeReads;
        receiveFrame(value,data);
    }
    return BM_ERROR_OK;
}
BM_StatusTypeDef retireStoppedTransmit(Channel& value,const Device& owner) {
    auto& api=state().api;
    // BM_ClearBuffer includes the port's firmware TX queue from 2.4.12.
    // Earlier firmware uses BMAPI's synchronous internal-loopback flush, which
    // restores the starting mode (OFF) before returning.
    const auto retired=BM_VERSION_CODE(owner.info.version)>=0x02040C00u ? api.clearAll(owner.handle) : api.recover(owner.handle);
    if(retired!=BM_ERROR_OK && value.nativeTxPending()) {
        // A failed legacy flush may have left loopback active. Neither an ACK nor
        // the cached OFF state is trustworthy until the next explicit retirement.
        value.interruptedTx=InterruptedTx::UntrustedAck;
        if(value.applicationRecovery) value.controllerStopped=false;
    }
    return retired;
}
static BM_StatusTypeDef readPortClock(const Device& owner,uint32_t& tick) {
    BM_StatusTypeDef stampResult=state().api.timestamp(owner.handle,&tick);
    if(stampResult==BM_ERROR_ILLOPERATION && localGen2X1(owner.info)) {
        // The first read can hit the controller's post-configuration busy window.
        std::this_thread::sleep_for(std::chrono::milliseconds(6));
        stampResult=state().api.timestamp(owner.handle,&tick);
        bmj::diagnostic::event(owner.diagnostics,"INITIAL_TIMESTAMP_RETRY",owner.id,static_cast<U>(stampResult));
    }
    return stampResult;
}
static bool legacyX1(const BM_ChannelInfoTypeDef& info) {
    return localGen2X1(info) && info.pid==0xF112 && firmwareCode(info)<0x02040C00u;
}
// Both the first stop and final activation can reset the same native clock.
// Use host elapsed time only between those samples, never for wire ACK checks.
static BM_StatusTypeDef preservePortClock(Channel& value,const Device& owner) {
    if(!value.applicationRecovery || !legacyX1(owner.info) || value.stoppedClock.at!=Clock::time_point{}) return BM_ERROR_OK;
    uint32_t tick=0;
    const auto sampled=readPortClock(owner,tick);
    // An idle Disconnect can still time out after the mode change and keep
    // the channel alive. A clock read alone must not prevent an idle close.
    if(sampled==BM_ERROR_OK) value.stoppedClock={tick+value.timestampOffset,Clock::now()};
    else if(!value.nativeTxPending() && !value.busOffReported) return BM_ERROR_OK;
    return sampled;
}
static BM_StatusTypeDef stopPort(Channel& value,const Device& owner,BM_CanModeTypeDef mode) {
    const auto previous=value.stoppedClock;
    const auto sampled=preservePortClock(value,owner);
    if(sampled!=BM_ERROR_OK) return sampled;
    const auto result=state().api.mode(owner.handle,mode);
    if(result!=BM_ERROR_OK) value.stoppedClock=previous;
    return result;
}
static BM_StatusTypeDef resumePortClock(Channel& value,const Device& owner) {
    if(value.stoppedClock.at==Clock::time_point{}) return BM_ERROR_OK;
    uint32_t tick=0;
    const auto result=readPortClock(owner,tick);
    if(result!=BM_ERROR_OK) return result;
    value.timestampOffset=value.publicTimestamp(0)-tick;
    value.stoppedClock={};
    return BM_ERROR_OK;
}
// The caller holds the channel lock. Serialize the native handle change with
// enumeration and device open/close, retaining the J2534 channel and filters.
static BM_StatusTypeDef reopenStoppedX1(Channel& value,Device& owner) {
    auto& shared=state();
    std::lock_guard<std::mutex> lock(shared.mutex);
    auto result=shared.api.close(owner.handle);
    if(result!=BM_ERROR_OK) return result;
    owner.handle=nullptr;
    BM_ChannelHandle replacement=nullptr;
    auto timing=value.appliedTiming;
    const auto term=value.termination ? BM_TRESISTOR_120 : BM_TRESISTOR_DISABLED;
    result=shared.api.open(&replacement,&owner.info,owner.idleMode(),term,&timing,nullptr,0);
    if(result!=BM_ERROR_OK) { owner.lost=true; return result; }
    owner.handle=replacement;
    value.controllerStopped=true;
    return BM_ERROR_OK;
}
enum class TxClearRequest { Application, Worker, BusOn, ClearQueue };
// Verified on Gen3 from 3.2.4.1: directional TX clear revokes publication
// of pre-clear mailbox acknowledgments. Already published USB records
// still require the device-clock boundary below.
bool canReclaimOnline(const Channel& value,const Device& owner) {
    if(firmwareCode(owner.info)<0x03020401u || value.controllerStopped ||
       value.recovery!=BusRecovery::Ready || value.busOffReported || value.retiredWhileTxPassive ||
       !value.awaitingBufferedAck.empty() || value.retiredSequences!=value.clearedSequences) return false;
    BM_CanStatusInfoTypeDef status={};
    return state().api.status(owner.handle,&status)==BM_ERROR_OK &&
        !status.TXBO && !status.TXBP && !status.TXWARN && !status.RXBP && !status.RXWARN;
}
BM_StatusTypeDef reclaimClearedTags(Channel& value,const std::shared_ptr<Device>& owner,TxClearRequest request) {
    if(value.applicationRecovery || !rawProtocol(value.protocol) || !localGen3(*owner) ||
       value.retiredSequences.count()+rawDepth<=value.retiredSequences.size()) return BM_ERROR_OK;
    // Other recovery states must finish their own hardware verification
    // first. An explicit clear is also the retry path out of TxClearFailed.
    if(value.interruptedTx!=InterruptedTx::None ||
       (value.recovery!=BusRecovery::Ready && value.recovery!=BusRecovery::TxClearFailed)) return BM_ERROR_OK;
    if(request!=TxClearRequest::Application || !canReclaimOnline(value,*owner)) {
        if(!value.controllerStopped) {
            const auto stopped=stopPort(value,*owner,BM_CAN_OFF_MODE);
            if(stopped!=BM_ERROR_OK) return stopped;
            value.controllerStopped=true;
        }
        const auto drained=readPendingCompletion(value,owner,true);
        const auto restarted=restartStoppedController(value,owner);
        if(restarted!=BM_ERROR_OK) return restarted;
        if(drained!=BM_ERROR_OK) return drained;
    }
    uint32_t tick=0;
    const auto sampled=readPortClock(*owner,tick);
    if(sampled!=BM_ERROR_OK) return sampled;
    finishBufferedAckWaiters(value,ERR_TIMEOUT);
    value.clearBoundary=ClockSample(tick,Clock::now());
    value.clearedSequences.reset();
    value.retiredSequences.reset();
    return BM_ERROR_OK;
}
BM_StatusTypeDef clearTransmitBuffer(Channel& value,const std::shared_ptr<Device>& owner,bool holdOff,
                                     TxClearRequest request=TxClearRequest::Application) {
    auto& api=state().api;
    if((!value.applicationRecovery && request!=TxClearRequest::Worker) || !value.active || !value.active->submitted)
        return api.clearDirection(owner->handle,BM_TXQ_BUFFER);
    holdOff=value.applicationRecovery && (holdOff || value.busOffReported || value.controllerStopped);
    const auto pending=readPendingCompletion(value,owner);
    if(pending!=BM_ERROR_OK || !value.active) return pending;
    // A directional clear can suppress a mailbox ACK even when the peer
    // received the frame. With the channel locked the worker cannot refill
    // the window. Give only the already submitted batch one shared deadline.
    if(request==TxClearRequest::ClearQueue && !holdOff && rawProtocol(value.protocol) &&
       localGen3(*owner) && supportsDirectionalTxClear(*owner) && !value.legacyEndpoint &&
       !value.active->periodic && !value.active->transmitFault &&
       value.interruptedTx==InterruptedTx::None && value.recovery==BusRecovery::Ready) {
        const auto start=Clock::now();
        const auto idle=std::chrono::milliseconds(20);
        const auto limit=start+std::chrono::milliseconds(100);
        auto deadline=start+idle;
        while(Clock::now()<deadline) {
            const auto remaining=value.tail.count;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            const auto result=readPendingCompletion(value,owner);
            if(result!=BM_ERROR_OK || !value.active) return result;
            // Only an advancing submitted prefix can extend the poll.
            if(value.tail.count<remaining) deadline=std::min(limit,Clock::now()+idle);
        }
    }
    const auto cleared=api.clear(owner->handle,BM_TXQ_BUFFER);
    if(cleared!=BM_ERROR_OK && cleared!=BM_ERROR_ILLOPERATION) return cleared;
    const auto confirmed=readPendingCompletion(value,owner);
    if(confirmed!=BM_ERROR_OK || !value.active) return confirmed;
    if(!holdOff) {
        BM_CanStatusInfoTypeDef status={};
        const auto observed=readControllerState(owner,status);
        if(observed!=BM_ERROR_OK) return observed;
        if(status.TXBO) {
            if(!value.applicationRecovery) return BM_ERROR_BUSOFF;
            indicateLinkDown(value,owner);
            holdOff=true;
        }
    }
    // The host and firmware queues can be empty while the CAN controller
    // is still retrying its mailbox. Stop this port before reporting TX_FAILED.
    if(!value.controllerStopped || value.interruptedTx==InterruptedTx::UntrustedAck) {
        const auto stopped=stopPort(value,*owner,BM_CAN_OFF_MODE);
        if(stopped!=BM_ERROR_OK) return stopped;
        value.controllerStopped=true;
        value.active->transmitFault=true;
    }
    const auto drained=readPendingCompletion(value,owner);
    if(drained!=BM_ERROR_OK) {
        if(value.applicationRecovery) indicateLinkDown(value,owner);
        return drained;
    }
    if(value.active) {
        if(cleared==BM_ERROR_ILLOPERATION) {
            // LINK_DOWN keeps the port offline until the application's BUS_ON.
            if(holdOff && request==TxClearRequest::Worker) return BM_ERROR_OK;
            const bool retry=value.interruptedTx==InterruptedTx::UntrustedAck;
            auto retired=retireStoppedTransmit(value,*owner);
            // Only an explicit BUS_ON may replace a legacy X1 port after its
            // previous retirement failed and loopback cleanup times out again.
            if(request==TxClearRequest::BusOn && retry && retired==BM_ERROR_BUSTIMEOUT &&
               legacyX1(owner->info)) {
                retired=reopenStoppedX1(value,*owner);
                bmj::diagnostic::event(owner->diagnostics,"BUS_ON_X1_REOPEN",value.id,retired);
            }
            if(retired!=BM_ERROR_OK) {
                if(value.applicationRecovery && !owner->lost) indicateLinkDown(value,owner);
                return retired;
            }
        }
        value.interruptedTx=InterruptedTx::None;
        finishActive(value,ERR_TIMEOUT,true);
    }
    if(holdOff) return BM_ERROR_OK;
    auto restarted=restartStoppedController(value,owner);
    if(restarted==BM_ERROR_OK) restarted=resumePortClock(value,*owner);
    if(restarted!=BM_ERROR_OK && value.applicationRecovery) indicateLinkDown(value,owner);
    return restarted;
}
long cancelPeriodicJobs(Channel& value,const std::shared_ptr<Device>& owner,U id) {
    if(value.retiringTx() && value.active && value.active->periodic &&
       (!id || value.active->periodic==id)) return fail(ERR_CHANNEL_IN_USE,"Transmit retirement in progress");
    const bool iso=isoProtocol(value.protocol);
    auto& active=iso ? value.periodicActive : value.active;
    if(active && active->periodic && (!id || active->periodic==id)) {
        const bool submitted=iso ? (value.wireSubmitted && value.periodicWire) : active->submitted;
        if(submitted) {
            const auto result=value.applicationRecovery ? clearTransmitBuffer(value,owner,value.busOffReported) : clearTxDirection(*owner);
            if(result!=BM_ERROR_OK) return nativeFailure(result,"Cancel periodic transmission");
            value.wireSubmitted=false; value.periodicWire=false;
        }
        if(iso) value.periodicIso.cancelSend();
        if(active) { finish(value,active,ERR_INVALID_MSG_ID,0); active.reset(); }
    }
    value.transmit.erase(std::remove_if(value.transmit.begin(),value.transmit.end(),
        [id](const std::shared_ptr<Job>& job){return job->periodic && (!id || job->periodic==id);}),value.transmit.end());
    return STATUS_NOERROR;
}
long validateMessage(const Channel& value, const PASSTHRU_MSG& msg) {
    if(value.listenOnly) return fail(ERR_NOT_SUPPORTED,"Listen-only channels cannot transmit");
    if(msg.ProtocolID!=value.protocol) return fail(ERR_MSG_PROTOCOL_ID,"Message protocol differs from the channel");
    const bool iso=isoProtocol(value.protocol);
    const U maximum=iso && !fdProtocol(value.protocol)
        ? 4UL+((msg.TxFlags&ISO15765_ADDR_TYPE)!=0)+bmj::ISO_CLASSIC_MAX_PDU
        : (iso ? 4128UL : 68UL);
    if(msg.DataSize<4 || msg.DataSize>maximum) return fail(ERR_INVALID_MSG,"Invalid CAN message size");
    U allowed=CAN_29BIT_ID;
    if(iso) allowed|=ISO15765_ADDR_TYPE|ISO15765_FRAME_PAD;
    if(fdProtocol(value.protocol)) allowed |= fdFormat(value.protocol)|fdBrs(value.protocol);
    if(msg.TxFlags & ~allowed) return fail(ERR_INVALID_MSG,"Unsupported CAN transmit flags");
    const bool extended=(msg.TxFlags & CAN_29BIT_ID)!=0;
    if(!(value.flags & CAN_ID_BOTH) && extended!=((value.flags & CAN_29BIT_ID)!=0))
        return fail(ERR_INVALID_MSG,"Message identifier format differs from the channel");
    if(canId(msg)>(extended ? 0x1FFFFFFFUL : 0x7FFUL)) return fail(ERR_INVALID_MSG,"CAN identifier out of range");
    if(iso) {
        if(msg.DataSize<=4UL+((msg.TxFlags&ISO15765_ADDR_TYPE)!=0)) return fail(ERR_INVALID_MSG,"Missing ISO-TP payload");
        return value.iso.validate(msg);
    }
    const U size=msg.DataSize-4;
    const bool fd=fdProtocol(value.protocol) && (msg.TxFlags & fdFormat(value.protocol));
    if((!fd && size>8) || dlc(size)<0) return fail(ERR_INVALID_MSG,"Invalid frame payload length");
    return STATUS_NOERROR;
}
void receiveFrame(Channel& value, const BM_DataTypeDef& data) {
    if((data.header.type & ~BM_ACK_DATA)!=BM_CAN_FD_DATA || data.length<8) return;
    const auto* frame=reinterpret_cast<const BM_CanMessageTypeDef*>(data.payload);
    if(data.header.type & BM_ACK_DATA) {
        // A header-only ACK cannot distinguish two uses of the same wire tag.
        // Reserve an unconfirmed tag until its one completion is consumed.
        if(value.interruptedTx==InterruptedTx::UntrustedAck) return;
        const uint8_t sequence=static_cast<uint8_t>(frame->ctrl.tx.SEQ);
        // USB can deliver an old event after tag reclamation. Its
        // device timestamp, unlike the time of the read, precedes the new epoch.
        const auto& boundary=value.clearBoundary;
        if(boundary.at!=Clock::time_point{} && Clock::now()-boundary.at<std::chrono::microseconds(0x40000000)) {
            const uint32_t elapsed=data.timestamp-boundary.tick;
            if(!elapsed || elapsed>=0x80000000u) return;
        }
        const auto old=value.oldAckWindows.find(sequence);
        if(old!=value.oldAckWindows.end() && old->second.contains(data.timestamp)) {
            // Across a device-clock wrap this can be the current physical ACK.
            // Resolve the uncertainty on this port before advancing the FIFO.
            if(value.recovery==BusRecovery::Ready && value.active && value.active->submitted &&
               sequence==value.activeSequence && withinSample(value.txClock,data.timestamp))
                value.recovery=BusRecovery::RetiringTx;
            return;
        }
        // A caller may have cleared its job after a failed hardware reset.
        // Its retired tag must still pass the epoch and frame checks below.
        const bool interrupted=value.interruptedTx!=InterruptedTx::None && sequence==value.activeSequence;
        if(!isoProtocol(value.protocol) && value.retiredSequences.test(sequence) && !interrupted) {
            for(auto& waiting:value.awaitingBufferedAck) {
                if(waiting.first!=sequence || waiting.second->resolved()) continue;
                waiting.second->confirmed=true;
                waiting.second->ackStamp=data.timestamp;
                break;
            }
            finishBufferedAckWaiters(value,STATUS_NOERROR);
            // Duplicate events for a cancelled raw tag must not match a
            // later use before the same port has crossed a clear boundary.
            if(!value.clearedSequences.test(sequence)) value.retiredSequences.reset(sequence);
            return;
        }

        auto* follower=value.tail.byTag(sequence);
        if(follower && follower->job->resolved()) return;
        // A local clear may already have completed the API request. The original
        // sequence still belongs to the hardware until its physical ACK or a reset.
        if(value.interruptedTx==InterruptedTx::AwaitingAck) {
            const auto& sent=follower ? follower->frame : value.submittedFrame;
            const uint32_t elapsed=data.timestamp-value.physicalAckAfter;
            // Both timestamps use the device microsecond clock. Ignore records from
            // the recovery interval, including loopback traffic delivered after mode restoration.
            if(!elapsed || elapsed>=0x80000000u || (!follower && sequence!=value.activeSequence) ||
               frame->ctrl.tx.IDE!=sent.ctrl.tx.IDE || frame->ctrl.tx.DLC!=sent.ctrl.tx.DLC ||
               frame->ctrl.tx.FDF!=sent.ctrl.tx.FDF || frame->ctrl.tx.BRS!=sent.ctrl.tx.BRS ||
               frame->ctrl.tx.RTR!=sent.ctrl.tx.RTR || frame->id.SID!=sent.id.SID ||
               (sent.ctrl.tx.IDE && frame->id.EID!=sent.id.EID)) return;
            auto owner=value.device.lock();
            uint32_t current=0;
            if(!owner || state().api.timestamp(owner->handle,&current)!=BM_ERROR_OK) return;
            // Compare distances from the same sample so a natural 32-bit wrap preserves ordering.
            const uint32_t window=current-value.physicalAckAfter;
            if(window>=0x80000000u || elapsed>window) return;
            // Some ports return only the CAN header in a TX event. Compare any echo bytes supplied.
            const size_t bytes=std::min<size_t>(data.length-8,lengths[sent.ctrl.tx.DLC]);
            if(memcmp(frame->payload,sent.payload,bytes)) return;
            if(!value.active) {
                value.retiredSequences.reset(sequence);
                value.interruptedTx=InterruptedTx::None;
            }
        }
        if(follower) {
            follower->job->confirmed=true;
            follower->job->ackStamp=data.timestamp;
            return;
        }
        if(isoProtocol(value.protocol)) {
            if(value.wireSubmitted && frame->ctrl.tx.SEQ==value.activeSequence) {
                (value.periodicWire ? value.periodicIso : value.iso).acknowledged(data.timestamp);
                value.wireSubmitted=false; value.periodicWire=false;
            }
            return;
        }
        if(value.active && value.active->submitted && frame->ctrl.tx.SEQ==value.activeSequence) {
            value.legacyResetObserved=false;
            finish(value,value.active,STATUS_NOERROR,data.timestamp);
            value.active.reset();
            while(value.tail.count) {
                auto& slot=value.tail.at(0);
                if(!slot.job->resolved()) {
                    value.active=std::move(slot.job);
                    value.activeSequence=slot.tag;
                    value.submittedFrame=slot.frame;
                    value.submittedAt=slot.submittedAt;
                    value.tail.pop();
                    break;
                }
                finishRaw(value,slot.job,STATUS_NOERROR);
                value.tail.pop();
            }
            // Keep validating the recovery epoch until the last outstanding ACK.
            if(!value.active && value.interruptedTx==InterruptedTx::AwaitingAck)
                value.interruptedTx=InterruptedTx::None;
        }
        return;
    }
    if(!value.connected || (value.retiringTx() && value.interruptedTx==InterruptedTx::UntrustedAck)) return;
    if(frame->ctrl.rx.RTR || (!fdProtocol(value.protocol) && frame->ctrl.rx.FDF)) return;
    if(!(value.flags & CAN_ID_BOTH) && (static_cast<bool>(frame->ctrl.rx.IDE)!=((value.flags & CAN_29BIT_ID)!=0))) return;
    const U bytes=lengths[frame->ctrl.rx.DLC];
    if(data.length<8+bytes) { value.overflow=true; return; }
    PASSTHRU_MSG msg={};
    msg.ProtocolID=value.protocol; msg.Timestamp=value.publicTimestamp(data.timestamp);
    msg.DataSize=4+bytes; msg.ExtraDataIndex=msg.DataSize;
    msg.RxStatus=frame->ctrl.rx.IDE ? CAN_29BIT_ID : 0;
    if(fdProtocol(value.protocol) && frame->ctrl.rx.FDF) {
        msg.RxStatus |= fdFormat(value.protocol);
        if(frame->ctrl.rx.BRS) msg.RxStatus |= fdBrs(value.protocol);
        if(frame->ctrl.rx.ESI) msg.RxStatus |= fdEsi(value.protocol);
    }
    putId(msg,frame->ctrl.rx.IDE ? BM_GET_EXT_MSG_ID(frame->id) : BM_GET_STD_MSG_ID(frame->id));
    memcpy(msg.Data+4,frame->payload,bytes);
    if(isoProtocol(value.protocol)) value.iso.receive(msg,data.timestamp);
    else {
        if(value.active && value.active->submitted && value.active->firstAfterRecovery)
            value.active->receivedWhilePending=true;
        if(accepted(value,msg)) queueReceived(value,msg);
        if(!value.busOffReported) {
            for(auto& entry:value.logical) {
                auto& logical=*entry.second;
                msg.ProtocolID=logical.protocol;
                logical.transport.receive(msg,data.timestamp);
                if(logical.compat) publishLogicalRx(value,logical);
            }
        }
    }
}
BM_StatusTypeDef discardInterruptedTx(Channel& value,const std::shared_ptr<Device>& owner,bool holdOff,TxClearRequest request) {
    if(!value.active || !value.active->submitted) return BM_ERROR_OK;
    const auto result=clearTransmitBuffer(value,owner,holdOff,request);
    if(result!=BM_ERROR_OK) {
        if(nativeCode(result)==ERR_DEVICE_NOT_CONNECTED) owner->lost=true;
        nativeFailure(result,"Discard interrupted CAN transmission");
        return result;
    }
    return BM_ERROR_OK;
}
void indicateLinkDown(Channel& value,const std::shared_ptr<Device>& owner) {
    if(value.busOffReported || (!value.applicationRecovery && !gmProtocol(value.protocol))) return;
    PASSTHRU_MSG indication={};
    indication.ProtocolID=value.protocol; indication.RxStatus=ERROR_IND; indication.DataSize=4;
    putId(indication,value.applicationRecovery ? 1u : 2u); // 05.00 LINK_DOWN or legacy GM error
    indication.Timestamp=indicationTimestamp(value);
    queueReceived(value,indication);
    value.busOffReported=true;
    if(value.applicationRecovery) bmj::diagnostic::event(owner->diagnostics,"LINK_DOWN",value.id);
    abortLogicalTraffic(value,ERR_TIMEOUT);
    indication.ProtocolID=bmj::ISO15765_LOGICAL;
    indication.RxStatus=0x20;
    for(auto& entry:value.logical) if(!entry.second->compat) queueLogicalReceived(*entry.second,indication);
}
void reportBusOff(Channel& value,const std::shared_ptr<Device>& owner) {
    if(value.busOffReported) return;
    if(value.applicationRecovery) discardInterruptedTx(value,owner,true,TxClearRequest::Worker);
    indicateLinkDown(value,owner);
}
void pollLogical(Channel& value,Clock::time_point now) {
    for(auto& entry:value.logical) {
        auto& logical=*entry.second;
        auto& transport=logical.transport;
        const bool ownsWire=value.active && value.active->logicalWire.get()==&logical;
        if(!ownsWire) {
            transport.poll();
            collectLogicalResult(value,logical);
            if(!logical.transmitting && (!transport.halfDuplex || !transport.receiving())) {
                const auto periodic=std::find_if(logical.periodic.begin(),logical.periodic.end(),[now](const auto& item) {
                    return now>=item.second.next;
                });
                if(periodic!=logical.periodic.end() || !logical.transmit.empty()) {
                    ReceivedMessage request{};
                    if(periodic!=logical.periodic.end()) {
                        auto& item=periodic->second;
                        request={item.message,item.handle};
                        item.next=now+std::chrono::milliseconds(item.interval);
                    } else {
                        request=logical.transmit.front();
                        logical.transmit.pop_front();
                    }
                    const long started=transport.start(request.message);
                    if(started==STATUS_NOERROR) {
                        logical.transmitting=true;
                        logical.transmitHandle=request.handle;
                        logical.transmitPeriodic=periodic==logical.periodic.end() ? 0 : periodic->first;
                    } else completeLogical(value,logical,request.handle,started,0);
                }
            }
        }
        publishLogicalRx(value,logical);
    }
}
std::shared_ptr<Job> nextLogicalWire(Channel& value,bool allowData) {
    auto next=value.logical.upper_bound(value.lastLogical);
    for(size_t i=0;i<value.logical.size();++i,++next) {
        if(next==value.logical.end()) next=value.logical.begin();
        auto& transport=next->second->transport;
        const auto* wire=transport.front();
        if(wire && wire->flow && IsoTpTimeAfter(isotp_user_get_us(),wire->confirmDeadline)) {
            transport.failed(ERR_TIMEOUT);
            continue;
        }
        if(!wire || (!allowData && !wire->flow)) continue;
        auto job=std::make_shared<Job>();
        job->logicalWire=next->second;
        job->flow=wire->flow; job->flowDeadline=wire->confirmDeadline;
        job->message.ProtocolID=value.protocol;
        job->message.TxFlags=wire->flags&(CAN_29BIT_ID|FD_CAN_FORMAT|FD_CAN_BRS);
        job->message.DataSize=4+wire->size;
        putId(job->message,wire->id);
        memcpy(job->message.Data+4,wire->data,wire->size);
        transport.submitted();
        value.lastLogical=next->first;
        return job;
    }
    return {};
}
// Raw periodic jobs use the same submitRaw counter. They run alone at
// the head, never as followers. A configured timer is not another writer.
// The device reports a port count, not tags. Freeze refill on partial loss:
// ACKs can still reduce the pending set, but a new submission invalidates
// attribution. Elapsed time alone is never evidence of a lost transmission.
bool observedWindowLoss(Channel& value,const Device& owner,Clock::time_point now) {
    const auto previous=value.lossSample;
    value.lossSample={};
    if(!rawProtocol(value.protocol) || !localGen3(owner) || firmwareCode(owner.info)<0x03020401u ||
       !state().api.control || value.legacyEndpoint || !value.logical.empty() ||
       value.active->logicalWire || !value.awaitingBufferedAck.empty() ||
       value.interruptedTx!=InterruptedTx::None || value.controllerStopped ||
       now-value.submittedAt<std::chrono::milliseconds(20)) return false;
    // BM_GET_STAT / BM_STAT_LOST_TX_MESSAGE. Skip failed or saturated reads.
    uint32_t lost=UINT32_MAX;
    if(!readGen2Stat(owner,0x82,lost) || lost>=999999999u) return false;
    unsigned pending=1;
    for(size_t i=0;i<value.tail.count;++i) {
        const auto& job=*value.tail.at(i).job;
        if(job.submitted && !job.resolved()) ++pending;
    }
    if(previous.writes==value.nativeWrites && lost>previous.lost) {
        const uint32_t delta=lost-previous.lost;
        if(delta==pending) {
            trace("TX_WINDOW_LOST",value.id,value.activeSequence,pending);
            return true;
        }
        if(delta<pending) {
            value.lossSample=previous;
            value.lossSample.partial=true;
            return false;
        }
    }
    value.lossSample.writes=value.nativeWrites;
    value.lossSample.lost=lost;
    return false;
}

void finishRetiredTransmit(Channel& value,bool txPassive,bool buffered) {
    value.retiredSequences.set(value.activeSequence);
    value.retiredWhileTxPassive=txPassive;
    // TX-only clear preserves RX. The old job can already have a physical ACK
    // queued behind ordinary traffic. Advance the FIFO while the reader drains it.
    if(buffered) {
        value.awaitingBufferedAck.emplace_back(value.activeSequence,std::move(value.active));
        while(value.tail.count) {
            auto& slot=value.tail.at(0);
            if(slot.job->submitted && !slot.job->resolved()) value.retiredSequences.set(slot.tag);
            value.awaitingBufferedAck.emplace_back(slot.tag,std::move(slot.job));
            value.tail.pop();
        }
    } else finishActive(value,ERR_TIMEOUT);
}
BM_StatusTypeDef retirePassiveTransmit(Channel& value,Device& owner,bool txPassive) {
    auto& api=state().api;
    const auto handle=owner.handle;
    if(value.recovery==BusRecovery::RetiringTx) {
        if(!value.active) return BM_ERROR_OK;
        const auto cleared=api.clear(handle,BM_TXQ_BUFFER);
        if(cleared==BM_ERROR_OK) {
            finishRetiredTransmit(value,txPassive,true);
            return BM_ERROR_OK;
        }
        if(supportsDirectionalTxClear(owner)) return cleared;
        if(cleared!=BM_ERROR_ILLOPERATION) return BM_ERROR_ILLHW;
        finishBufferedAckWaiters(value,ERR_TIMEOUT);
        value.recovery=BusRecovery::RetiringLegacyTx;
    }
    auto result=api.mode(handle,BM_CAN_OFF_MODE);
    if(result!=BM_ERROR_OK) return result;
    BM_CanModeTypeDef mode=BM_CAN_NORMAL_MODE;
    result=api.getMode(handle,&mode);
    if(result!=BM_ERROR_OK || mode!=BM_CAN_OFF_MODE) return result==BM_ERROR_OK ? BM_ERROR_CONFIG : result;

    // The stopped port cannot add physical traffic. Drain a bounded batch
    // per turn, preserving RX and giving an already delivered ACK priority.
    if(value.active && value.interruptedTx==InterruptedTx::None) {
        for(unsigned i=0;i<128;++i) {
            BM_DataTypeDef data={};
            result=api.read(handle,&data);
            if(result==BM_ERROR_QRCVEMPTY || result==BM_ERROR_BUSOFF) break;
            if(result!=BM_ERROR_OK) return result;
            ++value.nativeReads;
            receiveFrame(value,data);
            if(!value.active) break;
            if(i==127) return BM_ERROR_QXMTFULL;
        }
    }
    if(value.active || value.interruptedTx!=InterruptedTx::None) {
        // BMAPI owns the legacy controller flush and may enter loopback before
        // failing. Never use a completion from that interval.
        value.interruptedTx=InterruptedTx::UntrustedAck;
        result=api.clearAll(handle);
        if(result!=BM_ERROR_OK) {
            failTxClear(value,owner,result);
            return result;
        }
        const auto gen2Retirement=sampleGen2Retirement(value,owner);
        result=api.recoverBusOff(handle);
        if(result==BM_ERROR_OK && gen2Retirement.submission.at!=Clock::time_point{}) value.gen2Retirement=gen2Retirement;
        const auto listener=api.cancelWrite ? api.cancelWrite(handle) : BM_ERROR_ILLOPERATION;
        if(result==BM_ERROR_OK) result=listener;
        if(result!=BM_ERROR_OK) return result;
        if(value.active) finishRetiredTransmit(value,txPassive,false);
        value.interruptedTx=InterruptedTx::None;
    }
    // A failed old-firmware recovery can leave the temporary fast timing
    // installed. Restore the last verified settings before re-enabling CAN.
    BM_BitrateTypeDef timing={};
    result=api.getBitrate(handle,&timing);
    if(result!=BM_ERROR_OK) return result;
    if(memcmp(&timing,&value.appliedTiming,sizeof(timing))) {
        result=api.bitrate(handle,&value.appliedTiming);
        if(result==BM_ERROR_OK) result=api.getBitrate(handle,&timing);
        if(result!=BM_ERROR_OK || memcmp(&timing,&value.appliedTiming,sizeof(timing)))
            return result==BM_ERROR_OK ? BM_ERROR_CONFIG : result;
    }
    result=api.mode(handle,BM_CAN_NORMAL_MODE);
    if(result==BM_ERROR_OK) result=api.getMode(handle,&mode);
    if(result!=BM_ERROR_OK || !physicalCanMode(value.protocol,mode)) return result==BM_ERROR_OK ? BM_ERROR_CONFIG : result;
    return BM_ERROR_OK;
}
BM_StatusTypeDef submitRaw(Channel& value,Device& owner,const std::shared_ptr<Job>& job,uint8_t tag) {
    const PASSTHRU_MSG& msg=job->message;
    BM_DataTypeDef data={}; data.header.type=BM_CAN_FD_DATA; data.length=sizeof(BM_CanMessageTypeDef);
    auto* frame=reinterpret_cast<BM_CanMessageTypeDef*>(data.payload);
    frame->ctrl.tx.IDE=(msg.TxFlags & CAN_29BIT_ID)!=0;
    frame->ctrl.tx.FDF=fdProtocol(value.protocol) && (msg.TxFlags & fdFormat(value.protocol));
    frame->ctrl.tx.BRS=frame->ctrl.tx.FDF && (msg.TxFlags & fdBrs(value.protocol));
    frame->ctrl.tx.DLC=dlc(msg.DataSize-4); frame->ctrl.tx.SEQ=tag;
    BM_SET_CAN_MSG_ID(*frame,canId(msg));
    memcpy(frame->payload,msg.Data+4,msg.DataSize-4);
    const BM_StatusTypeDef result=state().api.write(owner.handle,&data,0,nullptr);
    if(result!=BM_ERROR_OK && nativeCode(result)!=ERR_BUFFER_FULL && value.lastNativeError!=static_cast<U>(result)) {
        bmj::diagnostic::event(owner.diagnostics,"NATIVE_WRITE_ERROR",value.id,static_cast<U>(result));value.lastNativeError=static_cast<U>(result);
    }
    if(result==BM_ERROR_OK) {
        job->submitted=true;
        ++value.nativeWrites;
        if(job==value.active) {
            value.submittedFrame=*frame;
            value.submittedAt=Clock::now();
            value.gen2ResetRequestKnown=false;
            value.gen2ResetWhilePending=false;
            if(!value.applicationRecovery && supportsLegacyResetStatus(owner)) {
                value.gen2ResetRequestKnown=readGen2Stat(owner,0xe0,value.gen2LastResetRequest);
                uint32_t phase=0;
                value.gen2ResetWhilePending=readGen2Stat(owner,0xe4,phase) && phase!=0;
            }
        } else {
            value.tail.next().frame=*frame;
            value.tail.next().submittedAt=Clock::now();
        }
    }
    return result;
}
bool canPipeline(const Channel& value,const Device& owner) {
    return rawProtocol(value.protocol) && !value.listenOnly && !value.legacyEndpoint && value.tail.canAppend() &&
        !(value.lossSample.partial && value.lossSample.writes==value.nativeWrites) &&
        !value.active->exclusiveWrite && !value.active->periodic && !value.active->logicalWire && !value.active->transmitFault &&
        (!value.applicationRecovery || value.periodic.empty() || !value.tail.count) &&
        value.logical.empty() && value.awaitingBufferedAck.empty() &&
        (value.transmit.empty() || (!value.transmit.front()->exclusiveWrite && !value.transmit.front()->periodic)) &&
        // Preserve stop-and-wait on pre-3.x firmware without a demonstrated benefit.
        localGen3(owner) && supportsDirectionalTxClear(owner) && !supportsLegacyResetStatus(owner);
}
void waitForWork(Channel& value,const Device& owner,std::unique_lock<std::mutex>& lock) {
    const auto notify=state().api.getNotification;
    BM_NotificationHandle event=nullptr;
    HANDLE pending=nullptr;
    // X1 recovery can reopen the port while the channel lock is released.
    // Only the worker's next read can confirm completion, never the wakeup.
    if(notify && rawProtocol(value.protocol) && value.active && !value.active->logicalWire &&
       value.active->submitted && notify(owner.handle,&event)==BM_ERROR_OK && event &&
       DuplicateHandle(GetCurrentProcess(),event,GetCurrentProcess(),&pending,SYNCHRONIZE,FALSE,0)) {
        // Arm under the channel lock so an enqueue cannot race the unlock.
        if(value.transmit.empty() && canPipeline(value,owner)) {
            if(!value.txWake) value.txWake.reset(CreateEventW(nullptr,FALSE,FALSE,nullptr));
            value.waitingForTx=bool(value.txWake);
        }
        HANDLE handles[]={pending,value.txWake.get()};
        const bool both=value.waitingForTx;
        lock.unlock();
        const DWORD result=both ? WaitForMultipleObjects(2,handles,FALSE,1) : WaitForSingleObject(pending,1);
        CloseHandle(pending);
        lock.lock();
        value.waitingForTx=false;
        if(result!=WAIT_FAILED || !value.active || !value.active->submitted || (!value.transmit.empty() && canPipeline(value,owner))) return;
    }
    value.changed.wait_for(lock,std::chrono::milliseconds(1));
}

void worker(std::shared_ptr<Channel> value) {
    bmj::diagnostic::ApiScope diagnosticScope("worker",value->id);
    auto owner=value->device.lock();
    try {
        std::unique_lock<std::mutex> lock(value->mutex);
        const auto collectIsoResult=[&](bmj::IsoTransport& transport,std::shared_ptr<Job>& job) {
            long result=STATUS_NOERROR; uint32_t stamp=0;
            if(transport.result(result,stamp) && job) {
                if(result==ERR_TIMEOUT || result==ERR_FAILED) {
                    uint32_t occurred=0; if(state().api.timestamp(owner->handle,&occurred)==BM_ERROR_OK) gmError(*value,4,occurred);
                }
                finish(*value,job,result,stamp); job.reset();
            }
        };
        bool preferLogical=true;
        while(!value->stopped && owner && !owner->lost && !owner->closing) {
            bool activity=false;
            for(unsigned i=0; value->connected && i<128; ++i) {
                BM_DataTypeDef data={};
                const BM_StatusTypeDef result=state().api.read(owner->handle,&data);
                if(result==BM_ERROR_QRCVEMPTY) {
                    if(!value->awaitingBufferedAck.empty()) finishBufferedAckWaiters(*value,ERR_TIMEOUT);
                    break;
                }
                if(result!=BM_ERROR_OK) {
                    if(value->lastNativeError!=static_cast<U>(result))
                        bmj::diagnostic::event(owner->diagnostics,"NATIVE_READ_ERROR",value->id,static_cast<U>(result));
                    value->lastNativeError=static_cast<U>(result);
                    if(nativeCode(result)==ERR_DEVICE_NOT_CONNECTED) owner->lost=true;
                    else if(!(result & (BM_ERROR_BUSOFF | BM_ERROR_BUSTIMEOUT))) value->overflow=true;
                    break;
                }
                ++value->nativeReads;receiveFrame(*value,data); activity=true;
            }
            const auto now=Clock::now();
            if(value->recoveryBlocksWrites() && !value->wireSubmitted && isoProtocol(value->protocol)) {
                collectIsoResult(value->iso,value->active);
                collectIsoResult(value->periodicIso,value->periodicActive);
            }
            if(value->connected && value->recovery==BusRecovery::Ready && value->interruptedTx==InterruptedTx::None && !value->controllerStopped &&
               !(value->applicationRecovery && value->busOffReported)) {
                // A passive retirement can consume the last batch of tags
                // without a caller issuing another CLEAR_TX_BUFFER.
                if(!value->active && value->retiredSequences.any()) {
                    const auto reclaimed=reclaimClearedTags(*value,owner,TxClearRequest::Worker);
                    if(reclaimed!=BM_ERROR_OK) {
                        failTxClear(*value,*owner,reclaimed);
                        continue;
                    }
                }
                pollLogical(*value,now);
                for(auto& item:value->periodic) {
                    if(now<item.second.next) continue;
                    bool pending=(value->active && value->active->periodic==item.first) ||
                        (value->periodicActive && value->periodicActive->periodic==item.first);
                    for(const auto& job:value->transmit) pending=pending || job->periodic==item.first;
                    if(!pending && !value->transmitFull(true)) {
                        auto job=std::make_shared<Job>(); job->message=item.second.message; job->periodic=item.first;
                        job->messageHandle=item.second.handle;
                        // Preserve arrival order with ordinary writes. A late
                        // cycle is coalesced below rather than jumping the queue.
                        value->transmit.push_back(job);
                    }
                    item.second.next+=std::chrono::milliseconds(item.second.interval);
                    if(item.second.next<=now) item.second.next=now+std::chrono::milliseconds(item.second.interval);
                }
                if(isoProtocol(value->protocol) && !value->periodicActive) {
                    auto job=std::find_if(value->transmit.begin(),value->transmit.end(),[](const std::shared_ptr<Job>& item){return item->periodic!=0;});
                    if(job!=value->transmit.end()) { value->periodicActive=*job; value->transmit.erase(job); }
                }
                if(!value->active) {
                    auto job=isoProtocol(value->protocol) ?
                        std::find_if(value->transmit.begin(),value->transmit.end(),[](const std::shared_ptr<Job>& item){return item->periodic==0;}) : value->transmit.begin();
                    value->active=nextLogicalWire(*value,preferLogical || job==value->transmit.end());
                    if(value->active) {
                        preferLogical=false;
                        if(!selectRawTag(*value,*owner,value->activeSequence)) {
                            finish(*value,value->active,ERR_EXCEEDED_LIMIT,0);
                            value->active.reset();
                        }
                        value->submittedAt=now;
                    } else if(job!=value->transmit.end()) {
                        value->active=*job; value->transmit.erase(job);
                        preferLogical=true;
                        if(!isoProtocol(value->protocol)) {
                            if(!selectRawTag(*value,*owner,value->activeSequence)) {
                                finish(*value,value->active,ERR_EXCEEDED_LIMIT,0);
                                value->active.reset();
                            }
                        }
                        value->submittedAt=now;
                    }
                }
                if(isoProtocol(value->protocol)) {
                    if(value->active && !value->active->submitted) {
                        const long result=value->iso.start(value->active->message);
                        if(result==STATUS_NOERROR) value->active->submitted=true;
                        else if(result!=ERR_BUFFER_FULL) { finish(*value,value->active,result,0); value->active.reset(); }
                    }
                    if(value->periodicActive && !value->periodicActive->submitted) {
                        value->periodicIso.settings=value->iso.settings;
                        const long result=value->periodicIso.start(value->periodicActive->message);
                        if(result==STATUS_NOERROR) value->periodicActive->submitted=true;
                        else if(result!=ERR_BUFFER_FULL) { finish(*value,value->periodicActive,result,0); value->periodicActive.reset(); }
                    }
                    value->iso.poll();
                    value->periodicIso.poll();
                    while(!value->iso.received.empty()) {
                        queueReceived(*value,value->iso.received.front()); value->iso.received.pop_front();
                    }
                    if(value->iso.overflow) { value->overflow=true; value->iso.overflow=false; }
                    collectIsoResult(value->iso,value->active); collectIsoResult(value->periodicIso,value->periodicActive);
                    const bool periodicOutgoing=value->periodicIso.front()!=nullptr;
                    auto& outgoingTransport=periodicOutgoing ? value->periodicIso : value->iso;
                    const auto* outgoing=outgoingTransport.front();
                    if(outgoing && outgoing->flow && !value->wireSubmitted &&
                       IsoTpTimeAfter(isotp_user_get_us(),outgoing->confirmDeadline)) {
                        outgoingTransport.failed(ERR_TIMEOUT); outgoing=nullptr;
                    }
                    if(outgoing && !value->wireSubmitted) {
                        BM_DataTypeDef data={}; data.header.type=BM_CAN_FD_DATA; data.length=sizeof(BM_CanMessageTypeDef);
                        auto* frame=reinterpret_cast<BM_CanMessageTypeDef*>(data.payload);
                        frame->ctrl.tx.IDE=(outgoing->flags&CAN_29BIT_ID)!=0;
                        frame->ctrl.tx.FDF=fdProtocol(value->protocol) && (outgoing->flags&fdFormat(value->protocol));
                        frame->ctrl.tx.BRS=frame->ctrl.tx.FDF && (outgoing->flags&fdBrs(value->protocol));
                        frame->ctrl.tx.DLC=dlc(outgoing->size);
                        frame->ctrl.tx.SEQ=value->nextSequence;
                        BM_SET_CAN_MSG_ID(*frame,outgoing->id); memcpy(frame->payload,outgoing->data,outgoing->size);
                        const BM_StatusTypeDef written=state().api.write(owner->handle,&data,0,nullptr);
                        if(written!=BM_ERROR_OK && nativeCode(written)!=ERR_BUFFER_FULL && value->lastNativeError!=static_cast<U>(written)) {
                            bmj::diagnostic::event(owner->diagnostics,"NATIVE_WRITE_ERROR",value->id,static_cast<U>(written));value->lastNativeError=static_cast<U>(written);
                        }
                        if(written==BM_ERROR_OK) {
                            ++value->nativeWrites;
                            value->submittedFrame=*frame;
                            value->activeSequence=value->nextSequence++; value->wireSubmitted=true; value->periodicWire=periodicOutgoing;
                            outgoingTransport.submitted(); value->submittedAt=now; activity=true;
                        } else if(written & (BM_ERROR_BUSOFF|BM_ERROR_BUSTIMEOUT)) {
                            recoverBus(*value,owner);
                        } else if(nativeCode(written)!=ERR_BUFFER_FULL && nativeCode(written)!=ERR_TIMEOUT) {
                            if(nativeCode(written)==ERR_DEVICE_NOT_CONNECTED) owner->lost=true;
                            outgoingTransport.failed(nativeCode(written));
                        }
                    }
                    const auto* submitted=(value->periodicWire ? value->periodicIso : value->iso).front();
                    const bool flowExpired=submitted && submitted->flow &&
                        IsoTpTimeAfter(isotp_user_get_us(),submitted->confirmDeadline);
                    if(value->wireSubmitted && (flowExpired || now-value->submittedAt>=std::chrono::seconds(1))) {
                        const auto cleared=clearTxDirection(*owner);
                        if(cleared!=BM_ERROR_OK) {
                            failTxClear(*value,*owner,cleared);
                        }
                        (value->periodicWire ? value->periodicIso : value->iso).failed(ERR_TIMEOUT);
                        value->wireSubmitted=false; value->periodicWire=false;
                    }
                } else if(value->active) {
                    if(!value->active->submitted && value->active->logicalWire &&
                       ((value->active->flow && IsoTpTimeAfter(isotp_user_get_us(),value->active->flowDeadline)) ||
                        now-value->submittedAt>=std::chrono::seconds(1))) {
                        finish(*value,value->active,ERR_TIMEOUT,0);
                        value->active.reset();
                        continue;
                    }
                    // A full native queue leaves the next request at the FIFO front.
                    for(size_t slot=0;slot<rawDepth;++slot) {
                        const bool following=value->active->submitted;
                        uint8_t tag=value->activeSequence;
                        if(following && (value->transmit.empty() || !canPipeline(*value,*owner) || !selectRawTag(*value,*owner,tag))) break;
                        // A new submission would invalidate the previous loss sample.
                        // Recheck a stalled, sampled window before filling its next slot.
                        if(following && value->lossSample.writes==value->nativeWrites) {
                            if(observedWindowLoss(*value,*owner,now)) {
                                finishRetiredTransmit(*value,value->active->sawTxPassive,true);
                                break;
                            }
                            if(value->lossSample.partial) break;
                        }
                        auto job=following ? value->transmit.front() : value->active;
                        const auto result=submitRaw(*value,*owner,job,tag);
                        if(result & (BM_ERROR_BUSOFF|BM_ERROR_BUSTIMEOUT)) {
                            if(value->applicationRecovery && (result & BM_ERROR_BUSOFF)) reportBusOff(*value,owner);
                            else recoverBus(*value,owner);
                            break;
                        }
                        const long error=nativeCode(result);
                        if(error==ERR_BUFFER_FULL || error==ERR_TIMEOUT) break;
                        if(error==ERR_DEVICE_NOT_CONNECTED) owner->lost=true;
                        if(following) {
                            auto& next=value->tail.next();
                            value->transmit.pop_front();
                            next.job=job;
                            next.tag=job->submitted ? tag : 0;
                            job->result=error;
                            ++value->tail.count;
                        } else if(result!=BM_ERROR_OK) {
                            finish(*value,job,error,0);
                            value->active.reset();
                            break;
                        }
                        activity=true;
                        if(error!=STATUS_NOERROR) break;
                    }
                }
            }
            if(now>=value->nextStatus) {
                BM_CanStatusInfoTypeDef status={};
                const BM_StatusTypeDef result=state().api.status(owner->handle,&status);
                value->nextStatus=now+std::chrono::milliseconds(100);
                // Only these flags accompany a populated BM_GetCanStatus snapshot.
                const bool statusAvailable=value->applicationRecovery
                    ? !(result & BM_ERROR_ILLOPERATION) && nativeCode(result)!=ERR_DEVICE_NOT_CONNECTED
                    : !(result & ~(BM_ERROR_ANYBUSERR | BM_ERROR_CONFIG | BM_ERROR_QXMTFULL));
                if(result!=BM_ERROR_OK) {
                    if(value->lastNativeError!=static_cast<U>(result))
                        bmj::diagnostic::event(owner->diagnostics,"NATIVE_STATUS_ERROR",value->id,static_cast<U>(result));
                    value->lastNativeError=static_cast<U>(result);
                }
                // A reset can refuse the first status poll before a valid snapshot reports it.
                if(!value->applicationRecovery && (statusAvailable || result==BM_ERROR_ILLOPERATION) && value->connected && !owner->lost &&
                   rawProtocol(value->protocol) && value->nativeTxPending() && supportsLegacyResetStatus(*owner) &&
                   !value->gen2ResetWhilePending) {
                    uint32_t phase=0,request=0;
                    // Detect an active reset before TXBO can start a second one.
                    if(readGen2Stat(*owner,0xe4,phase) && phase!=0) {
                        value->gen2ResetWhilePending=true;
                    } else if(readGen2Stat(*owner,0xe0,request)) {
                        if(value->gen2ResetRequestKnown && request!=value->gen2LastResetRequest) {
                            value->gen2ResetWhilePending=true;
                            trace("GEN2_RESET_WHILE_PENDING",value->id,value->activeSequence,request);
                        }
                        value->gen2LastResetRequest=request;
                        value->gen2ResetRequestKnown=true;
                    }
                }
                const bool legacyResetInProgress=supportsLegacyResetStatus(*owner) &&
                    (value->waitingForLegacyReset || value->recovery==BusRecovery::RetiringLegacyTx ||
                     ((value->legacyResetObserved || value->gen2ResetWhilePending) && value->nativeTxPending()));
                // A later internal reset can stall status while the next frame is still unconfirmed.
                if((!value->applicationRecovery && (result & BM_ERROR_ILLOPERATION) && !legacyResetInProgress) ||
                   nativeCode(result)==ERR_DEVICE_NOT_CONNECTED) owner->lost=true;
                if(statusAvailable && status.TXBO && value->connected) reportBusOff(*value,owner);
                if(statusAvailable && value->connected && !owner->lost && !value->applicationRecovery) {
                    if(!status.TXBO) value->busOffReported=false;
                    if(!status.TXBP && !(result & BM_ERROR_CONFIG)) value->retiredWhileTxPassive=false;
                    if(!value->retiringTx()) {
                        updateBusRecovery(*value,owner,status.TXBO!=0,!(result & BM_ERROR_CONFIG),now);
                        if(value->recovery==BusRecovery::Ready && !status.TXBO && !(result & BM_ERROR_CONFIG) &&
                           !isoProtocol(value->protocol) && value->active && value->active->submitted) {
                            auto& job=*value->active;
                            job.sawTxPassive=job.sawTxPassive || status.TXBP;
                            if(status.TXBP) for(size_t i=0;i<value->tail.count;++i) {
                                auto& pending=*value->tail.at(i).job;
                                if(pending.submitted && !pending.resolved()) pending.sawTxPassive=true;
                            }
                            if(observedWindowLoss(*value,*owner,now)) {
                                finishRetiredTransmit(*value,status.TXBP!=0,true);
                            } else if(now-value->submittedAt>=std::chrono::seconds(1)) {
                                // A later internal reset can discard the next submission without TXBP.
                                if(value->gen2ResetWhilePending) {
                                    recoverBus(*value,owner);
                                } else if(job.sawTxPassive && !value->retiredWhileTxPassive) {
                                    value->legacyResetObserved=false;
                                    value->recovery=BusRecovery::RetiringTx;
                                }
                            }
                        }
                    }
                    if(value->retiringTx() && now>=value->recoveryReadyAt) {
                        const bool directional=value->recovery==BusRecovery::RetiringTx && supportsDirectionalTxClear(*owner);
                        const auto retired=retirePassiveTransmit(*value,*owner,status.TXBP!=0);
                        trace("PASSIVE_TX_RETIRE",value->id,value->activeSequence,static_cast<U>(retired));
                        if(retired==BM_ERROR_OK) {
                            if(value->recovery==BusRecovery::RetiringLegacyTx && supportsLegacyResetStatus(*owner)) {
                                value->waitingForLegacyReset=true;
                                value->recovery=BusRecovery::ConfirmingTxClear;
                                value->nextStatus=now;
                            } else {
                                value->recovery=status.TXBO || (result & BM_ERROR_CONFIG)
                                    ? BusRecovery::Backoff : BusRecovery::Ready;
                            }
                            value->recoveryReadyAt=now;
                            value->changed.notify_all();
                        } else if(directional) failTxClear(*value,*owner,retired);
                        else if(nativeCode(retired)==ERR_DEVICE_NOT_CONNECTED) owner->lost=true;
                        else if(value->retiringTx()) value->recoveryReadyAt=now+std::chrono::seconds(1);
                    }
                }
                if(statusAvailable && value->applicationRecovery && !value->controllerStopped &&
                   !isoProtocol(value->protocol) && value->active && value->active->submitted) {
                    auto& job=*value->active;
                    if(!(result & ~(BM_ERROR_ANYBUSERR | BM_ERROR_QXMTFULL)) && status.RXBP) job.sawRxPassive=true;
                    job.transmitFault=job.transmitFault || status.TXBP || status.TXBO;
                    if((status.TXBP || status.TXBO)) for(size_t i=0;i<value->tail.count;++i) {
                        auto& pending=*value->tail.at(i).job;
                        if(pending.submitted && !pending.resolved()) pending.transmitFault=true;
                    }
                    const bool wireExpired=job.logicalWire && job.flow && IsoTpTimeAfter(isotp_user_get_us(),job.flowDeadline);
                    if(value->recovery==BusRecovery::Ready && (wireExpired ||
                       ((job.transmitFault || job.logicalWire) && now-value->submittedAt>=std::chrono::seconds(1))))
                        discardInterruptedTx(*value,owner,value->busOffReported,TxClearRequest::Worker);
                }
            }
            if(now>=value->nextHealth) {
                char detail[256]={};
                snprintf(detail,sizeof(detail),"native_rx_records=%llu native_tx_submissions=%llu completed_jobs=%llu failed_jobs=%llu rx_queue=%zu tx_queue=%zu overflow=%u lost=%u",
                    static_cast<unsigned long long>(value->nativeReads),static_cast<unsigned long long>(value->nativeWrites),
                    static_cast<unsigned long long>(value->completedJobs),static_cast<unsigned long long>(value->failedJobs),
                    value->received.size(),value->transmit.size(),value->overflow?1:0,owner->lost?1:0);
                bmj::diagnostic::event(owner->diagnostics,"CHANNEL_HEALTH",value->id,value->protocol,value->lastNativeError,detail);
                value->nextHealth=now+std::chrono::seconds(30);
            }
            if(owner->lost) break;
            if(!activity) waitForWork(*value,*owner,lock);
            else { lock.unlock(); std::this_thread::yield(); lock.lock(); }
        }
        abortLogicalTraffic(*value,ERR_INVALID_CHANNEL_ID);
        cancelTransmit(*value,owner && owner->lost ? ERR_DEVICE_NOT_CONNECTED : ERR_INVALID_CHANNEL_ID);
        value->changed.notify_all();
    } catch(...) {
        bmj::diagnostic::event(owner ? owner->diagnostics : bmj::diagnostic::Session(),"WORKER_EXCEPTION",value->id);
        std::lock_guard<std::mutex> lock(value->mutex);
        if(owner) owner->lost=true;
        for(auto& entry:value->logical) entry.second->disconnected=true;
        cancelTransmit(*value,ERR_FAILED); value->changed.notify_all();
    }
}
BM_StatusTypeDef disconnectPort(Channel& value,const std::shared_ptr<Device>& owner) {
    if(!owner->handle) return BM_ERROR_ILLHW;
    auto& api=state().api;
    const auto tx=api.clear(owner->handle,BM_TXQ_BUFFER);
    // 04.04 must clear before OFF. Gen2 can reject a clear immediately after the mode change.
    BM_StatusTypeDef buffers=value.applicationRecovery ? BM_ERROR_OK : api.clearAll(owner->handle);
    // Stop submissions before draining the final ACK. A full clear on an
    // older runtime cannot establish whether an unacknowledged frame retired.
    const auto mode=stopPort(value,*owner,owner->idleMode());
    if(value.applicationRecovery && mode==BM_ERROR_OK) value.controllerStopped=true;
    bool cleared=false;
    if(tx==BM_ERROR_ILLOPERATION && value.applicationRecovery && value.active && value.active->submitted) {
        if(mode!=BM_ERROR_OK) return mode;
        const auto drained=readPendingCompletion(value,owner);
        if(drained!=BM_ERROR_OK) return drained;
        if(value.active) {
            const auto retired=retireStoppedTransmit(value,*owner);
            if(retired!=BM_ERROR_OK) return retired;
            cleared=true;
        }
    }
    if(value.applicationRecovery && !cleared) buffers=api.clearAll(owner->handle);
    bmj::diagnostic::event(owner->diagnostics,"DISCONNECT_CLEAR_RESULT",static_cast<U>(tx),static_cast<U>(buffers),static_cast<U>(mode));
    if(tx!=BM_ERROR_OK && (tx!=BM_ERROR_ILLOPERATION || (!value.applicationRecovery && supportsDirectionalTxClear(*owner)))) return tx;
    return buffers!=BM_ERROR_OK ? buffers : mode;
}
BM_StatusTypeDef stop(const std::shared_ptr<Channel>& value,bool disconnect=false) {
    const auto owner=value->device.lock();
    BM_StatusTypeDef result=BM_ERROR_OK;
    {
        std::lock_guard<std::mutex> lock(value->mutex);
        if(disconnect) result=disconnectPort(*value,owner);
        if(disconnect && value->applicationRecovery && result!=BM_ERROR_OK &&
           nativeCode(result)!=ERR_DEVICE_NOT_CONNECTED) return result;
        value->stopped=true;
        if(!value->logical.empty()) {
            auto& shared=state();
            std::lock_guard<std::mutex> stateLock(shared.mutex);
            for(const auto& entry:value->logical) shared.logicalParents.erase(entry.first);
        }
        value->changed.notify_all();
    }
    if(value->thread.joinable()) value->thread.join();
    char detail[192]={};
    snprintf(detail,sizeof(detail),"native_rx_records=%llu native_tx_submissions=%llu completed_jobs=%llu failed_jobs=%llu",
        static_cast<unsigned long long>(value->nativeReads),static_cast<unsigned long long>(value->nativeWrites),
        static_cast<unsigned long long>(value->completedJobs),static_cast<unsigned long long>(value->failedJobs));
    bmj::diagnostic::event(owner ? owner->diagnostics : bmj::diagnostic::Session(),"CHANNEL_STOPPED",value->id,value->protocol,value->lastNativeError,detail);
    return result;
}
bool validRate(U rate) { return rate>=1000 && rate%1000==0 && rate/1000<=65535; }
long apply(Channel& value, const std::shared_ptr<Device>& owner, U rate, U dataRate, U term, bool connect, U samplePoint,
           const SamplePoints* requested=nullptr, BM_BitrateTypeDef* readbackRate=nullptr) {
    if(!validRate(rate) || !validRate(dataRate)) return fail(ERR_INVALID_BAUDRATE,"Bit rate cannot be represented by BMAPI");
    if(value.interruptedTx!=InterruptedTx::None || value.retiringTx())
        return fail(ERR_CHANNEL_IN_USE,"Wait for the interrupted transmission to retire before reconfiguring the port");
    if(value.applicationRecovery && value.connected) {
        BM_CanStatusInfoTypeDef status={};
        const auto observed=readControllerState(owner,status);
        if(observed!=BM_ERROR_OK) return nativeFailure(observed,"Read CAN state before reconfiguration");
        if(status.TXBO) reportBusOff(value,owner);
        if(value.busOffReported || value.controllerStopped)
            return fail(ERR_CHANNEL_IN_USE,"Use BUS_ON before reconfiguring this port");
    }
    auto& api=state().api;
    BM_BitrateTypeDef previousRate={};
    BM_TerminalResistorTypeDef previousTerm=BM_TRESISTOR_DISABLED;
    BM_CanModeTypeDef previousMode=BM_CAN_OFF_MODE;
    BM_StatusTypeDef previous=api.getBitrate(owner->handle,&previousRate);
    if(previous==BM_ERROR_OK) previous=api.getTermination(owner->handle,&previousTerm);
    if(previous==BM_ERROR_OK) previous=api.getMode(owner->handle,&previousMode);
    if(previous!=BM_ERROR_OK) return nativeFailure(previous,"Read configuration before update");
    const bool custom=fdProtocol(value.protocol) && owner->customSampling;
    const auto& samples=requested ? *requested : value.fdSamples;
    const bool exact=samples.nominal || samples.data;
    const U nominal=exact ? (samples.nominal ? samples.nominal : previousRate.nsamplepos)
                          : (custom ? owner->nominalSample : samplePoint);
    const U data=exact ? (samples.data ? samples.data : previousRate.dsamplepos)
                       : (custom ? owner->dataSample : 80);
    const char* source=exact ? "application" : (custom ? "Config" : "default_or_J2534");
    BM_BitrateTypeDef setting={}; setting.nbitrate=static_cast<uint16_t>(rate/1000);
    setting.dbitrate=static_cast<uint16_t>(dataRate/1000); setting.nsamplepos=static_cast<uint8_t>(nominal); setting.dsamplepos=static_cast<uint8_t>(data);
    BM_StatusTypeDef result=api.bitrate(owner->handle,&setting);
    if(result==BM_ERROR_OK) result=api.termination(owner->handle,term ? BM_TRESISTOR_120 : BM_TRESISTOR_DISABLED);
    if(result==BM_ERROR_OK) result=connect ? activateController(value,owner) : api.mode(owner->handle,owner->idleMode());
    BM_BitrateTypeDef applied={};
    bool readback=false;
    if(result==BM_ERROR_OK) { result=api.getBitrate(owner->handle,&applied);readback=result==BM_ERROR_OK; }
    if(result==BM_ERROR_OK && (applied.nbitrate!=setting.nbitrate || applied.dbitrate!=setting.dbitrate ||
        std::abs(static_cast<int>(applied.nsamplepos)-setting.nsamplepos)>(exact ? 0 : 2) ||
        std::abs(static_cast<int>(applied.dsamplepos)-setting.dsamplepos)>(exact && fdProtocol(value.protocol) ? 0 : 2))) result=BM_ERROR_CONFIG;
    if(result!=BM_ERROR_OK) {
        char detail[224]={};
        snprintf(detail,sizeof(detail),"sample_source=%s requested_nominal=%lu requested_data=%lu readback_valid=%u actual_nominal=%u actual_data=%u native_status=%lu",
            source,nominal,data,readback?1:0,applied.nsamplepos,applied.dsamplepos,static_cast<U>(result));
        bmj::diagnostic::event(owner->diagnostics,"CONFIG_REJECTED",rate,dataRate,term,detail);
        const BM_StatusTypeDef restoreRate=api.bitrate(owner->handle,&previousRate);
        const BM_StatusTypeDef restoreTerm=api.termination(owner->handle,previousTerm);
        const BM_StatusTypeDef restoreMode=api.mode(owner->handle,previousMode);
        BM_BitrateTypeDef restoredRate={};
        BM_TerminalResistorTypeDef restoredTerm=BM_TRESISTOR_DISABLED;
        BM_CanModeTypeDef restoredMode=BM_CAN_OFF_MODE;
        if(restoreRate!=BM_ERROR_OK || restoreTerm!=BM_ERROR_OK || restoreMode!=BM_ERROR_OK ||
           api.getBitrate(owner->handle,&restoredRate)!=BM_ERROR_OK || api.getTermination(owner->handle,&restoredTerm)!=BM_ERROR_OK ||
           api.getMode(owner->handle,&restoredMode)!=BM_ERROR_OK || restoredRate.nbitrate!=previousRate.nbitrate ||
           restoredRate.dbitrate!=previousRate.dbitrate || restoredRate.nsamplepos!=previousRate.nsamplepos ||
           restoredRate.dsamplepos!=previousRate.dsamplepos || restoredTerm!=previousTerm || restoredMode!=previousMode) {
            owner->lost=true;
            return fail(ERR_DEVICE_NOT_CONNECTED,"Configuration rollback failed; close and reopen");
        }
        return nativeFailure(result,"Apply CAN configuration");
    }
    if(readbackRate) *readbackRate=applied;
    if(requested && fdProtocol(value.protocol)) value.fdSamples=*requested;
    // An explicit, successfully applied physical configuration can be checked again after
    // an inherited loopback mode. Keep writes gated until the worker verifies the port.
    if(connect && value.recovery==BusRecovery::Failed) value.recovery=BusRecovery::Backoff;
    value.appliedTiming=applied;
    value.rate=rate; value.dataRate=dataRate; value.termination=term; value.connected=connect; value.samplePoint=fdProtocol(value.protocol) ? samplePoint : applied.nsamplepos;
    char detail[192]={};
    snprintf(detail,sizeof(detail),"nominal_sample=%u data_sample=%u can_enabled=%u sample_source=%s requested_nominal=%lu requested_data=%lu",
        applied.nsamplepos,applied.dsamplepos,connect?1:0,source,nominal,data);
    bmj::diagnostic::event(owner->diagnostics,"CONFIG_APPLIED",rate,dataRate,term,detail);
    return STATUS_NOERROR;
}
long configure(Channel& value, const std::shared_ptr<Device>& owner, SCONFIG_LIST* list, bool set) {
    if(!list || (list->NumOfParams && !list->ConfigPtr)) return fail(ERR_NULL_PARAMETER,"Missing SCONFIG_LIST");
    if(list->NumOfParams>64) return fail(ERR_EXCEEDED_LIMIT,"Too many configuration parameters");
    U rate=value.rate, dataRate=value.dataRate, term=value.termination, pins=value.pins, loop=value.loopback, samplePoint=value.samplePoint;
    auto iso=value.iso.settings;
    bool hardware=false;
    for(U i=0; i<list->NumOfParams; ++i) {
        auto& item=list->ConfigPtr[i];
        U current=0;
        if(item.Parameter==DATA_RATE) { current=rate; if(set) { rate=item.Value; hardware=true; } }
        else if(item.Parameter==BIT_SAMPLE_POINT && (value.protocol==CAN || value.protocol==CAN_PS)) {
            current=samplePoint;
            if(set) { if(item.Value>100) return fail(ERR_INVALID_IOCTL_VALUE,"BIT_SAMPLE_POINT must be 0..100 percent"); samplePoint=item.Value; hardware=true; }
        }
        else if(item.Parameter==LOOPBACK) { current=loop; if(set) { if(item.Value>1) return fail(ERR_INVALID_IOCTL_VALUE,"LOOPBACK must be 0 or 1"); loop=item.Value; } }
        else if(item.Parameter==J1962_PINS && value.protocol!=CAN && value.protocol!=ISO15765) {
            current=pins;
            if(set) {
                if(value.connected && fdProtocol(value.protocol)) return fail(ERR_CHANNEL_IN_USE,"Pins are already connected");
                if(item.Value!=0x060E) return fail(ERR_PIN_INVALID,"Only the selected port's fixed CAN pins 6/14 are supported");
                if(fdProtocol(value.protocol) && !dataRate) return fail(ERR_INVALID_IOCTL_VALUE,"Set the data phase rate before pins");
                pins=item.Value; hardware=true;
            }
        }
        else if(fdProtocol(value.protocol) && item.Parameter==(gmProtocol(value.protocol) ? CAN_FD_DATA_PHASE_RATE : FD_CAN_DATA_PHASE_RATE)) {
#ifdef BMJ2534_API_0500
            if(set && !item.Value) return fail(ERR_INVALID_IOCTL_VALUE,"05.00 CAN FD requires a nonzero data phase rate");
#endif
            current=dataRate; if(set) { dataRate=item.Value; hardware=true; }
        }
        else if(item.Parameter==HS_CAN_TERMINATION) {
            current=term?3:0;
            if(set) {
                if(item.Value!=0 && item.Value!=3) return fail(ERR_INVALID_IOCTL_VALUE,"HS_CAN_TERMINATION must be 0 (off) or 3 (120 ohms)");
                term=item.Value==3?1:0;hardware=true;
            }
        }
        else if(gmProtocol(value.protocol) && item.Parameter==CAN_FD_TERMINATION) {
            current=term;
            if(set) {
                if(item.Value>1)return fail(ERR_INVALID_IOCTL_VALUE,"GM CAN FD termination must be 0 or 1");
                term=item.Value;hardware=true;
            }
        }
        else if(gmProtocol(value.protocol) && item.Parameter==CAN_FD_TYPE) {
            current=0; if(set && item.Value) return fail(ERR_NOT_SUPPORTED,"Only ISO CAN FD format is supported");
        }
        else if(isoProtocol(value.protocol) && (item.Parameter==ISO15765_BS || item.Parameter==ISO15765_STMIN ||
            item.Parameter==ISO15765_WFT_MAX || item.Parameter==BS_TX || item.Parameter==STMIN_TX ||
            item.Parameter==ISO15765_PAD_VALUE || item.Parameter==N_CR_MAX || item.Parameter==N_CR_MAX_GM ||
            item.Parameter==FD_ISO15765_TX_DATA_LENGTH || item.Parameter==CAN_FD_TC_DATA_LENGTH)) {
            U* setting=nullptr;
            if(item.Parameter==ISO15765_BS) setting=&iso.bs;
            else if(item.Parameter==ISO15765_STMIN) setting=&iso.stmin;
            else if(item.Parameter==ISO15765_WFT_MAX) setting=&iso.wft;
            else if(item.Parameter==BS_TX) setting=&iso.bsTx;
            else if(item.Parameter==STMIN_TX) setting=&iso.stminTx;
            else if(item.Parameter==ISO15765_PAD_VALUE) setting=&iso.pad;
            else if(item.Parameter==(gmProtocol(value.protocol) ? N_CR_MAX_GM : N_CR_MAX)) setting=&iso.nCr;
            else if(fdProtocol(value.protocol) && item.Parameter==(gmProtocol(value.protocol) ? CAN_FD_TC_DATA_LENGTH : FD_ISO15765_TX_DATA_LENGTH)) setting=&iso.txDl;
            if(!setting) return fail(ERR_NOT_SUPPORTED,"Parameter belongs to another FD extension");
            current=*setting;
            if(set) {
                const U v=item.Value;
                const bool stmin=item.Parameter==ISO15765_STMIN || item.Parameter==STMIN_TX;
                if(setting==&iso.txDl) { if(v<8 || dlc(v)<0) return fail(ERR_INVALID_IOCTL_VALUE,"Invalid ISO-TP TX data length"); }
                else if(setting==&iso.nCr) { if(v<1 || v>0x7FFFFFFFUL) return fail(ERR_INVALID_IOCTL_VALUE,"N_Cr must be 1..2147483647 microseconds"); }
                else if(stmin) { if(v>127 && !(v>=0xF1 && v<=0xF9) && !(setting==&iso.stminTx && v==0xFFFF)) return fail(ERR_INVALID_IOCTL_VALUE,"Invalid STmin encoding"); }
                else if(v>255 && !(setting==&iso.bsTx && v==0xFFFF)) return fail(ERR_INVALID_IOCTL_VALUE,"ISO-TP parameter is out of range");
                *setting=v;
            }
        }
        else {
            // Keep the rejected input visible before returning the unchanged
            // error. Successful polling remains outside durable diagnostics.
            trace(set ? "SET_CONFIG_UNSUPPORTED" : "GET_CONFIG_UNSUPPORTED",
                item.Parameter,set ? item.Value : 0,value.protocol);
            return fail(ERR_NOT_SUPPORTED,"Configuration parameter is unsupported for this protocol");
        }
        if(!set) item.Value=current;
        trace(set ? "SET_CONFIG" : "GET_CONFIG",item.Parameter,set ? item.Value : current);
    }
    if(set) {
        if((hardware || isoProtocol(value.protocol)) && (value.active || value.periodicActive || value.wireSubmitted || !value.transmit.empty())) return fail(ERR_CHANNEL_IN_USE,"Stop pending traffic before reconfiguring");
        if(hardware) {
            const bool connect=value.protocol==CAN || value.protocol==ISO15765 || (pins!=0 && (!fdProtocol(value.protocol) || dataRate!=0));
            const long result=apply(value,owner,rate,dataRate ? dataRate : rate,term,connect,samplePoint);
            if(result!=STATUS_NOERROR) return result;
        }
        value.dataRate=dataRate; value.pins=pins; value.loopback=loop; value.changed.notify_all();
        value.iso.settings=iso;
    }
    return STATUS_NOERROR;
}
// Inspect the caller's in/out count before acquiring channel/queue locks.
// The caller retains ownership and must keep the buffer alive for the call.
bool resetMessageCount(U* count,U* requested) {
    __try { *requested=*count; *count=0; return true; }
    __except((GetExceptionCode()==EXCEPTION_ACCESS_VIOLATION || GetExceptionCode()==EXCEPTION_IN_PAGE_ERROR)
        ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) { return false; }
}
bool messageExtentValid(PASSTHRU_MSG* messages,U requested) {
    const uintptr_t maximum=static_cast<uintptr_t>(-1);
    return requested<=maximum/sizeof(PASSTHRU_MSG) &&
        reinterpret_cast<uintptr_t>(messages)<=maximum-static_cast<uintptr_t>(requested)*sizeof(PASSTHRU_MSG);
}
// Keep access faults inside a plain copy helper so channel locks still unwind
// normally. Caller buffers must remain alive throughout the API call.
__declspec(noinline) bool copyClientMessage(PASSTHRU_MSG* output,const PASSTHRU_MSG* input) {
    __try { memcpy(output,input,sizeof(*output)); return true; }
    __except((GetExceptionCode()==EXCEPTION_ACCESS_VIOLATION || GetExceptionCode()==EXCEPTION_IN_PAGE_ERROR)
        ? EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) { return false; }
}
long messageError(const char* api,U id,long code) noexcept {
    bmj::diagnostic::ApiScope scope(api,id);bmj::diagnostic::error(code,lastError);return code;
}
long readImpl(U id, PASSTHRU_MSG* messages, U* count, U timeout, U* handles = nullptr, bool preserveOverflow = false) {
    U requested=0;
    if(noDevices()) {
        if(count && !resetMessageCount(count,&requested)) return messageError("PassThruReadMsgs",id,fail(ERR_NULL_PARAMETER,"Inaccessible read count"));
        return messageError("PassThruReadMsgs",id,fail(ERR_INVALID_DEVICE_ID,"Call PassThruOpen first"));
    }
    if(!count || !resetMessageCount(count,&requested)) return messageError("PassThruReadMsgs",id,fail(ERR_NULL_PARAMETER,"Inaccessible read count"));
    if(!messages) return messageError("PassThruReadMsgs",id,fail(ERR_NULL_PARAMETER,"Missing read buffer"));
    if(!messageExtentValid(messages,requested)) return messageError("PassThruReadMsgs",id,fail(ERR_NULL_PARAMETER,"Read message extent overflows address space"));
    if(traceEnabled && readMetadataCount.fetch_add(1)<4) trace("READ_REQUEST",id,requested,timeout);
    auto value=channel(id);
    if(!value) return messageError("PassThruReadMsgs",id,fail(ERR_INVALID_CHANNEL_ID,"Unknown channel"));
    auto owner=value->device.lock(); std::unique_lock<std::mutex> lock(value->mutex);
    const auto deadline=Clock::now()+std::chrono::milliseconds(timeout);
    for(;;) {
        const long ready=available(*value,owner); if(ready) return messageError("PassThruReadMsgs",id,ready);
        while(*count<requested && !value->received.empty()) {
            if(!copyClientMessage(messages+*count,&value->received.front().message)) return messageError("PassThruReadMsgs",id,fail(ERR_NULL_PARAMETER,"Inaccessible read message buffer"));
            if (handles) handles[*count] = value->received.front().handle;
            if(value->received.front().reserved) {
                --value->unreadResults;
                --value->reservedResults;
            }
            ++*count; value->received.pop_front();
        }
        for(U code=1; code<=4 && value->received.size()<RX_LIMIT; ++code) {
            if(value->pendingGmErrors&(1UL<<code)) {
                value->pendingGmErrors&=~(1UL<<code); gmError(*value,code,value->pendingGmErrorTimestamp);
            }
        }
        if(value->overflow) { value->overflow=false; return messageError("PassThruReadMsgs",id,fail(ERR_BUFFER_OVERFLOW,"Receive queue overflowed")); }
        if(*count==requested || (!timeout && *count)) return STATUS_NOERROR;
        if(preserveOverflow) return ERR_BUFFER_EMPTY;
        if(!timeout || Clock::now()>=deadline)
            return fail(*count ? ERR_TIMEOUT : ERR_BUFFER_EMPTY,"Requested receive count was not available",false);
        value->changed.wait_until(lock,deadline);
    }
}
long writeImpl(U id, PASSTHRU_MSG* messages, U* count, U timeout, U handle = 0, bool exclusiveWrite = false) {
    U requested=0;
    if(noDevices()) {
        if(count && !resetMessageCount(count,&requested)) return messageError("PassThruWriteMsgs",id,fail(ERR_NULL_PARAMETER,"Inaccessible write count"));
        return messageError("PassThruWriteMsgs",id,fail(ERR_INVALID_DEVICE_ID,"Call PassThruOpen first"));
    }
    if(!count || !resetMessageCount(count,&requested)) return messageError("PassThruWriteMsgs",id,fail(ERR_NULL_PARAMETER,"Inaccessible write count"));
    if(!messages) return messageError("PassThruWriteMsgs",id,fail(ERR_NULL_PARAMETER,"Missing write buffer"));
    if(!messageExtentValid(messages,requested)) return messageError("PassThruWriteMsgs",id,fail(ERR_NULL_PARAMETER,"Write message extent overflows address space"));
    auto value=channel(id); if(!value) return messageError("PassThruWriteMsgs",id,fail(ERR_INVALID_CHANNEL_ID,"Unknown channel"));
    auto owner=value->device.lock(); std::unique_lock<std::mutex> lock(value->mutex);
    long ready=available(*value,owner); if(ready) return messageError("PassThruWriteMsgs",id,ready);
    if(!value->connected) return messageError("PassThruWriteMsgs",id,fail(ERR_CHANNEL_IN_USE,"Configure the channel pins and bit rates before transmission"));
    if(value->recoveryBlocksWrites()) return messageError("PassThruWriteMsgs",id,fail(ERR_TIMEOUT,"Bus-off recovery pending; retry or reinitialize the channel"));
    if(value->retiredSequences.all()) return messageError("PassThruWriteMsgs",id,fail(ERR_EXCEEDED_LIMIT,"No unambiguous transmit sequence is available"));
    const auto deadline=Clock::now()+std::chrono::milliseconds(timeout);
    for(U i=0; i<requested; ++i) {
        PASSTHRU_MSG message;
        if(!copyClientMessage(&message,messages+i)) return messageError("PassThruWriteMsgs",id,fail(ERR_NULL_PARAMETER,"Inaccessible write message buffer"));
        ready=validateMessage(*value,message); if(ready) return messageError("PassThruWriteMsgs",id,ready);
        if(traceEnabled && writeMetadataCount.fetch_add(1)<8) trace("WRITE_METADATA",message.ProtocolID,message.TxFlags,message.DataSize);
        const bool reserve=handle && rawProtocol(value->protocol);
        if(reserve && value->reservedResults>=RAW_TX_LIMIT)
            return messageError("PassThruWriteMsgs",id,fail(ERR_BUFFER_FULL,"Read outstanding transmit results first"));
        while(value->transmitFull(false)) {
            if(!timeout) return messageError("PassThruWriteMsgs",id,fail(ERR_BUFFER_FULL,"Transmit queue is full"));
            ready=available(*value,owner); if(ready) return messageError("PassThruWriteMsgs",id,ready);
            if(Clock::now()>=deadline) return messageError("PassThruWriteMsgs",id,fail(ERR_TIMEOUT,"Transmit queue did not accept all messages"));
            value->changed.wait_until(lock,deadline);
        }
        ready=available(*value,owner); if(ready) return messageError("PassThruWriteMsgs",id,ready);
        if(value->recoveryBlocksWrites()) return messageError("PassThruWriteMsgs",id,fail(ERR_TIMEOUT,"Bus-off recovery pending; retry or reinitialize the channel"));
        auto job=std::make_shared<Job>(); job->message=message; job->messageHandle=handle;
        job->exclusiveWrite=exclusiveWrite;
        value->transmit.push_back(job);
        if(value->waitingForTx) SetEvent(value->txWake.get());
        if(reserve) ++value->reservedResults;
        value->changed.notify_all();
        if(!timeout) { ++*count; continue; }
        while(!job->complete) {
            ready=available(*value,owner); if(ready) return messageError("PassThruWriteMsgs",id,ready);
            if(Clock::now()>=deadline) return messageError("PassThruWriteMsgs",id,fail(ERR_TIMEOUT,"Message has not completed on the bus; it remains queued"));
            value->changed.wait_until(lock,deadline);
        }
        if(job->result!=STATUS_NOERROR) return messageError("PassThruWriteMsgs",id,fail(job->result,"Message transmission failed or was cancelled"));
        ++*count;
    }
    return STATUS_NOERROR;
}
}
#define API_GUARD(expression) try { return (expression); } catch(const std::bad_alloc&) { return fail(ERR_EXCEEDED_LIMIT,"Memory limit exceeded"); } catch(...) { return fail(ERR_FAILED,"Internal API failure"); }

long bmj::connectLogicalChannel(U parent,U protocol,U flags,const Iso15765Descriptor* descriptor,U* output,U compat) {
    try {
        constexpr long invalidDescriptor=0x27;
        if(!descriptor || !output) return fail(ERR_NULL_PARAMETER,"Missing ISO 15765 descriptor or output");
        auto value=channel(parent);
        if(!value) return fail(ERR_INVALID_CHANNEL_ID,"Unknown physical channel");
        if(protocol!=ISO15765_LOGICAL) return fail(ERR_INVALID_PROTOCOL_ID,"Unknown logical CAN protocol");
        if(flags&~1u) return fail(ERR_INVALID_FLAGS,"Unsupported logical CAN flags");
        auto owner=value->device.lock();
        std::lock_guard<std::mutex> lock(value->mutex);
        const long ready=available(*value,owner);
        if(ready) return ready;
        if(value->listenOnly) return fail(ERR_NOT_SUPPORTED,"Listen-only channels cannot send flow control");
        if(!value->applicationRecovery || !value->connected || !rawProtocol(value->protocol))
            return fail(0x24,"Logical ISO 15765 requires a connected 05.00 CAN parent");
        const auto sendOnly=std::count_if(value->logical.begin(),value->logical.end(),[](const auto& entry){
            return (entry.second->compat&TransmitOnly)!=0;
        });
        if((compat&TransmitOnly) ? sendOnly!=0 : value->logical.size()-sendOnly>=bmj::ISO_FLOW_FILTER_LIMIT)
            return fail(ERR_EXCEEDED_LIMIT,"Too many logical channels on this port");
        const bool fd=fdProtocol(value->protocol);
        const U addressFlags=CAN_29BIT_ID|ISO15765_ADDR_TYPE;
        const U fdFlags=fd ? FD_CAN_FORMAT|FD_CAN_BRS : 0;
        if((descriptor->localFlags&~(addressFlags | ((compat&LegacyFlowFilter) ? ISO15765_FRAME_PAD : 0))) ||
           (descriptor->remoteFlags&~(addressFlags|ISO15765_FRAME_PAD|fdFlags)) ||
           ((descriptor->remoteFlags&FD_CAN_BRS) && !(descriptor->remoteFlags&FD_CAN_FORMAT)))
            return fail(invalidDescriptor,"Unsupported ISO 15765 address flags");
        const auto addressAllowed=[&](U addressFlags) {
            return (value->flags&CAN_ID_BOTH) || ((addressFlags^value->flags)&CAN_29BIT_ID)==0;
        };
        if(!addressAllowed(descriptor->localFlags) || !addressAllowed(descriptor->remoteFlags))
            return fail(invalidDescriptor,"ISO 15765 CAN ID format differs from the physical channel");
        auto logical=std::make_shared<LogicalChannel>();
        logical->protocol=fd ? FD_ISO15765_PS : ISO15765;
        const auto address=[&](U flags,const unsigned char* bytes) {
            PASSTHRU_MSG result{};
            result.ProtocolID=logical->protocol;
            result.TxFlags=flags;
            result.DataSize=4+((flags&ISO15765_ADDR_TYPE)!=0);
            memcpy(result.Data,bytes,result.DataSize);
            return result;
        };
        logical->compat=compat;
        logical->local=address(descriptor->localFlags,descriptor->localAddress);
        logical->remote=address(descriptor->remoteFlags,descriptor->remoteAddress);
        const auto overlaps=[](const PASSTHRU_MSG& left,const PASSTHRU_MSG& right,bool ignorePriority=false) {
            const U mask=ignorePriority ? 0xe3ffffffu : 0xffffffffu;
            if(((left.TxFlags^right.TxFlags)&CAN_29BIT_ID) || ((canId(left)^canId(right))&mask)) return false;
            return left.DataSize==4 || right.DataSize==4 || left.Data[4]==right.Data[4];
        };
        for(const auto& entry:value->logical) {
            const auto& existing=*entry.second;
            if((existing.compat|compat)&TransmitOnly) continue;
            if(overlaps(existing.local,logical->local,(existing.compat|compat)&IgnoreRxPriority) ||
               (!(compat&ReceiveOnly) && overlaps(existing.local,logical->remote,existing.compat&IgnoreRxPriority)) ||
               (!(existing.compat&ReceiveOnly) && (overlaps(existing.remote,logical->local,compat&IgnoreRxPriority) ||
                   (!(compat&ReceiveOnly) && overlaps(existing.remote,logical->remote)))))
                return fail(ERR_NOT_UNIQUE,"A logical channel already uses this ISO 15765 address");
        }
        auto mask=logical->local;
        memset(mask.Data,0xFF,mask.DataSize);
        if(compat&IgnoreRxPriority) mask.Data[0]=0xe3;
        auto& transport=logical->transport;
        transport.halfDuplex=(flags&1)==0;
        transport.gmIndications=(compat&GmIndications)!=0;
        transport.settings.wft=255;
        transport.settings.txDl=fd ? 64 : 8;
        if(!(compat&TransmitOnly)) {
            const long added=transport.add(1,mask,logical->local,logical->remote,!(compat&ReceiveOnly),!(compat&LegacyFlowFilter));
            if(added) return fail(invalidDescriptor,"Invalid ISO 15765 network address");
        }
        auto& shared=state();
        std::lock_guard<std::mutex> stateLock(shared.mutex);
        const U id=allocateId(shared);
        if(!id) return fail(ERR_EXCEEDED_LIMIT,"Channel ID space exhausted");
        value->logical.emplace(id,logical);
        try { shared.logicalParents.emplace(id,value); }
        catch(...) { value->logical.erase(id); throw; }
        *output=id;
        return STATUS_NOERROR;
    } catch(const std::bad_alloc&) { return fail(ERR_EXCEEDED_LIMIT,"Memory limit exceeded"); }
    catch(...) { return fail(ERR_FAILED,"Connect logical channel failed"); }
}
long bmj::disconnectLogicalChannel(U id) {
    try {
        auto value=logicalParent(id);
        if(!value) return fail(ERR_INVALID_CHANNEL_ID,"Unknown logical channel");
        auto owner=value->device.lock();
        std::lock_guard<std::mutex> lock(value->mutex);
        const auto found=value->logical.find(id);
        if(found==value->logical.end() || value->stopped)
            return fail(ERR_INVALID_CHANNEL_ID,"Logical channel is disconnected");
        if(owner && !owner->lost && value->active && value->active->submitted &&
           value->active->logicalWire==found->second) {
            const auto retired=clearTransmitBuffer(*value,owner,value->busOffReported);
            if(retired!=BM_ERROR_OK) return nativeFailure(retired,"Disconnect logical channel");
        }
        found->second->disconnected=true;
        cancelLogical(*value,*found->second,ERR_TIMEOUT);
        value->logical.erase(found);
        {
            auto& shared=state();
            std::lock_guard<std::mutex> stateLock(shared.mutex);
            shared.logicalParents.erase(id);
        }
        value->changed.notify_all();
        return owner && !owner->lost ? STATUS_NOERROR : fail(ERR_DEVICE_NOT_CONNECTED,"Device connection was lost");
    } catch(...) { return fail(ERR_FAILED,"Disconnect logical channel failed"); }
}
namespace {
long validateLogicalWrite(const Channel& value,const LogicalChannel& logical,PASSTHRU_MSG& message) {
    if(message.ProtocolID!=bmj::ISO15765_LOGICAL)
        return fail(ERR_MSG_PROTOCOL_ID,"Message protocol differs from the logical channel");
    const bool fd=fdProtocol(logical.protocol);
    const bool extended=(message.TxFlags&CAN_29BIT_ID)!=0;
    const U header=4+((message.TxFlags&ISO15765_ADDR_TYPE)!=0);
    const U allowedFlags=CAN_29BIT_ID|ISO15765_ADDR_TYPE|ISO15765_FRAME_PAD|(fd ? FD_CAN_FORMAT|FD_CAN_BRS : 0);
    if(message.DataSize<=header || message.DataSize>(fd ? sizeof(message.Data) : header+bmj::ISO_CLASSIC_MAX_PDU) ||
       (message.TxFlags&~allowedFlags) || ((message.TxFlags&FD_CAN_BRS) && !(message.TxFlags&FD_CAN_FORMAT)) ||
       (!(value.flags&CAN_ID_BOTH) && ((message.TxFlags^value.flags)&CAN_29BIT_ID)) ||
       canId(message)>(extended ? 0x1FFFFFFFUL : 0x7FFUL))
        return fail(ERR_INVALID_MSG,"Invalid ISO 15765 message");
    message.ProtocolID=logical.protocol;
    if(message.DataSize-header>logical.transport.singleFrameCapacity(message) &&
       (((logical.remote.TxFlags^message.TxFlags)&((logical.compat&bmj::LegacyFlowFilter) ? CAN_29BIT_ID|ISO15765_ADDR_TYPE : ~0u)) || memcmp(logical.remote.Data,message.Data,header) ||
        logical.transport.validate(message)!=STATUS_NOERROR))
        return fail(0x17,"Segmented ISO 15765 message must match the remote address and flags");
    return STATUS_NOERROR;
}
size_t periodicCount(const Channel& value) {
    size_t count=value.periodic.size();
    for(const auto& entry:value.logical) count+=entry.second->periodic.size();
    return count;
}
long stopLogicalPeriodic(Channel& value,LogicalChannel& logical,const std::shared_ptr<Device>& owner,U id) {
    if(id && !logical.periodic.count(id)) return fail(ERR_INVALID_MSG_ID,"Unknown logical periodic message");
    if(logical.transmitting && logical.transmitPeriodic && (!id || logical.transmitPeriodic==id)) {
        const bool ownsData=value.active && value.active->logicalWire.get()==&logical && !value.active->flow;
        if(ownsData && value.active->submitted) {
            const auto cleared=clearTransmitBuffer(value,owner,value.busOffReported);
            if(cleared!=BM_ERROR_OK) return nativeFailure(cleared,"Stop logical periodic message");
        } else if(ownsData) value.active.reset();
        logical.transport.cancelSend();
        logical.transmitting=false;
        logical.transmitPeriodic=0;
    }
    if(id) logical.periodic.erase(id);
    else logical.periodic.clear();
    value.changed.notify_all();
    return STATUS_NOERROR;
}
}
long bmj::queueMessage05(U id,PASSTHRU_MSG& message,U handle,U* count,bool exclusiveWrite) {
    try {
        auto value=logicalParent(id);
        if(!value) return writeImpl(id,&message,count,0,handle,exclusiveWrite);
        *count=0;
        auto owner=value->device.lock();
        std::lock_guard<std::mutex> lock(value->mutex);
        const auto found=value->logical.find(id);
        if(found==value->logical.end()) return fail(ERR_INVALID_CHANNEL_ID,"Logical channel is disconnected");
        const long ready=available(*value,owner);
        if(ready) return ready;
        auto& logical=*found->second;
        const long valid=validateLogicalWrite(*value,logical,message);
        if(valid) return valid;
        if(logical.transmit.size()+logical.transmitting>=TX_LIMIT)
            return fail(ERR_BUFFER_FULL,"Logical transmit queue is full");
        logical.transmit.push_back({message,handle});
        *count=1;
        value->changed.notify_all();
        return STATUS_NOERROR;
    } catch(const std::bad_alloc&) { return fail(ERR_EXCEEDED_LIMIT,"Memory limit exceeded"); }
    catch(...) { return fail(ERR_FAILED,"Queue logical message failed"); }
}
long bmj::readMessage05(U id,PASSTHRU_MSG& message,U& handle,U* count,U timeout,bool preserveOverflow) {
    try {
        auto value=logicalParent(id);
        if(!value) return readImpl(id,&message,count,timeout,&handle,preserveOverflow);
        *count=0;
        auto owner=value->device.lock();
        std::unique_lock<std::mutex> lock(value->mutex);
        const auto found=value->logical.find(id);
        if(found==value->logical.end()) return fail(ERR_INVALID_CHANNEL_ID,"Logical channel is disconnected");
        const auto logical=found->second;
        const auto deadline=Clock::now()+std::chrono::milliseconds(timeout);
        for(;;) {
            const long ready=available(*value,owner);
            if(ready) return ready;
            if(logical->disconnected) return fail(ERR_INVALID_CHANNEL_ID,"Logical channel is disconnected");
            if(!logical->received.empty()) {
                message=logical->received.front().message;
                handle=logical->received.front().handle;
                logical->received.pop_front();
                *count=1;
            }
            if(logical->overflow) {
                logical->overflow=false;
                return fail(ERR_BUFFER_OVERFLOW,"Logical receive queue overflowed");
            }
            if(*count) return STATUS_NOERROR;
            if(preserveOverflow) return ERR_BUFFER_EMPTY;
            if(!timeout || Clock::now()>=deadline)
                return fail(ERR_BUFFER_EMPTY,"Logical receive queue is empty",false);
            value->changed.wait_until(lock,deadline);
        }
    } catch(...) { return fail(ERR_FAILED,"Read logical message failed"); }
}
long bmj::logicalIoctl(U id,U operation,SCONFIG_LIST* parameters,bool& handled) {
    try {
        auto value=logicalParent(id);
        handled=static_cast<bool>(value);
        if(!value) return STATUS_NOERROR;
        auto owner=value->device.lock();
        std::lock_guard<std::mutex> lock(value->mutex);
        const auto found=value->logical.find(id);
        if(found==value->logical.end()) return fail(ERR_INVALID_CHANNEL_ID,"Logical channel is disconnected");
        const long ready=available(*value,owner);
        if(ready) return ready;
        auto& logical=*found->second;
        if(operation==CLEAR_RX_BUFFER) {
            const bool ownsWire=value->active && value->active->logicalWire.get()==&logical;
            logical.transport.clearRx(ownsWire && value->active->submitted);
            if(ownsWire && !value->active->submitted && value->active->flow) value->active.reset();
            clearReceiveData(logical.received,value->busOffReported,0x20);
            logical.overflow=false;
            return STATUS_NOERROR;
        }
        if(operation==CLEAR_TX_BUFFER) {
            if(value->active && value->active->logicalWire.get()==&logical && value->active->submitted) {
                const auto cleared=clearTransmitBuffer(*value,owner,value->busOffReported);
                if(cleared!=BM_ERROR_OK) return nativeFailure(cleared,"Clear logical transmit queue");
            }
            cancelLogical(*value,logical,ERR_TIMEOUT);
            return STATUS_NOERROR;
        }
        if(operation==CLEAR_PERIODIC_MSGS) return stopLogicalPeriodic(*value,logical,owner,0);
        if(operation!=GET_CONFIG && operation!=SET_CONFIG) return fail(ERR_INVALID_IOCTL_ID,"Unsupported ISO 15765 IOCTL");
        if(!parameters || (parameters->NumOfParams && !parameters->ConfigPtr))
            return fail(ERR_NULL_PARAMETER,"Missing ISO 15765 configuration");
        if(parameters->NumOfParams>128) return fail(ERR_EXCEEDED_LIMIT,"Too many configuration parameters");
        auto settings=logical.transport.settings;
        for(U i=0;i<parameters->NumOfParams;++i) {
            auto& item=parameters->ConfigPtr[i];
            U* field=nullptr;
            switch(item.Parameter) {
                case ISO15765_BS: field=&settings.bs; break;
                case ISO15765_STMIN: field=&settings.stmin; break;
                case BS_TX: field=&settings.bsTx; break;
                case STMIN_TX: field=&settings.stminTx; break;
                case 0x25: field=&settings.wft; break; // ISO15765_WAIT_LIMIT
                case 0x2b: field=&settings.pad; break; // ISO15765_PAD_VALUE
                case 0x2f: field=&settings.nCr; break; // N_CR_MAX
                case FD_ISO15765_TX_DATA_LENGTH:
                    if(fdProtocol(logical.protocol)) field=&settings.txDl;
                    break;
            }
            if(!field) return fail(0x1e,"Unsupported ISO 15765 configuration parameter");
            if(operation==GET_CONFIG) {
                item.Value=*field;
                continue;
            }
            const U v=item.Value;
            bool valid=v<=0xff;
            if(field==&settings.stmin || field==&settings.stminTx)
                valid=v<=127 || (v>=0xf1 && v<=0xf9);
            if(field==&settings.bsTx || field==&settings.stminTx) valid=valid || v==0xffff;
            if(field==&settings.nCr) valid=v>0 && v<=0x7fffffffu;
            if(field==&settings.txDl) valid=v>=8 && dlc(v)>=0;
            if(!valid) return fail(ERR_INVALID_IOCTL_VALUE,"Invalid ISO 15765 configuration value");
            *field=v;
        }
        if(operation==SET_CONFIG) logical.transport.settings=settings;
        return STATUS_NOERROR;
    } catch(...) { return fail(ERR_FAILED,"Logical IOCTL failed"); }
}
long bmj::startPeriodicMessage05(U id,PASSTHRU_MSG& message,U* output,U interval,U handle) {
    try {
        if(!output) return fail(ERR_NULL_PARAMETER,"Missing periodic message output");
        auto value=logicalParent(id);
        if(!value) return startPeriodicMessage(id,&message,output,interval,handle);
        auto owner=value->device.lock();
        std::lock_guard<std::mutex> lock(value->mutex);
        const auto found=value->logical.find(id);
        if(found==value->logical.end()) return fail(ERR_INVALID_CHANNEL_ID,"Logical channel is disconnected");
        const long ready=available(*value,owner);
        if(ready) return ready;
        auto& logical=*found->second;
        const long valid=validateLogicalWrite(*value,logical,message);
        if(valid) return valid;
        const U header=4+((message.TxFlags&ISO15765_ADDR_TYPE)!=0);
        if(message.DataSize-header>logical.transport.singleFrameCapacity(message))
            return fail(0x17,"Periodic ISO 15765 messages must fit in one CAN frame");
        if(interval<5 || interval>65535) return fail(ERR_INVALID_TIME_INTERVAL,"Periodic interval must be 5..65535 ms");
        if(periodicCount(*value)>=PERIODIC_LIMIT) return fail(ERR_EXCEEDED_LIMIT,"Periodic limit reached on this port");
        auto& shared=state();
        std::lock_guard<std::mutex> stateLock(shared.mutex);
        const U periodic=allocateId(shared);
        if(!periodic) return fail(ERR_EXCEEDED_LIMIT,"Message ID space exhausted");
        logical.periodic.emplace(periodic,Periodic{message,interval,Clock::now(),handle});
        *output=periodic;
        value->changed.notify_all();
        return STATUS_NOERROR;
    } catch(const std::bad_alloc&) { return fail(ERR_EXCEEDED_LIMIT,"Memory limit exceeded"); }
    catch(...) { return fail(ERR_FAILED,"Start logical periodic message failed"); }
}
long bmj::stopPeriodicMessage05(U id,U periodic) {
    try {
        auto value=logicalParent(id);
        if(!value) return PassThruStopPeriodicMsg(id,periodic);
        auto owner=value->device.lock();
        std::lock_guard<std::mutex> lock(value->mutex);
        const auto found=value->logical.find(id);
        if(found==value->logical.end()) return fail(ERR_INVALID_CHANNEL_ID,"Logical channel is disconnected");
        const long ready=available(*value,owner);
        if(ready) return ready;
        if(!periodic) return fail(ERR_INVALID_MSG_ID,"Unknown logical periodic message");
        return stopLogicalPeriodic(*value,*found->second,owner,periodic);
    } catch(...) { return fail(ERR_FAILED,"Stop logical periodic message failed"); }
}
long bmj::cancelMessage05(U id,U handle) {
    try {
        if(!handle) return fail(ERR_INVALID_MSG_ID,"A message handle is required for cancellation");
        auto value=logicalParent(id);
        const bool isLogical=static_cast<bool>(value);
        if(!value) value=channel(id);
        if(!value) return fail(ERR_INVALID_CHANNEL_ID,"Unknown 05.00 channel");
        auto owner=value->device.lock();
        std::lock_guard<std::mutex> lock(value->mutex);
        const long ready=available(*value,owner);
        if(ready) return ready;
        if(!value->applicationRecovery) return fail(ERR_INVALID_CHANNEL_ID,"Unknown 05.00 channel");
        const auto retire=[&]() -> long {
            if(value->active->submitted) {
                const auto result=clearTransmitBuffer(*value,owner,value->busOffReported);
                if(result!=BM_ERROR_OK) {
                    // Do not allow a later resume to accept the cancelled
                    // submission. BUS_ON must first retire its hardware owner.
                    if(value->active && value->active->submitted) {
                        value->interruptedTx=InterruptedTx::UntrustedAck;
                        const auto stopped=stopPort(*value,*owner,BM_CAN_OFF_MODE);
                        value->controllerStopped=stopped==BM_ERROR_OK;
                    }
                    indicateLinkDown(*value,owner);
                    return nativeFailure(result,"Cannot retire cancelled 05.00 transmission");
                }
                return STATUS_NOERROR;
            }
            finish(*value,value->active,ERR_TIMEOUT,0);
            value->active.reset();
            return STATUS_NOERROR;
        };
        if(isLogical) {
            const auto found=value->logical.find(id);
            if(found==value->logical.end()) return fail(ERR_INVALID_CHANNEL_ID,"Logical channel is disconnected");
            auto& logical=*found->second;
            auto queued=std::find_if(logical.transmit.begin(),logical.transmit.end(),
                [handle](const ReceivedMessage& request) { return request.handle==handle; });
            if(queued!=logical.transmit.end()) logical.transmit.erase(queued);
            else if(logical.transmitting && !logical.transmitPeriodic && logical.transmitHandle==handle) {
                if(value->active && value->active->logicalWire.get()==&logical && !value->active->flow) {
                    const long retired=retire();
                    if(retired) return retired;
                }
                if(logical.transmitting) {
                    logical.transport.cancelSend();
                    logical.transmitting=false;
                }
            }
        } else {
            auto queued=std::find_if(value->transmit.begin(),value->transmit.end(),[handle](const std::shared_ptr<Job>& job) {
                return !job->periodic && job->messageHandle==handle;
            });
            if(queued!=value->transmit.end()) {
                if((*queued)->messageHandle && rawProtocol(value->protocol)) --value->reservedResults;
                value->transmit.erase(queued);
            }
            else {
                if(value->tail.count && (value->active->messageHandle==handle || value->tail.byHandle(handle))) {
                    const auto pending=readPendingCompletion(*value,owner);
                    if(pending!=BM_ERROR_OK) return nativeFailure(pending,"Read pending cancellation");
                    // Reading ACKs may advance the head or resolve the target.
                    // A resolved follower still owns its ordered result.
                    auto* target=value->tail.byHandle(handle);
                    if(target && target->resolved()) return STATUS_NOERROR;
                    if(target || (value->active && value->active->messageHandle==handle)) {
                        for(size_t i=0;i<value->tail.count;++i) {
                            if(!value->tail.at(i).job->resolved())
                                return fail(ERR_CHANNEL_IN_USE,"Cannot cancel another pending transmission");
                        }
                    }
                }
                if(value->active && !value->active->logicalWire && !value->active->periodic && value->active->messageHandle==handle)
                    return retire();
            }
        }
        value->changed.notify_all();
        return STATUS_NOERROR;
    } catch(...) { return fail(ERR_FAILED,"Cancel 05.00 transmission failed"); }
}
long bmj::interfaceError(long code,const char* description) {
    return fail(code,description);
}
// A raw 05.00 FD channel can carry both Classic CAN and FD jobs.
static bool classicCanJob(U protocol,const Job& job) {
    return protocol==CAN || (protocol==FD_CAN_PS && !(job.message.TxFlags & fdFormat(protocol)));
}
static bool pendingAfterRecovery(const Job& job,const Device& owner) {
    if(!job.firstAfterRecovery || !job.receivedWhilePending || !hostTxQueueEmpty(owner)) return false;
    // Legacy X1 counters restart with the controller. Require evidence that
    // this port is receiving and no transmission has completed in this epoch.
    uint32_t rx=0,tx=UINT32_MAX;
    return readGen2Stat(owner,BM_STAT_RX_MESSAGE,rx) && rx!=0 &&
        readGen2Stat(owner,BM_STAT_TX_MESSAGE,tx) && tx==0;
}

long bmj::busOn(U id) {
    constexpr long initFailed=0x21;
    auto value=channel(id);
    if(!value) return fail(ERR_INVALID_CHANNEL_ID,"Unknown physical channel");
    auto owner=value->device.lock();
    std::lock_guard<std::mutex> lock(value->mutex);
    const long ready=available(*value,owner);
    if(ready) return ready;
    if(value->listenOnly) return fail(ERR_NOT_SUPPORTED,"BUS_ON is not available in listen-only mode");
    BM_CanStatusInfoTypeDef status={};
    auto& api=state().api;
    bool reactivated=false;
    const auto recoveryError=[&](BM_StatusTypeDef result,const char* message) {
        if(nativeCode(result)==ERR_DEVICE_NOT_CONNECTED) owner->lost=true;
        // A restarted port may have neither LINK_DOWN nor a saved legacy clock.
        // Keep queued writes parked until physical verification succeeds.
        if((reactivated || value->busOffReported || value->stoppedClock.at!=Clock::time_point{}) &&
           !value->controllerStopped && !owner->lost) {
            const auto stopped=stopPort(*value,*owner,value->busOffReported ? BM_CAN_OFF_MODE : owner->idleMode());
            if(stopped==BM_ERROR_OK) value->controllerStopped=true;
            else if(nativeCode(stopped)==ERR_DEVICE_NOT_CONNECTED) owner->lost=true;
            else indicateLinkDown(*value,owner);
        }
        return fail(initFailed,message);
    };
    const auto readState=[&]() -> long {
        const auto result=readControllerState(owner,status);
        if(result!=BM_ERROR_OK)
            return recoveryError(result,"Cannot read CAN controller status");
        return STATUS_NOERROR;
    };
    const long observed=readState();
    if(observed) return observed;
    const bool observedBusOff=status.TXBO!=0;
    bmj::diagnostic::event(owner->diagnostics,"BUS_ON_REQUEST",id,observedBusOff,value->busOffReported);
    if(observedBusOff) indicateLinkDown(*value,owner);
    // An X1-PRO can stop completing a Classic CAN write without reporting bus-off.
    // Only an explicit recovery request may retire this otherwise unreported stall.
    const bool stalled=value->applicationRecovery &&
        localGen2X1(owner->info) && owner->info.pid==0xF112 &&
        value->active && value->active->submitted && classicCanJob(value->protocol,*value->active) &&
        !value->active->logicalWire && !value->active->periodic &&
        Clock::now()-value->submittedAt>=std::chrono::seconds(1) &&
        (value->active->sawRxPassive || pendingAfterRecovery(*value->active,*owner));
    const bool verifyPhysicalPort=value->busOffReported || value->controllerStopped ||
        value->interruptedTx!=InterruptedTx::None || stalled;
    if(verifyPhysicalPort) {
        const auto result=discardInterruptedTx(*value,owner,true,TxClearRequest::BusOn);
        if(result!=BM_ERROR_OK) {
            char detail[80]={};
            snprintf(detail,sizeof(detail),"Cannot discard interrupted CAN transmission: BMAPI status 0x%lX",static_cast<U>(result));
            return recoveryError(result,detail);
        }
    }
    if(value->controllerStopped) {
        const auto restarted=restartStoppedController(*value,owner);
        if(restarted!=BM_ERROR_OK) return recoveryError(restarted,"Cannot restart the CAN controller");
        reactivated=true;
        const long checked=readState();
        if(checked) return checked;
        if(status.TXBO) indicateLinkDown(*value,owner);
    }
    if(value->busOffReported && status.TXBO) {
        // Without an in-flight write, recovery itself can be the first reset,
        // even if it times out and BUS_ON must be retried.
        const auto sampled=preservePortClock(*value,*owner);
        if(sampled!=BM_ERROR_OK) return recoveryError(sampled,"Cannot sample the CAN clock before recovery");
        const auto recovered=api.recover(owner->handle);
        if(recovered!=BM_ERROR_OK) return recoveryError(recovered,"CAN bus-off recovery failed");
        const auto deadline=Clock::now()+std::chrono::milliseconds(100);
        for(;;) {
            const long checked=readState();
            if(checked) return checked;
            if(!status.TXBO) break;
            if(Clock::now()>=deadline) return recoveryError(BM_ERROR_BUSOFF,"CAN controller did not return bus-on");
            Sleep(1);
        }
    }
    if(verifyPhysicalPort) {
        BM_CanModeTypeDef mode=BM_CAN_OFF_MODE;
        const auto readMode=api.getMode(owner->handle,&mode);
        if(readMode!=BM_ERROR_OK) return recoveryError(readMode,"Cannot verify CAN mode after BUS_ON");
        if(!physicalCanMode(value->protocol,mode,true))
            return recoveryError(BM_ERROR_CONFIG,"CAN controller is not in physical normal mode");
        BM_BitrateTypeDef rates={};
        const auto readRates=api.getBitrate(owner->handle,&rates);
        if(readRates!=BM_ERROR_OK) return recoveryError(readRates,"Cannot verify CAN timing after BUS_ON");
        if(rates.nbitrate!=value->rate/1000 || rates.dbitrate!=value->dataRate/1000)
            return recoveryError(BM_ERROR_CONFIG,"CAN timing differs from the channel configuration");
    }
    const auto resumed=resumePortClock(*value,*owner);
    if(resumed!=BM_ERROR_OK) return recoveryError(resumed,"Cannot read the reactivated CAN clock");
    // Bind only the already queued head to the actual restart. Never carry
    // a prior job's RXBP into a later write or arm an idle channel.
    if(reactivated && value->applicationRecovery && legacyX1(owner->info) &&
       !value->active && !value->transmit.empty() && value->logical.empty() && value->periodic.empty() &&
       classicCanJob(value->protocol,*value->transmit.front()))
        value->transmit.front()->firstAfterRecovery=true;
    value->busOffReported=false;
    bmj::diagnostic::event(owner->diagnostics,"BUS_ON_COMPLETE",id,verifyPhysicalPort,status.TXBO);
    value->changed.notify_all();
    return STATUS_NOERROR;
}
long bmj::enumeratePassThruPorts(std::vector<BM_ChannelInfoTypeDef>& ports, std::vector<std::string>& inUse) {
    auto& shared=state();
    std::lock_guard<std::mutex> lock(shared.mutex);
    UnusedApiCleanup cleanup{shared};
    std::string error;
    if(!shared.api.load(error)) return fail(ERR_DEVICE_NOT_CONNECTED,error.c_str());
    const auto status=shared.api.list(ports);
    if(status!=BM_ERROR_OK) return nativeFailure(status,"Enumerate");
    // A different revision or process can hold the adapter-wide lease. Its
    // sibling ports are visible to BMAPI but cannot be opened by this shell.
    for(const auto& info:ports) {
        const auto key=bmj::identity(info);
        const auto uid=key.substr(0,24);
        const bool sharedHere=std::any_of(shared.devices.begin(),shared.devices.end(),[&](const std::pair<const U,std::shared_ptr<Device>>& device){
            return bmj::identity(device.second->info).compare(0,24,uid)==0;
        });
        if(sharedHere) continue;
        const std::wstring name=L"Global\\BUSMUST.BMJ2534.Device."+std::wstring(uid.begin(),uid.end());
        HANDLE lease=OpenMutexW(SYNCHRONIZE,FALSE,name.c_str());
        if(lease || GetLastError()==ERROR_ACCESS_DENIED) inUse.push_back(key);
        if(lease) CloseHandle(lease);
    }
    for(const auto& pair:shared.devices) {
        const auto& owner=*pair.second;
        if(owner.lost || owner.closing) continue;
        const auto key=bmj::identity(owner.info);
        inUse.push_back(key);
        if(std::none_of(ports.begin(),ports.end(),[&](const BM_ChannelInfoTypeDef& p){return bmj::identity(p)==key;}))
            ports.push_back(owner.info);
    }
    return STATUS_NOERROR;
}
long WINAPI PassThruOpen(void* name, U* id) {
    const auto diagnosticSession=bmj::diagnostic::start();
    bmj::diagnostic::ApiScope diagnosticScope("PassThruOpen");
    bmj::diagnostic::event(diagnosticSession,"OPEN_BEGIN");
    try {
        refreshTrace();
        if(!id) return fail(ERR_NULL_PARAMETER,"Missing device ID output"); *id=0;
        if(!callerPacking(_ReturnAddress(),"OPEN_CALL")) return fail(ERR_NOT_SUPPORTED,"INCA J2534 backend packing differs from this provider");
        std::string selected=name ? static_cast<const char*>(name) : std::string();
        bool defaultTermination=false;
        // J2534-2 clients may request extension mode without a vendor selector.
        // Resolve the empty suffix through configuration, never by enumeration order.
        if(selected.compare(0,8,"J2534-2:")==0) {
            selected.erase(0,8);
        }
        const bool defaultSelection=!name || strcmp(static_cast<const char*>(name),"J2534-2:")==0;
        // Read once per Open: later Config saves never alter a live session.
        bmj::Selection configured;
        const auto status=bmj::readSelection(configured);
        if(status==bmj::SelectionStatus::InvalidSnapshot || (status==bmj::SelectionStatus::Invalid && defaultSelection))
            return fail(ERR_FAILED,"The saved selection is invalid or unreadable; use BUSMUST J2534 Configuration");
        if(defaultSelection) {
            if(configured.mode==bmj::SelectionMode::Auto) {
                // Auto is resolved once per Open, never persisted as a UID.
                // The opened Device owns this exact identity until Close.
                auto& initial=state();std::lock_guard<std::mutex> lock(initial.mutex);
                UnusedApiCleanup cleanup{initial};std::string error;
                if(!initial.api.load(error))return fail(ERR_DEVICE_NOT_CONNECTED,error.c_str());
                std::vector<BM_ChannelInfoTypeDef> candidates;
                const auto enumerated=initial.api.list(candidates);
                if(enumerated!=BM_ERROR_OK)return nativeFailure(enumerated,"Enumerate first selection");
                if(candidates.empty())return fail(ERR_DEVICE_NOT_CONNECTED,"No local CAN/CAN FD channel is connected");
                if(candidates.size()!=1)return fail(ERR_FAILED,"Select a device and channel in BUSMUST J2534 Configuration");
                configured.device=bmj::identity(candidates.front());
            }
            selected=configured.device;
            defaultTermination=configured.termination;
        }
        if(selected.empty()) return fail(ERR_FAILED,"An empty explicit device selector is invalid");
        bmj::diagnostic::event(diagnosticSession,"DEVICE_SELECTION",0,0,0,selected.c_str());
        if(!defaultSelection && !bmj::savedTermination(selected,defaultTermination,&configured))
            return fail(ERR_FAILED,"Cannot read this device/port's saved termination preference");
        auto& value=state(); std::lock_guard<std::mutex> lock(value.mutex);
        UnusedApiCleanup cleanup{value};
        for(const auto& entry:value.devices) {
            if(bmj::identity(entry.second->info)==selected)
                return fail(ERR_DEVICE_IN_USE,"The selected port is already open");
        }
        std::shared_ptr<Device::Lease> lease;
        // Coordinate before BMAPI enumeration, which cannot inspect a device
        // owned by another process. Never turn that known owner into "absent".
        if(selected.size()>24 && selected[24]==':' &&
            selected.find_first_not_of("0123456789ABCDEF",0)>=24) {
            const std::string uid=selected.substr(0,24);
            for(const auto& entry:value.devices) {
                if(bmj::identity(entry.second->info).compare(0,24,uid)==0) { lease=entry.second->lease; break; }
            }
            if(!lease) {
                lease=std::make_shared<Device::Lease>();
                const std::wstring leaseName=L"Global\\BUSMUST.BMJ2534.Device."+std::wstring(uid.begin(),uid.end());
                SetLastError(ERROR_SUCCESS);
                lease->handle=CreateMutexW(nullptr,FALSE,leaseName.c_str());
                const DWORD error=GetLastError();
                if(!lease->handle) return fail(error==ERROR_ACCESS_DENIED ? ERR_DEVICE_IN_USE : ERR_FAILED,
                                               "Cannot acquire the selected device lease");
                if(error==ERROR_ALREADY_EXISTS) return fail(ERR_DEVICE_IN_USE,"The selected physical device is open in another J2534 process");
            }
        }
        std::string error;
        if(!value.api.load(error)) return fail(ERR_DEVICE_NOT_CONNECTED,error.c_str());
        bmj::diagnostic::event(diagnosticSession,"BMAPI_RUNTIME_VERSION",value.api.version(),0,0,"");
        std::vector<BM_ChannelInfoTypeDef> infos;
        BM_StatusTypeDef result=value.api.list(infos);
        if(result!=BM_ERROR_OK) return nativeFailure(result,"Enumerate");
        auto found=std::find_if(infos.begin(),infos.end(),[&](const BM_ChannelInfoTypeDef& info){ return bmj::identity(info)==selected; });
        if(found==infos.end()) return fail(ERR_DEVICE_NOT_CONNECTED,"The selected device/port is absent or cannot be accessed");
        auto owner=std::make_shared<Device>(); owner->info=*found; owner->id=allocateId(value); owner->lease=lease;
        owner->diagnostics=diagnosticSession;
        char identityDetail[256]={};
        snprintf(identityDetail,sizeof(identityDetail),"model=%.*s sn=%.*s firmware=%u.%u.%u.%u",static_cast<int>(sizeof(owner->info.name)),owner->info.name,
            static_cast<int>(sizeof(owner->info.sn)),owner->info.sn,owner->info.version[0],owner->info.version[1],owner->info.version[2],owner->info.version[3]);
        bmj::diagnostic::event(diagnosticSession,"DEVICE_IDENTITY",owner->id,owner->info.port,owner->info.cap,identityDetail);
        owner->defaultTermination=defaultTermination;
        owner->customSampling=configured.mode==bmj::SelectionMode::Manual && configured.device==selected && configured.customSampling;
        owner->classicSampling=owner->customSampling && configured.classicSampling;
        owner->nominalSample=configured.nominalSample;owner->dataSample=configured.dataSample;
        if(!owner->id) return fail(ERR_EXCEEDED_LIMIT,"Device ID space exhausted");
        BM_BitrateTypeDef rates={}; rates.nbitrate=500; rates.dbitrate=500; rates.nsamplepos=75; rates.dsamplepos=80;
        result=value.api.open(&owner->handle,&owner->info,owner->idleMode(),BM_TRESISTOR_DISABLED,&rates,nullptr,0);
        if(result!=BM_ERROR_OK) return nativeFailure(result,"Open");
        if(!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(&PassThruOpen),&owner->selfReference)) {
            value.api.close(owner->handle); return fail(ERR_FAILED,"Cannot retain the active provider module");
        }
        try { value.devices.emplace(owner->id,owner); }
        catch(...) { value.api.close(owner->handle); FreeLibrary(owner->selfReference); throw; }
        *id=owner->id; trace("OPEN_OK",*id); return STATUS_NOERROR;
    } catch(const std::bad_alloc&) { return fail(ERR_EXCEEDED_LIMIT,"Memory limit exceeded"); }
    catch(...) { return fail(ERR_FAILED,"Open failed"); }
}
long WINAPI PassThruClose(U id) {
    bmj::diagnostic::ApiScope diagnosticScope("PassThruClose",id);
    try {
        if(noDevices()) return fail(ERR_INVALID_DEVICE_ID,"Call PassThruOpen first");
        trace("CLOSE",id);
        auto owner=device(id); if(!owner) return fail(ERR_INVALID_DEVICE_ID,"Unknown device");
        std::shared_ptr<Channel> active;
        { std::lock_guard<std::mutex> lock(owner->mutex);
          if(owner->closing.exchange(true)) return fail(ERR_INVALID_DEVICE_ID,"Device is closing");
          active=owner->channel; }
        if(active) stop(active);
        auto& value=state(); std::lock_guard<std::mutex> lock(value.mutex);
        if(active) value.channels.erase(active->id);
        const BM_StatusTypeDef result=owner->handle ? value.api.close(owner->handle) : BM_ERROR_OK;
        bmj::diagnostic::event(owner->diagnostics,"NATIVE_CLOSE_RESULT",id,static_cast<U>(result));
        value.devices.erase(id);
        if(value.devices.empty()) value.api.unload();
        FreeLibrary(owner->selfReference);
        return result==BM_ERROR_OK ? STATUS_NOERROR : nativeFailure(result,"Close");
    } catch(...) { return fail(ERR_FAILED,"Close failed"); }
}
long WINAPI PassThruConnect(U id,U protocol,U flags,U rate,U* output) {
    return bmj::connectPhysicalChannel(id,protocol,flags,rate,output,false,0);
}
#ifdef BMJ2534_API_0500
static long supportsRawResource(U id,U pins) {
    try {
        auto owner=device(id);
        if(!owner) return ERR_INVALID_DEVICE_ID;
        std::lock_guard<std::mutex> lock(owner->mutex);
        // PassThruOpen accepts only local physical CAN ports with a loaded BMAPI.
        return pins==0x060E && !owner->closing && !owner->lost
            ? STATUS_NOERROR : ERR_NOT_SUPPORTED;
    } catch(...) { return ERR_FAILED; }
}
extern "C" long WINAPI J2534ExtSupportsListenOnlyV1(U id,U pins) {
    return supportsRawResource(id,pins);
}
extern "C" long WINAPI J2534ExtSupportsTerminationV1(U id,U pins) {
    // Loading a physical port requires both terminal register accessors.
    return supportsRawResource(id,pins);
}
extern "C" long WINAPI J2534ExtSupportsTxCompletionV1(U id,U pins) {
    // The raw transmit engine correlates BM_ACK_DATA with the outstanding wire tag.
    return supportsRawResource(id,pins);
}
#endif
// Legacy adapters send blocking and asynchronous jobs through the same ABI.
// Only inspect the already loaded companion at connect, never on the hot path.
static bool legacyEndpointLoaded() {
    const auto directory=bmj::moduleDirectory();
    if(directory.empty()) return true;
    HMODULE endpoint=nullptr;
    if(!GetModuleHandleExW(0,(directory+L"BMJ2534Endpoint.dll").c_str(),&endpoint))
        return GetLastError()!=ERROR_MOD_NOT_FOUND;
    const bool legacy=!GetProcAddress(endpoint,"BMJ2534MarksExclusiveV1");
    FreeLibrary(endpoint);
    return legacy;
}
long bmj::connectPhysicalChannel(U id,U protocol,U flags,U rate,U* output,bool applicationRecovery,U initialDataRate,bool deferPins,bool listenOnly) {
    bmj::diagnostic::ApiScope diagnosticScope("PassThruConnect",id);
    try {
        if(noDevices()) { if(output) *output=0; return fail(ERR_INVALID_DEVICE_ID,"Call PassThruOpen first"); }
        trace("CONNECT",protocol,flags,rate);
        if(!output) return fail(ERR_NULL_PARAMETER,"Missing channel ID output"); *output=0;
        auto owner=device(id); if(!owner) return fail(ERR_INVALID_DEVICE_ID,"Unknown device");
        std::lock_guard<std::mutex> ownerLock(owner->mutex);
        if(owner->lost) return fail(ERR_DEVICE_NOT_CONNECTED,"Device connection was lost");
        if(owner->closing) return fail(ERR_INVALID_DEVICE_ID,"Device is closing");
        if(!rawProtocol(protocol) && !isoProtocol(protocol)) return fail(ERR_INVALID_PROTOCOL_ID,"Protocol is not implemented");
        if(fdProtocol(protocol) && !(owner->info.cap & BM_CAN_FD_CAP)) return fail(ERR_INVALID_PROTOCOL_ID,"The selected physical port does not support CAN FD");
        if(flags & ~(CAN_29BIT_ID|CAN_ID_BOTH)) return fail(ERR_INVALID_FLAGS,"Invalid connect flags");
        if(!validRate(rate)) return fail(ERR_INVALID_BAUDRATE,"Invalid nominal bit rate");
        if(owner->channel) return fail(ERR_CHANNEL_IN_USE,"The selected physical port already has a channel");
        auto active=std::make_shared<Channel>(); active->protocol=protocol; active->flags=flags;
        if(listenOnly && (!applicationRecovery || !rawProtocol(protocol)))
            return fail(ERR_NOT_SUPPORTED,"Listen-only is unavailable on the selected port");
        active->listenOnly=listenOnly;
        active->applicationRecovery=applicationRecovery;
        active->legacyEndpoint=applicationRecovery && !listenOnly && legacyEndpointLoaded();
        if(isoProtocol(protocol) && fdProtocol(protocol)) {
            active->iso.settings.txDl=64;
            if(gmProtocol(protocol)) { active->iso.settings.nCr=150000; active->iso.settings.pad=0xCC; }
        }
        if(applicationRecovery && fdProtocol(protocol) && !initialDataRate)
            return fail(ERR_INVALID_IOCTL_VALUE,"Set the data phase rate before pins");
        active->rate=rate;
        active->dataRate=gmProtocol(protocol) ? rate*10 : (fdProtocol(protocol) ? initialDataRate : rate);
        active->pins=(!deferPins && (protocol==CAN || protocol==ISO15765 || initialDataRate!=0)) ? 0x060E : 0;
        active->device=owner;
        const U defaultData=active->dataRate;
        // Config supplies the initial Classic CAN sample point; subsequent
        // standard J2534 SET_CONFIG remains authoritative and GET reports readback.
        if(!fdProtocol(protocol) && owner->classicSampling) active->samplePoint=owner->nominalSample;
        long result=apply(*active,owner,rate,defaultData ? defaultData : rate,!listenOnly && owner->defaultTermination ? 1 : 0,active->pins!=0,active->samplePoint);
        if(result) return result;
        struct Rollback {
            std::shared_ptr<Device> owner; bool armed=true;
            explicit Rollback(const std::shared_ptr<Device>& device) : owner(device) {}
            ~Rollback() { if(armed && state().api.mode(owner->handle,owner->idleMode())!=BM_ERROR_OK) owner->lost=true; }
        } rollback{owner};
        active->dataRate=defaultData;
        // Keep the native free-running clock across channel reconnects.
        // Preserve the existing clock-read failure check without rebasing events.
        uint32_t initialTimestamp=0;
        const auto stampResult=readPortClock(*owner,initialTimestamp);
        if(stampResult!=BM_ERROR_OK) return nativeFailure(stampResult,"Read initial timestamp");
        {
            auto& value=state(); std::lock_guard<std::mutex> lock(value.mutex);
            active->id=allocateId(value); if(!active->id) return fail(ERR_EXCEEDED_LIMIT,"Channel ID space exhausted");
            value.channels.emplace(active->id,active);
        }
        try { active->thread=std::thread(worker,active); }
        catch(...) {
            auto& value=state(); std::lock_guard<std::mutex> lock(value.mutex); value.channels.erase(active->id);
            value.api.mode(owner->handle,owner->idleMode()); throw;
        }
        owner->channel=active; *output=active->id; rollback.armed=false; trace("CONNECT_OK",*output); return STATUS_NOERROR;
    } catch(const std::bad_alloc&) { return fail(ERR_EXCEEDED_LIMIT,"Memory limit exceeded"); }
    catch(...) { return fail(ERR_FAILED,"Connect failed"); }
}
BOOL WINAPI DllMain(HINSTANCE, DWORD reason, LPVOID reserved) {
    if(reason==DLL_PROCESS_DETACH && !reserved) {
        // Active devices retain a module reference. Normal unload therefore has
        // no workers or USB resources, and needs only heap bookkeeping cleanup.
        delete stateSlot(); stateSlot()=nullptr;
    }
    return TRUE;
}
long WINAPI PassThruDisconnect(U id) {
    bmj::diagnostic::ApiScope diagnosticScope("PassThruDisconnect",id);
    try {
        if(noDevices()) return fail(ERR_INVALID_DEVICE_ID,"Call PassThruOpen first");
        auto active=channel(id); if(!active) return fail(ERR_INVALID_CHANNEL_ID,"Unknown channel");
        auto owner=active->device.lock(); if(!owner) return fail(ERR_DEVICE_NOT_CONNECTED,"Device is absent");
        std::lock_guard<std::mutex> ownerLock(owner->mutex);
        if(owner->closing || owner->channel!=active) return fail(ERR_INVALID_CHANNEL_ID,"Channel is no longer active");
        const auto result=stop(active,true);
        if(result!=BM_ERROR_OK && !active->stopped) return nativeFailure(result,"Disconnect");
        if(result!=BM_ERROR_OK) owner->lost=true;
        { auto& value=state(); std::lock_guard<std::mutex> lock(value.mutex); value.channels.erase(id); }
        owner->channel.reset();
        return result==BM_ERROR_OK ? STATUS_NOERROR : nativeFailure(result,"Disconnect");
    } catch(...) { return fail(ERR_FAILED,"Disconnect failed"); }
}
long WINAPI PassThruReadMsgs(U id,PASSTHRU_MSG* messages,U* count,U timeout) {
    try {return readImpl(id,messages,count,timeout);}
    catch(const std::bad_alloc&) {return messageError("PassThruReadMsgs",id,fail(ERR_EXCEEDED_LIMIT,"Memory limit exceeded"));}
    catch(...) {return messageError("PassThruReadMsgs",id,fail(ERR_FAILED,"Internal API failure"));}
}
long WINAPI PassThruWriteMsgs(U id,PASSTHRU_MSG* messages,U* count,U timeout) {
    try {return writeImpl(id,messages,count,timeout);}
    catch(const std::bad_alloc&) {return messageError("PassThruWriteMsgs",id,fail(ERR_EXCEEDED_LIMIT,"Memory limit exceeded"));}
    catch(...) {return messageError("PassThruWriteMsgs",id,fail(ERR_FAILED,"Internal API failure"));}
}
long WINAPI PassThruStartPeriodicMsg(U id,PASSTHRU_MSG* message,U* output,U interval) {
    return bmj::startPeriodicMessage(id,message,output,interval,0);
}
long bmj::startPeriodicMessage(U id,PASSTHRU_MSG* message,U* output,U interval,U handle) {
    bmj::diagnostic::ApiScope diagnosticScope("PassThruStartPeriodicMsg",id);
    try {
        if(noDevices()) { if(output) *output=0; return fail(ERR_INVALID_DEVICE_ID,"Call PassThruOpen first"); }
        if(!message || !output) return fail(ERR_NULL_PARAMETER,"Missing periodic message/output"); *output=0;
        auto value=channel(id); if(!value) return fail(ERR_INVALID_CHANNEL_ID,"Unknown channel");
        auto owner=value->device.lock(); std::lock_guard<std::mutex> lock(value->mutex);
        long result=available(*value,owner); if(result) return result;
        if(value->recoveryBlocksWrites()) return fail(ERR_TIMEOUT,"Bus-off recovery pending; retry or reinitialize the channel");
        result=validateMessage(*value,*message); if(result) return result;
        if(isoProtocol(value->protocol) && message->DataSize-4-((message->TxFlags&ISO15765_ADDR_TYPE)!=0)>value->iso.singleFrameCapacity(*message))
            return fail(ERR_INVALID_MSG,"Periodic ISO-TP messages must fit in a single frame");
        if(interval<5 || interval>65535) return fail(ERR_INVALID_TIME_INTERVAL,"Periodic interval must be 5..65535 ms");
        if(periodicCount(*value)>=PERIODIC_LIMIT) return fail(ERR_EXCEEDED_LIMIT,"Periodic message limit reached");
        auto& global=state(); U periodicId;
        { std::lock_guard<std::mutex> stateLock(global.mutex); periodicId=allocateId(global); }
        if(!periodicId) return fail(ERR_EXCEEDED_LIMIT,"Message ID space exhausted");
        value->periodic.emplace(periodicId,Periodic{*message,interval,Clock::now(),handle});
        *output=periodicId; value->changed.notify_all(); return STATUS_NOERROR;
    } catch(...) { return fail(ERR_EXCEEDED_LIMIT,"Cannot create a periodic message"); }
}
long WINAPI PassThruStopPeriodicMsg(U id,U message) {
    bmj::diagnostic::ApiScope diagnosticScope("PassThruStopPeriodicMsg",id);
    try {
        if(noDevices()) return fail(ERR_INVALID_DEVICE_ID,"Call PassThruOpen first");
        auto value=channel(id); if(!value) return fail(ERR_INVALID_CHANNEL_ID,"Unknown channel");
        auto owner=value->device.lock(); std::lock_guard<std::mutex> lock(value->mutex);
        long result=available(*value,owner); if(result) return result;
        if(value->periodic.find(message)==value->periodic.end()) return fail(ERR_INVALID_MSG_ID,"Unknown periodic message");
        result=cancelPeriodicJobs(*value,owner,message); if(result) return result;
        value->periodic.erase(message); value->changed.notify_all(); return STATUS_NOERROR;
    } catch(...) { return fail(ERR_FAILED,"Stop periodic message failed"); }
}
long WINAPI PassThruStartMsgFilter(U id,U type,PASSTHRU_MSG* mask,PASSTHRU_MSG* pattern,PASSTHRU_MSG* flow,U* output) {
    bmj::diagnostic::ApiScope diagnosticScope("PassThruStartMsgFilter",id);
    try {
        if(noDevices()) { if(output) *output=0; return fail(ERR_INVALID_DEVICE_ID,"Call PassThruOpen first"); }
        trace("FILTER",id,type);
        if(!mask || !pattern || !output) return fail(ERR_NULL_PARAMETER,"Missing filter parameters"); *output=0;
        auto value=channel(id); if(!value) return fail(ERR_INVALID_CHANNEL_ID,"Unknown channel");
        auto owner=value->device.lock(); std::lock_guard<std::mutex> lock(value->mutex);
        long result=available(*value,owner); if(result) return result;
        if(isoProtocol(value->protocol)) {
            if(type!=FLOW_CONTROL_FILTER) return fail(ERR_INVALID_FILTER_ID,"ISO-TP requires a flow control filter");
            if(!flow && !gmProtocol(value->protocol)) return fail(ERR_NULL_PARAMETER,"Missing flow control message");
            if(mask->ProtocolID!=value->protocol || pattern->ProtocolID!=value->protocol || (flow && flow->ProtocolID!=value->protocol)) return fail(ERR_MSG_PROTOCOL_ID,"Filter protocol mismatch");
            if(!(value->flags&CAN_ID_BOTH) && ((pattern->TxFlags&CAN_29BIT_ID)!=0)!=((value->flags&CAN_29BIT_ID)!=0)) return fail(ERR_INVALID_MSG,"Filter identifier format differs from the channel");
            auto& global=state(); U filterId;
            { std::lock_guard<std::mutex> stateLock(global.mutex); filterId=allocateId(global); }
            if(!filterId) return fail(ERR_EXCEEDED_LIMIT,"Filter ID space exhausted");
            result=value->iso.add(filterId,*mask,*pattern,flow ? *flow : *pattern,flow!=nullptr);
            if(result) return fail(result,"Invalid, conflicting or excessive flow control filter");
            *output=filterId; return STATUS_NOERROR;
        }
        if(type!=PASS_FILTER && type!=BLOCK_FILTER) return fail(ERR_INVALID_FILTER_ID,"Filter type is unsupported for raw CAN");
        if(flow) return fail(ERR_INVALID_MSG,"Raw CAN filters must not specify flow control");
        const U maximum=fdProtocol(value->protocol) ? 68 : 12;
        if(mask->ProtocolID!=value->protocol || pattern->ProtocolID!=value->protocol) return fail(ERR_MSG_PROTOCOL_ID,"Filter protocol mismatch");
        if(mask->DataSize<4 || mask->DataSize>maximum || mask->DataSize!=pattern->DataSize ||
            mask->TxFlags!=pattern->TxFlags || (pattern->TxFlags & ~CAN_29BIT_ID)) return fail(ERR_INVALID_MSG,"Invalid filter size or flags");
        if(!(value->flags&CAN_ID_BOTH) && ((pattern->TxFlags&CAN_29BIT_ID)!=0)!=((value->flags&CAN_29BIT_ID)!=0))
            return fail(ERR_INVALID_MSG,"Filter identifier format differs from the channel");
        if(value->filters.size()==FILTER_LIMIT) return fail(ERR_EXCEEDED_LIMIT,"Filter limit reached");
        size_t sameType=0;
        for(const auto& entry:value->filters) if(entry.second.type==type) ++sameType;
        if(sameType>=10) return fail(ERR_EXCEEDED_LIMIT,"Filter type limit reached");
        auto& global=state(); U filterId;
        { std::lock_guard<std::mutex> stateLock(global.mutex); filterId=allocateId(global); }
        if(!filterId) return fail(ERR_EXCEEDED_LIMIT,"Filter ID space exhausted");
        value->filters.emplace(filterId,Filter{type,*mask,*pattern}); *output=filterId; return STATUS_NOERROR;
    } catch(...) { return fail(ERR_EXCEEDED_LIMIT,"Cannot create a filter"); }
}
long WINAPI PassThruStopMsgFilter(U id,U filter) {
    bmj::diagnostic::ApiScope diagnosticScope("PassThruStopMsgFilter",id);
    try {
        if(noDevices()) return fail(ERR_INVALID_DEVICE_ID,"Call PassThruOpen first");
        auto value=channel(id); if(!value) return fail(ERR_INVALID_CHANNEL_ID,"Unknown channel");
        auto owner=value->device.lock(); std::lock_guard<std::mutex> lock(value->mutex);
        long result=available(*value,owner); if(result) return result;
        if(isoProtocol(value->protocol)) {
            if(!value->iso.contains(filter)) return fail(ERR_INVALID_FILTER_ID,"Unknown filter");
            const auto* front=value->iso.front();
            if(value->wireSubmitted && !value->periodicWire && front && front->filterId==filter) {
                // Only the one submitted frame can be in the BMAPI TX queue.
                // Other conversations' queued frames remain in the transport.
                const auto cleared=clearTxDirection(*owner);
                if(cleared!=BM_ERROR_OK) return nativeFailure(cleared,"Stop active flow control filter");
                value->wireSubmitted=false;
            }
            value->iso.remove(filter);
        } else if(!value->filters.erase(filter)) return fail(ERR_INVALID_FILTER_ID,"Unknown filter");
        return STATUS_NOERROR;
    } catch(...) { return fail(ERR_FAILED,"Stop filter failed"); }
}
long WINAPI PassThruSetProgrammingVoltage(U id,U,U) {
    bmj::diagnostic::ApiScope diagnosticScope("PassThruSetProgrammingVoltage",id);
    API_GUARD(([&]() -> long {
        auto owner=device(id); if(!owner) return fail(ERR_INVALID_DEVICE_ID,"Unknown device");
        if(owner->lost || owner->closing) return fail(ERR_DEVICE_NOT_CONNECTED,"Device is disconnected");
        return fail(ERR_NOT_SUPPORTED,"Programming voltage is not available");
    })());
}
long WINAPI PassThruReadVersion(U id,char* firmware,char* dll,char* api) {
    bmj::diagnostic::ApiScope diagnosticScope("PassThruReadVersion",id);
    try {
        if(noDevices()) return fail(ERR_INVALID_DEVICE_ID,"Call PassThruOpen first");
        if(!firmware || !dll || !api) return fail(ERR_NULL_PARAMETER,"Missing version buffers");
        auto& value=state(); std::lock_guard<std::mutex> lock(value.mutex);
        auto found=value.devices.find(id); if(found==value.devices.end()) return fail(ERR_INVALID_DEVICE_ID,"Unknown device");
        const auto& owner=found->second;
        if(owner->lost || owner->closing) return fail(ERR_DEVICE_NOT_CONNECTED,"Device is disconnected");
        sprintf_s(firmware,80,"%u.%u.%u.%u",owner->info.version[0],owner->info.version[1],owner->info.version[2],owner->info.version[3]);
        strcpy_s(dll,80,BMJ_FILEVERSION_STRING);
        strcpy_s(api,80,"04.04"); return STATUS_NOERROR;
    } catch(...) { return fail(ERR_FAILED,"Read version failed"); }
}
long WINAPI PassThruGetLastError(char* output) {
    if(!output) return ERR_NULL_PARAMETER;
    strcpy_s(output,80,lastError); return STATUS_NOERROR;
}
#ifdef BMJ2534_API_0500
// A PS channel has no physical handle before pin selection. Use the same
// Open snapshot as Connect, without activating pins or re-reading preferences.
extern "C" long WINAPI BMJ2534GetPortDefaultV1(U id,SCONFIG* item) {
    API_GUARD(([&]() -> long {
        if(!item) return ERR_NULL_PARAMETER;
        const auto owner=device(id);
        if(!owner) return ERR_INVALID_DEVICE_ID;
        if(owner->lost || owner->closing) return ERR_DEVICE_NOT_CONNECTED;
        if(item->Parameter==HS_CAN_TERMINATION) item->Value=owner->defaultTermination ? 3 : 0;
        else if(item->Parameter==BIT_SAMPLE_POINT) item->Value=owner->classicSampling ? owner->nominalSample : defaultSamplePoint;
        else return ERR_NOT_SUPPORTED;
        return STATUS_NOERROR;
    })());
}
#endif
// Optional application timing ABI. Keep the wire record fixed-width on both architectures.
extern "C" int32_t WINAPI J2534ExtConfigureCanTimingV1(uint32_t id,uint32_t phases,ProviderCanTimingV1* timing) {
    try {
        if(!timing) return fail(ERR_NULL_PARAMETER,"Missing timing record");
        if(timing->size!=sizeof(*timing) || timing->version!=1 || (phases & ~3u))
            return fail(ERR_INVALID_IOCTL_VALUE,"Unknown timing record or phase mask");
        auto value=channel(id);
        if(!value) return fail(ERR_INVALID_CHANNEL_ID,"Unknown channel");
        auto owner=value->device.lock();
        std::lock_guard<std::mutex> lock(value->mutex);
        const long stateResult=available(*value,owner);
        if(stateResult) return stateResult;
        const bool fd=fdProtocol(value->protocol);
        if((phases & 2u) && !fd) return fail(ERR_NOT_SUPPORTED,"Classic CAN has no data phase");
        BM_BitrateTypeDef actual={};
        if(phases) {
            if(timing->nominalBitrate!=value->rate || (fd && timing->dataBitrate!=value->dataRate) ||
               ((phases & 1u) && (!timing->nominalSample || timing->nominalSample>=100)) ||
               ((phases & 2u) && (!timing->dataSample || timing->dataSample>=100)))
                return fail(ERR_INVALID_IOCTL_VALUE,"Timing request does not match the channel configuration");
            if(value->active || value->periodicActive || !value->periodic.empty() || !value->transmit.empty() || value->wireSubmitted)
                return fail(ERR_CHANNEL_IN_USE,"Stop pending traffic before reconfiguring");
            SamplePoints samples=value->fdSamples;
            if(phases & 1u) samples.nominal=timing->nominalSample;
            if(phases & 2u) samples.data=timing->dataSample;
            const long result=apply(*value,owner,value->rate,value->dataRate,value->termination,
                                    value->connected,value->samplePoint,&samples,&actual);
            if(result) return result;
        } else {
            const auto result=state().api.getBitrate(owner->handle,&actual);
            if(result!=BM_ERROR_OK) return nativeFailure(result,"Read channel timing");
        }
        timing->nominalBitrate=actual.nbitrate*1000u;
        timing->dataBitrate=fd ? actual.dbitrate*1000u : 0u;
        timing->nominalSample=actual.nsamplepos;
        timing->dataSample=fd ? actual.dsamplepos : 0u;
        return STATUS_NOERROR;
    } catch(...) { return fail(ERR_FAILED,"Channel timing failed"); }
}
long WINAPI PassThruIoctl(U id,U ioctl,void* input,void* output) {
    bmj::diagnostic::ApiScope diagnosticScope("PassThruIoctl",id);
    try {
        if(noDevices()) return fail(ERR_INVALID_DEVICE_ID,"Call PassThruOpen first");
        trace("IOCTL",id,ioctl);
        if(!callerPacking(_ReturnAddress(),"IOCTL_CALL")) return fail(ERR_NOT_SUPPORTED,"INCA J2534 backend packing differs from this provider");
        if(ioctl==GET_DEVICE_INFO) {
            auto owner=device(id); if(!owner) return fail(ERR_INVALID_DEVICE_ID,"Unknown device");
            if(owner->lost || owner->closing) return fail(ERR_DEVICE_NOT_CONNECTED,"Device is disconnected");
            auto* list=static_cast<SPARAM_LIST*>(input);
            if(!list || (list->NumOfParams && !list->ParamPtr)) return fail(ERR_NULL_PARAMETER,"Missing SPARAM_LIST");
            if(list->NumOfParams>128) return fail(ERR_EXCEEDED_LIMIT,"Too many capability parameters");
            for(U i=0;i<list->NumOfParams;++i) {
                auto& item=list->ParamPtr[i]; item.Supported=0;
                if(item.Parameter==6 || item.Parameter==7 || item.Parameter==0x4C || item.Parameter==0x4D) {
                    item.Supported=1; item.Value=(item.Parameter==6 || item.Parameter==7 || (owner->info.cap & BM_CAN_FD_CAP)) ? 1 : 0;
                }
                else if(item.Parameter==1) {
                    // SERIAL_NUMBER is a 32-bit value. Report the printed serial
                    // only when its complete decimal representation fits.
                    U serial=0;
                    size_t n=0;
                    for(;n<sizeof(owner->info.sn) && owner->info.sn[n];++n) {
                        const auto c=owner->info.sn[n];
                        if(c<'0' || c>'9' || serial>(0xffffffffUL-(c-'0'))/10) break;
                        serial=serial*10+(c-'0');
                    }
                    if(n && (n==sizeof(owner->info.sn) || !owner->info.sn[n])) {
                        item.Supported=1; item.Value=serial;
                    }
                }
            }
            return STATUS_NOERROR;
        }
        auto value=channel(id);
        if(!value) {
            if(ioctl==READ_VBATT || ioctl==READ_PROG_VOLTAGE) {
                auto owner=device(id);
                if(owner) {
                    if(owner->lost || owner->closing) return fail(ERR_DEVICE_NOT_CONNECTED,"Device is disconnected");
                    return fail(ERR_NOT_SUPPORTED,"Voltage measurement is unavailable");
                }
            }
            return fail(ERR_INVALID_CHANNEL_ID,"Unknown channel");
        }
        auto owner=value->device.lock(); std::lock_guard<std::mutex> lock(value->mutex);
        long result=available(*value,owner); if(result) return result;
        if(ioctl==GET_CONFIG || ioctl==SET_CONFIG) return configure(*value,owner,static_cast<SCONFIG_LIST*>(input),ioctl==SET_CONFIG);
        if(ioctl==GET_PROTOCOL_INFO) {
            auto* list=static_cast<SPARAM_LIST*>(input);
            if(!list || (list->NumOfParams && !list->ParamPtr)) return fail(ERR_NULL_PARAMETER,"Missing SPARAM_LIST");
            if(list->NumOfParams>128) return fail(ERR_EXCEEDED_LIMIT,"Too many capability parameters");
            for(U i=0;i<list->NumOfParams;++i) {
                auto& item=list->ParamPtr[i]; item.Supported=1;
                switch(item.Parameter) {
                    case 1:item.Value=static_cast<U>(RX_LIMIT)*(isoProtocol(value->protocol) ? 4128 : (fdProtocol(value->protocol) ? 68 : 12));break;
                    case 2:case 3:item.Value=isoProtocol(value->protocol) ? 0 : 10;break;
                    case 4:item.Value=isoProtocol(value->protocol) ? 5 : (fdProtocol(value->protocol) ? 68 : 12);break;
                    case 5:item.Value=PERIODIC_LIMIT;break;
                    case 6:item.Value=isoProtocol(value->protocol) ? (fdProtocol(value->protocol) ? 66 : 11) : (fdProtocol(value->protocol) ? 68 : 12);break;
                    case 0x12:item.Value=isoProtocol(value->protocol) ? bmj::ISO_FLOW_FILTER_LIMIT : 0;break;
                    case 0x13:item.Value=isoProtocol(value->protocol) ? 255 : 0;break;
                    case 0x10:item.Value=1;break;
                    case 0x11:item.Value=0;break;
                    case 0x1B:item.Value=1;break;
                    case 0x6C:item.Supported=fdProtocol(value->protocol) ? 1 : 0;item.Value=1;break;
                    default:item.Supported=0;break;
                }
            }
            return STATUS_NOERROR;
        }
        if(ioctl==CLEAR_RX_BUFFER || ioctl==CLEAR_TX_BUFFER) {
            if(ioctl==CLEAR_TX_BUFFER && value->active && value->active->logicalWire) {
                cancelQueuedTransmit(*value,ERR_TIMEOUT);
                value->changed.notify_all();
                return STATUS_NOERROR;
            }
            if(ioctl==CLEAR_TX_BUFFER && value->retiringTx())
                return fail(ERR_CHANNEL_IN_USE,"Transmit retirement in progress");
            if(ioctl==CLEAR_TX_BUFFER && value->recovery==BusRecovery::TxClearFailed && !supportsDirectionalTxClear(*owner))
                return fail(ERR_NOT_SUPPORTED,"Reopen a legacy port after a failed full clear");
            const auto clear=ioctl==CLEAR_RX_BUFFER ? state().api.clearDirection(owner->handle,BM_RXQ_BUFFER)
                                                   : (value->applicationRecovery ? clearTransmitBuffer(*value,owner,value->busOffReported,TxClearRequest::ClearQueue) : clearTxDirection(*owner));
            if(clear!=BM_ERROR_OK) return nativeFailure(clear,"Clear buffer");
            if(ioctl==CLEAR_RX_BUFFER) {
                if(value->applicationRecovery) clearReceiveData(value->received,value->busOffReported,ERROR_IND);
                else value->received.clear();
                value->overflow=false;
                value->pendingGmErrors=0;
                value->iso.clearRx(value->wireSubmitted && !value->periodicWire);
            } else {
                if(!value->applicationRecovery && rawProtocol(value->protocol) && value->nativeTxPending()) {
                    value->retiredSequences.set(value->activeSequence);
                    if(localGen3(*owner)) {
                        value->clearedSequences.set(value->activeSequence);
                        for(size_t i=0;i<value->tail.count;++i) {
                            const auto& slot=value->tail.at(i);
                            if(slot.job->submitted) {
                                value->clearedSequences.set(slot.tag);
                                value->retiredSequences.set(slot.tag);
                            }
                        }
                    }
                }
                cancelTransmit(*value,ERR_TIMEOUT);
                const auto reclaimed=reclaimClearedTags(*value,owner,TxClearRequest::Application);
                if(reclaimed!=BM_ERROR_OK) {
                    failTxClear(*value,*owner,reclaimed);
                    return nativeFailure(reclaimed,"Retire cleared transmit tags");
                }
                if(value->recovery==BusRecovery::TxClearFailed) {
                    value->recovery=BusRecovery::ConfirmingTxClear;
                    value->nextStatus=Clock::now();
                }
            }
            value->changed.notify_all(); return STATUS_NOERROR;
        }
        if(ioctl==CLEAR_PERIODIC_MSGS) {
            result=cancelPeriodicJobs(*value,owner,0); if(result) return result;
            value->periodic.clear(); value->changed.notify_all(); return STATUS_NOERROR;
        }
        if(ioctl==CLEAR_MSG_FILTERS) {
            const auto* front=value->iso.front();
            if(isoProtocol(value->protocol) && value->wireSubmitted && !value->periodicWire && front && front->filterId!=0) {
                const auto clear=clearTxDirection(*owner);
                if(clear!=BM_ERROR_OK) return nativeFailure(clear,"Clear flow control filters");
                value->wireSubmitted=false;
            }
            value->filters.clear(); value->iso.clearFilters(); return STATUS_NOERROR;
        }
        if(ioctl==READ_VBATT || ioctl==READ_PROG_VOLTAGE) return fail(ERR_NOT_SUPPORTED,"Voltage measurement is unavailable");
        (void)output;
        return fail(ERR_INVALID_IOCTL_ID,"Unsupported IOCTL");
    } catch(const std::bad_alloc&) { return fail(ERR_EXCEEDED_LIMIT,"Memory limit exceeded"); }
    catch(...) { return fail(ERR_FAILED,"IOCTL failed"); }
}
