// Multiplay - net layer: Winsock2 UDP on one dedicated thread.
//
// Threading contract (Phase 1 report, section 5.2):
//   * Every socket operation happens on the net thread created by start().
//   * The game/script thread only calls the non-blocking queue/drain functions below.
//   * Received snapshots land in a mutex-guarded double buffer; received events, hellos,
//     welcomes and pongs land in a mutex-guarded inbox queue.
//   * This file never calls a game native. It does not even include the hook headers.
//
// Reliability: EVENT packets are retransmitted by the net thread until an ACK for their
// seq arrives, at most kEventMaxTries sends in total; after that the event is dropped and
// a counter is bumped (the game side can only log it - state snapshots keep flowing, so a
// lost transition event self-heals on the next snapshot in the MVP design).
// Received EVENTs are de-duplicated per session: a retransmit (its ACK was lost) is ACKed
// again but delivered to the inbox only once.
//
// Session replacement (0.2.1): all per-session state in this layer - sequence counters,
// the EVENT retransmit queue, the snapshot double buffer's seq baseline, the EVENT
// receive de-dup baseline - belongs to one session and is reset whenever a session
// ends (stop) or is replaced. A host replaces its session when a HELLO arrives from
// an address other than the current peer's while a session is established (the peer
// restarted and came back from a new ephemeral port, typically before the old
// session's silence timeout fired): a fresh session id is issued and the state is
// reset on the spot, so the new session's small sequence numbers are never mistaken
// for stale packets of the old one.
#pragma once

#include <cstdint>
#include <string>

#include "netproto.h"

namespace net {

// A received packet, decoded just enough for the game side / the test harness.
struct Inbox {
    netproto::Type type = netproto::Type(0);
    uint32_t seq = 0;
    uint32_t sessionId = 0;
    // Payloads (only the member matching type is meaningful):
    netproto::Hello hello{};
    netproto::Welcome welcome{};
    netproto::Event event{};
    uint32_t pingTickMs = 0;    // Ping / Pong: the tick value carried
    std::string fromIp;         // sender "a.b.c.d"
    uint16_t fromPort = 0;
    // Hello only, host side: the sender's address differs from the peer address on
    // file (or none was on file) - i.e. this is a (re)connecting peer, not a HELLO
    // retransmit from the peer of the running session. When a session was already
    // established, the net layer has *already* replaced it (new session id, all
    // per-session state reset) by the time this packet reaches the inbox; the game
    // side uses the flag to reset its own session state the same way (0.2.1).
    bool fromNewPeer = false;
};

enum class Role { None, Host, Client };

// Start the net thread. Host: bind udpPort and wait for a HELLO.
// Client: bind an ephemeral port and remember ip:port as the peer (HELLO is sent by the
// caller via sendHello, retransmitted by the caller until a WELCOME arrives).
// Returns false (and sets err) when Winsock or the bind fails. Safe to call when stopped.
bool startHost(uint16_t udpPort, std::string* err);
bool startClient(const std::string& ip, uint16_t udpPort, std::string* err);

// Stop the net thread and close the socket. Blocking but bounded (the thread polls with a
// short receive timeout). Safe to call when already stopped.
void stop();
bool running();
Role role();

// Session id (0 until established). The host issues it when the first HELLO arrives;
// the client adopts the one in WELCOME. Set by the net thread, read anywhere.
uint32_t sessionId();

// ---- game thread -> net thread (all non-blocking, mutex-guarded queues) ----
void sendSnapshot(const netproto::Snapshot& s);   // latest-only: overwrites an unsent one
void sendTraffic(const netproto::Traffic& t);     // latest-only, same pattern (host -> client traffic list, 0.4.0)
void sendHello(const std::string& name, uint64_t pedModelKey);
void sendWelcome(const std::string& name, uint64_t pedModelKey);  // host: answer to a HELLO
void sendEvent(netproto::EventKind kind, uint64_t a, int64_t b);  // reliable (ACK + retry)
void sendPing(uint32_t tickMs);
void sendBye();                                   // best effort, sent at once (twice)

// ---- net thread -> game thread (call from the script fiber / test loop) ----
// Latest received snapshot (double buffer). Returns false when none has arrived yet.
bool latestSnapshot(netproto::Snapshot* out, uint32_t* seqOut);
// Latest received traffic list (same latest-only discipline as the snapshot,
// with its own seq baseline). Returns false when none has arrived yet.
bool latestTraffic(netproto::Traffic* out, uint32_t* seqOut);
// Pop one received non-snapshot packet (HELLO / WELCOME / EVENT / PONG / BYE).
bool pollInbox(Inbox* out);

// Diagnostics (monotonic counters, atomics).
uint32_t droppedEvents();
uint64_t packetsSent();
uint64_t packetsReceived();

}  // namespace net
