// Multiplay - wire protocol (platform independent: no Windows / Winsock headers here).
//
// Packet layout (Phase 1 report, section 5.3). All fields are little-endian, which is the
// native byte order of every x86-64 machine this mod can run on; the structs are packed
// and static_assert'ed so a compiler change cannot silently change the wire format.
//
//   Header:  u32 magic 'MPM1' | u16 version | u16 type | u32 seq | u32 sessionId
//   HELLO:   client -> host, player name (join attempt; retransmitted until WELCOME)
//   WELCOME: host -> client, sessionId + host name + host ped model key
//   SNAPSHOT: both ways, 20 Hz, latest-only (older seq is dropped); carries the
//             sender's game clock (v2) for host-authoritative time sync, and the
//             sender's weather + combat state (v3). The riding flag (0.2.0) uses
//             flag bit 7, which was unused before, so the wire size and the
//             version stay at v3: an older build ignores the bit and falls back
//             to the pre-0.2.0 duplicate-vehicle behaviour for a riding peer.
//             v4 (0.4.0) appends the sender's vehicle damage state (burst-tyre
//             and broken-window bit masks + engine health) to the vehicle block,
//             so the wire size grows and the version goes up: v3 builds cannot
//             talk to v4 builds.
//   TRAFFIC:  host -> client only, ~7 Hz, latest-only like SNAPSHOT: the ambient
//             vehicles around the host (at most kMaxTrafficVehicles), for the
//             client's optional nearby-traffic reproduction (0.4.0). A separate
//             message type, so the snapshot format is untouched by it.
//   EVENT:   both ways, reliable: ACK + retransmit, at most 3 tries (see net.cpp)
//   ACK:     acknowledges an EVENT seq
//   PING:    carries the sender's tick counter; the peer echoes it back as PONG
//   PONG:    echo of PING, used for the RTT display
//   BYE:     best-effort goodbye (also sent as an EVENT kind, see EventKind::Bye)
#pragma once

#include <cstdint>
#include <cstring>

namespace netproto {

constexpr uint32_t kMagic = 0x314D504Du;  // 'MPM1' as little-endian bytes M,P,M,1
constexpr uint16_t kVersion = 4;          // v4 (0.4.0): Snapshot carries vehicle damage state; TRAFFIC message; EVENT VehicleExploded (v3 was 0.1.5: weather + combat state; EVENT Damage)
constexpr size_t kMaxName = 32;           // bytes of UTF-8, not counting the NUL we add locally
constexpr size_t kMaxPacket = 512;        // every packet type fits well inside this

enum class Type : uint16_t {
    Hello = 1,
    Welcome = 2,
    Snapshot = 3,
    Event = 4,
    Ack = 5,
    Ping = 6,
    Pong = 7,
    Bye = 8,
    Traffic = 9,  // host -> client ambient-vehicle list (0.4.0), latest-only
};

enum class EventKind : uint32_t {
    ModelChanged = 1,   // a = new ped model key (u64)
    EnterVehicle = 2,   // a = vehicle model key (u64), b = seat (i8 in the low byte)
    ExitVehicle = 3,
    Respawned = 4,
    Bye = 5,
    Damage = 6,         // a = HP damage the sender dealt to the receiver's player (PvP)
    VehicleExploded = 7,  // the vehicle the sender was driving is dead (0.4.0): the
                          // receiver explodes its reproduction of that vehicle
};

// Snapshot flags (Snapshot::flags).
constexpr uint8_t kFlagInVehicle = 1 << 0;
constexpr uint8_t kFlagDead = 1 << 1;
constexpr uint8_t kFlagInAir = 1 << 2;
constexpr uint8_t kFlagRagdoll = 1 << 3;
constexpr uint8_t kFlagSwimming = 1 << 4;
constexpr uint8_t kFlagClockValid = 1 << 5;  // Snapshot::clockSecOfDay holds the sender's game clock
constexpr uint8_t kFlagWeatherValid = 1 << 6;  // Snapshot::weatherHash holds the sender's weather
constexpr uint8_t kFlagRidingRemote = 1 << 7;  // sender is a passenger in the *peer's* reproduced vehicle:
                                               // seat (Snapshot::seat) is their seat in it, and the receiver
                                               // seats the reproduced ped in the vehicle they are driving
                                               // themselves instead of spawning a second copy of the car

// Snapshot::vehStateFlags (protocol v4, vehicle damage state of the sender's vehicle).
constexpr uint8_t kVehStateValid = 1 << 0;  // vehTyreMask / vehWindowMask / vehEngineHealth hold the sender's vehicle damage state

// Snapshot::combatFlags (PvP attack state of the sender's own ped).
constexpr uint8_t kCombatMelee = 1 << 0;     // IS_PED_IN_MELEE_COMBAT
constexpr uint8_t kCombatShooting = 1 << 1;  // IS_PED_SHOOTING

// Snapshot::moveState.
constexpr uint8_t kMoveIdle = 0;
constexpr uint8_t kMoveWalk = 1;
constexpr uint8_t kMoveRun = 2;
constexpr uint8_t kMoveSprint = 3;
constexpr uint8_t kMoveAir = 4;  // jumping / falling

#pragma pack(push, 1)
struct Header {
    uint32_t magic = kMagic;
    uint16_t version = kVersion;
    uint16_t type = 0;        // Type
    uint32_t seq = 0;         // per-type monotonic sequence, sender side
    uint32_t sessionId = 0;   // 0 until the host issues one in WELCOME
};

struct Hello {
    Header h;                 // type = Type::Hello, sessionId = 0
    char name[kMaxName] = {}; // UTF-8, NUL padded
    uint64_t pedModelKey = 0; // the joiner's current ped model (64-bit key)
};

struct Welcome {
    Header h;                 // type = Type::Welcome, sessionId = issued session
    char name[kMaxName] = {}; // host's player name
    uint64_t pedModelKey = 0; // host's current ped model (64-bit key)
};

struct Snapshot {
    Header h;                 // type = Type::Snapshot
    uint64_t pedModelKey = 0;
    float pos[3] = {};
    float vel[3] = {};        // derived from position deltas (there is no GET_ENTITY_VELOCITY)
    float rot[3] = {};        // GET_ENTITY_ROTATION, order 2 (game units: radians in GTA VI)
    float heading = 0;        // radians
    uint32_t weaponHash = 0;  // weapons::current()
    uint8_t flags = 0;        // kFlag*
    uint8_t moveState = 0;    // kMove*
    int8_t seat = 0;          // valid when flags & kFlagInVehicle: -1 driver, 0.. passengers
    uint8_t combatFlags = 0;  // kCombat* (was the reserved byte before protocol v3)
    // Vehicle block: valid only when flags & kFlagInVehicle.
    uint64_t vehModelKey = 0;
    float vehPos[3] = {};
    float vehVel[3] = {};     // derived from position deltas, same as vel
    float vehRot[3] = {};
    float vehSpeed = 0;       // GET_ENTITY_SPEED of the vehicle (scalar, m/s)
    // Game clock of the sender (protocol v2): seconds of day, 0..86399, valid when
    // flags & kFlagClockValid. The host is the authority; the client applies it
    // (see online.cpp, time sync). Both sides send it; only the client applies it.
    // uint32_t, not uint16_t: a day has 86400 seconds, which does not fit in 16 bits.
    uint32_t clockSecOfDay = 0;
    // Weather of the sender (protocol v3): the weather type hash name, valid when
    // flags & kFlagWeatherValid. The host is the authority, like the clock: the
    // client applies it on connect and whenever it changes (see online.cpp).
    uint32_t weatherHash = 0;
    // Vehicle damage state (protocol v4): valid only when the sender is in a
    // vehicle AND vehStateFlags & kVehStateValid. The receiver applies the
    // differences to its reproduction of that vehicle (see online.cpp).
    uint8_t vehTyreMask = 0;    // bit w (0..7) set: tyre w is burst (IS_VEHICLE_TYRE_BURST)
    uint8_t vehWindowMask = 0;  // bit w (0..7) set: window w is NOT intact (IS_VEHICLE_WINDOW_INTACT == false)
    int16_t vehEngineHealth = 0;  // GET_VEHICLE_ENGINE_HEALTH of the sender's vehicle, rounded (game range is about -4000..1000)
    uint8_t vehStateFlags = 0;  // kVehState*
};

struct Event {
    Header h;                 // type = Type::Event
    uint32_t kind = 0;        // EventKind
    uint64_t a = 0;
    int64_t b = 0;
};

struct Ack {
    Header h;                 // type = Type::Ack; seq echoes the EVENT seq being acknowledged
};

// Nearby traffic (0.4.0): the host lists the ambient vehicles around itself and
// the client (with Sync Nearby Traffic on) reproduces them. Full-state every
// packet: a slot that vanishes from the list is a vehicle the host no longer
// tracks (out of range, or pushed out of the nearest-kMaxTrafficVehicles set).
constexpr int kMaxTrafficVehicles = 10;

struct TrafficVehicle {
    uint8_t slot = 0;         // host-assigned stable id, 0..kMaxTrafficVehicles-1
    uint64_t modelKey = 0;
    float pos[3] = {};
    float vel[3] = {};        // derived from position deltas on the host, like Snapshot::vel
    float heading = 0;        // radians
    int16_t engineHealth = 0; // GET_VEHICLE_ENGINE_HEALTH, rounded
    uint8_t tyreMask = 0;     // same encoding as Snapshot::vehTyreMask
    uint8_t windowMask = 0;   // same encoding as Snapshot::vehWindowMask
};

struct Traffic {
    Header h;                 // type = Type::Traffic
    uint8_t count = 0;        // valid entries in vehicles[], 0..kMaxTrafficVehicles
    TrafficVehicle vehicles[kMaxTrafficVehicles];
};

struct PingPong {
    Header h;                 // type = Type::Ping or Type::Pong
    uint32_t tickMs = 0;      // sender's own millisecond tick (GET_GAME_TIMER on the game side,
                              // a local monotonic tick in the loopback test)
};
#pragma pack(pop)

static_assert(sizeof(Header) == 16, "wire header size");
static_assert(sizeof(Snapshot) == 16 + 8 + 12 + 12 + 12 + 4 + 4 + 4 + 8 + 12 + 12 + 12 + 4 + 4 + 4 + 5, "wire snapshot size");
static_assert(sizeof(Hello) == 16 + 32 + 8, "wire hello size");
static_assert(sizeof(Welcome) == 16 + 32 + 8, "wire welcome size");
static_assert(sizeof(Event) == 16 + 4 + 8 + 8, "wire event size");
static_assert(sizeof(TrafficVehicle) == 1 + 8 + 12 + 12 + 4 + 2 + 1 + 1, "wire traffic vehicle size");
static_assert(sizeof(Traffic) == 16 + 1 + sizeof(TrafficVehicle) * kMaxTrafficVehicles, "wire traffic size");
static_assert(sizeof(Traffic) <= kMaxPacket, "traffic packet fits the packet budget");

// Fill a header for an outgoing packet.
inline void initHeader(Header& h, Type t, uint32_t seq, uint32_t sessionId) {
    h.magic = kMagic;
    h.version = kVersion;
    h.type = static_cast<uint16_t>(t);
    h.seq = seq;
    h.sessionId = sessionId;
}

// Basic validity of a received buffer: right magic, right version, at least a header long.
inline bool validHeader(const void* data, size_t len) {
    if (!data || len < sizeof(Header)) return false;
    Header h;
    std::memcpy(&h, data, sizeof h);
    return h.magic == kMagic && h.version == kVersion;
}

inline Type typeOf(const void* data, size_t len) {
    if (!validHeader(data, len)) return Type(0);
    Header h;
    std::memcpy(&h, data, sizeof h);
    return static_cast<Type>(h.type);
}

// Copy a player name into a fixed wire field (truncates at kMaxName bytes, always NUL padded).
inline void setName(char (&dst)[kMaxName], const char* src) {
    std::memset(dst, 0, kMaxName);
    if (!src) return;
    size_t n = std::strlen(src);
    if (n > kMaxName - 1) n = kMaxName - 1;  // keep one byte of NUL padding
    std::memcpy(dst, src, n);
}

// Read a wire name field into a bounded local buffer (always NUL terminated).
inline void getName(const char (&src)[kMaxName], char* dst, size_t dstSize) {
    if (!dst || dstSize == 0) return;
    size_t n = 0;
    while (n < kMaxName && n + 1 < dstSize && src[n] != '\0') ++n;
    std::memcpy(dst, src, n);
    dst[n] = '\0';
}

}  // namespace netproto
