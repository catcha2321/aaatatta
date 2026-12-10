// Multiplay - net layer implementation. See net.h for the threading contract.
// Winsock2 only; no game headers beyond the shared protocol definition.
#include "net.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "ws2_32.lib")

namespace net {
namespace {

constexpr int kEventMaxTries = 3;        // total sends of one EVENT before it is dropped
constexpr int kEventRetryMs = 300;       // spacing between EVENT retransmits
constexpr size_t kInboxMax = 64;         // bounded: a flood drops the oldest control packet
constexpr int kRecvTimeoutMs = 20;       // net thread poll cadence

std::atomic<bool> g_run{false};
std::thread g_thread;
Role g_role = Role::None;
std::atomic<uint32_t> g_session{0};

// Peer address. Written before the thread starts (host: filled in when HELLO arrives,
// guarded by g_peerMutex after that).
std::mutex g_peerMutex;
sockaddr_in g_peer{};
bool g_havePeer = false;

// ---- outbound queues (game thread writes, net thread reads) ----
std::mutex g_outMutex;
bool g_snapPending = false;
netproto::Snapshot g_snapOut{};
bool g_trafPending = false;
netproto::Traffic g_trafOut{};
std::deque<std::vector<uint8_t>> g_outRaw;   // HELLO / PING / BYE: already-encoded packets
struct PendingEvent {
    netproto::Event pkt;
    int tries = 0;
    std::chrono::steady_clock::time_point nextSend{};
};
std::deque<PendingEvent> g_events;

// Sequence counters (net thread owns the ones it stamps; game-thread helpers stamp theirs
// under g_outMutex, which the net thread also holds when it reads the queues).
uint32_t g_seqSnap = 0, g_seqHello = 0, g_seqPing = 0, g_seqBye = 0, g_seqEvent = 0, g_seqTraffic = 0;

// ---- inbound (net thread writes, game thread reads) ----
std::mutex g_inMutex;
bool g_snapInValid = false;
netproto::Snapshot g_snapIn{};
uint32_t g_snapInSeq = 0;
uint32_t g_snapInSession = 0;  // session the buffered snapshot belongs to: a snapshot
                               // from another session starts a fresh seq baseline
                               // instead of being dropped as "stale" (0.2.1)
bool g_trafInValid = false;
netproto::Traffic g_trafIn{};
uint32_t g_trafInSeq = 0;
uint32_t g_trafInSession = 0;  // same per-session seq baseline discipline as the snapshot
std::deque<Inbox> g_inbox;

// EVENT receive de-duplication (0.2.1): the last EVENT seq delivered to the inbox,
// per session. A retransmitted EVENT (its ACK was lost) is ACKed again but not
// delivered twice - before this, a lost ACK meant e.g. a Damage EVENT was applied
// twice. Touched only on the net thread and in resetNetSessionState() (which runs
// either on the net thread or while it is stopped), so no extra locking.
uint32_t g_eventRxSession = 0;
uint32_t g_eventRxSeq = 0;

std::atomic<uint32_t> g_droppedEvents{0};
std::atomic<uint64_t> g_sent{0}, g_received{0};

void pushInbox(const Inbox& in) {
    std::lock_guard<std::mutex> lk(g_inMutex);
    if (g_inbox.size() >= kInboxMax) g_inbox.pop_front();
    g_inbox.push_back(in);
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

// Issue a fresh session id. The counter mixed in guarantees two ids issued in the
// same timer tick still differ (a session takeover can follow the original issue
// within milliseconds, and the peer must be able to tell the sessions apart).
uint32_t issueSessionId() {
    static std::atomic<uint32_t> counter{0};
    const uint32_t c = ++counter;
    const uint32_t id = uint32_t(GetTickCount()) ^ (c * 0x9E3779B9u) ^ 0x4D504D31u;
    return id ? id : 1;
}

// Reset every piece of per-session state in this layer: outbound sequence counters,
// the pending snapshot, the EVENT retransmit queue (a leftover event of the old
// session must never be sent into the new one), the inbound snapshot buffer and its
// seq baseline, the inbox (control packets of the old session are meaningless now)
// and the EVENT receive de-dup baseline. The session id itself and the peer address
// are the caller's business. Runs on the net thread (session takeover), from
// startCommon (thread not started yet) or from stop (thread already joined).
void resetNetSessionState() {
    {
        std::lock_guard<std::mutex> lk(g_outMutex);
        g_outRaw.clear();
        g_events.clear();
        g_snapPending = false;
        g_trafPending = false;
        g_seqSnap = g_seqHello = g_seqPing = g_seqBye = g_seqEvent = g_seqTraffic = 0;
    }
    {
        std::lock_guard<std::mutex> lk(g_inMutex);
        g_inbox.clear();
        g_snapInValid = false;
        g_snapInSeq = 0;
        g_snapInSession = 0;
        g_trafInValid = false;
        g_trafInSeq = 0;
        g_trafInSession = 0;
    }
    g_eventRxSession = 0;
    g_eventRxSeq = 0;
}

void rawSend(SOCKET s, const void* data, size_t len, const sockaddr_in& to) {
    if (sendto(s, static_cast<const char*>(data), int(len), 0,
               reinterpret_cast<const sockaddr*>(&to), int(sizeof to)) != SOCKET_ERROR)
        ++g_sent;
}

// One pass of outbound work: called by the net thread every loop iteration.
void flushOutbound(SOCKET s) {
    sockaddr_in to;
    const bool haveTo = peerAddr(&to);

    // Snapshot: latest-only, stamped and sent here so the seq is net-thread owned.
    {
        std::lock_guard<std::mutex> lk(g_outMutex);
        if (g_snapPending && haveTo) {
            netproto::Snapshot pkt = g_snapOut;
            netproto::initHeader(pkt.h, netproto::Type::Snapshot, ++g_seqSnap, g_session.load());
            rawSend(s, &pkt, sizeof pkt, to);
            g_snapPending = false;
        }
        // Traffic list: latest-only with its own seq, same as the snapshot.
        if (g_trafPending && haveTo) {
            netproto::Traffic pkt = g_trafOut;
            netproto::initHeader(pkt.h, netproto::Type::Traffic, ++g_seqTraffic, g_session.load());
            rawSend(s, &pkt, sizeof pkt, to);
            g_trafPending = false;
        }
    }
    // Raw one-shot packets (HELLO / PING / BYE): already encoded by the caller. HELLO goes
    // to the address the client was started with, which peerAddr already holds for clients.
    for (;;) {
        std::vector<uint8_t> pkt;
        {
            std::lock_guard<std::mutex> lk(g_outMutex);
            if (g_outRaw.empty()) break;
            pkt = std::move(g_outRaw.front());
            g_outRaw.pop_front();
        }
        if (haveTo && pkt.size() >= sizeof(netproto::Header)) rawSend(s, pkt.data(), pkt.size(), to);
    }
    // Reliable events: send / retransmit until ACKed, at most kEventMaxTries sends.
    if (!haveTo) return;
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lk(g_outMutex);
    for (auto it = g_events.begin(); it != g_events.end();) {
        if (now < it->nextSend) { ++it; continue; }
        if (it->tries >= kEventMaxTries) {
            ++g_droppedEvents;
            it = g_events.erase(it);
            continue;
        }
        netproto::Event pkt = it->pkt;
        pkt.h.sessionId = g_session.load();
        rawSend(s, &pkt, sizeof pkt, to);
        ++it->tries;
        it->nextSend = now + std::chrono::milliseconds(kEventRetryMs);
        ++it;
    }
}

void ackEvent(uint32_t seq) {
    std::lock_guard<std::mutex> lk(g_outMutex);
    for (auto it = g_events.begin(); it != g_events.end(); ++it)
        if (it->pkt.h.seq == seq) { g_events.erase(it); return; }
}

// Handle one received datagram on the net thread.
void handlePacket(SOCKET s, const uint8_t* data, size_t len, const sockaddr_in& from) {
    if (!netproto::validHeader(data, len)) return;
    netproto::Header h;
    std::memcpy(&h, data, sizeof h);
    const auto type = static_cast<netproto::Type>(h.type);
    ++g_received;

    char ipbuf[64] = {};
    inet_ntop(AF_INET, &from.sin_addr, ipbuf, sizeof ipbuf);

    // Session filter: once a session exists, packets from another session are dropped.
    // HELLO (session 0) is the exception: it starts a session on the host.
    const uint32_t sess = g_session.load();
    if (sess != 0 && h.sessionId != sess && type != netproto::Type::Hello) return;

    Inbox in;
    in.type = type;
    in.seq = h.seq;
    in.sessionId = h.sessionId;
    in.fromIp = ipbuf;
    in.fromPort = ntohs(from.sin_port);

    switch (type) {
    case netproto::Type::Hello: {
        if (len < sizeof(netproto::Hello)) return;
        std::memcpy(&in.hello, data, sizeof in.hello);
        if (g_role == Role::Host) {
            // Is this sender the peer of the running session, or a (re)connecting
            // one? A restarted client binds a new ephemeral port, so its HELLO
            // almost always comes from a different address than the old peer's.
            bool newPeer;
            {
                std::lock_guard<std::mutex> lk(g_peerMutex);
                newPeer = !g_havePeer || g_peer.sin_addr.s_addr != from.sin_addr.s_addr ||
                          g_peer.sin_port != from.sin_port;
            }
            if (newPeer && g_session.load() != 0) {
                // Session takeover (0.2.1): the old session is replaced on the
                // spot. Without this, the old session id stayed in force and -
                // worse - the snapshot buffer kept the old session's seq
                // baseline, so every snapshot of the new session (seq restarting
                // at 1) was dropped as "stale" and the peer froze at its spawn
                // position forever: the reconnect bug this release fixes.
                resetNetSessionState();
                g_session.store(issueSessionId());
            } else if (g_session.load() == 0) {
                g_session.store(issueSessionId());
            }
            // Adopt this sender as the peer (a reconnect from a new port is fine).
            setPeer(from);
            in.fromNewPeer = newPeer;
            in.sessionId = g_session.load();
        }
        pushInbox(in);
        break;
    }
    case netproto::Type::Welcome: {
        if (len < sizeof(netproto::Welcome)) return;
        std::memcpy(&in.welcome, data, sizeof in.welcome);
        if (g_role == Role::Client && h.sessionId != 0) g_session.store(h.sessionId);
        pushInbox(in);
        break;
    }
    case netproto::Type::Snapshot: {
        if (len < sizeof(netproto::Snapshot)) return;
        netproto::Snapshot snap;
        std::memcpy(&snap, data, sizeof snap);
        std::lock_guard<std::mutex> lk(g_inMutex);
        if (h.sessionId != g_snapInSession) {
            // First snapshot of a different session than the buffered one: its
            // seq baseline starts over, so reset ours instead of dropping every
            // packet as stale against the old session's last seq (0.2.1).
            g_snapInSession = h.sessionId;
            g_snapInSeq = 0;
            g_snapInValid = false;
        }
        if (!g_snapInValid || h.seq > g_snapInSeq) {  // latest-only double buffer
            g_snapIn = snap;
            g_snapInSeq = h.seq;
            g_snapInValid = true;
        }
        break;
    }
    case netproto::Type::Traffic: {
        if (len < sizeof(netproto::Traffic)) return;
        netproto::Traffic traf;
        std::memcpy(&traf, data, sizeof traf);
        std::lock_guard<std::mutex> lk(g_inMutex);
        if (h.sessionId != g_trafInSession) {
            // First traffic list of a different session: restart the seq
            // baseline, exactly like the snapshot buffer above (0.2.1 lesson).
            g_trafInSession = h.sessionId;
            g_trafInSeq = 0;
            g_trafInValid = false;
        }
        if (!g_trafInValid || h.seq > g_trafInSeq) {  // latest-only, like the snapshot
            g_trafIn = traf;
            g_trafInSeq = h.seq;
            g_trafInValid = true;
        }
        break;
    }
    case netproto::Type::Event: {
        if (len < sizeof(netproto::Event)) return;
        std::memcpy(&in.event, data, sizeof in.event);
        // ACK at once, from this thread (socket work stays on the net thread).
        // Duplicates are ACKed too - the sender retransmits because it never saw
        // our first ACK - but they are not delivered to the inbox a second time.
        sockaddr_in to;
        if (peerAddr(&to)) {
            netproto::Ack ack;
            netproto::initHeader(ack.h, netproto::Type::Ack, h.seq, g_session.load());
            rawSend(s, &ack, sizeof ack, to);
        }
        if (h.sessionId != g_eventRxSession) {  // a new session restarts the seq
            g_eventRxSession = h.sessionId;
            g_eventRxSeq = 0;
        }
        if (h.seq <= g_eventRxSeq) break;  // retransmit of an already-delivered EVENT
        g_eventRxSeq = h.seq;
        pushInbox(in);
        break;
    }
    case netproto::Type::Ack:
        ackEvent(h.seq);
        break;
    case netproto::Type::Ping: {
        if (len < sizeof(netproto::PingPong)) return;
        netproto::PingPong pp;
        std::memcpy(&pp, data, sizeof pp);
        sockaddr_in to;
        if (peerAddr(&to)) {  // echo straight back as PONG
            netproto::PingPong pong = pp;
            netproto::initHeader(pong.h, netproto::Type::Pong, h.seq, g_session.load());
            rawSend(s, &pong, sizeof pong, to);
        }
        break;
    }
    case netproto::Type::Pong: {
        if (len < sizeof(netproto::PingPong)) return;
        netproto::PingPong pp;
        std::memcpy(&pp, data, sizeof pp);
        in.pingTickMs = pp.tickMs;
        pushInbox(in);
        break;
    }
    case netproto::Type::Bye:
        pushInbox(in);
        break;
    default:
        break;
    }
}

void threadMain(SOCKET s) {
    std::vector<uint8_t> buf(netproto::kMaxPacket * 2);
    while (g_run.load()) {
        flushOutbound(s);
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
    }
    closesocket(s);
    WSACleanup();
}

bool startCommon(Role role_, const std::string& ip, uint16_t port, std::string* err) {
    if (g_run.load()) { if (err) *err = "net layer already running"; return false; }
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) { if (err) *err = "WSAStartup failed"; return false; }
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) { if (err) *err = "socket() failed"; WSACleanup(); return false; }
    sockaddr_in local{};
    local.sin_family = AF_INET;
    local.sin_addr.s_addr = htonl(INADDR_ANY);
    local.sin_port = htons(role_ == Role::Host ? port : 0);
    if (bind(s, reinterpret_cast<sockaddr*>(&local), int(sizeof local)) == SOCKET_ERROR) {
        if (err) *err = "bind() failed (port in use?)";
        closesocket(s);
        WSACleanup();
        return false;
    }
    {
        std::lock_guard<std::mutex> lk(g_peerMutex);
        g_havePeer = false;
        if (role_ == Role::Client) {
            g_peer = sockaddr_in{};
            g_peer.sin_family = AF_INET;
            g_peer.sin_port = htons(port);
            if (inet_pton(AF_INET, ip.c_str(), &g_peer.sin_addr) != 1) {
                if (err) *err = "bad IPv4 address: " + ip;
                closesocket(s);
                WSACleanup();
                return false;
            }
            g_havePeer = true;
        }
    }
    resetNetSessionState();
    g_session.store(0);
    g_role = role_;
    g_run.store(true);
    g_thread = std::thread(threadMain, s);
    return true;
}

template <typename T>
void queueRaw(const T& pkt) {
    std::vector<uint8_t> bytes(sizeof(T));
    std::memcpy(bytes.data(), &pkt, sizeof(T));
    std::lock_guard<std::mutex> lk(g_outMutex);
    g_outRaw.push_back(std::move(bytes));
}

}  // namespace

bool startHost(uint16_t udpPort, std::string* err) { return startCommon(Role::Host, "", udpPort, err); }
bool startClient(const std::string& ip, uint16_t udpPort, std::string* err) { return startCommon(Role::Client, ip, udpPort, err); }

void stop() {
    if (!g_run.load()) return;
    g_run.store(false);
    if (g_thread.joinable()) g_thread.join();
    g_role = Role::None;
    g_session.store(0);
    // The session is over: forget the peer's address and every piece of
    // per-session state, so nothing of this session can leak into the next one
    // even if start* is somehow not the next call (0.2.1).
    {
        std::lock_guard<std::mutex> lk(g_peerMutex);
        g_havePeer = false;
    }
    resetNetSessionState();
}

bool running() { return g_run.load(); }
Role role() { return g_role; }
uint32_t sessionId() { return g_session.load(); }

void sendSnapshot(const netproto::Snapshot& s) {
    std::lock_guard<std::mutex> lk(g_outMutex);
    g_snapOut = s;
    g_snapPending = true;
}

void sendTraffic(const netproto::Traffic& t) {
    std::lock_guard<std::mutex> lk(g_outMutex);
    g_trafOut = t;
    g_trafPending = true;
}

void sendHello(const std::string& name, uint64_t pedModelKey) {
    netproto::Hello pkt;
    uint32_t seq;
    { std::lock_guard<std::mutex> lk(g_outMutex); seq = ++g_seqHello; }
    netproto::initHeader(pkt.h, netproto::Type::Hello, seq, 0);
    netproto::setName(pkt.name, name.c_str());
    pkt.pedModelKey = pedModelKey;
    queueRaw(pkt);
}

void sendWelcome(const std::string& name, uint64_t pedModelKey) {
    netproto::Welcome pkt;
    netproto::initHeader(pkt.h, netproto::Type::Welcome, 1, g_session.load());
    netproto::setName(pkt.name, name.c_str());
    pkt.pedModelKey = pedModelKey;
    queueRaw(pkt);
}

void sendEvent(netproto::EventKind kind, uint64_t a, int64_t b) {
    PendingEvent pe;
    netproto::initHeader(pe.pkt.h, netproto::Type::Event, 0, g_session.load());
    pe.pkt.kind = static_cast<uint32_t>(kind);
    pe.pkt.a = a;
    pe.pkt.b = b;
    std::lock_guard<std::mutex> lk(g_outMutex);
    pe.pkt.h.seq = ++g_seqEvent;
    pe.nextSend = std::chrono::steady_clock::now();
    g_events.push_back(pe);
}

void sendPing(uint32_t tickMs) {
    netproto::PingPong pkt;
    uint32_t seq;
    { std::lock_guard<std::mutex> lk(g_outMutex); seq = ++g_seqPing; }
    netproto::initHeader(pkt.h, netproto::Type::Ping, seq, g_session.load());
    pkt.tickMs = tickMs;
    queueRaw(pkt);
}

void sendBye() {
    for (int i = 0; i < 2; ++i) {
        netproto::Header pkt;
        uint32_t seq;
        { std::lock_guard<std::mutex> lk(g_outMutex); seq = ++g_seqBye; }
        netproto::initHeader(pkt, netproto::Type::Bye, seq, g_session.load());
        queueRaw(pkt);
    }
}

bool latestSnapshot(netproto::Snapshot* out, uint32_t* seqOut) {
    std::lock_guard<std::mutex> lk(g_inMutex);
    if (!g_snapInValid) return false;
    if (out) *out = g_snapIn;
    if (seqOut) *seqOut = g_snapInSeq;
    return true;
}

bool latestTraffic(netproto::Traffic* out, uint32_t* seqOut) {
    std::lock_guard<std::mutex> lk(g_inMutex);
    if (!g_trafInValid) return false;
    if (out) *out = g_trafIn;
    if (seqOut) *seqOut = g_trafInSeq;
    return true;
}

bool pollInbox(Inbox* out) {
    std::lock_guard<std::mutex> lk(g_inMutex);
    if (g_inbox.empty()) return false;
    *out = g_inbox.front();
    g_inbox.pop_front();
    return true;
}

uint32_t droppedEvents() { return g_droppedEvents.load(); }
uint64_t packetsSent() { return g_sent.load(); }
uint64_t packetsReceived() { return g_received.load(); }

}  // namespace net
