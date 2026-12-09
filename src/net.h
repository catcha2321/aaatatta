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
void sendHello(const std::string& name, uint64_t pedModelKey);
void sendWelcome(const std::string& name, uint64_t pedModelKey);  // host: answer to a HELLO
void sendEvent(netproto::EventKind kind, uint64_t a, int64_t b);  // reliable (ACK + retry)
void sendPing(uint32_t tickMs);
void sendBye();                                   // best effort, sent at once (twice)

// ---- net thread -> game thread (call from the script fiber / test loop) ----
// Latest received snapshot (double buffer). Returns false when none has arrived yet.
bool latestSnapshot(netproto::Snapshot* out, uint32_t* seqOut);
// Pop one received non-snapshot packet (HELLO / WELCOME / EVENT / PONG / BYE).
bool pollInbox(Inbox* out);

// Diagnostics (monotonic counters, atomics).
uint32_t droppedEvents();
uint64_t packetsSent();
uint64_t packetsReceived();

}  // namespace net
