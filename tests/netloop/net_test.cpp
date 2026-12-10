// Multiplay - net layer loopback test (console program, no game involved).
//
// One endpoint is the real net layer (src/net.cpp) running as a client; the other endpoint
// is a raw Winsock UDP socket in this same process playing the host by hand. That checks
// the wire protocol (src/netproto.h) and the net layer against an independent peer:
//   HELLO -> WELCOME handshake, session id adoption,
//   SNAPSHOT both ways with increasing sequence numbers,
//   EVENT -> ACK (and no retransmit after the ACK),
//   the protocol v3 fields (weather hash, combat flags, Damage EVENT),
//   the riding flag + seat (0.2.0, still wire v3),
//   the protocol v4 fields (0.4.0: vehicle damage state in the SNAPSHOT,
//   VehicleExploded EVENT, and the TRAFFIC list: multiple vehicles, slots
//   added and removed between lists),
//   PING -> PONG echo,
//   reconnect (0.2.1): R1 - explicit disconnect and rejoin with restarted sequence
//   counters (no retransmit of the old session's queued EVENT may leak, the new
//   session's seq-1 SNAPSHOT must be accepted); R2 - the peer vanishes without a
//   BYE (the timeout case at wire level) and rejoins from a new port while the
//   host still holds the old session: the host must replace the session (new id,
//   clean baselines, old-session packets dropped, seq-1 SNAPSHOT accepted) and a
//   retransmitted EVENT must be ACKed but delivered only once.
//   Loopback Bot (0.5.0): the real bot endpoint (src/bot.cpp) on loopback -
//   the net layer joins it as an ordinary client; Mirror must answer HELLO
//   with its WELCOME and stream the fed snapshot back shifted +3 m to the
//   right of its heading, a Damage EVENT must show up in the bot's log with
//   its amount, and Patrol must anchor on the fed snapshot and set off
//   walking ahead of it.
// Exit code 0 = all checks passed, 1 = a check failed (printed to stdout).
//
// Build (from the repository root, in a VS x64 developer prompt):
//   cl /nologo /std:c++17 /EHsc /MT /I src tests\netloop\net_test.cpp src\net.cpp src\bot.cpp ws2_32.lib /Fe:build\net_test.exe
// Run: build\net_test.exe
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

#include "bot.h"
#include "net.h"
#include "netproto.h"

#pragma comment(lib, "ws2_32.lib")

namespace {

int g_failures = 0;
void check(bool ok, const char* what) {
    std::printf("%s %s\n", ok ? "PASS" : "FAIL", what);
    if (!ok) ++g_failures;
}

constexpr uint16_t kHostPort = 27499;  // test-only port on loopback
constexpr uint32_t kSession = 0x1234ABCDu;

// The hand-rolled host endpoint.
struct RawHost {
    SOCKET s = INVALID_SOCKET;
    sockaddr_in client{};
    bool haveClient = false;

    bool open() {
        s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) return false;
        sockaddr_in local{};
        local.sin_family = AF_INET;
        local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        local.sin_port = htons(kHostPort);
        return bind(s, reinterpret_cast<sockaddr*>(&local), int(sizeof local)) != SOCKET_ERROR;
    }
    // Receive one datagram within ms; returns its length or -1.
    int recv(uint8_t* buf, int cap, int ms, sockaddr_in* from) {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(s, &rf);
        timeval tv{};
        tv.tv_sec = ms / 1000;
        tv.tv_usec = (ms % 1000) * 1000;
        if (select(0, &rf, nullptr, nullptr, &tv) <= 0) return -1;
        int fl = int(sizeof *from);
        return recvfrom(s, reinterpret_cast<char*>(buf), cap, 0, reinterpret_cast<sockaddr*>(from), &fl);
    }
    void send(const void* data, size_t len) {
        sendto(s, static_cast<const char*>(data), int(len), 0,
               reinterpret_cast<const sockaddr*>(&client), int(sizeof client));
    }
    ~RawHost() { if (s != INVALID_SOCKET) closesocket(s); }
};

// A hand-rolled client endpoint (for the phase where the net layer plays the host).
// Each instance binds its own ephemeral port on first send, so two instances are
// two different "addresses" - exactly what a restarted client looks like.
struct RawClient {
    SOCKET s = INVALID_SOCKET;
    sockaddr_in hostAddr{};
    uint16_t ownPort = 0;

    bool open(uint16_t hostPort) {
        s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (s == INVALID_SOCKET) return false;
        hostAddr.sin_family = AF_INET;
        hostAddr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        hostAddr.sin_port = htons(hostPort);
        return true;
    }
    void send(const void* data, size_t len) {
        sendto(s, static_cast<const char*>(data), int(len), 0,
               reinterpret_cast<const sockaddr*>(&hostAddr), int(sizeof hostAddr));
        if (!ownPort) {
            sockaddr_in me{};
            int l = int(sizeof me);
            if (getsockname(s, reinterpret_cast<sockaddr*>(&me), &l) == 0)
                ownPort = ntohs(me.sin_port);
        }
    }
    int recv(uint8_t* buf, int cap, int ms) {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(s, &rf);
        timeval tv{};
        tv.tv_sec = ms / 1000;
        tv.tv_usec = (ms % 1000) * 1000;
        if (select(0, &rf, nullptr, nullptr, &tv) <= 0) return -1;
        sockaddr_in from{};
        int fl = int(sizeof from);
        return recvfrom(s, reinterpret_cast<char*>(buf), cap, 0, reinterpret_cast<sockaddr*>(&from), &fl);
    }
    void sendHello(uint32_t seq, const char* name, uint64_t modelKey) {
        netproto::Hello hello{};
        netproto::initHeader(hello.h, netproto::Type::Hello, seq, 0);
        netproto::setName(hello.name, name);
        hello.pedModelKey = modelKey;
        send(&hello, sizeof hello);
    }
    void sendSnapshot(uint32_t seq, uint32_t session, float x, float y, float z) {
        netproto::Snapshot snap{};
        netproto::initHeader(snap.h, netproto::Type::Snapshot, seq, session);
        snap.pedModelKey = 4242;
        snap.pos[0] = x; snap.pos[1] = y; snap.pos[2] = z;
        send(&snap, sizeof snap);
    }
    void sendEvent(uint32_t seq, uint32_t session, netproto::EventKind kind, uint64_t a) {
        netproto::Event ev{};
        netproto::initHeader(ev.h, netproto::Type::Event, seq, session);
        ev.kind = uint32_t(kind);
        ev.a = a;
        send(&ev, sizeof ev);
    }
    ~RawClient() { if (s != INVALID_SOCKET) closesocket(s); }
};

// Wait until the net layer's inbox yields a packet of the wanted type (or time out).
bool waitInbox(netproto::Type want, int timeoutMs, net::Inbox* out) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline) {
        net::Inbox in;
        if (net::pollInbox(&in)) {
            if (in.type == want) { *out = in; return true; }
            std::printf("  (ignored inbox packet type %u while waiting)\n", unsigned(in.type));
            continue;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

}  // namespace

int main() {
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { std::printf("FAIL WSAStartup\n"); return 1; }

    RawHost host;
    check(host.open(), "raw host socket binds loopback");

    std::string err;
    check(net::startClient("127.0.0.1", kHostPort, &err), "net layer starts as client");
    if (!err.empty()) std::printf("  err: %s\n", err.c_str());

    uint8_t buf[2048];
    sockaddr_in from{};

    // ---- HELLO -> WELCOME ---------------------------------------------------------------
    net::sendHello("NetTest", 0x1122334455667788ull);
    int n = host.recv(buf, sizeof buf, 3000, &from);
    check(n == int(sizeof(netproto::Hello)), "host receives a HELLO of the right size");
    netproto::Hello hello{};
    if (n >= int(sizeof hello)) std::memcpy(&hello, buf, sizeof hello);
    check(netproto::validHeader(&hello, sizeof hello) && hello.h.type == uint16_t(netproto::Type::Hello),
          "HELLO header magic/version/type");
    check(hello.h.seq == 1, "HELLO seq starts at 1");
    char nm[64];
    netproto::getName(hello.name, nm, sizeof nm);
    check(std::string(nm) == "NetTest", "HELLO carries the player name");
    check(hello.pedModelKey == 0x1122334455667788ull, "HELLO carries the 64-bit ped model key");
    host.client = from;
    host.haveClient = true;

    netproto::Welcome welcome{};
    netproto::initHeader(welcome.h, netproto::Type::Welcome, 1, kSession);
    netproto::setName(welcome.name, "RawHost");
    welcome.pedModelKey = 0x99AABBCCDDEEFF00ull;
    host.send(&welcome, sizeof welcome);
    net::Inbox in{};
    check(waitInbox(netproto::Type::Welcome, 3000, &in), "client receives WELCOME");
    check(in.sessionId == kSession && net::sessionId() == kSession, "client adopts the session id");
    netproto::getName(in.welcome.name, nm, sizeof nm);
    check(std::string(nm) == "RawHost" && in.welcome.pedModelKey == 0x99AABBCCDDEEFF00ull,
          "WELCOME carries host name + model key");

    // ---- SNAPSHOT client -> host, sequence check -----------------------------------------
    uint32_t lastSeq = 0;
    bool seqOk = true;
    for (int i = 0; i < 3; ++i) {
        netproto::Snapshot s{};
        s.pedModelKey = 42;
        s.pos[0] = 100.f + i;
        s.pos[1] = 200.f;
        s.pos[2] = 10.f;
        s.flags = netproto::kFlagInVehicle | netproto::kFlagClockValid | netproto::kFlagWeatherValid;
        s.vehModelKey = 777;
        s.clockSecOfDay = 45296;  // 12:34:56 - protocol v2 clock field must round-trip
        s.weatherHash = 0xDEADBEEFu;  // protocol v3 weather field must round-trip
        s.combatFlags = netproto::kCombatMelee | netproto::kCombatShooting;  // protocol v3
        // Protocol v4 vehicle damage state: two burst tyres, two broken windows,
        // a nearly-dead engine (negative health included - the game range goes
        // below zero when a vehicle burns).
        s.vehTyreMask = 0xA5;
        s.vehWindowMask = 0x3C;
        s.vehEngineHealth = -1234;
        s.vehStateFlags = netproto::kVehStateValid;
        net::sendSnapshot(s);
        n = host.recv(buf, sizeof buf, 3000, &from);
        if (n != int(sizeof(netproto::Snapshot))) { seqOk = false; break; }
        netproto::Snapshot got{};
        std::memcpy(&got, buf, sizeof got);
        if (got.h.type != uint16_t(netproto::Type::Snapshot) || got.h.seq <= lastSeq) seqOk = false;
        if (got.pos[0] != 100.f + i || got.vehModelKey != 777) seqOk = false;
        if (got.clockSecOfDay != 45296 || !(got.flags & netproto::kFlagClockValid)) seqOk = false;
        if (got.weatherHash != 0xDEADBEEFu || !(got.flags & netproto::kFlagWeatherValid)) seqOk = false;
        if (got.combatFlags != (netproto::kCombatMelee | netproto::kCombatShooting)) seqOk = false;
        if (got.vehTyreMask != 0xA5 || got.vehWindowMask != 0x3C || got.vehEngineHealth != -1234 ||
            !(got.vehStateFlags & netproto::kVehStateValid))
            seqOk = false;
        lastSeq = got.h.seq;
    }
    check(seqOk, "SNAPSHOTs arrive with strictly increasing seq and intact payload (incl. v4 vehicle damage state)");

    // ---- SNAPSHOT host -> client -----------------------------------------------------------
    {
        netproto::Snapshot s{};
        netproto::initHeader(s.h, netproto::Type::Snapshot, 7, kSession);
        s.pedModelKey = 4242;
        s.pos[0] = -5.f; s.pos[1] = 6.f; s.pos[2] = 7.f;
        s.flags = netproto::kFlagClockValid | netproto::kFlagWeatherValid | netproto::kFlagInVehicle;
        s.clockSecOfDay = 86399;  // 23:59:59 - edge of the seconds-of-day range
        s.weatherHash = 0x12345678u;
        s.combatFlags = netproto::kCombatMelee;
        s.vehTyreMask = 0x11;    // protocol v4 vehicle damage state, host -> client
        s.vehWindowMask = 0x82;
        s.vehEngineHealth = 250;
        s.vehStateFlags = netproto::kVehStateValid;
        host.send(&s, sizeof s);
        bool ok = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
        while (std::chrono::steady_clock::now() < deadline && !ok) {
            netproto::Snapshot got{};
            uint32_t gotSeq = 0;
            if (net::latestSnapshot(&got, &gotSeq) && gotSeq == 7 && got.pedModelKey == 4242) ok = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(ok, "client stores the host SNAPSHOT in the double buffer");
        netproto::Snapshot clk{};
        uint32_t clkSeq = 0;
        check(net::latestSnapshot(&clk, &clkSeq) && clk.clockSecOfDay == 86399 &&
                  (clk.flags & netproto::kFlagClockValid),
              "SNAPSHOT clock field (seconds of day) survives the round trip");
        check(clk.weatherHash == 0x12345678u && (clk.flags & netproto::kFlagWeatherValid) &&
                  clk.combatFlags == netproto::kCombatMelee,
              "SNAPSHOT weather hash + combat flags (protocol v3) survive the round trip");
        check(clk.vehTyreMask == 0x11 && clk.vehWindowMask == 0x82 && clk.vehEngineHealth == 250 &&
                  (clk.vehStateFlags & netproto::kVehStateValid),
              "SNAPSHOT vehicle damage state (protocol v4) survives the round trip");
        // A stale (older seq) snapshot must not overwrite it.
        netproto::Snapshot stale{};
        netproto::initHeader(stale.h, netproto::Type::Snapshot, 3, kSession);
        stale.pedModelKey = 1;
        host.send(&stale, sizeof stale);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        netproto::Snapshot got{};
        uint32_t gotSeq = 0;
        check(net::latestSnapshot(&got, &gotSeq) && gotSeq == 7, "stale SNAPSHOT seq is dropped");
    }

    // ---- SNAPSHOT riding flag (0.2.0: flag bit 7 + seat, wire-compatible v3) ----------------
    {
        // Client -> host: a passenger ride in the peer's vehicle must round-trip
        // with its seat, so the driver side can seat the reproduced ped.
        netproto::Snapshot s{};
        s.pedModelKey = 42;
        s.flags = netproto::kFlagInVehicle | netproto::kFlagRidingRemote;
        s.seat = 2;
        s.vehModelKey = 777;
        net::sendSnapshot(s);
        n = host.recv(buf, sizeof buf, 3000, &from);
        bool ok = false;
        if (n == int(sizeof(netproto::Snapshot))) {
            netproto::Snapshot got{};
            std::memcpy(&got, buf, sizeof got);
            ok = (got.flags & netproto::kFlagRidingRemote) && (got.flags & netproto::kFlagInVehicle) &&
                 got.seat == 2 && got.vehModelKey == 777;
        }
        check(ok, "SNAPSHOT riding flag + seat (client -> host) survive the round trip");

        // Host -> client: the same fields must land in the double buffer.
        netproto::Snapshot rs{};
        netproto::initHeader(rs.h, netproto::Type::Snapshot, 9, kSession);
        rs.pedModelKey = 4242;
        rs.flags = netproto::kFlagInVehicle | netproto::kFlagRidingRemote;
        rs.seat = 0;
        host.send(&rs, sizeof rs);
        bool ok2 = false;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
        while (std::chrono::steady_clock::now() < deadline && !ok2) {
            netproto::Snapshot got{};
            uint32_t gotSeq = 0;
            if (net::latestSnapshot(&got, &gotSeq) && gotSeq == 9 &&
                (got.flags & netproto::kFlagRidingRemote) && got.seat == 0)
                ok2 = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(ok2, "SNAPSHOT riding flag + seat (host -> client) survive the round trip");
    }

    // ---- EVENT client -> host + ACK stops retransmits --------------------------------------
    net::sendEvent(netproto::EventKind::EnterVehicle, 777, -1);
    n = host.recv(buf, sizeof buf, 3000, &from);
    check(n == int(sizeof(netproto::Event)), "host receives the EVENT");
    netproto::Event ev{};
    if (n >= int(sizeof ev)) std::memcpy(&ev, buf, sizeof ev);
    check(ev.kind == uint32_t(netproto::EventKind::EnterVehicle) && ev.a == 777 && ev.b == -1,
          "EVENT payload intact");
    {
        netproto::Ack ack;
        netproto::initHeader(ack.h, netproto::Type::Ack, ev.h.seq, kSession);
        host.send(&ack, sizeof ack);
        // The retry spacing is 300 ms; after an ACK, nothing more may arrive within 900 ms.
        n = host.recv(buf, sizeof buf, 900, &from);
        check(n == -1, "no EVENT retransmit after ACK");
    }

    // ---- EVENT host -> client: net layer must ACK and deliver -------------------------------
    {
        netproto::Event ev2{};
        netproto::initHeader(ev2.h, netproto::Type::Event, 55, kSession);
        ev2.kind = uint32_t(netproto::EventKind::Respawned);
        host.send(&ev2, sizeof ev2);
        check(waitInbox(netproto::Type::Event, 3000, &in) && in.event.kind == uint32_t(netproto::EventKind::Respawned),
              "client delivers the host EVENT to the inbox");
        n = host.recv(buf, sizeof buf, 3000, &from);
        bool ackOk = false;
        if (n == int(sizeof(netproto::Ack))) {
            netproto::Ack ack{};
            std::memcpy(&ack, buf, sizeof ack);
            ackOk = ack.h.seq == 55;
        }
        check(ackOk, "client ACKs the host EVENT with its seq");
    }

    // ---- EVENT host -> client: Damage (protocol v3, PvP) ------------------------------------
    {
        netproto::Event dmg{};
        netproto::initHeader(dmg.h, netproto::Type::Event, 56, kSession);
        dmg.kind = uint32_t(netproto::EventKind::Damage);
        dmg.a = 37;  // HP damage dealt
        host.send(&dmg, sizeof dmg);
        check(waitInbox(netproto::Type::Event, 3000, &in) &&
                  in.event.kind == uint32_t(netproto::EventKind::Damage) && in.event.a == 37,
              "client delivers the host Damage EVENT with its amount");
        n = host.recv(buf, sizeof buf, 3000, &from);
        bool ackOk = false;
        if (n == int(sizeof(netproto::Ack))) {
            netproto::Ack ack{};
            std::memcpy(&ack, buf, sizeof ack);
            ackOk = ack.h.seq == 56;
        }
        check(ackOk, "client ACKs the Damage EVENT with its seq");
    }

    // ---- EVENT host -> client: VehicleExploded (protocol v4, vehicle explosion sync) --------
    {
        netproto::Event ex{};
        netproto::initHeader(ex.h, netproto::Type::Event, 57, kSession);
        ex.kind = uint32_t(netproto::EventKind::VehicleExploded);
        host.send(&ex, sizeof ex);
        check(waitInbox(netproto::Type::Event, 3000, &in) &&
                  in.event.kind == uint32_t(netproto::EventKind::VehicleExploded),
              "client delivers the host VehicleExploded EVENT");
        n = host.recv(buf, sizeof buf, 3000, &from);
        bool ackOk = false;
        if (n == int(sizeof(netproto::Ack))) {
            netproto::Ack ack{};
            std::memcpy(&ack, buf, sizeof ack);
            ackOk = ack.h.seq == 57;
        }
        check(ackOk, "client ACKs the VehicleExploded EVENT with its seq");
    }

    // ---- TRAFFIC client -> host (protocol v4, nearby traffic list) ----------------------------
    {
        netproto::Traffic t{};
        t.count = 3;
        t.vehicles[0].slot = 0;
        t.vehicles[0].modelKey = 0x1111222233334444ull;
        t.vehicles[0].pos[0] = 10.f; t.vehicles[0].pos[1] = 20.f; t.vehicles[0].pos[2] = 30.f;
        t.vehicles[0].vel[0] = 5.f;
        t.vehicles[0].heading = 1.5f;
        t.vehicles[0].engineHealth = 900;
        t.vehicles[0].tyreMask = 0x04;
        t.vehicles[1].slot = 1;
        t.vehicles[1].modelKey = 0x5555666677778888ull;
        t.vehicles[1].pos[0] = -40.f; t.vehicles[1].pos[1] = 3.f; t.vehicles[1].pos[2] = 12.f;
        t.vehicles[1].engineHealth = -200;
        t.vehicles[1].windowMask = 0x21;
        t.vehicles[2].slot = 7;
        t.vehicles[2].modelKey = 999;
        t.vehicles[2].pos[0] = 1.f; t.vehicles[2].pos[1] = 2.f; t.vehicles[2].pos[2] = 3.f;
        net::sendTraffic(t);
        n = host.recv(buf, sizeof buf, 3000, &from);
        bool ok = false;
        if (n == int(sizeof(netproto::Traffic))) {
            netproto::Traffic got{};
            std::memcpy(&got, buf, sizeof got);
            ok = got.h.type == uint16_t(netproto::Type::Traffic) && got.h.seq == 1 && got.count == 3 &&
                 got.vehicles[0].slot == 0 && got.vehicles[0].modelKey == 0x1111222233334444ull &&
                 got.vehicles[0].pos[1] == 20.f && got.vehicles[0].vel[0] == 5.f &&
                 got.vehicles[0].heading == 1.5f && got.vehicles[0].engineHealth == 900 &&
                 got.vehicles[0].tyreMask == 0x04 &&
                 got.vehicles[1].slot == 1 && got.vehicles[1].engineHealth == -200 &&
                 got.vehicles[1].windowMask == 0x21 &&
                 got.vehicles[2].slot == 7 && got.vehicles[2].modelKey == 999;
        }
        check(ok, "TRAFFIC list (3 vehicles, slots/models/state) survives client -> host");
    }

    // ---- TRAFFIC host -> client: latest-only buffer, slots added / removed -------------------
    {
        auto sendList = [&](uint32_t seq, int count, const int* slots) {
            netproto::Traffic t{};
            netproto::initHeader(t.h, netproto::Type::Traffic, seq, kSession);
            t.count = uint8_t(count);
            for (int i = 0; i < count; ++i) {
                t.vehicles[i].slot = uint8_t(slots[i]);
                t.vehicles[i].modelKey = 1000 + slots[i];
                t.vehicles[i].pos[0] = 50.f + slots[i];
                t.vehicles[i].pos[1] = 60.f;
                t.vehicles[i].pos[2] = 5.f;
                t.vehicles[i].engineHealth = 800;
            }
            host.send(&t, sizeof t);
        };
        const int slotsA[3] = {0, 1, 2};
        sendList(1, 3, slotsA);
        bool okA = false;
        const auto deadlineA = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
        while (std::chrono::steady_clock::now() < deadlineA && !okA) {
            netproto::Traffic got{};
            uint32_t gotSeq = 0;
            if (net::latestTraffic(&got, &gotSeq) && gotSeq == 1 && got.count == 3 &&
                got.vehicles[2].slot == 2 && got.vehicles[2].modelKey == 1002)
                okA = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(okA, "client stores the host TRAFFIC list (3 slots)");

        // The next list drops slot 1 and adds slot 5: the buffer must reflect
        // exactly the newest list (full-state semantics).
        const int slotsB[3] = {0, 2, 5};
        sendList(2, 3, slotsB);
        bool okB = false;
        const auto deadlineB = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
        while (std::chrono::steady_clock::now() < deadlineB && !okB) {
            netproto::Traffic got{};
            uint32_t gotSeq = 0;
            if (net::latestTraffic(&got, &gotSeq) && gotSeq == 2 && got.count == 3 &&
                got.vehicles[0].slot == 0 && got.vehicles[1].slot == 2 &&
                got.vehicles[2].slot == 5 && got.vehicles[2].modelKey == 1005)
                okB = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(okB, "newest TRAFFIC list replaces the old one (slot 1 removed, slot 5 added)");

        // A stale (older seq) list must not overwrite the newest one.
        sendList(1, 3, slotsA);
        std::this_thread::sleep_for(std::chrono::milliseconds(150));
        netproto::Traffic got{};
        uint32_t gotSeq = 0;
        check(net::latestTraffic(&got, &gotSeq) && gotSeq == 2, "stale TRAFFIC seq is dropped");
    }

    // ---- PING -> PONG -----------------------------------------------------------------------
    net::sendPing(123456);
    n = host.recv(buf, sizeof buf, 3000, &from);
    check(n == int(sizeof(netproto::PingPong)), "host receives PING");
    netproto::PingPong pp{};
    if (n >= int(sizeof pp)) std::memcpy(&pp, buf, sizeof pp);
    check(pp.tickMs == 123456, "PING carries the tick value");
    pp.h.type = uint16_t(netproto::Type::Pong);
    host.send(&pp, sizeof pp);
    check(waitInbox(netproto::Type::Pong, 3000, &in) && in.pingTickMs == 123456, "client receives the PONG echo");

    // ---- BYE -----------------------------------------------------------------------------------
    net::sendBye();
    bool byeOk = false;
    for (int i = 0; i < 2 && !byeOk; ++i) {
        n = host.recv(buf, sizeof buf, 3000, &from);
        if (n >= int(sizeof(netproto::Header))) {
            netproto::Header h{};
            std::memcpy(&h, buf, sizeof h);
            if (h.type == uint16_t(netproto::Type::Bye)) byeOk = true;
        }
    }
    check(byeOk, "host receives BYE");

    // ---- Reconnect R1: explicit disconnect, then join again (0.2.1) -------------------------
    // Regression test for the reconnect bug: after a disconnect, the peer's sequence
    // counters restart at 1. Nothing of the old session - an un-ACKed EVENT still in
    // the retransmit queue, the old session id, the old seq baselines - may leak
    // into the new session, and the new session's snapshots must be accepted even
    // though their seq is far below the old session's last one.
    {
        // Queue an EVENT and never ACK it: it sits in the retransmit queue when we
        // disconnect. Its first send is expected; no retransmit may follow into
        // the next session.
        while (host.recv(buf, sizeof buf, 50, &from) > 0) {}  // drain leftovers (2nd BYE copy)
        net::sendEvent(netproto::EventKind::ModelChanged, 111, 0);
        n = host.recv(buf, sizeof buf, 3000, &from);
        bool firstTry = false;
        if (n == int(sizeof(netproto::Event))) {
            netproto::Event evq{};
            std::memcpy(&evq, buf, sizeof evq);
            firstTry = evq.kind == uint32_t(netproto::EventKind::ModelChanged);
        }
        check(firstTry, "un-ACKed EVENT is in flight before the disconnect");

        net::stop();
        check(net::startClient("127.0.0.1", kHostPort, &err), "net layer restarts as client (reconnect)");
        net::sendHello("NetTest2", 0x1122334455667788ull);
        n = host.recv(buf, sizeof buf, 3000, &from);
        bool helloOk = false;
        if (n == int(sizeof(netproto::Hello))) {
            netproto::Hello h2{};
            std::memcpy(&h2, buf, sizeof h2);
            helloOk = h2.h.seq == 1;  // tx counters restarted with the new session
        }
        check(helloOk, "reconnect HELLO restarts the seq at 1 (and no stale EVENT came first)");
        host.client = from;  // the restarted client has a new ephemeral port
        // Give the old EVENT's retry timer (300 ms) room to fire twice: nothing may come.
        n = host.recv(buf, sizeof buf, 800, &from);
        check(n == -1, "no retransmit of the old session's EVENT leaks into the new session");

        constexpr uint32_t kSession2 = 0x5678FEDCu;
        netproto::Welcome welcome2{};
        netproto::initHeader(welcome2.h, netproto::Type::Welcome, 1, kSession2);
        netproto::setName(welcome2.name, "RawHost");
        welcome2.pedModelKey = 0x99AABBCCDDEEFF00ull;
        host.send(&welcome2, sizeof welcome2);
        check(waitInbox(netproto::Type::Welcome, 3000, &in) && in.sessionId == kSession2 &&
                  net::sessionId() == kSession2,
              "reconnected client adopts the new session id");

        // The new session's first SNAPSHOT has seq 1 - far below the old session's
        // last received seq (9). It must be stored, not dropped as stale.
        netproto::Snapshot sB{};
        netproto::initHeader(sB.h, netproto::Type::Snapshot, 1, kSession2);
        sB.pedModelKey = 4242;
        sB.pos[0] = 555.f; sB.pos[1] = 666.f; sB.pos[2] = 20.f;
        host.send(&sB, sizeof sB);
        bool okB = false;
        const auto deadlineB = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
        while (std::chrono::steady_clock::now() < deadlineB && !okB) {
            netproto::Snapshot got{};
            uint32_t gotSeq = 0;
            if (net::latestSnapshot(&got, &gotSeq) && gotSeq == 1 && got.pos[0] == 555.f &&
                got.pos[1] == 666.f)
                okB = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(okB, "reconnected SNAPSHOT (seq restarted at 1, new position) is accepted, not dropped as stale");

        // A fresh EVENT of the new session restarts its seq at 1 as well.
        net::sendEvent(netproto::EventKind::Respawned, 0, 0);
        n = host.recv(buf, sizeof buf, 3000, &from);
        bool evOk = false;
        if (n == int(sizeof(netproto::Event))) {
            netproto::Event ev2{};
            std::memcpy(&ev2, buf, sizeof ev2);
            evOk = ev2.h.seq == 1 && ev2.kind == uint32_t(netproto::EventKind::Respawned);
            netproto::Ack ack;
            netproto::initHeader(ack.h, netproto::Type::Ack, ev2.h.seq, kSession2);
            host.send(&ack, sizeof ack);
        }
        check(evOk, "reconnected EVENT restarts the event seq at 1");
    }

    // ---- Reconnect R2: host side, peer vanishes (timeout equivalent) and rejoins -----------
    // The net layer now plays the host. Client A connects and pushes its snapshot
    // seq up to 500, then disappears WITHOUT a BYE - at the wire level that is
    // what a timeout disconnect looks like. Client B (a restarted A: new ephemeral
    // port) then says HELLO while the host still holds session 1. The host must
    // replace the session on the spot: new session id, clean baselines - and B's
    // snapshots (seq from 1) must flow, where the old code dropped every one of
    // them against session 1's seq baseline (and its session filter).
    {
        constexpr uint16_t kHostPort2 = 27500;
        net::stop();
        check(net::startHost(kHostPort2, &err), "net layer restarts as host (reconnect R2)");
        RawClient a, b;
        check(a.open(kHostPort2) && b.open(kHostPort2), "raw clients open");

        a.sendHello(1, "ClientA", 4242);
        check(waitInbox(netproto::Type::Hello, 3000, &in), "host receives A's HELLO");
        const uint32_t s1 = net::sessionId();
        check(s1 != 0, "host issues a session id for A");
        net::sendWelcome("HostSide", 777);
        n = a.recv(buf, sizeof buf, 3000);
        bool wOk = false;
        if (n == int(sizeof(netproto::Welcome))) {
            netproto::Welcome w{};
            std::memcpy(&w, buf, sizeof w);
            wOk = w.h.sessionId == s1;
        }
        check(wOk, "A receives WELCOME with session 1");

        a.sendSnapshot(500, s1, 10.f, 20.f, 30.f);
        bool snapA = false;
        const auto deadlineA = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
        while (std::chrono::steady_clock::now() < deadlineA && !snapA) {
            netproto::Snapshot got{};
            uint32_t gotSeq = 0;
            if (net::latestSnapshot(&got, &gotSeq) && gotSeq == 500 && got.pos[0] == 10.f) snapA = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(snapA, "A's SNAPSHOT (seq 500) is stored");
        a.sendEvent(41, s1, netproto::EventKind::Damage, 5);
        check(waitInbox(netproto::Type::Event, 3000, &in) &&
                  in.event.kind == uint32_t(netproto::EventKind::Damage) && in.event.a == 5,
              "A's EVENT is delivered");

        // A vanishes (no BYE - the timeout case). B reconnects from a new port.
        b.sendHello(1, "ClientB", 4242);
        check(waitInbox(netproto::Type::Hello, 3000, &in) && in.fromNewPeer,
              "host sees B's HELLO as a new peer (reconnect)");
        const uint32_t s2 = net::sessionId();
        check(s2 != 0 && s2 != s1, "host replaces the session id on reconnect");
        netproto::Snapshot tmp{};
        uint32_t tmpSeq = 0;
        check(!net::latestSnapshot(&tmp, &tmpSeq),
              "old session's buffered SNAPSHOT is cleared on reconnect");
        net::sendWelcome("HostSide", 777);
        n = b.recv(buf, sizeof buf, 3000);
        bool w2Ok = false;
        if (n == int(sizeof(netproto::Welcome))) {
            netproto::Welcome w{};
            std::memcpy(&w, buf, sizeof w);
            w2Ok = w.h.sessionId == s2;
        }
        check(w2Ok, "B receives WELCOME with the new session id");

        // Packets of the dead session are refused now.
        a.sendSnapshot(501, s1, 11.f, 20.f, 30.f);
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
        check(!net::latestSnapshot(&tmp, &tmpSeq), "old-session SNAPSHOT after reconnect is dropped");

        // B's stream restarts at seq 1, far below A's 500: it must be accepted.
        b.sendSnapshot(1, s2, 555.f, 666.f, 20.f);
        bool snapB = false;
        const auto deadlineB2 = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
        while (std::chrono::steady_clock::now() < deadlineB2 && !snapB) {
            netproto::Snapshot got{};
            uint32_t gotSeq = 0;
            if (net::latestSnapshot(&got, &gotSeq) && gotSeq == 1 && got.pos[0] == 555.f &&
                got.pos[1] == 666.f)
                snapB = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(snapB, "B's SNAPSHOT (seq restarted at 1, new position) is accepted after reconnect");

        // B's first EVENT (seq 1 of the new session) is delivered - the de-dup
        // baseline was reset, so seq 1 is not mistaken for an old retransmit -
        // and a retransmit of that same EVENT is ACKed but not delivered twice.
        b.sendEvent(1, s2, netproto::EventKind::Damage, 9);
        check(waitInbox(netproto::Type::Event, 3000, &in) &&
                  in.event.kind == uint32_t(netproto::EventKind::Damage) && in.event.a == 9,
              "B's EVENT (new session, seq 1) is delivered");
        n = b.recv(buf, sizeof buf, 3000);  // drain the ACK of the first send
        bool ack1 = n == int(sizeof(netproto::Ack));
        b.sendEvent(1, s2, netproto::EventKind::Damage, 9);  // the retransmit
        n = b.recv(buf, sizeof buf, 3000);
        bool ack2 = n == int(sizeof(netproto::Ack));
        check(ack1 && ack2, "both the EVENT and its retransmit are ACKed");
        bool dupDelivered = false;
        const auto deadlineDup = std::chrono::steady_clock::now() + std::chrono::milliseconds(400);
        while (std::chrono::steady_clock::now() < deadlineDup) {
            net::Inbox extra;
            if (net::pollInbox(&extra) && extra.type == netproto::Type::Event) dupDelivered = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(!dupDelivered, "retransmitted EVENT is not delivered twice");
    }

    // ---- Loopback Bot (0.5.0): Mirror ------------------------------------------------
    // The bot (src/bot.cpp) is a real UDP endpoint on loopback speaking
    // protocol v4; the net layer joins it as an ordinary client. Mirror must
    // answer HELLO with a WELCOME naming itself and issuing a session, then
    // stream the fed snapshot back shifted +3 m to the right of its heading
    // (heading 0 faces +Y, so the right-hand side is +X) - the position and
    // the vehicle block alike. A Damage EVENT must be logged by the bot with
    // its amount (that log line is the test's proof the damage crossed over).
    {
        constexpr uint16_t kBotPort = 27498;
        net::stop();
        check(bot::start(bot::Mode::Mirror, kBotPort, &err), "loopback bot starts (Mirror)");
        check(net::startClient("127.0.0.1", kBotPort, &err), "net layer joins the bot");
        net::sendHello("BotTester", 0x1122334455667788ull);
        check(waitInbox(netproto::Type::Welcome, 3000, &in), "bot answers HELLO with WELCOME");
        netproto::getName(in.welcome.name, nm, sizeof nm);
        check(std::string(nm) == "Mirror Bot" && in.sessionId != 0 &&
                  in.welcome.pedModelKey == 0x1122334455667788ull,
              "bot WELCOME: name, issued session, echoed model key");

        netproto::Snapshot feed{};
        feed.pedModelKey = 0x1122334455667788ull;
        feed.pos[0] = 100.f; feed.pos[1] = 200.f; feed.pos[2] = 10.f;
        feed.heading = 0.f;  // facing +Y: the right-hand side is +X
        net::sendSnapshot(feed);
        bool mirrorOk = false;
        const auto deadlineM = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
        while (std::chrono::steady_clock::now() < deadlineM && !mirrorOk) {
            netproto::Snapshot got{};
            uint32_t gotSeq = 0;
            if (net::latestSnapshot(&got, &gotSeq) && gotSeq >= 1 &&
                got.pedModelKey == 0x1122334455667788ull &&
                std::fabs(got.pos[0] - 103.f) < 0.01f && std::fabs(got.pos[1] - 200.f) < 0.01f &&
                std::fabs(got.pos[2] - 10.f) < 0.01f)
                mirrorOk = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(mirrorOk, "Mirror bot streams the fed snapshot back at +3 m to the right");

        feed.flags = netproto::kFlagInVehicle;
        feed.vehModelKey = 777;
        feed.vehPos[0] = 100.f; feed.vehPos[1] = 200.f; feed.vehPos[2] = 10.f;
        net::sendSnapshot(feed);
        bool mirrorVehOk = false;
        const auto deadlineV = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
        while (std::chrono::steady_clock::now() < deadlineV && !mirrorVehOk) {
            netproto::Snapshot got{};
            uint32_t gotSeq = 0;
            if (net::latestSnapshot(&got, &gotSeq) && got.vehModelKey == 777 &&
                std::fabs(got.vehPos[0] - 103.f) < 0.01f && std::fabs(got.vehPos[1] - 200.f) < 0.01f &&
                std::fabs(got.pos[0] - 103.f) < 0.01f)
                mirrorVehOk = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(mirrorVehOk, "Mirror bot offsets the vehicle block by the same +3 m");

        net::sendEvent(netproto::EventKind::Damage, 37, 0);
        bool dmgLogged = false;
        const auto deadlineD = std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
        while (std::chrono::steady_clock::now() < deadlineD && !dmgLogged) {
            std::string line;
            while (bot::pollLog(&line))
                if (line.find("damage amount 37") != std::string::npos) dmgLogged = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(dmgLogged, "bot logs the Damage EVENT with its amount");
        net::stop();
        bot::stop();
        check(!bot::running(), "loopback bot stops");
    }

    // ---- Loopback Bot (0.5.0): Patrol ---------------------------------------------------
    // Anchored on the first fed snapshot (origin, heading 0 = facing +Y), the
    // patrol dummy must set off walking towards +Y at the walk speed, with
    // the fed model key.
    {
        constexpr uint16_t kBotPort2 = 27497;
        check(bot::start(bot::Mode::Patrol, kBotPort2, &err), "loopback bot starts (Patrol)");
        check(net::startClient("127.0.0.1", kBotPort2, &err), "net layer joins the patrol bot");
        net::sendHello("BotTester", 4242);
        check(waitInbox(netproto::Type::Welcome, 3000, &in), "patrol bot answers HELLO with WELCOME");
        netproto::getName(in.welcome.name, nm, sizeof nm);
        check(std::string(nm) == "Patrol Bot", "patrol bot WELCOME name");

        netproto::Snapshot feed{};
        feed.pedModelKey = 4242;
        feed.pos[0] = 0.f; feed.pos[1] = 0.f; feed.pos[2] = 10.f;
        feed.heading = 0.f;
        net::sendSnapshot(feed);
        bool walkOk = false;
        const auto deadlineP = std::chrono::steady_clock::now() + std::chrono::milliseconds(4000);
        while (std::chrono::steady_clock::now() < deadlineP && !walkOk) {
            netproto::Snapshot got{};
            uint32_t gotSeq = 0;
            if (net::latestSnapshot(&got, &gotSeq) && got.pedModelKey == 4242 &&
                got.moveState == netproto::kMoveWalk && got.pos[1] > 0.4f &&
                std::fabs(got.pos[0]) < 0.01f)
                walkOk = true;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(walkOk, "Patrol bot walks ahead from the anchor (walk state, +Y)");
        net::stop();
        bot::stop();
    }

    net::stop();
    check(net::packetsSent() > 0 && net::packetsReceived() > 0, "packet counters moved");

    std::printf(g_failures == 0 ? "NET TEST: ALL PASS\n" : "NET TEST: %d FAILURE(S)\n", g_failures);
    WSACleanup();
    return g_failures == 0 ? 0 : 1;
}
