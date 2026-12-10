// Multiplay - loopback test bot implementation. See bot.h for the design.
// Winsock2 only; no game headers beyond the shared protocol definition and
// the bot's own header (the same discipline as net.cpp).
#include "bot.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

namespace bot {
namespace {

constexpr double kSnapshotHz = 20.0;      // outgoing snapshot rate, same as the real peer path
constexpr int kRecvTimeoutMs = 20;        // bot thread poll cadence (same as net.cpp)
constexpr size_t kLogMax = 128;           // bounded log queue: a flood drops the oldest line
constexpr float kMirrorOffsetM = 3.0f;    // Mirror: lateral (right-hand) offset of the returned snapshot
constexpr float kPatrolLengthM = 10.0f;   // Patrol: A -> B distance (B is this far ahead of A)
constexpr float kPatrolWalkMps = 1.0f;    // Patrol: A -> B speed (the walk-task table's walk speed)
constexpr float kPatrolSprintMps = 3.0f;  // Patrol: B -> A speed (the walk-task table's sprint speed)
constexpr double kPatrolWaitSec = 2.0;    // Patrol: stand time at A before the next round

std::atomic<bool> g_run{false};
std::thread g_thread;
Mode g_mode = Mode::Mirror;
std::atomic<uint32_t> g_session{0};

// Peer address (the game client's endpoint). Written on the bot thread when a
// HELLO arrives; read on the bot thread only, the mutex is for tidiness with
// start()/stop(), which run while the thread is down or stopping.
std::mutex g_peerMutex;
sockaddr_in g_peer{};
bool g_havePeer = false;

// ---- log queue (bot thread writes, game thread drains via pollLog) ----
std::mutex g_logMutex;
std::deque<std::string> g_logs;

void botLog(const char* f, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, f);
    vsnprintf(buf, sizeof buf, f, ap);
    va_end(ap);
    std::lock_guard<std::mutex> lk(g_logMutex);
    if (g_logs.size() >= kLogMax) g_logs.pop_front();
    g_logs.emplace_back(buf);
}

const char* botName() { return g_mode == Mode::Mirror ? "Mirror Bot" : "Patrol Bot"; }

// ---- per-session state (bot thread owns all of it; reset on start and on a
// (re)connect, so a new session never inherits the old one's baselines - the
// 0.2.1 reconnect lesson, applied to the bot as well) ----
uint32_t g_seqSnap = 0;
uint32_t g_seqWelcome = 0;

// The newest SNAPSHOT received from the player, with its seq baseline.
bool g_inValid = false;
netproto::Snapshot g_in{};
uint32_t g_inSeq = 0;

// EVENT receive de-duplication, same discipline as net.cpp: a retransmitted
// EVENT is ACKed again but logged/delivered only once.
uint32_t g_eventRxSeq = 0;

// Patrol state machine (see bot.h). Anchored on the first SNAPSHOT of a
// session: A is that snapshot's position, B is kPatrolLengthM ahead of it
// along its heading.
struct Patrol {
    bool anchored = false;
    float ax = 0, ay = 0, az = 0;  // point A
    float bx = 0, by = 0;          // point B (same Z as A)
    float px = 0, py = 0;          // current position (Z is always az)
    float heading = 0;             // current facing (radians)
    int phase = 0;                 // 0 = walk A->B, 1 = sprint B->A, 2 = wait at A
    double waitLeft = 0;           // seconds left in phase 2
};
Patrol g_patrol;

void resetSessionState() {
    g_seqSnap = 0;
    g_seqWelcome = 0;
    g_inValid = false;
    g_inSeq = 0;
    g_eventRxSeq = 0;
    g_patrol = Patrol{};
}

// Issue a fresh session id (same mixing as net.cpp's: two ids issued in the
// same timer tick still differ).
uint32_t issueSessionId() {
    static std::atomic<uint32_t> counter{0};
    const uint32_t c = ++counter;
    const uint32_t id = uint32_t(GetTickCount()) ^ (c * 0x9E3779B9u) ^ 0x424F5431u;
    return id ? id : 1;
}

bool peerAddr(sockaddr_in* out) {
    std::lock_guard<std::mutex> lk(g_peerMutex);
    if (!g_havePeer) return false;
    *out = g_peer;
    return true;
}

void setPeer(const sockaddr_in& a) {
    std::lock_guard<std::mutex> lk(g_peerMutex);
    g_peer = a;
    g_havePeer = true;
}

void forgetPeer() {
    std::lock_guard<std::mutex> lk(g_peerMutex);
    g_havePeer = false;
}

void rawSend(SOCKET s, const void* data, size_t len, const sockaddr_in& to) {
    sendto(s, static_cast<const char*>(data), int(len), 0,
           reinterpret_cast<const sockaddr*>(&to), int(sizeof to));
}

// End the running session (the peer said BYE): forget the peer and every
// per-session baseline, so a later HELLO starts a genuinely fresh session.
// The endpoint itself keeps running until stop().
void endSession(const char* why) {
    botLog("bot: session ended (%s)", why);
    resetSessionState();
    g_session.store(0);
    forgetPeer();
}

void sendWelcome(SOCKET s, const sockaddr_in& to, uint64_t joinerModelKey) {
    netproto::Welcome pkt;
    netproto::initHeader(pkt.h, netproto::Type::Welcome, ++g_seqWelcome, g_session.load());
    netproto::setName(pkt.name, botName());
    // Echo the joiner's own model key (as a real host sends its own): the
    // client's seed spawn then uses the same model the snapshots will carry.
    pkt.pedModelKey = joinerModelKey;
    rawSend(s, &pkt, sizeof pkt, to);
}

// ---- outgoing snapshots -------------------------------------------------------

// Mirror: the player's newest snapshot, shifted +kMirrorOffsetM to the right
// of their heading. The game's heading convention (see online.cpp): heading
// is atan2(dx, dy), so the forward unit vector is (sin h, cos h) and the
// right-hand unit vector is (cos h, -sin h).
bool buildMirrorSnapshot(netproto::Snapshot* out) {
    if (!g_inValid) return false;
    *out = g_in;
    const float h = g_in.heading;
    const float rx = std::cos(h) * kMirrorOffsetM;
    const float ry = -std::sin(h) * kMirrorOffsetM;
    out->pos[0] += rx;
    out->pos[1] += ry;  // Z unchanged
    if (out->flags & netproto::kFlagInVehicle) {
        out->vehPos[0] += rx;
        out->vehPos[1] += ry;
    }
    return true;
}

// Patrol: advance the state machine by dt and describe where the dummy is.
// Speeds match the walk-task table online.cpp uses for a reproduced ped
// (walk 1.0 / run 2.0 / sprint 3.0 m/s), so the receiver's task speeds line
// up with what the bot claims to be doing.
bool buildPatrolSnapshot(double dt, netproto::Snapshot* out) {
    if (!g_inValid) return false;  // no snapshot yet: no model key, no anchor
    Patrol& p = g_patrol;
    if (!p.anchored) {
        p.ax = g_in.pos[0];
        p.ay = g_in.pos[1];
        p.az = g_in.pos[2];
        const float h = g_in.heading;
        p.bx = p.ax + std::sin(h) * kPatrolLengthM;
        p.by = p.ay + std::cos(h) * kPatrolLengthM;
        p.px = p.ax;
        p.py = p.ay;
        p.heading = h;
        p.phase = 0;
        p.waitLeft = 0;
        p.anchored = true;
        botLog("bot: patrol anchored at (%.1f, %.1f, %.1f), heading %.2f", p.ax, p.ay, p.az, h);
    }
    float vx = 0, vy = 0;
    uint8_t moveState = netproto::kMoveIdle;
    if (p.phase == 2) {
        p.waitLeft -= dt;
        if (p.waitLeft <= 0) p.phase = 0;
    } else {
        const float tx = p.phase == 0 ? p.bx : p.ax;
        const float ty = p.phase == 0 ? p.by : p.ay;
        const float speed = p.phase == 0 ? kPatrolWalkMps : kPatrolSprintMps;
        const float dx = tx - p.px, dy = ty - p.py;
        const float dist = std::sqrt(dx * dx + dy * dy);
        const float step = speed * float(dt);
        if (dist <= step || dist < 0.001f) {
            p.px = tx;
            p.py = ty;
            if (p.phase == 0) {
                p.phase = 1;
            } else {
                p.phase = 2;
                p.waitLeft = kPatrolWaitSec;
            }
        } else {
            const float ux = dx / dist, uy = dy / dist;
            p.px += ux * step;
            p.py += uy * step;
            vx = ux * speed;
            vy = uy * speed;
            p.heading = std::atan2(ux, uy);  // the game's heading convention
            moveState = p.phase == 0 ? netproto::kMoveWalk : netproto::kMoveSprint;
        }
    }
    netproto::Snapshot s{};
    s.pedModelKey = g_in.pedModelKey;  // the player's own model (a protagonist: the Hitbox Proxy test case)
    s.pos[0] = p.px;
    s.pos[1] = p.py;
    s.pos[2] = p.az;
    s.vel[0] = vx;
    s.vel[1] = vy;
    s.vel[2] = 0;
    s.rot[0] = 0;
    s.rot[1] = 0;
    s.rot[2] = p.heading;  // rotation order 2: Z is the yaw, in the same radians as heading here
    s.heading = p.heading;
    s.weaponHash = g_in.weaponHash;  // carry the same weapon the player carries
    s.moveState = moveState;
    *out = s;
    return true;
}

void sendSnapshot(SOCKET s, double dt) {
    sockaddr_in to;
    if (g_session.load() == 0 || !peerAddr(&to)) return;
    netproto::Snapshot pkt;
    const bool ok = g_mode == Mode::Mirror ? buildMirrorSnapshot(&pkt)
                                           : buildPatrolSnapshot(dt, &pkt);
    if (!ok) return;
    netproto::initHeader(pkt.h, netproto::Type::Snapshot, ++g_seqSnap, g_session.load());
    rawSend(s, &pkt, sizeof pkt, to);
}

// ---- incoming packets -----------------------------------------------------------

void handlePacket(SOCKET s, const uint8_t* data, size_t len, const sockaddr_in& from) {
    if (!netproto::validHeader(data, len)) return;
    netproto::Header h;
    std::memcpy(&h, data, sizeof h);
    const auto type = static_cast<netproto::Type>(h.type);

    // Session filter: once a session exists, packets of another session are
    // dropped. HELLO (session 0) is the exception: it (re)starts a session.
    const uint32_t sess = g_session.load();
    if (sess != 0 && h.sessionId != sess && type != netproto::Type::Hello) return;

    switch (type) {
    case netproto::Type::Hello: {
        if (len < sizeof(netproto::Hello)) return;
        netproto::Hello hello;
        std::memcpy(&hello, data, sizeof hello);
        bool newPeer;
        {
            std::lock_guard<std::mutex> lk(g_peerMutex);
            newPeer = !g_havePeer || g_peer.sin_addr.s_addr != from.sin_addr.s_addr ||
                      g_peer.sin_port != from.sin_port;
        }
        if (newPeer || g_session.load() == 0) {
            // A fresh join (or a rejoin from a new address): replace the
            // session on the spot, exactly like the real host does (0.2.1).
            resetSessionState();
            g_session.store(issueSessionId());
            setPeer(from);
            char ipbuf[64] = {};
            inet_ntop(AF_INET, &from.sin_addr, ipbuf, sizeof ipbuf);
            botLog("bot: hello from %s:%u - session %u issued (%s)", ipbuf,
                   unsigned(ntohs(from.sin_port)), g_session.load(), botName());
        } else {
            setPeer(from);  // HELLO retransmit from the peer of the running session
        }
        sendWelcome(s, from, hello.pedModelKey);
        break;
    }
    case netproto::Type::Snapshot: {
        if (len < sizeof(netproto::Snapshot)) return;
        if (g_session.load() == 0) return;
        netproto::Snapshot snap;
        std::memcpy(&snap, data, sizeof snap);
        if (!g_inValid || h.seq > g_inSeq) {  // latest-only, like the real thing
            g_in = snap;
            g_inSeq = h.seq;
            g_inValid = true;
        }
        break;
    }
    case netproto::Type::Event: {
        if (len < sizeof(netproto::Event)) return;
        netproto::Event ev;
        std::memcpy(&ev, data, sizeof ev);
        // ACK at once, duplicates included (the sender retransmits because it
        // never saw the first ACK) - but log a given seq only once.
        netproto::Ack ack;
        netproto::initHeader(ack.h, netproto::Type::Ack, h.seq, g_session.load());
        rawSend(s, &ack, sizeof ack, from);
        if (h.seq <= g_eventRxSeq) break;  // retransmit of an already-logged EVENT
        g_eventRxSeq = h.seq;
        switch (static_cast<netproto::EventKind>(ev.kind)) {
        case netproto::EventKind::Damage:
            // The test payoff: proof, in ViceHook.log, that the damage the
            // player dealt to the dummy actually crossed the wire.
            botLog("bot: event damage amount %llu", (unsigned long long)ev.a);
            break;
        case netproto::EventKind::Bye:
            botLog("bot: event bye (the player is leaving)");
            endSession("peer bye event");
            break;
        default:
            botLog("bot: event kind %u (a %llu, b %lld)", unsigned(ev.kind),
                   (unsigned long long)ev.a, (long long)ev.b);
            break;
        }
        break;
    }
    case netproto::Type::Ping: {
        if (len < sizeof(netproto::PingPong)) return;
        netproto::PingPong pp;
        std::memcpy(&pp, data, sizeof pp);
        netproto::initHeader(pp.h, netproto::Type::Pong, h.seq, g_session.load());
        rawSend(s, &pp, sizeof pp, from);  // echo, like the real net layer does
        break;
    }
    case netproto::Type::Bye:
        botLog("bot: bye packet (the player is leaving)");
        if (g_session.load() != 0) endSession("peer bye");
        break;
    default:
        break;  // WELCOME / ACK / PONG / TRAFFIC from a client: not expected, ignored
    }
}

void threadMain(SOCKET s) {
    std::vector<uint8_t> buf(netproto::kMaxPacket * 2);
    auto nextSnapAt = std::chrono::steady_clock::now();
    auto lastSnapAt = nextSnapAt;
    while (g_run.load()) {
        fd_set rf;
        FD_ZERO(&rf);
        FD_SET(s, &rf);
        timeval tv{};
        tv.tv_usec = kRecvTimeoutMs * 1000;
        const int r = select(0, &rf, nullptr, nullptr, &tv);
        if (r > 0 && FD_ISSET(s, &rf)) {
            sockaddr_in from{};
            int fromLen = int(sizeof from);
            const int n = recvfrom(s, reinterpret_cast<char*>(buf.data()), int(buf.size()), 0,
                                   reinterpret_cast<sockaddr*>(&from), &fromLen);
            if (n > 0) handlePacket(s, buf.data(), size_t(n), from);
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= nextSnapAt) {
            double dt = std::chrono::duration<double>(now - lastSnapAt).count();
            if (dt < 0) dt = 0;
            if (dt > 0.25) dt = 0.25;  // a stall must not teleport the patrol dummy
            sendSnapshot(s, dt);
            lastSnapAt = now;
            nextSnapAt = now + std::chrono::milliseconds(int(1000.0 / kSnapshotHz));
        }
    }
    closesocket(s);
    WSACleanup();
}

}  // namespace

bool start(Mode mode_, uint16_t udpPort, std::string* err) {
    if (g_run.load()) { if (err) *err = "bot already running"; return false; }
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { if (err) *err = "WSAStartup failed"; return false; }
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) { if (err) *err = "socket() failed"; WSACleanup(); return false; }
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // loopback only: a test tool, never reachable from the network
    local.sin_port = htons(udpPort);
    if (bind(s, reinterpret_cast<sockaddr*>(&local), int(sizeof local)) == SOCKET_ERROR) {
        if (err) *err = "bind() failed (port in use?)";
        closesocket(s);
        WSACleanup();
        return false;
    }
    g_mode = mode_;
    resetSessionState();
    g_session.store(0);
    forgetPeer();
    g_run.store(true);
    g_thread = std::thread(threadMain, s);
    return true;
}

void stop() {
    if (!g_run.load()) return;
    g_run.store(false);
    if (g_thread.joinable()) g_thread.join();
    g_session.store(0);
    forgetPeer();
    resetSessionState();
}

bool running() { return g_run.load(); }
Mode mode() { return g_mode; }

bool pollLog(std::string* out) {
    std::lock_guard<std::mutex> lk(g_logMutex);
    if (g_logs.empty()) return false;
    if (out) *out = g_logs.front();
    g_logs.pop_front();
    return true;
}

}  // namespace bot
