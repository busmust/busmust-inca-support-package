// SPDX-License-Identifier: Apache-2.0
// Opt-in test for two isolated physical CAN ports. Build once per architecture.
#include "bmj2534.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

using U = unsigned long;

template<class T> static T load(HMODULE dll, const char* name) {
    FARPROC address = GetProcAddress(dll, name);
    if (!address) throw name;
    T function;
    static_assert(sizeof(function) == sizeof(address), "Unexpected pointer size");
    memcpy(&function, &address, sizeof(function));
    return function;
}

static PASSTHRU_MSG frame(bool reply, U sequence) {
    PASSTHRU_MSG m = {};
    m.ProtocolID = CAN;
    m.DataSize = m.ExtraDataIndex = 12;
    m.Data[2] = 6;
    m.Data[3] = reply ? 2 : 1;
    for (U i = 0; i < 4; ++i) {
        m.Data[4+i] = static_cast<unsigned char>(sequence >> (8*i));
        m.Data[8+i] = static_cast<unsigned char>(~m.Data[4+i]);
    }
    return m;
}

int main(int argc, char** argv) {
    if (argc != 5 || (strcmp(argv[3], "reply") && strcmp(argv[3], "request")) ||
        !*argv[2] || (strcmp(argv[4], "100") && strcmp(argv[4], "512"))) {
        fprintf(stderr, "Usage: probe <absolute install root> <port> request|reply 100|512\n");
        return 2;
    }
    const bool reply = !strcmp(argv[3], "reply");
    const U count = strtoul(argv[4], nullptr, 10);
    const std::string path = std::string(argv[1]) + (sizeof(void*) == 4 ?
        "\\runtime\\x86\\BMJ25332.dll" : "\\runtime\\x64\\BMJ2534.dll");
    HMODULE dll = LoadLibraryExA(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!dll) { fprintf(stderr, "Load failed: %lu %s\n", GetLastError(), path.c_str()); return 1; }
    U dev = 0, ch = 0, filter = 0, sent = 0, received = 0;
    bool opened = false, connected = false, filtering = false;
    int result = 1;
    try {
#define BIND(name) auto name = load<decltype(&::name)>(dll, #name)
        BIND(PassThruOpen); BIND(PassThruClose); BIND(PassThruReadVersion);
        BIND(PassThruConnect); BIND(PassThruDisconnect); BIND(PassThruIoctl);
        BIND(PassThruStartMsgFilter); BIND(PassThruStopMsgFilter);
        BIND(PassThruWriteMsgs); BIND(PassThruReadMsgs); BIND(PassThruGetLastError);
#undef BIND
        auto check = [&](long rc, const char* operation) {
            if (!rc) return;
            char message[256] = {};
            PassThruGetLastError(message);
            fprintf(stderr, "%s rc=%ld %s\n", operation, rc, message);
            throw operation;
        };
        try {
            check(PassThruOpen(argv[2], &dev), "open");
            opened = true;
            char fw[256] = {}, version[256] = {}, api[256] = {}, loaded[MAX_PATH] = {};
            check(PassThruReadVersion(dev, fw, version, api), "version");
            if (!GetModuleFileNameA(dll, loaded, MAX_PATH) || strcmp(api, "04.04")) throw "module/API";
            printf("module=%s dll=%s api=%s firmware=%s port=%s role=%s\n",
                   loaded, version, api, fw, argv[2], argv[3]);
            check(PassThruConnect(dev, CAN, 0, 500000, &ch), "connect");
            connected = true;
            SCONFIG term = {HS_CAN_TERMINATION, 3};
            SCONFIG_LIST config = {1, &term};
            check(PassThruIoctl(ch, SET_CONFIG, &config, nullptr), "termination");
            PASSTHRU_MSG mask = {}, pattern = frame(!reply, 0);
            mask.ProtocolID = CAN;
            mask.DataSize = mask.ExtraDataIndex = pattern.DataSize = pattern.ExtraDataIndex = 4;
            memset(mask.Data, 0xff, 4);
            check(PassThruStartMsgFilter(ch, PASS_FILTER, &mask, &pattern, nullptr, &filter), "filter");
            filtering = true;
            auto send = [&](U seq) {
                auto msg = frame(reply, seq);
                U n = 1;
                check(PassThruWriteMsgs(ch, &msg, &n, 1000), "write");
                if (n != 1) throw "write count";
                ++sent;
            };
            auto receive = [&](U seq) {
                auto expected = frame(!reply, seq);
                for (int i = 0; i < (reply && !seq ? 25 : 5); ++i) {
                    PASSTHRU_MSG msg = {};
                    U n = 1;
                    long rc = PassThruReadMsgs(ch, &msg, &n, 500);
                    if (rc == ERR_TIMEOUT || rc == ERR_BUFFER_EMPTY) continue;
                    check(rc, "read");
                    if (n == 1 && (msg.RxStatus & (TX_MSG_TYPE | TX_INDICATION))) continue;
                    if (n != 1 || msg.ProtocolID != CAN || msg.DataSize != expected.DataSize ||
                        memcmp(msg.Data, expected.Data, expected.DataSize)) throw "unexpected frame";
                    printf("rx seq=%lu id=60%u timestamp=%lu\n", seq, unsigned(msg.Data[3]), msg.Timestamp);
                    ++received;
                    return;
                }
                throw "receive timeout";
            };
            puts("READY");
            fflush(stdout);
            for (U i = 0; i < count; ++i) {
                if (!reply) send(i);
                receive(i);
                if (reply) send(i);
            }
            result = 0;
        } catch (const char* error) { fprintf(stderr, "FAIL %s\n", error); }
        if (filtering && PassThruStopMsgFilter(ch, filter)) result = 1;
        if (connected && PassThruDisconnect(ch)) result = 1;
        if (opened && PassThruClose(dev)) result = 1;
    } catch (const char* name) { fprintf(stderr, "Missing export: %s\n", name); }
    FreeLibrary(dll);
    printf("%s sent=%lu received=%lu\n", result ? "FAIL" : "PASS", sent, received);
    return result;
}
