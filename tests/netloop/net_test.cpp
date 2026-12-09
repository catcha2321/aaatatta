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
//   PING -> PONG echo.
// Exit code 0 = all checks passed, 1 = a check failed (printed to stdout).
//
// Build (from the repository root, in a VS x64 developer prompt):
//   cl /nologo /std:c++17 /EHsc /MT /I src tests\netloop\net_test.cpp src\net.cpp ws2_32.lib /Fe:build\net_test.exe
// Run: build\net_test.exe
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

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
        lastSeq = got.h.seq;
    }
    check(seqOk, "SNAPSHOTs arrive with strictly increasing seq and intact payload");

    // ---- SNAPSHOT host -> client -----------------------------------------------------------
    {
        netproto::Snapshot s{};
        netproto::initHeader(s.h, netproto::Type::Snapshot, 7, kSession);
        s.pedModelKey = 4242;
        s.pos[0] = -5.f; s.pos[1] = 6.f; s.pos[2] = 7.f;
        s.flags = netproto::kFlagClockValid | netproto::kFlagWeatherValid;
        s.clockSecOfDay = 86399;  // 23:59:59 - edge of the seconds-of-day range
        s.weatherHash = 0x12345678u;
        s.combatFlags = netproto::kCombatMelee;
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

    net::stop();
    check(net::packetsSent() > 0 && net::packetsReceived() > 0, "packet counters moved");

    std::printf(g_failures == 0 ? "NET TEST: ALL PASS\n" : "NET TEST: %d FAILURE(S)\n", g_failures);
    WSACleanup();
    return g_failures == 0 ? 0 : 1;
}
