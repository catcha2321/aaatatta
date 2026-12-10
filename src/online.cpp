// Multiplay - Online Co-op (2 players over UDP/IP). See the Phase 1 report, section 5.
//
// Everything in this file runs on the UI script fiber (online::tick is called from the
// frame loop in main.cpp), except entity *creation*, which must wait for the game and is
// posted to the worker fiber with jobs::post - the same pattern coop.cpp uses for makeP2.
// The net layer (net.cpp) owns the socket on its own thread and never calls a native;
// this file only exchanges plain netproto structs with it.
//
// Deliberately NOT done in the MVP (Phase 1 report, sections 3.2 / 5.1): the local co-op
// (coop.cpp) is not ticked and not linked from the menu, NPC sync, mission sync.
// (Attack motion and PvP damage sync were added in 0.1.5 - see the PvP section
// below. Riding in the other player's vehicle as a passenger was added in 0.2.0 - see
// the passenger-sync sections below. The PvP damage path was rebuilt in 0.3.0: a deep
// HP buffer instead of one-shot deaths, plus the optional invisible hitbox proxy -
// see the damage-setup and hitbox sections below. Vehicle damage/explosion sync
// and the host-authoritative nearby-traffic sync were added in 0.4.0 - see the
// vehicle damage and traffic sections below; ambient *peds* stay unsynced.)
// (A loopback test bot for one-PC checks was added in 0.5.0 - see bot.h and
// the "Test:" menu entries below. It changes nothing about real sessions: the
// game joins it through the ordinary client path.)
#include "kerosene.h"
#include "bot.h"
#include "net.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <vector>

namespace online {
namespace {

// ---- tuning constants (Phase 1 report, section 5.4; stop/drift fixes in 0.1.1) ----------
constexpr float kStopDeadzoneM = 0.4f;      // on foot: horizontal error below this AND peer slower than kStopSpeedMps -> hard stop (clear tasks once, heading only). Was 0.35 up to 0.1.5. Since 0.5.1 this is only the full stop's grace period (see kFullStopHoldSec); the settle itself is the full stop below.
constexpr float kStopSpeedMps = 0.15f;      // peer speed below this counts as "stopped": no go-to task, and dead reckoning uses zero velocity (foot and vehicle)
constexpr double kFullStopHoldSec = 0.250;  // 0.5.1: the peer's speed staying below kStopSpeedMps for this long enters the full stop (tasks cleared + velocity zeroed once, one settle placement, then nothing is issued until the peer moves again). Field report: the old instantaneous deadzone let the ped keep its walk cycle after the peer had stopped, and the resting position stayed slightly off
constexpr float kFullStopSettleErrM = 0.15f;  // 0.5.1: on entering the full stop, a remaining 3D error at/above this is settled with exactly one NO_OFFSET placement (below it, the ped is already where it should be and is not written at all)
// Animated (Task) movement: the on-foot reproduction of the original 0.1.0 build,
// restored verbatim in 0.1.8. In the field it was the build whose gait felt most
// natural, while the later Direct Lerp default (0.1.3) slid the ped around and
// the predicted-point task variants (0.1.6/0.1.7) degenerated into standing
// still between correction warps. So the walk task is TASK_GO_TO_COORD_ANY_MEANS
// with the task speed taken from the peer's move state, exactly as 0.1.0 (and
// coop.cpp for its second player) did. Three deliberate differences from 0.1.0
// were kept in 0.1.8, each marked at its site:
//   (1) the snap places with SET_ENTITY_COORDS_NO_OFFSET instead of
//       game::teleport, so a centre-coords Z no longer lands ~1 m high;
//   (2) the standStill deadband is replaced by a velocity-based stop: clear the
//       tasks once when the peer is stopped and close, heading only after that;
//   (3) the lifecycle around it (existence watch, range gating, model fallback)
//       is the later builds' - it is not part of this movement path.
// 0.1.9 then adjusted *how the ped catches up* inside that frame, because with
// the 0.1.0 snap distance (3 m) a running peer crossed the threshold over and
// over and every correction was a visible warp. The hard snap is reserved
// for real desync (stuck on geometry, a teleport, a respawn) at 5 m; inside
// the band below it the ped closes the gap on its own feet: the task aims at
// a point slightly ahead of the target (lead) and its speed is boosted in
// proportion to the error. 0.1.9 also pulled the ped towards the target a
// little every frame (an exponential soft-lerp placement); 0.1.10 removed
// that again, because in the field the per-frame placement overwrote the
// walk cycle and the ped went back to sliding around standing upright -
// below the 5 m snap the position is now never written directly at all.
constexpr float kFootSnapDistanceM = 5.0f;  // on foot: 3D error above this -> hard snap (was 3.0 up to 0.1.8, which a running peer crossed constantly; the snap itself is NO_OFFSET, see (1))
// Task continuation (0.5.2): the 0.1.0 reissue rule (re-issue when the target
// moved 0.4 m on an axis, or every kTaskReissueSec = 0.4 s) re-issued the
// go-to task several times a second while the peer ran, and every reissue
// restarted the ped's gait - the field test showed the reproduction running
// in bursts ("moves, stops, moves, stops"). A running task is now continued
// instead of re-issued while the ped still has kTaskContinueDistM or more to
// go to the issued target and the peer's direction of travel has not swung
// past 30 degrees since the issue; see the issue site in applyRemote() for
// the full rule, including the stall heuristic that stands in for a task
// status query (GET_SCRIPT_TASK_STATUS takes a task-type hash whose value
// nothing in this repository confirms, so it is not guessed).
constexpr float kTaskContinueDistM = 2.0f;    // 0.5.2: remaining distance to the issued task target at/above which the running task is left alone
constexpr float kTaskDirChangeCos = 0.86602540f;  // 0.5.2: cos(30 deg): the peer's travel direction swinging further than this since the issue re-issues the task
constexpr double kTaskStallSec = 0.5;         // 0.5.2: a ped that has not moved kTaskStallMoveM for this long is judged stalled (see the issue site)
constexpr float kTaskStallMoveM = 0.25f;      // 0.5.2: measured movement (from the ped's own coordinates between ticks) that resets the stall window
constexpr float kTaskStallPeerMinMps = 1.0f;  // 0.5.2: the stall judgement only applies while the peer moves at least this fast ...
constexpr float kTaskStallTargetMinM = 1.0f;  // 0.5.2: ... with at least this much distance still to go to the target
constexpr float kTaskLeadSec = 0.4f;        // 0.1.9: the walk task aims this far ahead of the interpolated target, along the peer's velocity (low-speed / stopped case)
constexpr float kTaskLeadMaxM = 2.0f;       // 0.1.9: the lead offset is clamped to this length (horizontal) in the low-speed case
// 0.2.0 lead redesign: with the 0.1.9 lead (at most 2 m) a *moving* peer's ped kept
// nearly reaching its task target, decelerating into it, falling behind again and
// finally crossing the 5 m snap - arrive/decelerate/warp cycling. While the peer is
// actually moving (walk/run/sprint above kTaskLeadMoveMinMps) the task therefore
// aims much further ahead along the peer's velocity: lead = peer speed x
// kTaskLeadMoveSec, clamped to kTaskLeadMoveMaxM, which puts the target roughly
// 3-5 m ahead at running speed and keeps the ped at full pace instead of letting
// it arrive. At low speed or stopped, the old short lead above applies.
// 0.5.1 unified the stop control into a timed full stop (see kFullStopHoldSec):
// the 0.1.8 velocity deadzone below cleared the tasks the first frame the peer
// looked stopped, but the ped could still be mid-stride on a velocity the game
// kept, and nothing ever closed the last few centimetres of resting error -
// the peer stood still while the reproduction kept walking in place, slightly
// off position. Now a peer slow for kFullStopHoldSec is stopped once and for
// the rest of the stop: tasks cleared, velocity zeroed, one settle placement
// if a real error remains, and no task or assist is issued until they move.
constexpr float kTaskLeadMoveSec = 1.0f;    // 0.2.0: lead time while the peer is moving (peer speed x this = lead distance)
constexpr float kTaskLeadMoveMaxM = 5.0f;   // 0.2.0: the moving lead is clamped to this length (horizontal)
constexpr float kTaskLeadMoveMinMps = 0.5f; // 0.2.0: peer horizontal speed at/above this counts as "moving" for the long lead
// Far-target mode (0.5.3): the 0.2.0 lead (at most 5 m) plus the 0.5.2
// continuation rule (re-issue at 2 m remaining) still cycled a running peer's
// ped through run -> arrive-decelerate -> re-issue: the target sat only a few
// metres ahead, so roughly every 3 m of running the ped entered the go-to
// task's own arrival-deceleration zone, shed its gait, and only then was the
// task re-issued - the field test still showed "moves, stops, moves, stops"
// (with Velocity Assist on and off alike, so the assist is not the cause).
// While the peer is actually running (peerMoving, see applyRemote), the task
// target now sits kTaskFarLeadM ahead of the interpolated position along the
// SMOOTHED travel direction, and the task is re-issued early, once the ped
// closes to kTaskFarReissueM of that far target - the ped never enters the
// arrival zone at all. Entry/exit uses speed hysteresis (in at
// kTaskLeadMoveMinMps, out below kTaskFarExitMps, and out whenever the move
// state leaves walk/run/sprint) so the target basis cannot flap at the
// boundary; a mode change re-issues once (reason "reset" in the log below).
// At low speed / stopped, the existing short leads above apply unchanged.
constexpr float kTaskFarLeadM = 18.0f;      // 0.5.3: far-target distance ahead of the interpolated position while the peer is running
constexpr float kTaskFarReissueM = 9.0f;    // 0.5.3: in far mode, re-issue once the ped closes to within this of the issued far target (the near_goal reason)
constexpr float kTaskFarExitMps = 0.3f;     // 0.5.3: far mode exits below this peer horizontal speed (entry is kTaskLeadMoveMinMps); the 0.3-0.5 band is the hysteresis
constexpr int kDirSmoothFrames = 5;         // 0.5.3: travel-direction smoothing window: this many recent per-tick interpolated-velocity samples are averaged (see pushDirSample)
constexpr float kTaskBoostPerMeter = 0.2f;  // 0.1.9: task speed boost per metre of horizontal error (factor = 1 + min(err, kFootSnapDistanceM) * this, so at most 2x)
constexpr float kTaskSpeedMaxMps = 4.5f;    // 0.1.9: the boosted task speed never exceeds this
// Velocity Assist (0.2.1): the "Direct Lerp + walk animation" idea cannot be built
// in this game build - there is no TASK_PLAY_ANIM among its natives (see npc.cpp)
// and no walk/run clip names exist in the data files - so instead the walk task
// keeps producing the gait while SET_ENTITY_VELOCITY (natives.h, real) helps the
// ped's physics body track the target: every frame while the peer is moving, the
// ped's velocity is set to the peer's interpolated velocity plus a correction
// proportional to the remaining error. No position is ever written, so the walk
// cycle is not overwritten the way 0.1.9's per-frame placement overwrote it; the
// velocity only biases where the task-driven ped drifts. The correction is
// horizontal only and capped, so it can hurry a lagging ped but never fling it.
// 0.5.1 retune: the 0.2.1 gain (1.5) and cap (3.0) could overshoot - the ped
// hurried past the target, came back, and the error never quite settled (field
// report, with the full stop above). The correction is gentler now and has a
// deadband, so inside kVelAssistDeadbandM of the target the ped's velocity is
// exactly the peer's and no correction accumulates at all.
constexpr float kVelAssistGain = 1.0f;       // correction velocity per metre of horizontal error (1/s). Was 1.5 in 0.2.1.
constexpr float kVelAssistMaxCorrMps = 2.0f; // cap on the correction part of the assisted velocity. Was 3.0 in 0.2.1.
constexpr float kVelAssistDeadbandM = 0.3f;  // 0.5.1: horizontal error below this gets no correction (the peer's own velocity is still applied verbatim)
constexpr float kVehSnapDistanceM = 5.0f;   // vehicle: error above this -> snap
constexpr int kVehEngineApplyThreshold = 50;  // vehicle damage sync (0.4.0): a reproduced vehicle's engine health is re-applied only when the received value drifts from the applied one by more than this - never overwritten per frame
constexpr float kTyreBurstStrength = 1000.f;  // vehicle damage sync (0.4.0): the strength argument of SET_VEHICLE_TYRE_BURST. The SDK declares the parameter but documents no scale for it; 1000 is the full-burst value this passes (a field check is still owed - if a burst does not take in game, this argument is the first suspect)
constexpr float kTrafficRadiusM = 100.0f;     // traffic sync (0.4.0): the host lists ambient vehicles within this radius of itself
constexpr double kTrafficSendSec = 0.15;      // traffic sync (0.4.0): host list cadence (~7 Hz, inside the designed 5-10 Hz band)
constexpr float kTrafficHostRangeM = 150.0f;  // traffic sync (0.4.0): the host sends lists only while the peer is within this distance; the client drops its replicas past the same range
constexpr float kTrafficResumeRangeM = 100.0f;  // traffic sync (0.4.0): the client (re)activates reproduction only when the peer is back within this - hysteresis against flapping at the 150 m cut-off
constexpr double kTrafficListFreshSec = 2.0;  // traffic sync (0.4.0): no list for this long -> reproduction off (this is also how the host's own 150 m cut-off shows up on the client)
constexpr double kTrafficSlotGraceSec = 1.0;  // traffic sync (0.4.0): a slot missing from the lists for this long loses its replica (one dropped packet must not delete a car)
constexpr int kTrafficEnumerateMax = 24;      // traffic sync (0.4.0): the host enumerates more vehicles than the 10 it sends, so its exclusions (its own car, the peer's car) cannot starve the list
constexpr double kRideEnterTimeoutSec = 10.0;  // passenger sync: a redirected TASK_ENTER_VEHICLE gets this long (its own timeout) before the direct-placement fallback
constexpr double kRideEnterLostSec = 0.75;     // passenger sync: the game reporting "not entering" for this long cancels a redirected enter (the player walked away)
constexpr double kDeadReckonMaxSec = 0.250; // max extrapolation past the last snapshot (foot and vehicle)
constexpr double kSnapshotHz = 20.0;        // outgoing snapshot rate
constexpr uint16_t kBotPortDefault = 27451;  // loopback test bot (0.5.0): the bot endpoint's UDP port on 127.0.0.1 (startBot moves it by one if it would collide with the configured host port)
constexpr double kWarnAfterSec = 5.0;       // no packet for this long: warn
constexpr double kTimeoutSec = 10.0;        // no packet for this long: auto disconnect
constexpr double kHelloRetrySec = 0.5;      // client HELLO retransmit spacing (10 tries)
constexpr int kHelloMaxTries = 10;
constexpr double kInterpDelaySecDefault = 0.100;  // receive-side interpolation delay
constexpr float kSpawnRangeM = 180.0f;      // create/keep the remote ped only within this distance of the local player
constexpr float kDespawnRangeM = 200.0f;    // beyond this, drop the remote ped/vehicle (hysteresis vs kSpawnRangeM, so the boundary does not flap)
constexpr float kLostBelowTargetM = 50.0f;  // ped exists but this far below the target Z -> it fell out of the world: treat as lost and respawn
constexpr int kModelLoadTimeoutMs = 2000;   // REQUEST_MODEL wait before giving up / falling back (was 6000 in 0.1.1 and earlier)
constexpr double kRespawnFreshSec = 2.0;    // auto-respawn only while the newest snapshot is at most this old
constexpr int kTimeSyncThresholdSec = 60;   // client re-syncs its clock to the host only when the drift reaches this many game seconds (the connect-time sync is unconditional)
constexpr double kAttackWindowSec = 0.4;    // PvP: while a reproduced melee attack plays, position placement pauses for this long so the fight task is not overwritten at once
constexpr double kShotFxMinSec = 0.12;      // PvP: minimum spacing between reproduced bullet effects while the peer holds the trigger
constexpr double kDamageAttribSec = 1.0;    // PvP: a drop in the remote ped's HP counts as ours if we were in melee/shooting within this window (when the damaged-by query has no answer)
constexpr int kPvpHealthBuffer = 1000;      // PvP (0.3.0): HP pool of a damage-carrying reproduced ped (the visual in buffer mode, or the hitbox proxy). Deep enough that no single hit kills it here; trackRemoteDamage() measures the drop, forwards it and tops the pool back up at once, so the reproduction only ever dies when the peer's own player does (via the snapshot's dead flag)
constexpr int kDamageEventCap = 100;        // PvP (0.3.0): most damage one hit may forward to the peer. SET_PED_SUFFERS_CRITICAL_HITS does not exist in this build's natives.h (no CRITICAL native at all), so this cap is what stops a citizen model's critical-hit maths from one-shotting the peer through a single lucky hit
constexpr float kHitboxForwardOffsetM = 0.35f;  // hitbox proxy (0.5.1): the hitbox is placed this far in front of the visual ped, towards the local player (the side shots and swings come from), so the aim raycast meets the damageable citizen body before the untargetable protagonist model behind it. The 0.3.0 attach put it on the visual's exact coordinates, and in the field the ray hit the visual first and the peer could not be shot at all
constexpr double kGroupRecheckSec = 1.0;    // PvP: how often the remote ped's relationship groups are re-read against the neutral target (0.1.7 group upkeep)
constexpr double kGroupLogRepeatSec = 10.0; // PvP: while the same group drift persists, its log line repeats at most this often

constexpr float kPi = 3.14159265f;
constexpr float kTwoPi = 6.28318531f;

// ---- settings (online.ini) ---------------------------------------------------------------
struct Settings {
    std::string name = "Player";
    int hostPort = 27450;
    std::string joinIp = "10.12.24.233";
    int joinPort = 27450;
    bool remoteInvincible = false;  // extra protection on top of PvP Mode; OFF by default since 0.1.5 (was on in 0.1.4 and earlier)
    int interpDelayMs = 100;
    int moveMode = 0;  // 0 = Animated (Task), 1 = Direct Lerp (online.ini move_mode); Animated is the default (Direct Lerp slides the ped around with no gait)
    bool syncTime = true;  // client matches the host's clock (online.ini sync_time); on by default
    bool syncWeather = true;  // client matches the host's weather (online.ini sync_weather); on by default
    bool pvpMode = true;  // players can fight and damage each other (online.ini pvp_mode); ON by default
    bool forceGenericModel = false;  // test aid: build the remote ped from a nearby citizen's model instead of the peer's (online.ini force_generic_model); OFF by default
    bool velocityAssist = true;  // Animated mode: SET_ENTITY_VELOCITY helps the walk task track the target (online.ini velocity_assist); ON by default, OFF reproduces 0.2.0 exactly
    bool hitboxProxy = true;  // PvP (0.3.0): an invisible citizen-model ped placed in front of the remote ped carries its damage, so a protagonist-model visual can be fought (online.ini hitbox_proxy); ON by default, and takes priority over Force Generic Ped Model
    bool visualNoCollision = true;  // A/B test (0.5.2): while the hitbox proxy is the damage path and the peer is on foot, the visual ped's collision is switched off so aim raycasts pass through the protagonist model to the hitbox (online.ini visual_no_collision); ON by default for the field test
    bool debugShowHitbox = false;  // debug aid (0.5.2): draw the hitbox at alpha 128 instead of its usual alpha 1, to see where it actually stands (online.ini debug_show_hitbox); OFF by default
    bool syncTraffic = false;  // nearby traffic (0.4.0): the client reproduces the host's ambient vehicles and suppresses its own traffic (online.ini sync_traffic); OFF by default. The host sends the lists only while this is on on the host side too
};
Settings g_cfg;
bool g_cfgLoaded = false;

std::wstring iniPath() { return util::dataDir() + L"online.ini"; }

void loadCfg() {
    util::Ini ini;
    if (ini.load(iniPath())) {
        g_cfg.name = ini.get("name", g_cfg.name);
        g_cfg.hostPort = ini.geti("host_port", g_cfg.hostPort);
        g_cfg.joinIp = ini.get("join_ip", g_cfg.joinIp);
        g_cfg.joinPort = ini.geti("join_port", g_cfg.joinPort);
        g_cfg.remoteInvincible = ini.geti("remote_invincible", 0) != 0;
        g_cfg.interpDelayMs = ini.geti("interp_delay_ms", 100);
        g_cfg.moveMode = ini.geti("move_mode", 0) != 0 ? 1 : 0;
        g_cfg.syncTime = ini.geti("sync_time", 1) != 0;
        g_cfg.syncWeather = ini.geti("sync_weather", 1) != 0;
        g_cfg.pvpMode = ini.geti("pvp_mode", 1) != 0;
        g_cfg.forceGenericModel = ini.geti("force_generic_model", 0) != 0;
        g_cfg.velocityAssist = ini.geti("velocity_assist", 1) != 0;
        g_cfg.hitboxProxy = ini.geti("hitbox_proxy", 1) != 0;
        g_cfg.visualNoCollision = ini.geti("visual_no_collision", 1) != 0;
        g_cfg.debugShowHitbox = ini.geti("debug_show_hitbox", 0) != 0;
        g_cfg.syncTraffic = ini.geti("sync_traffic", 0) != 0;
    }
    if (g_cfg.name.empty()) g_cfg.name = "Player";
    g_cfg.name = g_cfg.name.substr(0, 24);
    g_cfg.hostPort = std::max(1, std::min(65535, g_cfg.hostPort));
    g_cfg.joinPort = std::max(1, std::min(65535, g_cfg.joinPort));
    g_cfgLoaded = true;
}

void saveCfg() {
    util::Ini ini;
    ini.load(iniPath());  // keep unknown keys
    ini.set("name", g_cfg.name);
    ini.seti("host_port", g_cfg.hostPort);
    ini.set("join_ip", g_cfg.joinIp);
    ini.seti("join_port", g_cfg.joinPort);
    ini.seti("remote_invincible", g_cfg.remoteInvincible ? 1 : 0);
    ini.seti("interp_delay_ms", g_cfg.interpDelayMs);
    ini.seti("move_mode", g_cfg.moveMode);
    ini.seti("sync_time", g_cfg.syncTime ? 1 : 0);
    ini.seti("sync_weather", g_cfg.syncWeather ? 1 : 0);
    ini.seti("pvp_mode", g_cfg.pvpMode ? 1 : 0);
    ini.seti("force_generic_model", g_cfg.forceGenericModel ? 1 : 0);
    ini.seti("velocity_assist", g_cfg.velocityAssist ? 1 : 0);
    ini.seti("hitbox_proxy", g_cfg.hitboxProxy ? 1 : 0);
    ini.seti("visual_no_collision", g_cfg.visualNoCollision ? 1 : 0);
    ini.seti("debug_show_hitbox", g_cfg.debugShowHitbox ? 1 : 0);
    ini.seti("sync_traffic", g_cfg.syncTraffic ? 1 : 0);
    ini.save(iniPath(), "# Multiplay online settings (written by the menu; safe to edit)\n");
}

// ---- state --------------------------------------------------------------------------------
enum class State { Off, Listening, Connecting, Connected };
State g_state = State::Off;
std::string g_peerName;
double g_lastRecvAt = 0;       // util::now() of the newest peer traffic (snapshot or inbox)
double g_lastSnapSentAt = 0;
double g_lastPingSentAt = 0;
double g_connectAt = 0;
int g_helloTries = 0;
double g_lastHelloAt = 0;
bool g_warned = false;
bool g_isHost = false;         // this side's role in the session; the host's game clock is the authority
bool g_clockSynced = false;    // client only: the unconditional connect-time clock sync has been applied
bool g_weatherSynced = false;  // client only: the connect-time weather apply has happened
uint32_t g_weatherApplied = 0; // last weather hash this client applied from the host

// PvP state (0.1.5).
bool g_peerMeleeWas = false;    // peer's melee flag on the previous applied snapshot (rising edge = attack start)
double g_attackUntil = 0;       // while util::now() < this, a reproduced melee attack is playing: no position placement
bool g_attackActive = false;    // a fight task was issued for the current attack window
double g_lastShotFxAt = 0;      // last reproduced bullet effect (throttle)
double g_lastLocalAttackAt = 0; // last time the *local* player was in melee combat / shooting (damage attribution)
int g_remoteLastHp = -1;        // HP of the reproduced ped as last tracked; -1 = not tracking (reset on (re)spawn)
int g_pingMs = -1;             // last measured RTT, -1 unknown
uint32_t g_pingSentTick = 0;   // GET_GAME_TIMER value carried by the last PING

// The remote player as reproduced in *this* game.
Ped g_remote;
uint64_t g_remoteModel = 0;    // model key the current g_remote was built from
bool g_remoteSpawnBusy = false;
Vehicle g_remoteVeh;
uint64_t g_remoteVehModel = 0;
bool g_remoteVehSpawnBusy = false;
bool g_remoteInVeh = false;
// Vehicle damage state (0.4.0): what has already been applied to one vehicle on
// the receiving side, so a received damage state writes only its differences
// (see applyVehicleState). The entity halves identify the vehicle the applied
// state belongs to; a different vehicle resets the tracker on first use.
struct VehStateApplied {
    uint64_t entA = 0, entB = 0;
    uint8_t tyre = 0, window = 0;
    int engine = 0;
    bool engineValid = false;
    void reset() { entA = entB = 0; tyre = window = 0; engine = 0; engineValid = false; }
};
VehStateApplied g_remoteVehState;  // applied to g_remoteVeh
VehStateApplied g_myVehState;      // applied to my own vehicle while the peer rides in it
bool g_remoteVehExploded = false;  // a VehicleExploded EVENT was already applied to the current g_remoteVeh
bool g_myVehExploded = false;      // ... or to my vehicle for the current ride
// Explosion watch (sender side, 0.4.0): the last vehicle *I* drove (never the
// peer's reproduction) and whether its death was already reported to the peer.
Vehicle g_myLastVehicle;
bool g_myVehExplodeSent = false;

// Nearby traffic sync (0.4.0, see the traffic section below). Host side: the
// ambient vehicles around the host, each pinned to a stable wire slot, with
// the previous position the wire velocity is derived from.
struct HostTrafficSlot {
    Vehicle veh;
    int slot = -1;
    Vector3 prevPos{};
    double prevAt = 0;
    float vel[3] = {};
};
std::vector<HostTrafficSlot> g_hostTraffic;
double g_lastTrafficSentAt = 0;
// Client side: one reproduction per wire slot, with the two newest samples
// for interpolation (the same discipline as the player snapshot, simplified).
struct TrafficReplica {
    Vehicle veh;
    uint64_t model = 0;
    bool spawnBusy = false;
    float p0[3] = {}; double t0 = 0;  // older sample: position + arrival time
    float p1[3] = {}; double t1 = 0;  // newest sample
    float vel[3] = {};
    float heading = 0;
    double lastSeenAt = 0;            // last list that contained this slot
    bool present = false;             // in the newest list
    int engine = 0;
    uint8_t tyre = 0, window = 0;
    VehStateApplied state;            // damage state applied to this replica
};
TrafficReplica g_trafficReplicas[netproto::kMaxTrafficVehicles];
bool g_trafficActive = false;         // client: replicas shown + own traffic suppressed
double g_lastTrafficAt = 0;           // client: arrival time of the newest list
uint32_t g_lastTrafficSeq = 0;
uint32_t g_trafficGen = 0;            // bumped when all replicas are cleared: spawn jobs of the old generation delete what they made instead of adopting it
void clearTrafficReplicas();          // defined in the traffic section below
// Hitbox proxy (0.3.0): an invisible citizen-model ped standing in for
// g_remote, carrying the damage the visual's own model will not take
// (protagonist models cannot be targeted - the 0.1.7-0.2.0 field tests).
// Exists only while the peer is on foot; see updateHitboxProxy() /
// spawnHitbox(). Since 0.5.1 it is not attached: placeHitbox() puts it every
// frame kHitboxForwardOffsetM in front of the visual, towards the local
// player (see the constant).
Ped g_hitbox;
uint64_t g_hitboxModel = 0;    // citizen model key g_hitbox was built from
bool g_hitboxSpawnBusy = false;
double g_hitboxNextTryAt = 0;  // a spawn attempt (failed or not) is retried at most every few seconds
int g_hitboxLastHp = -1;       // HP of the hitbox as last tracked (buffer mode); -1 = not tracking
float g_hitboxDirX = 0, g_hitboxDirY = 0;  // 0.5.1: last valid placement direction (visual -> local player, unit XY); kept while the two stand on the same spot, where no direction can be computed
bool g_hitboxDirValid = false;
int g_hitboxAlphaApplied = -1;  // 0.5.2: the alpha last written to the hitbox (1 normally, 128 while Debug: Show Hitbox is on); -1 = nothing written yet, so the toggle only writes on change
bool g_visualCollisionOff = false;  // Visual No Collision (0.5.2): SET_ENTITY_COLLISION(FALSE) is currently applied to the visual ped ...
Ped g_visualCollisionPed{};         // ... namely this one (a rebuilt ped is a different ped and spawns with collision on, so the bookkeeping restarts)
// Passenger sync (0.2.0). Driver side: the peer is riding in *my* vehicle and the
// reproduced ped is seated in it (g_remoteRideSeat is the seat it sits in).
bool g_remoteRidingMine = false;
int g_remoteRideSeat = -2;
// Passenger sync (0.2.0). Passenger side: an enter-vehicle control press on the
// reproduced vehicle was redirected to a passenger seat (see updateLocalRideState).
bool g_localEnterRedirect = false;
int g_localEnterSeat = -2;
double g_localEnterAt = 0;
double g_localEnterLostAt = 0;  // first tick the game stopped reporting the enter (0 = still entering)
int g_blip = 0;
bool g_blipAttached = false;
uint32_t g_remoteWeapon = 0;   // last weapon hash applied to the remote ped
double g_lastTaskAt = 0;       // last Animated-mode walk task issue time (0 = none issued)
float g_lastTaskX = 0, g_lastTaskY = 0;
float g_lastTaskDirX = 0, g_lastTaskDirY = 0;  // task continuation (0.5.2): the peer's horizontal travel direction (unit) when the running task was issued
bool g_lastTaskDirValid = false;               // task continuation (0.5.2): false when the peer was too slow at issue time for a direction to exist (counts as "unchanged")
bool g_lastTaskFar = false;                    // far-target mode (0.5.3): the running task was issued with a far target (a mode mismatch at the issue site re-issues)
// Task reissue reasons (0.5.3): every TASK_GO_TO_COORD_ANY_MEANS issue is
// logged with one of these, so a field report can show whether a running
// peer's reissues are the benign far-mode near_goal rhythm or something
// misfiring (dir_change / stall tripping on packet jitter). Issues that
// follow an invalidation carry the reason the invalidation recorded in
// g_taskPendingReason; issues decided at the issue site itself compute
// theirs there (near_goal / dir_change / stall).
enum class TaskIssueReason { None, First, NearGoal, DirChange, Stall, Resume, Snap, Reset };
TaskIssueReason g_taskPendingReason = TaskIssueReason::First;  // why the next fresh issue happens (set by invalidateTaskIssue; First until anything invalidates)
double g_lastTaskCallAt = 0;   // when the go-to task was last actually called (never invalidated: the reissue log's "after" baseline)
bool g_taskFarMode = false;    // far-target mode (0.5.3): hysteresis state, entered/exited in the lead block of applyRemote
// Travel-direction smoothing (0.5.3): a ring buffer of the peer's recent
// interpolated horizontal velocity samples (one per applyRemote tick that
// reaches the task path). The far target and the dir_change judgement both
// use the average, so one jittered snapshot cannot swing either. Averaging
// the velocity vectors themselves weights slow samples down naturally: a
// near-stopped frame contributes a near-zero vector, not a wild direction.
float g_dirSmoothX[kDirSmoothFrames] = {};
float g_dirSmoothY[kDirSmoothFrames] = {};
int g_dirSmoothHead = 0;   // next write slot
int g_dirSmoothCount = 0;  // samples currently held (<= kDirSmoothFrames)
float g_taskStallRefX = 0, g_taskStallRefY = 0;  // stall heuristic (0.5.2): the ped position the current stillness window is measured from ...
double g_taskStallRefAt = 0;                     // ... and when that window started (0 = no window running)
bool g_remoteStopped = false;  // stop deadzone: tasks were cleared once; do not re-clear every frame
double g_peerSlowSince = 0;    // full stop (0.5.1): when the peer's speed was first seen below kStopSpeedMps in the current slow streak (0 = the peer is moving)
bool g_fullStop = false;       // full stop (0.5.1): the peer has been slow for kFullStopHoldSec and the ped was settled once; nothing is issued until the peer moves again
bool g_directCleared = false;  // Direct Lerp mode: tasks were cleared once on entering the mode
uint64_t g_remoteBuiltForKey = 0;   // peer model key the current g_remote answers for (g_remoteModel is the model actually used; they differ when the fallback model was used)
uint64_t g_failedModelKey = 0;      // peer model key known not to load here: spawn attempts go straight to the fallback model until the peer's key changes
uint64_t g_spawnBlockedKey = 0;     // peer model key for which even the fallback failed: no spawn attempts at all until the peer's key changes
bool g_remoteUsingFallback = false; // g_remote was built from the local player's model because the peer's key would not load
uint64_t g_genericModelKey = 0;     // Force Generic Ped Model: an ordinary citizen model key acquired at runtime from a nearby ped (0 = none yet)
bool g_remoteUsingGeneric = false;  // g_remote was built from g_genericModelKey instead of the peer's model
double g_lastGenericScanAt = 0;     // last nearby-peds scan for the generic key (throttled to 1/s)
double g_lastGroupCheckAt = 0;      // PvP group upkeep: last periodic relationship-group re-check
double g_lastGroupLogAt = 0;        // PvP group upkeep: when the current drift was last logged
uint32_t g_lastGroupDriftSide = 0, g_lastGroupDriftHome = 0;  // PvP group upkeep: the drift values last logged (0/0 = no drift tracked)
bool g_lastGroupDriftStuck = false; // PvP group upkeep: the last logged drift did not take the re-apply
bool g_remoteOutOfRange = false;    // peer is outside spawn range: no ped/vehicle is kept (blip only)

const char* taskIssueReasonName(TaskIssueReason r) {
    switch (r) {
    case TaskIssueReason::First: return "first";
    case TaskIssueReason::NearGoal: return "near_goal";
    case TaskIssueReason::DirChange: return "dir_change";
    case TaskIssueReason::Stall: return "stall";
    case TaskIssueReason::Resume: return "resume";
    case TaskIssueReason::Snap: return "snap";
    case TaskIssueReason::Reset: return "reset";
    default: return "none";
    }
}

// Direction smoothing (0.5.3): see the globals block. Cleared by
// invalidateTaskIssue, so no direction survives a transition it should not.
void pushDirSample(float vx, float vy) {
    g_dirSmoothX[g_dirSmoothHead] = vx;
    g_dirSmoothY[g_dirSmoothHead] = vy;
    g_dirSmoothHead = (g_dirSmoothHead + 1) % kDirSmoothFrames;
    if (g_dirSmoothCount < kDirSmoothFrames) ++g_dirSmoothCount;
}

void clearDirSamples() {
    g_dirSmoothHead = 0;
    g_dirSmoothCount = 0;
}

// The smoothed travel direction (unit XY) from the averaged samples.
// Returns false when the average is too small to define a direction (the
// peer is effectively stopped, or opposing samples cancelled out).
bool smoothedDir(float* dx, float* dy) {
    if (g_dirSmoothCount <= 0) return false;
    float sx = 0, sy = 0;
    for (int i = 0; i < g_dirSmoothCount; ++i) {
        sx += g_dirSmoothX[i];
        sy += g_dirSmoothY[i];
    }
    const float len = std::sqrt(sx * sx + sy * sy);
    if (len < 1e-4f) return false;
    *dx = sx / len;
    *dy = sy / len;
    return true;
}

// Forget the running go-to task (task continuation, 0.5.2): the next moving
// tick issues a fresh one instead of "continuing" a task that was cleared
// (a stop, an attack window, a snap, a vehicle transition) or that belonged
// to a ped which no longer exists. Called from every such transition. The
// reason (0.5.3) is remembered in g_taskPendingReason and becomes the
// reissue log's reason for the fresh issue that follows; transitions with
// no more specific reason use the default, Reset.
void invalidateTaskIssue(TaskIssueReason reason = TaskIssueReason::Reset) {
    g_lastTaskAt = 0;
    g_lastTaskDirValid = false;
    g_taskStallRefAt = 0;
    g_taskPendingReason = reason;
    g_lastTaskFar = false;
    g_taskFarMode = false;  // re-evaluated from the peer's speed on the next task-path tick
    clearDirSamples();
}

// RemotePed debug state for the menu's RemotePed row, maintained by the lifecycle,
// spawnRemotePed() and its worker job.
enum class RemoteState { None, Spawning, Ok, Fallback, OutOfRange, Lost, ModelFailed };
RemoteState g_remoteState = RemoteState::None;
float g_dbgPeerDistM = 0;  // local player -> newest snapshot position (m)
const char* remoteStateName() {
    switch (g_remoteState) {
    case RemoteState::Spawning: return "Spawning";
    case RemoteState::Ok: return "Ok";
    case RemoteState::Fallback: return "Fallback";
    case RemoteState::OutOfRange: return "Out of range";
    case RemoteState::Lost: return "Lost";
    case RemoteState::ModelFailed: return "Model failed";
    default: return "None";
    }
}

// The reproduced ped is damageable exactly when PvP is on and the separate
// invincible setting is off. With PvP off the peer is friendly scenery again.
bool effectiveInvincible() { return g_cfg.remoteInvincible || !g_cfg.pvpMode; }

// Hitbox proxy (0.3.0): the proxy is the damage path exactly when damage can
// flow at all (same condition as the buffer mode it replaces on the visual)
// and the menu toggle is on.
bool hitboxProxyWanted() { return g_cfg.hitboxProxy && !effectiveInvincible(); }

// Debug values for the Status menu row, written by applyRemote()/pollNet() every tick.
enum class SyncState { Idle, Walk, Snap, Direct, Vehicle, Attack, Riding };
SyncState g_syncState = SyncState::Idle;
float g_dbgErrM = 0;         // horizontal distance: reproduced ped vs interpolated target
float g_dbgPeerSpeed = 0;    // peer's horizontal speed from the newest snapshot (m/s)
const char* syncStateName() {
    switch (g_syncState) {
    case SyncState::Walk: return "Walk";
    case SyncState::Snap: return "Snap";
    case SyncState::Direct: return "Direct";
    case SyncState::Vehicle: return "Vehicle";
    case SyncState::Attack: return "Attack";
    case SyncState::Riding: return "Riding";
    default: return "Idle";
    }
}

// Received snapshots for interpolation: the two newest, with local arrival times.
struct TimedSnap {
    netproto::Snapshot s{};
    double at = 0;
    bool valid = false;
};
TimedSnap g_snapPrev, g_snapLast;
uint32_t g_lastSnapSeq = 0;

// Sending-side velocity derivation (no GET_ENTITY_VELOCITY exists: position deltas only).
Vector3 g_prevPos{};
double g_prevPosAt = 0;
Vector3 g_prevVehPos{};
double g_prevVehPosAt = 0;

// ---- small maths helpers ------------------------------------------------------------------
// Wrap an angle difference to [-pi, pi): the shortest way around. Angles in this game are
// radians; the same helper serves degree-valued rotation components by wrapping at 360.
float wrapPi(float a) {
    while (a >= kPi) a -= kTwoPi;
    while (a < -kPi) a += kTwoPi;
    return a;
}
float lerpAngle(float a, float b, float t) { return a + wrapPi(b - a) * t; }
float wrapDeg(float a) {
    while (a >= 180.f) a -= 360.f;
    while (a < -180.f) a += 360.f;
    return a;
}
float lerpAngleDeg(float a, float b, float t) { return a + wrapDeg(b - a) * t; }
// Rotation components come from GET_ENTITY_ROTATION; their unit is learned by the game
// layer for the camera, but entity rotations in the base mod are passed back verbatim
// (vehicles.cpp resets a vehicle with GET/SET_ENTITY_ROTATION unchanged). Interpolating
// component-wise with a 360 wrap is correct for degrees; for radians the wrap would only
// differ at exactly +-pi, where lerpAngle-style wrapping also applies. We therefore
// interpolate with the degree wrap only when the jump is large, and otherwise lerp raw -
// in practice consecutive snapshots differ by a few degrees at most.
float lerpRot(float a, float b, float t) {
    float d = b - a;
    if (d > 180.f || d < -180.f) return a + wrapDeg(d) * t;  // crossed the 0/360 seam
    if (d > kPi || d < -kPi) return a + wrapPi(d) * t;       // crossed the -pi/pi seam
    return a + d * t;
}
float dist3(const float a[3], const float b[3]) {
    const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}
// Horizontal (XY) distance: the stop deadzone and the foot snap are judged on this, so a
// small height difference never keeps a "stopped" peer walking or blocks a snap.
float dist2D(const float a[3], const float b[3]) {
    const float dx = a[0] - b[0], dy = a[1] - b[1];
    return std::sqrt(dx * dx + dy * dy);
}
float horizSpeed(const float v[3]) { return std::sqrt(v[0] * v[0] + v[1] * v[1]); }
// Turn the reproduced ped's heading towards the target by the shortest arc, smoothed
// per frame (used while stopped and in Direct Lerp mode, where no task turns the ped).
void smoothHeading(const engine::Handle& h, Ped p, float targetHeading) {
    const float cur = game::heading(p);
    engine::entity::setHeading(h, lerpAngle(cur, targetHeading, 0.35f));
}

// ---- PvP targetability (0.1.6) --------------------------------------------------------------
// Field report: with PvP on, aiming at the other player still showed the "cannot
// attack a friendly" crosshair and neither gunfire nor grappling worked. The washout
// below undoes everything in the spawn setup that can make a ped a protected
// friendly, using only natives that exist in this build's natives.h:
//   - the ped is taken out of the local player's ped group (REMOVE_PED_FROM_GROUP)
//   - its relationship group AND its default (home) group are set to the neutral
//     civilian group CIVMALE (the same joaat premise bodyguards.cpp relies on for
//     COP: GTA V group names hash the same in this game)
//   - non-temporary events are explicitly un-blocked (the PvP-off path blocks them
//     via ignoreEvents, which also pins the ped's current task)
//   - damage and ragdoll are explicitly allowed (SET_ENTITY_CAN_BE_DAMAGED,
//     SET_PED_CAN_RAGDOLL - invincibility itself stays with effectiveInvincible())
// There is no SET_CAN_ATTACK_FRIENDLY / NETWORK_SET_FRIENDLY_FIRE_OPTION and no
// SET_PED_CAN_BE_TARGETTED(_BY_PLAYER) in this natives.h (only
// SET_PED_CAN_BE_TARGETED_WHEN_INJURED, which is a different thing), so there is no
// friendly-fire switch to flip on the local player: making the *remote ped* a
// neutral, damageable non-group-member is the whole mechanism. Whether the
// protagonist models (Jason / Lucia) carry an extra hard lock beyond their
// relationship group cannot be decided from code - the before/after group hashes
// and relationTo values are logged so a field test can tell: if the ped's original
// group already equals the local player's group, the group overwrite is the fix;
// if it still cannot be targeted with a neutral group, the lock lives elsewhere.
//
// 0.1.7 field log: the unlock line showed the read-back *unchanged* by the sets
// (group 0xA448EF1C -> 0xA448EF1C, relationTo(player) 2 -> 2, while the player's
// own group is 0x6F0783F5 = joaat("PLAYER") and the target is 0x02B8FA80 =
// joaat("CIVMALE")). So either the game restores the ped's group after the fact,
// or the set does not take on this ped at all. maintainPvpGroups() below re-checks
// every second to separate the two, and the Force Generic Ped Model menu toggle
// separates "the model carries the lock" from "the lock is not about the model".
uint32_t neutralGroup() { return util::joaat("CIVMALE"); }

void applyPvpUnlock(Ped p) {
    const engine::Handle h = toHandle(p), me = toHandle(game::me());
    const bool haveMe = game::exists(game::me());
    const uint32_t neutral = neutralGroup();
    const uint32_t groupBefore = engine::ped::side(h);
    const uint32_t homeBefore = engine::ped::homeSide(h);
    const int relBefore = haveMe ? engine::ped::relationTo(h, me) : -999;
    engine::ped::leaveGroup(h);
    engine::ped::setSide(h, neutral);
    engine::ped::setHomeSide(h, neutral);
    PED::SET_BLOCKING_OF_NON_TEMPORARY_EVENTS(p, FALSE);
    ENTITY::SET_ENTITY_CAN_BE_DAMAGED(p, TRUE);
    engine::ped::setRagdoll(h, true);
    util::log("online: pvp unlock: group 0x%08X -> 0x%08X, home 0x%08X -> 0x%08X, "
              "relationTo(player) %d -> %d (player group 0x%08X)",
              groupBefore, engine::ped::side(h), homeBefore, engine::ped::homeSide(h),
              relBefore, haveMe ? engine::ped::relationTo(h, me) : -999,
              haveMe ? engine::ped::side(me) : 0);
}

// PvP group upkeep (0.1.7): while PvP is on and the reproduced ped exists, re-read
// its relationship groups once a second. On drift from the neutral target,
// re-apply and read back *in the same tick*: if that read-back already shows the
// target, the value seen at the next check tells whether the game restored the
// group in between; if the read-back never shows the target, the set itself does
// not take on this ped. Logging is deliberately sparse: a line is written when a
// *new* drift value is seen or the stuck state changes, and while the same drift
// persists it repeats at most every kGroupLogRepeatSec - a game that restores the
// group every frame must not spam ViceHook.log once a second forever.
void maintainPvpGroups(double now) {
    if (!g_cfg.pvpMode || !game::exists(g_remote)) return;
    if (now - g_lastGroupCheckAt < kGroupRecheckSec) return;
    g_lastGroupCheckAt = now;
    const engine::Handle h = toHandle(g_remote);
    const uint32_t target = neutralGroup();
    const uint32_t side = engine::ped::side(h);
    const uint32_t home = engine::ped::homeSide(h);
    if (side == target && home == target) {
        if (g_lastGroupDriftSide || g_lastGroupDriftHome) {
            util::log("online: pvp group upkeep: groups are at the neutral target 0x%08X again", target);
            g_lastGroupDriftSide = g_lastGroupDriftHome = 0;
            g_lastGroupDriftStuck = false;
        }
        return;
    }
    engine::ped::setSide(h, target);
    engine::ped::setHomeSide(h, target);
    const uint32_t side2 = engine::ped::side(h);
    const uint32_t home2 = engine::ped::homeSide(h);
    const bool stuck = side2 != target || home2 != target;
    const bool newDrift = side != g_lastGroupDriftSide || home != g_lastGroupDriftHome ||
                          stuck != g_lastGroupDriftStuck;
    if (newDrift || now - g_lastGroupLogAt >= kGroupLogRepeatSec) {
        util::log("online: pvp group upkeep: drift side 0x%08X home 0x%08X (target 0x%08X); "
                  "re-applied, read back side 0x%08X home 0x%08X - %s",
                  side, home, target, side2, home2,
                  stuck ? "the set does not stick on this ped"
                        : "the re-apply took, so the game had restored it");
        g_lastGroupLogAt = now;
        g_lastGroupDriftSide = side;
        g_lastGroupDriftHome = home;
        g_lastGroupDriftStuck = stuck;
    }
}

// ---- PvP damage setup and the hitbox proxy (0.3.0) ------------------------------------------
// A reproduced ped that can take damage is in exactly one of three setups:
//   invincible  - effectiveInvincible(): no damage flows at all (stock 400 HP,
//                 SET_ENTITY_INVINCIBLE + cannot-be-damaged, as before 0.3.0);
//   buffer mode - the ped itself carries the damage, but on a kPvpHealthBuffer
//                 HP pool instead of the stock pool, so no single hit (a citizen
//                 model's critical-hit maths included) can kill it on this side.
//                 trackRemoteDamage() measures each drop, forwards it to the
//                 peer and tops the pool straight back up; the reproduction
//                 dies only when the peer's own player dies;
//   proxy mode  - the visual ped is scenery (invincible setup) and an invisible
//                 citizen-model ped standing in front of it - the hitbox -
//                 carries the damage in buffer mode instead (0.3.0 attached
//                 it to the visual; 0.5.1 places it per frame instead, see
//                 placeHitbox()). This is for models that cannot
//                 be targeted at all (the protagonist models of the field
//                 tests): the peer keeps their own look, the fight happens
//                 against the citizen body hidden inside it.
// proxyScenic says which side of the proxy split a *spawn* lands on: at spawn
// time the hitbox itself may not exist yet, so the spawn setup predicts from
// "proxy wanted and a citizen key is already acquired"; transitions on a live
// ped (applyVisualDamageMode) look at the hitbox that actually exists.
void applyDamageSetup(Ped p, bool proxyScenic) {
    if (!game::exists(p)) return;
    const engine::Handle h = toHandle(p);
    if (effectiveInvincible() || proxyScenic) {
        engine::entity::setHealth(h, 400);
        engine::entity::setInvincible(h, true);
        return;
    }
    // Buffer mode: raise both health pools (PED::SET_PED_MAX_HEALTH is the ped
    // pool; engine::entity::setHealth raises the entity pool the health getter
    // reads) and leave the ped fully damageable.
    PED::SET_PED_MAX_HEALTH(p, kPvpHealthBuffer);
    engine::entity::setHealth(h, kPvpHealthBuffer);
    engine::entity::setInvincible(h, false);
}

// Re-apply the visual ped's damage setup after a transition that changed which
// ped carries the damage (hitbox spawned / removed, invincibility toggled).
void applyVisualDamageMode() {
    if (!game::exists(g_remote)) return;
    applyDamageSetup(g_remote, hitboxProxyWanted() && game::exists(g_hitbox));
    g_remoteLastHp = -1;  // the setup may have changed the pool: re-baseline the delta tracker
}

// Remove the hitbox proxy, if any, and hand the damage back to the visual ped
// (a no-op for the visual when it is being deleted too: applyVisualDamageMode
// checks that it still exists). Called from every cleanup path that removes
// the visual, so the pair can never be left half-deleted. Safe to call every
// tick: with no hitbox in place it does nothing at all - in particular it does
// NOT re-apply the visual's damage setup, which would top its HP pool back up
// and re-baseline the damage tracker.
// The hitbox's working alpha (0.5.2): 128 while the Debug: Show Hitbox menu
// toggle is on (half-transparent, so its real position can be eyeballed), and
// 1 otherwise - invisible to the eye, but not 0: an entity at alpha 0 might
// drop out of hit detection altogether, which is one of the live suspects
// for the "lock-on tracks but the peer cannot be shot" field reports (the
// 0.5.1 offset alone did not clear it). Whether alpha 1 keeps the hitbox
// hittable where alpha 0 did not is a field-test question, like alpha 0
// itself was in 0.3.0.
int hitboxAlpha() { return g_cfg.debugShowHitbox ? 128 : 1; }

void deleteHitbox() {
    Ped p = g_hitbox;
    g_hitbox = Ped{};
    g_hitboxModel = 0;
    g_hitboxLastHp = -1;
    g_hitboxDirValid = false;
    g_hitboxAlphaApplied = -1;
    if (!game::exists(p)) return;
    // The hitbox is no longer attached (0.5.1), but the detach stays: it is a
    // no-op on an unattached ped and makes sure nothing this build - or an
    // older one in a mixed session - left pinned is deleted while attached.
    ENTITY::DETACH_ENTITY(p, TRUE, TRUE);
    jobs::post("Online: removing hitbox proxy", [p]() mutable {
        Ped x = p;
        game::deleteEntity(x);
    });
    applyVisualDamageMode();
}

// Set up a freshly created hitbox ped (its per-frame placement in front of
// the visual is placeHitbox()'s business, not the spawn setup's).
void setupHitboxPed(Ped p, Ped visual) {
    const engine::Handle h = toHandle(p);
    engine::entity::keep(h);
    // Same side washout as the visual (setupRemotePed): with PvP on the ped is a
    // neutral, damageable non-group-member; the PvP-off branch is unreachable
    // while the proxy is wanted, but mirrors the visual's setup for safety.
    if (g_cfg.pvpMode) {
        applyPvpUnlock(p);
    } else {
        const engine::Handle me = toHandle(game::me());
        engine::ped::setSide(h, engine::ped::side(me));
        engine::ped::ignoreEvents(h);
    }
    engine::ped::stripLaw(h);
    // The hitbox is the pair's damage carrier: buffer mode (see above).
    PED::SET_PED_MAX_HEALTH(p, kPvpHealthBuffer);
    engine::entity::setHealth(h, kPvpHealthBuffer);
    engine::entity::setInvincible(h, false);
    ENTITY::SET_ENTITY_VISIBLE(p, TRUE);
    ENTITY::SET_ENTITY_COLLISION(p, TRUE, TRUE, TRUE);
    ENTITY::FREEZE_ENTITY_POSITION(p, FALSE);
    engine::ped::clearTasks(h, false);
    // Invisible but present: alpha 1 since 0.5.2 (alpha 0 up to 0.5.1), and
    // deliberately NOT SET_ENTITY_VISIBLE (FALSE) - a fully invisible entity
    // is the variant most likely to drop out of targeting altogether. Alpha 0
    // itself carries the same suspicion (it may drop the ped out of hit
    // detection), which is why the working alpha is now 1: invisible to the
    // eye, but not the value most likely to be culled. 128 while the Debug:
    // Show Hitbox toggle is on. Whether any of these can be locked onto and
    // hit is a field-test question (0.3.0 report); the alpha route is the one
    // the design calls for, so it is what ships.
    ENTITY::SET_ENTITY_ALPHA(p, hitboxAlpha(), FALSE);
    g_hitboxAlphaApplied = hitboxAlpha();
    // No collision with the visual (two solid bodies on the same spot would
    // push each other apart) or with the local player (an invisible body must
    // never block their movement).
    ENTITY::SET_ENTITY_NO_COLLISION_ENTITY(p, visual, TRUE);
    ENTITY::SET_ENTITY_NO_COLLISION_ENTITY(visual, p, TRUE);
    Ped me = game::me();
    if (game::exists(me)) {
        ENTITY::SET_ENTITY_NO_COLLISION_ENTITY(p, me, TRUE);
        ENTITY::SET_ENTITY_NO_COLLISION_ENTITY(me, p, TRUE);
    }
    // No attach (0.5.1): 0.3.0 attached the hitbox to the visual with
    // ATTACH_ENTITY_TO_ENTITY (the simplest form the SDK declares - bone 0,
    // zero offset - there being no call anywhere in this repository to copy
    // an argument pattern from). The field test showed the cost of the zero
    // offset: hitbox and visual occupied the same coordinates, so the aim
    // raycast met the untargetable protagonist model first and the peer
    // still could not be shot. The hitbox is now placed by placeHitbox()
    // every frame instead, kHitboxForwardOffsetM in front of the visual
    // towards the local player; nothing here pins it any more.
}

// Spawn the hitbox proxy on the current visual ped (worker fiber: model load +
// create must wait for the game, exactly like spawnRemotePed). The citizen key
// comes from acquireGenericModel() - read from a real nearby human NPC, never
// guessed. Until a key exists the visual carries the damage itself (buffer
// mode); the tick's updateHitboxProxy() adds the hitbox the moment one can be
// built, and its completion flips the visual to scenery.
void spawnHitbox(double now) {
    if (g_hitboxSpawnBusy || !g_genericModelKey) return;
    if (!game::exists(g_remote) || game::exists(g_hitbox)) return;
    g_hitboxSpawnBusy = true;
    g_hitboxNextTryAt = now + 5.0;  // a failed attempt is not retried for a few seconds
    const uint64_t key = g_genericModelKey;
    const Ped visual = g_remote;
    const Vector3 pos = game::coords(visual);
    const float heading = game::heading(visual);
    if (!jobs::post("Online: hitbox proxy", [key, visual, pos, heading]() mutable {
        if (!game::loadModel(key, kModelLoadTimeoutMs) || !game::modelIsPed(key)) {
            game::releaseModel(key);
            g_hitboxSpawnBusy = false;
            // The visual may have been set up as scenery in expectation of this
            // hitbox: hand the damage back to it (buffer mode) until the retry.
            applyVisualDamageMode();
            util::log("online: hitbox proxy: citizen model 0x%016llX would not load; the visual keeps the damage",
                      (unsigned long long)key);
            return;
        }
        Ped p;
        const bool ok = game::createPed(key, pos, heading, &p);
        game::releaseModel(key);
        g_hitboxSpawnBusy = false;
        if (!ok || !game::exists(p)) {
            applyVisualDamageMode();  // same hand-back as the load failure above
            util::log("online: hitbox proxy: could not create the hitbox ped (model 0x%016llX)",
                      (unsigned long long)key);
            return;
        }
        if (!game::exists(visual) || visual != g_remote) {
            // The visual was rebuilt (or the session ended) while this job ran:
            // the hitbox belongs to the ped it was made for, so drop it.
            game::deleteEntity(p);
            return;
        }
        ENTITY::SET_ENTITY_AS_MISSION_ENTITY(p, TRUE, TRUE);
        setupHitboxPed(p, visual);
        g_hitbox = p;
        g_hitboxModel = key;
        g_hitboxLastHp = -1;  // fresh ped: HP tracking starts from its buffer pool
        applyVisualDamageMode();  // the visual is scenery from here on
        util::log("online: hitbox proxy spawned (model 0x%016llX, placed in front of the remote ped)",
                  (unsigned long long)key);
    })) {
        g_hitboxSpawnBusy = false;  // job queue full: try again next tick
    }
}

// Place the hitbox for this frame (0.5.1): in front of the visual ped,
// towards the local player - the side every shot and swing at the peer comes
// from on this machine - so the aim raycast and the bullets meet the
// damageable citizen body before the untargetable protagonist model behind
// it. The 0.3.0 attach put the hitbox on the visual's exact coordinates and
// the ray hit the visual first (field report: lock-on tracked, but the peer
// could not be shot). 0.5.1 shipped the offset alone, deliberately leaving
// the visual's collision on (whether SET_ENTITY_COLLISION(visual, FALSE)
// would drop the visual through the ground or freeze its gait cannot be
// decided from code); the 0.5.1 field test still could not shoot the peer,
// so 0.5.2 adds the collision switch as the Visual No Collision A/B toggle
// (applyVisualCollision(), below) - the ground question stays the field
// test's to answer.
// The offset direction is recomputed from the two positions every frame;
// while the local player stands (nearly) on the visual's spot no direction
// exists, so the last valid one is kept - and before the first one, the
// hitbox simply sits on the visual, as in 0.3.0, for that frame. Z is the
// visual's own: the hitbox shares its ground. The velocity is zeroed every
// frame (the Direct Lerp pattern) so gravity or a knock cannot accumulate
// between placements and drag the hitbox off the visual; the hitbox needs no
// gait of its own, so writing its position every frame costs nothing - the
// 0.1.9/0.1.10 lesson against per-frame placement was about the *visual's*
// walk cycle, which is never written here.
void placeHitbox() {
    if (!game::exists(g_hitbox) || !game::exists(g_remote)) return;
    const Vector3 vp = game::coords(g_remote);
    Ped me = game::me();
    if (game::exists(me)) {
        const Vector3 mp = game::coords(me);
        const float dx = mp.x - vp.x, dy = mp.y - vp.y;
        const float d = std::sqrt(dx * dx + dy * dy);
        if (d > 0.05f) {
            g_hitboxDirX = dx / d;
            g_hitboxDirY = dy / d;
            g_hitboxDirValid = true;
        }
    }
    float ox = 0.f, oy = 0.f;
    if (g_hitboxDirValid) {
        ox = g_hitboxDirX * kHitboxForwardOffsetM;
        oy = g_hitboxDirY * kHitboxForwardOffsetM;
    }
    ENTITY::SET_ENTITY_COORDS_NO_OFFSET(g_hitbox, game::vec(vp.x + ox, vp.y + oy, vp.z),
                                        FALSE, FALSE, FALSE, -1.0f);
    ENTITY::SET_ENTITY_VELOCITY(g_hitbox, game::vec(0.f, 0.f, 0.f));
    engine::entity::setHeading(toHandle(g_hitbox), game::heading(g_remote));
}

// Keep the hitbox proxy in step with the session, once per tick after
// applyRemote(): it exists only while the proxy is the damage path, the visual
// ped exists and the peer is on foot. Vehicle and riding transitions are also
// handled where they happen (applyRemote deletes the hitbox as they start);
// this is the spawn side plus the safety net for everything else (toggle off,
// the game dropping the hitbox, the hitbox dying despite its buffer).
void updateHitboxProxy(double now) {
    if (!hitboxProxyWanted() || !game::exists(g_remote) || g_remoteSpawnBusy) {
        deleteHitbox();
        return;
    }
    const bool peerInVeh = g_snapLast.valid &&
        (g_snapLast.s.flags & (netproto::kFlagInVehicle | netproto::kFlagRidingRemote)) != 0;
    if (peerInVeh || g_remoteInVeh || g_remoteRidingMine) {
        deleteHitbox();
        return;
    }
    if (game::exists(g_hitbox)) {
        if (PED::IS_PED_DEAD_OR_DYING(g_hitbox, FALSE)) {
            util::log("online: hitbox proxy died despite its buffer; respawning it");
            deleteHitbox();  // respawned below on a later tick
            return;
        }
        // Debug: Show Hitbox (0.5.2): the alpha follows the toggle, written
        // only when it changes (the spawn setup wrote the initial value).
        const int wantAlpha = hitboxAlpha();
        if (wantAlpha != g_hitboxAlphaApplied) {
            ENTITY::SET_ENTITY_ALPHA(g_hitbox, wantAlpha, FALSE);
            g_hitboxAlphaApplied = wantAlpha;
        }
        placeHitbox();  // 0.5.1: per-frame placement in front of the visual
        return;
    }
    if (!g_genericModelKey) return;  // visual-only until a citizen model is acquired
    if (now < g_hitboxNextTryAt) return;  // last attempt is still fresh (see spawnHitbox)
    spawnHitbox(now);
}

// Visual No Collision (0.5.2): an A/B test for the "lock-on tracks the peer
// but they cannot be shot" problem. The 0.5.1 hitbox offset (+0.35 m towards
// the local player) did not clear it in the field, so the next suspect is the
// protagonist-model visual itself intercepting the aim raycast / bullets from
// behind or around the hitbox. While the menu toggle is on, the hitbox proxy
// is the damage path and the peer is on foot, the visual's collision is
// switched off - SET_ENTITY_COLLISION with freecam.cpp's argument patterns
// (off: FALSE, FALSE, FALSE; on: TRUE, TRUE, FALSE - the only call pattern
// for this native in the repository) - so shots should pass through the
// visual model and reach the hitbox in front of it. Evaluated every tick
// from the desired state, so every transition restores it: toggle off, proxy
// off (or PvP / invincibility making the proxy unwanted), the peer boarding
// a vehicle or riding in mine, the ped being rebuilt (a fresh ped spawns
// with collision on - the bookkeeping is keyed to the ped it was applied to,
// and the delete/spawn paths also reset it) and disconnect (the ped is
// deleted). The open risk is the one the 0.5.1 report flagged: a
// collision-less ped might sink through the ground or lose its gait - that
// is exactly what this A/B is in the field to answer, and the toggle turns
// it back off.
void applyVisualCollision() {
    const bool peerInVeh = g_snapLast.valid &&
        (g_snapLast.s.flags & (netproto::kFlagInVehicle | netproto::kFlagRidingRemote)) != 0;
    const bool want = g_cfg.visualNoCollision && hitboxProxyWanted() &&
                      game::exists(g_remote) && !peerInVeh && !g_remoteInVeh &&
                      !g_remoteRidingMine;
    if (g_visualCollisionOff &&
        (!game::exists(g_remote) || g_remote != g_visualCollisionPed)) {
        // The ped the collision was switched off on is gone (deleted or
        // rebuilt): whatever stands there now spawned with collision on.
        g_visualCollisionOff = false;
    }
    if (want && !g_visualCollisionOff) {
        ENTITY::SET_ENTITY_COLLISION(g_remote, FALSE, FALSE, FALSE);
        g_visualCollisionOff = true;
        g_visualCollisionPed = g_remote;
        util::log("online: visual no collision: applied to the remote ped (Visual No Collision test)");
    } else if (!want && g_visualCollisionOff) {
        ENTITY::SET_ENTITY_COLLISION(g_remote, TRUE, TRUE, FALSE);
        g_visualCollisionOff = false;
        util::log("online: visual no collision: restored on the remote ped");
    }
}

// ---- remote entity lifecycle ---------------------------------------------------------------
void setupRemotePed(Ped p) {
    // coop.cpp setUp(), with "ours" always true: the remote ped is always one we made.
    const engine::Handle h = toHandle(p), me = toHandle(game::me());
    engine::entity::keep(h);
    // Side / events: with PvP off the ped joins the local player's relationship
    // group and ignores events, so the game treats it as a protected friendly (the
    // 0.1.4 behaviour). With PvP on, applyPvpUnlock() makes it a neutral,
    // targetable ped instead - and ignoreEvents is NOT called, because blocking
    // non-temporary events also blocks the hit reactions PvP needs.
    // stripLaw is not a relationship setting - it only stops police/guard models
    // from running law behaviour - so it stays in both modes.
    if (g_cfg.pvpMode) {
        applyPvpUnlock(p);
    } else {
        engine::ped::setSide(h, engine::ped::side(me));
        engine::ped::ignoreEvents(h);
    }
    engine::ped::stripLaw(h);
    ENTITY::SET_ENTITY_VISIBLE(p, TRUE);
    ENTITY::RESET_ENTITY_ALPHA(p);
    ENTITY::SET_ENTITY_COLLISION(p, TRUE, TRUE, TRUE);
    ENTITY::FREEZE_ENTITY_POSITION(p, FALSE);
    // Damage setup (0.3.0, see the damage-setup section above): invincible, HP
    // buffer, or - when the hitbox proxy is wanted and a citizen key is already
    // acquired, so the hitbox is about to be placed - scenery, with the
    // hitbox carrying the damage instead.
    applyDamageSetup(p, hitboxProxyWanted() && g_genericModelKey != 0);
    engine::ped::clearTasks(h, false);
}

void removeBlip() {
    if (g_blip) engine::blips::remove(g_blip);
    g_blip = 0;
    g_blipAttached = false;
}

void deleteRemoteEntities(bool keepBlip = false) {
    if (!keepBlip) removeBlip();
    deleteHitbox();  // the hitbox belongs to the visual: it goes with it (0.3.0)
    clearTrafficReplicas();  // traffic replicas belong to the session too (0.4.0)
    Ped p = g_remote;
    Vehicle v = g_remoteVeh;
    g_remote = Ped{};
    g_remoteVeh = Vehicle{};
    g_remoteModel = 0;
    g_remoteBuiltForKey = 0;
    g_remoteUsingFallback = false;
    g_remoteUsingGeneric = false;
    g_lastGroupDriftSide = g_lastGroupDriftHome = 0;
    g_lastGroupDriftStuck = false;
    g_remoteVehModel = 0;
    g_remoteInVeh = false;
    g_remoteVehState.reset();
    g_myVehState.reset();
    g_remoteVehExploded = false;
    g_myVehExploded = false;
    g_remoteRidingMine = false;
    g_remoteRideSeat = -2;
    g_localEnterRedirect = false;
    g_localEnterSeat = -2;
    g_remoteWeapon = 0;
    g_remoteStopped = false;
    g_peerSlowSince = 0;
    g_fullStop = false;
    g_directCleared = false;
    invalidateTaskIssue();
    g_visualCollisionOff = false;  // the ped it was applied to is going away (0.5.2)
    g_remoteLastHp = -1;
    g_attackActive = false;
    g_peerMeleeWas = false;
    if (game::exists(v)) {
        jobs::post("Online: removing remote vehicle", [v]() mutable {
            Vehicle x = v;
            game::deleteEntity(x);
        });
    }
    if (game::exists(p)) {
        engine::entity::setInvincible(toHandle(p), false);
        jobs::post("Online: removing remote player", [p]() mutable {
            Ped x = p;
            game::deleteEntity(x);
        });
    }
}

// Delete just the reproduced ped (vehicle and blip stay). Used when the ped is judged
// lost (fell out of the world): the lifecycle respawns it right after. The delete job is
// queued before the spawn job, and jobs run FIFO on the worker fiber.
void deleteRemotePedOnly() {
    deleteHitbox();  // belongs to the ped being dropped: it goes with it (0.3.0)
    Ped p = g_remote;
    g_remote = Ped{};
    g_remoteModel = 0;
    g_remoteBuiltForKey = 0;
    g_remoteUsingFallback = false;
    g_remoteUsingGeneric = false;
    g_lastGroupDriftSide = g_lastGroupDriftHome = 0;
    g_lastGroupDriftStuck = false;
    g_remoteRidingMine = false;
    g_remoteRideSeat = -2;
    g_remoteWeapon = 0;
    g_remoteStopped = false;
    g_peerSlowSince = 0;
    g_fullStop = false;
    g_directCleared = false;
    invalidateTaskIssue();
    g_visualCollisionOff = false;  // the ped it was applied to is going away (0.5.2)
    g_remoteLastHp = -1;
    g_attackActive = false;
    g_peerMeleeWas = false;
    if (game::exists(p)) {
        engine::entity::setInvincible(toHandle(p), false);
        jobs::post("Online: removing lost remote player", [p]() mutable {
            Ped x = p;
            game::deleteEntity(x);
        });
    }
}

// Spawn (or respawn, when the model changed) the remote ped at the snapshot position.
// Runs partly on the worker fiber: model load + create must wait for the game.
//
// Model fallback (0.1.2): if the peer's model key does not load within
// kModelLoadTimeoutMs (or is not a ped), the key is logged to ViceHook.log, remembered
// in g_failedModelKey, and the ped is built from the *local player's* model instead -
// that model is guaranteed to exist in this game. While the key stays failed, later
// (re)spawns go straight to the fallback. If the fallback itself fails, the key is
// blocked in g_spawnBlockedKey so no tick ever retries it; both memories clear when
// the peer's model key changes.
void spawnRemotePed(const netproto::Snapshot& s) {
    if (g_remoteSpawnBusy || !s.pedModelKey) return;
    const uint64_t key = s.pedModelKey;
    if (g_failedModelKey && g_failedModelKey != key) g_failedModelKey = 0;  // peer moved on
    if (g_spawnBlockedKey && g_spawnBlockedKey != key) g_spawnBlockedKey = 0;
    if (g_spawnBlockedKey == key) {
        g_remoteState = RemoteState::ModelFailed;
        return;
    }
    if (game::exists(g_remote) && g_remoteBuiltForKey == key) return;
    // Range gate: never spawn for a peer too far away - their area may not even be
    // loaded here, so the ped would fall through the ground. The lifecycle in tick()
    // spawns it once the peer is inside kSpawnRangeM.
    Ped me = game::me();
    const uint64_t fallbackKey = game::exists(me) ? game::modelOf(me) : 0;
    if (game::exists(me)) {
        const Vector3 mp = game::coords(me);
        const float mpArr[3] = {mp.x, mp.y, mp.z};
        if (dist3(mpArr, s.pos) > kSpawnRangeM) {
            g_remoteState = RemoteState::OutOfRange;
            return;
        }
    }
    const bool knownBad = g_failedModelKey == key;
    // Force Generic Ped Model (0.1.7): while the toggle is on and a citizen model
    // key has been acquired, the ped is built from that key instead of the peer's.
    // The hitbox proxy (0.3.0) takes priority when both are on: the visual then
    // keeps the peer's model and the citizen key goes to the hitbox instead.
    const uint64_t genericKey =
        (g_cfg.forceGenericModel && !hitboxProxyWanted() && g_genericModelKey && g_genericModelKey != key)
            ? g_genericModelKey : 0;
    deleteHitbox();  // a (re)build replaces the visual: its hitbox goes with it and is re-added by updateHitboxProxy()
    g_remoteSpawnBusy = true;
    g_remoteState = RemoteState::Spawning;
    const Vector3 pos = game::vec(s.pos[0], s.pos[1], s.pos[2]);
    const float heading = s.heading;
    const bool replacing = game::exists(g_remote);
    Ped old = g_remote;
    if (!jobs::post("Online: remote player", [key, fallbackKey, genericKey, knownBad, pos, heading, replacing, old]() mutable {
        if (replacing && game::exists(old)) game::deleteEntity(old);
        uint64_t useKey = key;
        bool fallback = false;
        bool generic = false;
        if (genericKey) {
            // The citizen model belongs to a ped already walking around in this
            // game, so it is loaded by definition; if it still will not load, fall
            // through to the peer's model (and its own fallback) below.
            if (game::loadModel(genericKey, kModelLoadTimeoutMs) && game::modelIsPed(genericKey)) {
                useKey = genericKey;
                generic = true;
            } else {
                game::releaseModel(genericKey);
                util::log("online: generic model 0x%016llX would not load; using the peer's model",
                          (unsigned long long)genericKey);
            }
        }
        if (!generic) {
            if (knownBad) {
                fallback = true;
                useKey = fallbackKey;
            } else if (!game::loadModel(key, kModelLoadTimeoutMs) || !game::modelIsPed(key)) {
                game::releaseModel(key);
                g_failedModelKey = key;
                util::log("online: remote ped model 0x%016llX failed to load within %d ms (or is not a ped); falling back to the local player's model",
                          (unsigned long long)key, kModelLoadTimeoutMs);
                fallback = true;
                useKey = fallbackKey;
            }
        }
        if (fallback) {
            if (!useKey || useKey == key || !game::loadModel(useKey, kModelLoadTimeoutMs) ||
                !game::modelIsPed(useKey)) {
                if (useKey && useKey != key) game::releaseModel(useKey);
                g_spawnBlockedKey = key;
                g_remoteState = RemoteState::ModelFailed;
                g_remoteSpawnBusy = false;
                util::log("online: fallback model 0x%016llX also failed for peer key 0x%016llX; not retrying until the peer's model changes",
                          (unsigned long long)useKey, (unsigned long long)key);
                return;
            }
        }
        Ped p;
        const bool ok = game::createPed(useKey, pos, heading, &p);
        game::releaseModel(useKey);
        g_remoteSpawnBusy = false;
        if (!ok || !game::exists(p)) {
            if (fallback) g_spawnBlockedKey = key;  // do not loop create attempts for this key
            g_remoteState = RemoteState::Lost;
            util::log("online: could not create the remote ped (model 0x%016llX%s)",
                      (unsigned long long)useKey, fallback ? ", fallback" : "");
            return;
        }
        ENTITY::SET_ENTITY_AS_MISSION_ENTITY(p, TRUE, TRUE);
        setupRemotePed(p);
        g_remote = p;
        g_remoteModel = useKey;
        g_remoteBuiltForKey = key;
        g_remoteUsingFallback = fallback;
        g_remoteUsingGeneric = generic;
        g_remoteState = fallback ? RemoteState::Fallback : RemoteState::Ok;
        g_remoteWeapon = 0;
        g_remoteStopped = false;
        g_directCleared = false;
        invalidateTaskIssue();
        g_visualCollisionOff = false;  // a fresh ped spawns with collision on (0.5.2)
        g_remoteRidingMine = false;
        g_remoteRideSeat = -2;
        g_remoteLastHp = -1;  // fresh ped: HP tracking restarts from its full health
        g_attackActive = false;
        g_peerMeleeWas = false;
        removeBlip();  // re-attach to the new ped on the next tick
        util::log("online: remote player spawned (model 0x%016llX%s%s)", (unsigned long long)useKey,
                  generic ? ", generic (Force Generic Ped Model)"
                          : fallback ? ", fallback for the peer's model" : "",
                  (hitboxProxyWanted() && g_genericModelKey)
                      ? ", hitbox proxy visual (its damage rides on the invisible hitbox)"
                      : "");
    })) {
        g_remoteSpawnBusy = false;  // job queue full: try again next tick
        g_remoteState = RemoteState::None;
    }
}

// Force Generic Ped Model (0.1.7): while the toggle is on, find an ordinary citizen
// model to build the remote ped from. The key is never guessed - it is read at
// runtime from a real NPC nearby (game::nearbyPeds excludes the local player and
// player peds; our own reproduction and any ped already using the peer's model are
// skipped, since reusing either would defeat the test). Only human peds count:
// the 0.1.9 field test caught the scan picking up a bird (an a_c_* animal model),
// so non-humans are filtered out with IS_PED_HUMAN (0.1.10) - which also means a
// key is only ever cached after passing the human check, and the key itself is
// a runtime-only value (never written to online.ini), so nothing stale can be
// picked up from an older build. Scans are throttled to once a second and stop
// once a key is cached. Until then the peer's own model is used; the moment a
// key is acquired, a ped built from the peer's model is rebuilt from the citizen
// model, so the toggle takes effect mid-session.
void acquireGenericModel(double now) {
    // The citizen key feeds two features: Force Generic Ped Model (the visual
    // itself is built from it) and the hitbox proxy (0.3.0, an invisible second
    // ped built from it). Either one being on is enough to scan for a key.
    if ((!g_cfg.forceGenericModel && !g_cfg.hitboxProxy) || g_genericModelKey) return;
    if (now - g_lastGenericScanAt < 1.0) return;
    g_lastGenericScanAt = now;
    const uint64_t peerKey = g_snapLast.valid ? g_snapLast.s.pedModelKey : 0;
    for (const Ped& p : game::nearbyPeds(60.f, 32)) {
        if (!game::exists(p) || p == g_remote) continue;
        if (!PED::IS_PED_HUMAN(p)) continue;  // animals (a_c_* birds etc.) are not citizens
        const uint64_t k = game::modelOf(p);
        if (!k || k == peerKey) continue;
        g_genericModelKey = k;
        util::log("online: citizen model 0x%016llX acquired from a nearby ped (generic model / hitbox proxy)",
                  (unsigned long long)k);
        // Rebuild from the citizen model only for Force Generic itself - and
        // only when the hitbox proxy is not taking over, since the proxy keeps
        // the peer's model on the visual and uses the key for the hitbox.
        if (g_cfg.forceGenericModel && !hitboxProxyWanted() && game::exists(g_remote) &&
            !g_remoteUsingGeneric)
            deleteRemotePedOnly();
        return;
    }
}

void spawnRemoteVehicle(const netproto::Snapshot& s) {
    if (g_remoteVehSpawnBusy || !s.vehModelKey) return;
    if (game::exists(g_remoteVeh) && g_remoteVehModel == s.vehModelKey) return;
    g_remoteVehSpawnBusy = true;
    const uint64_t key = s.vehModelKey;
    const Vector3 pos = game::vec(s.vehPos[0], s.vehPos[1], s.vehPos[2]);
    const float heading = s.heading;
    Vehicle old = g_remoteVeh;
    const bool replacing = game::exists(old);
    jobs::post("Online: remote vehicle", [key, pos, heading, replacing, old]() mutable {
        if (replacing && game::exists(old)) game::deleteEntity(old);
        if (!game::loadModel(key, kModelLoadTimeoutMs) || !game::modelIsVehicle(key)) {
            game::releaseModel(key);
            g_remoteVehSpawnBusy = false;
            util::log("online: remote vehicle model 0x%016llX is not a vehicle this build can make",
                      (unsigned long long)key);
            return;
        }
        Vehicle v;
        const bool ok = game::createVehicle(key, pos, heading, &v);
        game::releaseModel(key);
        g_remoteVehSpawnBusy = false;
        if (!ok || !game::exists(v)) {
            util::log("online: could not create the remote vehicle (ViceHook.log)");
            return;
        }
        ENTITY::SET_ENTITY_AS_MISSION_ENTITY(v, TRUE, TRUE);
        g_remoteVeh = v;
        g_remoteVehModel = key;
        g_remoteVehExploded = false;  // a fresh reproduction can explode again (0.4.0)
        // Put the driver straight into the driver's seat (warp style, as in coop's fallback).
        if (game::exists(g_remote)) engine::ped::putInVehicle(toHandle(g_remote), toHandle(v), -1);
        util::log("online: remote vehicle spawned (model 0x%016llX)", (unsigned long long)key);
    });
}

void dropRemoteVehicle() {
    // MVP choice: the reproduced vehicle is deleted when the peer gets out. Keeping it
    // would leave an unowned duplicate of a vehicle the peer may drive away in their own
    // game a moment later, and two copies of "the same" car would then diverge. Deleting
    // is the simple, non-diverging option; the peer's next drive spawns a fresh one.
    Vehicle v = g_remoteVeh;
    g_remoteVeh = Vehicle{};
    g_remoteVehModel = 0;
    g_remoteInVeh = false;
    g_remoteVehState.reset();
    g_remoteVehExploded = false;
    g_localEnterRedirect = false;
    g_localEnterSeat = -2;
    if (game::exists(v)) {
        // Passenger sync (0.2.0): the local player may be riding in this copy (they
        // got in with the ordinary enter control). Start their exit before the
        // delete job runs - deleting a vehicle with the player still inside is
        // not a state worth testing.
        Ped me = game::me();
        if (game::exists(me)) {
            const engine::Handle mh = toHandle(me);
            if (engine::ped::inAnyVehicle(mh) && engine::ped::vehicleUsing(mh) == toHandle(v))
                engine::ped::leaveVehicle(mh);
        }
        jobs::post("Online: removing remote vehicle", [v]() mutable {
            Vehicle x = v;
            game::deleteEntity(x);
        });
    }
}

// ---- connection control ----------------------------------------------------------------------
// Reset ALL session-scoped state on this side (0.2.1). Called on every path that
// ends a session (disconnect: manual, timeout, peer BYE) and on every path that
// starts one (onConnected, and the host's reconnect takeover in pollNet), so no
// path can leak the old session into the new one.
//
// The leak this fixes: g_lastSnapSeq was never reset anywhere. pollNet accepts a
// snapshot only when its seq is greater than g_lastSnapSeq, so after a reconnect
// - where the peer's seq counters restart at 1 - every new snapshot was judged
// "stale" against the old session's last seq and dropped forever. The reproduced
// ped then only ever existed from the HELLO/WELCOME seed spawn (which places it
// at the *local* player's position) and never moved again: the field report
// "after reconnecting, the other player stands in a completely wrong place and
// nothing is reflected any more". The same applied to the sender-side velocity
// derivation (a new session's first snapshot inherited the old session's last
// position and produced a bogus velocity) and to assorted timers and trackers
// below. Entity handles are NOT touched here: deleteRemoteEntities() owns those
// (and already resets the per-ped trackers tied to the deleted entities).
// g_genericModelKey deliberately survives: it is a citizen model key read from
// this game world, not from the session, so it stays valid across reconnects.
void resetSessionState() {
    // Received-snapshot interpolation state and its seq baseline.
    g_snapPrev.valid = g_snapLast.valid = false;
    g_lastSnapSeq = 0;
    // Sender-side velocity derivation (position deltas of *this* player).
    g_prevPos = Vector3{};
    g_prevPosAt = 0;
    g_prevVehPos = Vector3{};
    g_prevVehPosAt = 0;
    // Send / ping timers.
    g_lastSnapSentAt = 0;
    g_lastPingSentAt = 0;
    g_pingSentTick = 0;
    g_pingMs = -1;
    // Walk-task issue state (the X/Y half was not reset by deleteRemoteEntities).
    g_lastTaskX = 0;
    g_lastTaskY = 0;
    invalidateTaskIssue();  // the direction / stall halves (0.5.2)
    // Full-stop state (0.5.1): a new session's first slow sample starts a
    // fresh streak, and no ped is born settled.
    g_peerSlowSince = 0;
    g_fullStop = false;
    // PvP playback / attribution timers.
    g_attackUntil = 0;
    g_lastShotFxAt = 0;
    g_lastLocalAttackAt = 0;
    g_lastGroupCheckAt = 0;
    g_lastGroupLogAt = 0;
    // Passenger-sync local enter redirect timers (flags/seat are entity state,
    // reset by deleteRemoteEntities / dropRemoteVehicle).
    g_localEnterAt = 0;
    g_localEnterLostAt = 0;
    // Model memories and lifecycle/debug state.
    g_failedModelKey = 0;
    g_spawnBlockedKey = 0;
    g_remoteOutOfRange = false;
    g_remoteState = RemoteState::None;
    g_syncState = SyncState::Idle;
    g_dbgErrM = 0;
    g_dbgPeerSpeed = 0;
    g_dbgPeerDistM = 0;
    g_lastGenericScanAt = 0;
    // Host-authoritative sync: a fresh session re-syncs clock and weather.
    g_clockSynced = false;
    g_weatherSynced = false;
    g_weatherApplied = 0;
    g_warned = false;
    // Vehicle damage sync (0.4.0): the explosion watch starts over, and the
    // applied-state trackers forget the old session's vehicles (the entity
    // check in applyVehicleState would catch a mismatch anyway).
    g_myLastVehicle = Vehicle{};
    g_myVehExplodeSent = false;
    g_remoteVehState.reset();
    g_myVehState.reset();
    g_remoteVehExploded = false;
    g_myVehExploded = false;
    // Traffic sync (0.4.0): the host's slot table and the client's list
    // bookkeeping start over with the session (the replicas themselves are
    // deleteRemoteEntities' business, like the other reproduced entities).
    g_hostTraffic.clear();
    g_lastTrafficSentAt = 0;
    g_lastTrafficAt = 0;
    g_lastTrafficSeq = 0;
}

// ---- loopback test bot (0.5.0) -------------------------------------------------------------
// The bot (bot.cpp) is a protocol-only UDP endpoint on 127.0.0.1; starting one
// is: start the endpoint, then join it through the ordinary client path, so a
// bot session is indistinguishable from a real one everywhere below the menu.
// Its log lines are drained here, on the game thread (the bot thread never
// logs itself).
void drainBotLogs() {
    std::string line;
    while (bot::pollLog(&line)) util::log("%s", line.c_str());
}

void startBot(bot::Mode mode);  // defined below (it calls startJoin)

void disconnect(bool notifyPeer, const char* why) {
    // A running test bot belongs to the session being ended, whatever state
    // the session itself is in: stop it first (its last log lines are drained
    // right after), so no orphan endpoint survives a Disconnect - and picking
    // a bot menu entry while one is already running restarts it below with a
    // fresh session.
    bot::stop();
    drainBotLogs();
    if (g_state == State::Off) return;
    if (notifyPeer && net::running()) {
        net::sendEvent(netproto::EventKind::Bye, 0, 0);
        net::sendBye();
    }
    net::stop();
    deleteRemoteEntities();
    resetSessionState();
    g_state = State::Off;
    g_isHost = false;
    g_peerName.clear();
    if (why) util::notify("Online: %s", why);
    util::log("online: disconnected (%s)", why ? why : "-");
}

void startHost() {
    if (!g_cfgLoaded) loadCfg();
    disconnect(false, nullptr);
    std::string err;
    if (!net::startHost(uint16_t(g_cfg.hostPort), &err)) {
        util::notify("Online: could not host on port %d (%s)", g_cfg.hostPort, err.c_str());
        return;
    }
    g_isHost = true;
    g_state = State::Listening;
    g_lastRecvAt = util::now();
    util::notify("Online: hosting on UDP %d - waiting for a player to join", g_cfg.hostPort);
}

void startJoin(const std::string& ip, int port) {
    if (!g_cfgLoaded) loadCfg();
    disconnect(false, nullptr);
    std::string err;
    if (!net::startClient(ip, uint16_t(port), &err)) {
        util::notify("Online: could not connect to %s:%d (%s)", ip.c_str(), port, err.c_str());
        return;
    }
    g_cfg.joinIp = ip;
    g_cfg.joinPort = port;
    saveCfg();
    g_isHost = false;
    g_state = State::Connecting;
    g_connectAt = util::now();
    g_helloTries = 0;
    g_lastHelloAt = 0;
    util::notify("Online: joining %s:%d ...", ip.c_str(), port);
}

void startBot(bot::Mode mode) {
    if (!g_cfgLoaded) loadCfg();
    uint16_t port = kBotPortDefault;
    if (port == uint16_t(g_cfg.hostPort)) port = uint16_t(kBotPortDefault + 1);
    // Join first, bot second: startJoin disconnects whatever is running
    // (including a previous bot - so re-picking a bot menu entry restarts it
    // with a fresh session), and the client's HELLO retransmits (0.5 s apart,
    // ~7 s of patience) easily cover the moment the endpoint appears below.
    // startJoin also remembers the target as the Join IP default (online.ini);
    // the bot's loopback address is not the player's real default, so put
    // theirs back afterwards.
    const std::string keepIp = g_cfg.joinIp;
    const int keepPort = g_cfg.joinPort;
    startJoin("127.0.0.1", int(port));
    if (g_state != State::Connecting) return;  // the join itself failed (already reported)
    g_cfg.joinIp = keepIp;
    g_cfg.joinPort = keepPort;
    saveCfg();
    std::string err;
    if (!bot::start(mode, port, &err)) {
        util::notify("Online: could not start the test bot (%s)", err.c_str());
        disconnect(false, nullptr);
        return;
    }
    util::log("online: loopback test bot started (%s) on 127.0.0.1:%u",
              mode == bot::Mode::Mirror ? "Mirror Bot" : "Patrol Bot", unsigned(port));
    util::notify("Online: test bot started - joining it on 127.0.0.1:%u", unsigned(port));
    drainBotLogs();
}

void onConnected(const std::string& peerName) {
    // A fresh session starts from a clean slate (0.2.1): no interpolation state,
    // no seq baseline, no sync trackers may survive from a previous session -
    // see resetSessionState() for the reconnect bug that made this necessary.
    // (The reproduced entities, if any, are the caller's business: the host's
    // reconnect takeover deletes them before this runs.)
    resetSessionState();
    g_state = State::Connected;
    g_peerName = peerName.empty() ? "Player 2" : peerName;
    g_lastRecvAt = util::now();
    util::notify("Online: connected to %s", g_peerName.c_str());
    util::log("online: connected, peer '%s', session %u", g_peerName.c_str(), net::sessionId());
}

// ---- weather ---------------------------------------------------------------------------------
// The sender's current weather as a type hash. GET_CURR_WEATHER_STATE writes the
// previous and the incoming weather hashes plus the blend factor between them through
// out pointers; this SDK types its parameters as Any (one raw cell), so the pointers
// go through as integer cells. No code in the base mod reads the weather back, so if
// the call leaves both hashes at 0 (or returns the hash of neither side), fall back to
// GET_NEXT_WEATHER_TYPE_HASH_NAME, which names the weather being transitioned to.
uint32_t currentWeatherHash() {
    Hash prev = 0, next = 0;
    float blend = 0.f;
    MISC::GET_CURR_WEATHER_STATE(Any(uintptr_t(&prev)), Any(uintptr_t(&next)), Any(uintptr_t(&blend)));
    uint32_t h = (blend >= 0.5f && next) ? uint32_t(next) : uint32_t(prev);
    if (!h) h = uint32_t(next);
    if (!h) h = uint32_t(MISC::GET_NEXT_WEATHER_TYPE_HASH_NAME());
    return h;
}

// ---- vehicle damage state (0.4.0) -------------------------------------------------------------
// Scan a vehicle's damage into the wire encoding: burst tyres and broken
// windows as bit masks over indices 0..7, plus the engine health. Every query
// is a real native of this build (IS_VEHICLE_TYRE_BURST / IS_VEHICLE_WINDOW_INTACT
// / GET_VEHICLE_ENGINE_HEALTH - re-checked against natives.h for this change).
// Door damage is deliberately not part of this: the SDK has SET_VEHICLE_DOOR_BROKEN
// but no query that reads a door's damaged state back, so there is nothing
// truthful to send.
void scanVehicleDamage(Entity ve, uint8_t* tyreMask, uint8_t* windowMask, int* engineHealth) {
    uint8_t tm = 0, wm = 0;
    for (int w = 0; w < 8; ++w) {
        if (VEHICLE::IS_VEHICLE_TYRE_BURST(ve, w, FALSE)) tm |= uint8_t(1u << w);
        if (!VEHICLE::IS_VEHICLE_WINDOW_INTACT(ve, w)) wm |= uint8_t(1u << w);
    }
    *tyreMask = tm;
    *windowMask = wm;
    const float eh = VEHICLE::GET_VEHICLE_ENGINE_HEALTH(ve);
    *engineHealth = int(std::max(-32768.f, std::min(32767.f, eh)));
}

// Apply a received damage state to the vehicle that represents the sender's
// vehicle in *this* game (their reproduced vehicle, my own vehicle while the
// peer rides in it, or a traffic replica). Only differences against the
// applied state are written, and the engine health only when it drifted past
// kVehEngineApplyThreshold - nothing here runs per frame on an unchanged car.
// The smoke / fire stages are not set directly: they follow the engine health
// the game itself computes from, so matching the health reproduces them.
void applyVehicleState(Vehicle v, uint8_t tyreMask, uint8_t windowMask, int engineHealth,
                       VehStateApplied* st) {
    if (!game::exists(v)) return;
    if (st->entA != v.a || st->entB != v.b) {
        const uint64_t a = v.a, b = v.b;
        st->reset();
        st->entA = a;
        st->entB = b;
    }
    // A full repair on the sender's side (windows were broken here, both masks
    // are clear now) can only be mirrored whole: SET_VEHICLE_FIXED restores
    // tyres, windows and health at once. A single window cannot be restored on
    // its own - no native in this build does that - so partial window repairs
    // simply stay broken here until the vehicle is rebuilt.
    if (st->window != 0 && windowMask == 0 && tyreMask == 0) {
        VEHICLE::SET_VEHICLE_FIXED(v);
        st->tyre = 0;
        st->window = 0;
        st->engineValid = false;  // the fix reset the health too: re-apply below
    }
    for (int w = 0; w < 8; ++w) {
        const uint8_t bit = uint8_t(1u << w);
        const bool want = (tyreMask & bit) != 0;
        const bool have = (st->tyre & bit) != 0;
        if (want && !have)
            VEHICLE::SET_VEHICLE_TYRE_BURST(v, w, TRUE, kTyreBurstStrength);
        else if (!want && have)
            VEHICLE::SET_VEHICLE_TYRE_FIXED(v, w);
        if (want) st->tyre |= bit; else st->tyre &= uint8_t(~bit);
    }
    for (int w = 0; w < 8; ++w) {
        const uint8_t bit = uint8_t(1u << w);
        if ((windowMask & bit) && !(st->window & bit)) {
            VEHICLE::REMOVE_VEHICLE_WINDOW(v, w);
            st->window |= bit;
        }
    }
    if (!st->engineValid || std::abs(engineHealth - st->engine) > kVehEngineApplyThreshold) {
        VEHICLE::SET_VEHICLE_ENGINE_HEALTH(v, float(engineHealth));
        st->engine = engineHealth;
        st->engineValid = true;
    }
}

void applySnapshotVehicleState(Vehicle v, const netproto::Snapshot& s, VehStateApplied* st) {
    if (!(s.vehStateFlags & netproto::kVehStateValid)) return;
    applyVehicleState(v, s.vehTyreMask, s.vehWindowMask, int(s.vehEngineHealth), st);
}

// ---- explosion sync (0.4.0) -------------------------------------------------------------------
// Watch the last vehicle *I* drove (never the peer's reproduction: its death is
// the peer's own business and arrives through their watch). When it dies, tell
// the peer once - reliably, via EVENT - so the entity representing that vehicle
// on their side explodes too. The vehicle is remembered past getting out: a car
// I parked and walked away from can still be blown up, and while I am out of it
// my snapshots carry no vehicle block at all, so the EVENT is the only channel
// that can carry the news.
void watchLocalVehicleExplosion() {
    Ped me = game::me();
    if (game::exists(me)) {
        const engine::Handle mh = toHandle(me);
        if (engine::ped::inAnyVehicle(mh)) {
            const Vehicle v = toEntity(engine::ped::vehicleUsing(mh));
            // The peer's reproduced vehicle is excluded: I may be riding in it
            // as a passenger, but it is their car, not mine.
            if (game::exists(v) && !(game::exists(g_remoteVeh) && v == g_remoteVeh) &&
                v != g_myLastVehicle) {
                g_myLastVehicle = v;
                g_myVehExplodeSent = false;
            }
        }
    }
    if (!game::exists(g_myLastVehicle)) {
        g_myLastVehicle = Vehicle{};
        return;
    }
    if (!g_myVehExplodeSent && ENTITY::IS_ENTITY_DEAD(g_myLastVehicle)) {
        g_myVehExplodeSent = true;
        net::sendEvent(netproto::EventKind::VehicleExploded, 0, 0);
        util::log("online: my vehicle died; told the peer to explode their copy of it");
    }
}

// ---- nearby traffic sync (0.4.0) ----------------------------------------------------------------
// Host-authoritative ambient *vehicle* sync (peds are out of scope). The host
// lists the ambient vehicles around itself - at most kMaxTrafficVehicles
// within kTrafficRadiusM - about 7 times a second in a dedicated TRAFFIC
// message; the client, with Sync Nearby Traffic on, suppresses its own
// ambient traffic (SET_VEHICLE_DENSITY_MULTIPLIER_THIS_FRAME(0) every frame
// while active) and reproduces the host's list instead, so both players see
// the same cars in the same places instead of a car "suddenly appearing" when
// the other player drives into view. It runs only while the two players are
// within kTrafficHostRangeM of each other; past that the client deletes its
// replicas, stops suppressing, and its own traffic returns (and the host
// stops sending, which the client also notices as stale lists). Reproduction
// is a simplified version of the player-vehicle path: interpolate the two
// newest samples, extrapolate briefly, snap past kVehSnapDistanceM, nudge by
// velocity below it. Strict collision/AI fidelity is out of scope - the
// replicas only have to *look* like the host's traffic. Slot ids live in
// their own namespace (the TRAFFIC message), so they can never collide with
// the peer's own vehicle (g_remoteVeh), which is excluded from the list.
void deleteTrafficReplica(int slot) {
    TrafficReplica& r = g_trafficReplicas[slot];
    Vehicle v = r.veh;
    r.veh = Vehicle{};
    r.model = 0;
    r.state.reset();
    r.t0 = r.t1 = 0;
    r.lastSeenAt = 0;
    r.present = false;
    if (game::exists(v)) {
        jobs::post("Online: removing traffic vehicle", [v]() mutable {
            Vehicle x = v;
            game::deleteEntity(x);
        });
    }
}

void clearTrafficReplicas() {
    ++g_trafficGen;  // spawn jobs still in flight belong to the old generation
    for (int slot = 0; slot < netproto::kMaxTrafficVehicles; ++slot) deleteTrafficReplica(slot);
    g_trafficActive = false;
}

// Spawn one traffic replica (worker fiber: model load + create must wait for
// the game, exactly like spawnRemoteVehicle).
void spawnTrafficReplica(int slot, const netproto::TrafficVehicle& e) {
    TrafficReplica& r = g_trafficReplicas[slot];
    r.spawnBusy = true;
    const uint64_t key = e.modelKey;
    const Vector3 pos = game::vec(e.pos[0], e.pos[1], e.pos[2]);
    const float heading = e.heading;
    const uint32_t gen = g_trafficGen;
    if (!jobs::post("Online: traffic vehicle", [slot, key, pos, heading, gen]() mutable {
        TrafficReplica& rr = g_trafficReplicas[slot];
        rr.spawnBusy = false;
        if (!game::loadModel(key, kModelLoadTimeoutMs) || !game::modelIsVehicle(key)) {
            game::releaseModel(key);
            util::log("online: traffic sync: model 0x%016llX is not a vehicle this build can make",
                      (unsigned long long)key);
            return;
        }
        Vehicle v;
        const bool ok = game::createVehicle(key, pos, heading, &v);
        game::releaseModel(key);
        if (!ok || !game::exists(v)) return;
        if (gen != g_trafficGen || rr.lastSeenAt <= 0) {
            // The session (or the sync) ended, or the slot was dropped from
            // the host's list, while this job ran: the replica belongs to a
            // state nobody tracks any more, so drop it instead of adopting it.
            game::deleteEntity(v);
            return;
        }
        ENTITY::SET_ENTITY_AS_MISSION_ENTITY(v, TRUE, TRUE);
        rr.veh = v;
        rr.model = key;
        rr.state.reset();
    })) {
        r.spawnBusy = false;  // job queue full: the next list retries
    }
}

// Take one received list into the replica table (client, script fiber).
void ingestTrafficList(const netproto::Traffic& t, double now) {
    for (auto& r : g_trafficReplicas) r.present = false;
    const int count = std::min<int>(int(t.count), netproto::kMaxTrafficVehicles);
    for (int i = 0; i < count; ++i) {
        const netproto::TrafficVehicle& e = t.vehicles[i];
        if (e.slot >= netproto::kMaxTrafficVehicles || !e.modelKey) continue;
        TrafficReplica& r = g_trafficReplicas[e.slot];
        // The host freed and reused this slot for a different car: drop the
        // old replica first, so the samples below seed a fresh pair for the
        // new car instead of interpolating from the old one's position.
        if (game::exists(r.veh) && r.model != e.modelKey) deleteTrafficReplica(e.slot);
        r.present = true;
        r.lastSeenAt = now;
        // Shift the sample pair (the first sample seeds both halves).
        if (r.t1 > 0) {
            for (int k = 0; k < 3; ++k) r.p0[k] = r.p1[k];
            r.t0 = r.t1;
        } else {
            for (int k = 0; k < 3; ++k) r.p0[k] = e.pos[k];
            r.t0 = now;
        }
        for (int k = 0; k < 3; ++k) r.p1[k] = e.pos[k];
        r.t1 = now;
        for (int k = 0; k < 3; ++k) r.vel[k] = e.vel[k];
        r.heading = e.heading;
        r.engine = int(e.engineHealth);
        r.tyre = e.tyreMask;
        r.window = e.windowMask;
        if (!game::exists(r.veh) && !r.spawnBusy) spawnTrafficReplica(e.slot, e);
    }
}

// Move every live replica towards its sampled target (client, while active).
void updateTrafficReplicas(double now) {
    const double delay = std::max(0, g_cfg.interpDelayMs) / 1000.0;
    const double t = now - delay;
    for (int slot = 0; slot < netproto::kMaxTrafficVehicles; ++slot) {
        TrafficReplica& r = g_trafficReplicas[slot];
        if (!r.present && r.lastSeenAt > 0 && now - r.lastSeenAt > kTrafficSlotGraceSec) {
            deleteTrafficReplica(slot);  // gone from the host's list for good
            continue;
        }
        if (!game::exists(r.veh) || r.t1 <= 0) continue;
        float target[3];
        // Velocity is only trusted inside the extrapolation window; past it
        // the target freezes and the nudge below uses zero velocity, so a
        // stale replica parks instead of driving off on its own.
        const bool stale = (t - r.t1) > kDeadReckonMaxSec;
        if (r.t0 > 0 && r.t0 < r.t1 && t < r.t1) {
            const double span = r.t1 - r.t0;
            float a = span > 0.0001 ? float((t - r.t0) / span) : 1.f;
            if (a < 0) a = 0;
            if (a > 1) a = 1;
            for (int i = 0; i < 3; ++i) target[i] = r.p0[i] + (r.p1[i] - r.p0[i]) * a;
        } else {
            double extra = t - r.t1;
            if (extra < 0) extra = 0;
            if (extra > kDeadReckonMaxSec) extra = kDeadReckonMaxSec;
            for (int i = 0; i < 3; ++i)
                target[i] = r.p1[i] + (stale ? 0.f : r.vel[i]) * float(extra);
        }
        const Vector3 vp = game::coords(r.veh);
        const float curPos[3] = {vp.x, vp.y, vp.z};
        const float err = dist3(curPos, target);
        // Heading: keep the replica's current pitch/roll and replace only the
        // yaw component - rotation z is the heading component in this build
        // (vehicles.cpp's Flip Upright reads GET_ENTITY_ROTATION and keeps
        // exactly r.z while levelling the car).
        Vector3 rot = ENTITY::GET_ENTITY_ROTATION(r.veh, 2);
        rot.z = r.heading;
        ENTITY::SET_ENTITY_ROTATION(r.veh, rot, 2, TRUE);
        if (err > kVehSnapDistanceM) {
            ENTITY::SET_ENTITY_COORDS_NO_OFFSET(r.veh, game::vec(target[0], target[1], target[2]),
                                                FALSE, FALSE, FALSE, -1.0f);
        } else {
            const float vx = stale ? 0.f : r.vel[0];
            const float vy = stale ? 0.f : r.vel[1];
            const float vz = stale ? 0.f : r.vel[2];
            ENTITY::SET_ENTITY_VELOCITY(r.veh, game::vec(vx + (target[0] - vp.x) * 4.f,
                                                         vy + (target[1] - vp.y) * 4.f,
                                                         vz + (target[2] - vp.z) * 4.f));
        }
        // The host's damage state for this car (burst tyres, windows, engine
        // health) rides along in the list and is applied like the player's.
        applyVehicleState(r.veh, r.tyre, r.window, r.engine, &r.state);
    }
}

// Build and send one traffic list (host, script fiber).
void sendTrafficList(double now) {
    if (!g_isHost || !g_cfg.syncTraffic) return;
    if (now - g_lastTrafficSentAt < kTrafficSendSec) return;
    if (!g_snapLast.valid) return;
    Ped me = game::me();
    if (!game::exists(me)) return;
    const Vector3 mp = game::coords(me);
    const float mpArr[3] = {mp.x, mp.y, mp.z};
    // Bandwidth and sense: shared traffic only matters while the players are
    // near each other. Past the range the client drops its replicas anyway
    // (and reads the silence as the sync switching off).
    if (dist3(mpArr, g_snapLast.s.pos) > kTrafficHostRangeM) return;
    g_lastTrafficSentAt = now;

    // Candidates: ambient vehicles around me, nearest first (game::nearbyVehicles
    // already leaves out the vehicle I am in). Excluded on top: the peer's
    // reproduced vehicle - it is the peer's car, synced by the snapshot path,
    // not traffic (the reproduced ped's vehicle *is* that car, so one check
    // covers both).
    std::vector<Vehicle> cands;
    for (const Vehicle& v : game::nearbyVehicles(kTrafficRadiusM, kTrafficEnumerateMax)) {
        if (!game::exists(v)) continue;
        if (game::exists(g_remoteVeh) && v == g_remoteVeh) continue;
        cands.push_back(v);
    }
    // Reconcile the slot table: slots whose vehicle left the candidate set are
    // freed; new vehicles take the lowest free slot, nearest first.
    for (size_t i = 0; i < g_hostTraffic.size();) {
        bool alive = false;
        for (const Vehicle& v : cands)
            if (v == g_hostTraffic[i].veh) { alive = true; break; }
        if (!alive) g_hostTraffic.erase(g_hostTraffic.begin() + i);
        else ++i;
    }
    for (const Vehicle& v : cands) {
        if (int(g_hostTraffic.size()) >= netproto::kMaxTrafficVehicles) break;
        bool have = false;
        for (const auto& hs : g_hostTraffic)
            if (hs.veh == v) { have = true; break; }
        if (have) continue;
        bool used[netproto::kMaxTrafficVehicles] = {};
        for (const auto& hs : g_hostTraffic)
            if (hs.slot >= 0 && hs.slot < netproto::kMaxTrafficVehicles) used[hs.slot] = true;
        int slot = -1;
        for (int s = 0; s < netproto::kMaxTrafficVehicles; ++s)
            if (!used[s]) { slot = s; break; }
        if (slot < 0) break;
        HostTrafficSlot hs;
        hs.veh = v;
        hs.slot = slot;
        hs.prevPos = game::coords(v);
        hs.prevAt = now;
        g_hostTraffic.push_back(hs);
    }
    // Build the packet in slot order, deriving each vehicle's velocity from
    // its position delta since the previous list (no GET_ENTITY_VELOCITY
    // exists in this build - the same derivation the snapshot uses).
    std::vector<HostTrafficSlot*> order;
    for (auto& hs : g_hostTraffic) order.push_back(&hs);
    std::sort(order.begin(), order.end(),
              [](const HostTrafficSlot* a, const HostTrafficSlot* b) { return a->slot < b->slot; });
    netproto::Traffic t{};
    int n = 0;
    for (HostTrafficSlot* hs : order) {
        const Vector3 p = game::coords(hs->veh);
        const double dt = now - hs->prevAt;
        if (dt > 0.05 && dt < 1.0) {
            hs->vel[0] = float((p.x - hs->prevPos.x) / dt);
            hs->vel[1] = float((p.y - hs->prevPos.y) / dt);
            hs->vel[2] = float((p.z - hs->prevPos.z) / dt);
        }
        hs->prevPos = p;
        hs->prevAt = now;
        netproto::TrafficVehicle& e = t.vehicles[n++];
        e.slot = uint8_t(hs->slot);
        e.modelKey = game::modelOf(hs->veh);
        e.pos[0] = p.x; e.pos[1] = p.y; e.pos[2] = p.z;
        e.vel[0] = hs->vel[0]; e.vel[1] = hs->vel[1]; e.vel[2] = hs->vel[2];
        e.heading = game::heading(hs->veh);
        int vehEngine = 0;
        scanVehicleDamage(hs->veh, &e.tyreMask, &e.windowMask, &vehEngine);
        e.engineHealth = int16_t(vehEngine);
    }
    t.count = uint8_t(n);
    net::sendTraffic(t);
}

// Per-tick driver: the host side sends, the client side receives and applies.
void updateTrafficSync(double now) {
    if (g_isHost) {
        sendTrafficList(now);
        return;
    }
    // Client: take in the newest list first, so the activation logic below
    // judges by current freshness. Lists are ingested only while the toggle
    // is on; the arrival time is tracked either way, so turning the toggle on
    // mid-session activates as soon as the next list lands.
    netproto::Traffic t;
    uint32_t tseq = 0;
    if (net::latestTraffic(&t, &tseq) && tseq != g_lastTrafficSeq) {
        g_lastTrafficSeq = tseq;
        g_lastTrafficAt = now;
        if (g_cfg.syncTraffic) ingestTrafficList(t, now);
    }
    // Activation hysteresis: reproduction starts only once the peer is back
    // within kTrafficResumeRangeM, and ends past kTrafficHostRangeM, when the
    // toggle goes off, or when the lists stop (which is how the host's own
    // 150 m cut-off announces itself here).
    if (g_trafficActive) {
        if (!g_cfg.syncTraffic || g_dbgPeerDistM > kTrafficHostRangeM ||
            now - g_lastTrafficAt > kTrafficListFreshSec) {
            util::log("online: traffic sync off (peer %.0f m, toggle %s, list %.1f s old)",
                      g_dbgPeerDistM, g_cfg.syncTraffic ? "on" : "off", now - g_lastTrafficAt);
            clearTrafficReplicas();
        }
    } else if (g_cfg.syncTraffic && g_dbgPeerDistM <= kTrafficResumeRangeM &&
               g_lastTrafficAt > 0 && now - g_lastTrafficAt <= kTrafficListFreshSec) {
        g_trafficActive = true;
        util::log("online: traffic sync on (peer %.0f m)", g_dbgPeerDistM);
    }
    if (!g_trafficActive) return;
    // Suppress my own ambient traffic while the host's list is what I see.
    // The multiplier is per-frame, so the moment the sync deactivates, the
    // game's own traffic returns on its own. (The base mod's World page sets
    // the same multiplier from its own setting when that is not on default;
    // it ticks after this file, so a non-default World traffic setting wins
    // over the suppression - noted in the 0.4.0 report.)
    VEHICLE::SET_VEHICLE_DENSITY_MULTIPLIER_THIS_FRAME(0.f);
    updateTrafficReplicas(now);
}

// ---- sending: build a snapshot of the local player -------------------------------------------
void buildAndSendSnapshot() {
    Ped me = game::me();
    if (!game::exists(me)) return;
    const double now = util::now();
    const Vector3 pos = game::coords(me);

    netproto::Snapshot s{};
    s.pedModelKey = game::modelOf(me);
    s.pos[0] = pos.x; s.pos[1] = pos.y; s.pos[2] = pos.z;
    // Velocity from position deltas (there is no GET_ENTITY_VELOCITY native; coop.cpp's
    // drive() derives a vehicle's forward speed the same way).
    if (g_prevPosAt > 0) {
        const double dt = now - g_prevPosAt;
        if (dt > 0.001 && dt < 0.5) {
            s.vel[0] = float((pos.x - g_prevPos.x) / dt);
            s.vel[1] = float((pos.y - g_prevPos.y) / dt);
            s.vel[2] = float((pos.z - g_prevPos.z) / dt);
        }
    }
    g_prevPos = pos;
    g_prevPosAt = now;

    const Vector3 rot = ENTITY::GET_ENTITY_ROTATION(me, 2);
    s.rot[0] = rot.x; s.rot[1] = rot.y; s.rot[2] = rot.z;
    s.heading = game::heading(me);
    s.weaponHash = weapons::current(me);

    const engine::Handle h = toHandle(me);
    uint8_t flags = 0;
    if (engine::entity::isDead(h)) flags |= netproto::kFlagDead;
    if (engine::entity::inAir(h)) flags |= netproto::kFlagInAir;
    if (engine::ped::isRagdoll(h)) flags |= netproto::kFlagRagdoll;
    if (PED::IS_PED_SWIMMING(me)) flags |= netproto::kFlagSwimming;

    // Move state from the game's own ped queries (names/ids from natives.h; the walking /
    // running / sprinting queries live in the TASK namespace there).
    uint8_t move = netproto::kMoveIdle;
    if (flags & (netproto::kFlagInAir)) move = netproto::kMoveAir;
    else if (PED::IS_PED_JUMPING(me)) move = netproto::kMoveAir;
    else if (TASK::IS_PED_SPRINTING(me)) move = netproto::kMoveSprint;
    else if (TASK::IS_PED_RUNNING(me)) move = netproto::kMoveRun;
    else if (TASK::IS_PED_WALKING(me)) move = netproto::kMoveWalk;
    s.moveState = move;

    // Vehicle block.
    const engine::Handle v = engine::ped::vehicleUsing(h);
    if (v.valid() && engine::ped::inAnyVehicle(h)) {
        flags |= netproto::kFlagInVehicle;
        const Entity ve = toEntity(v);
        int seat = -1;
        for (int i = -1; i < 7; ++i)
            if (engine::vehicle::pedInSeat(v, i) == h) { seat = i; break; }
        s.seat = int8_t(seat);
        // Passenger sync (0.2.0): if the vehicle I am sitting in is the peer's
        // reproduced vehicle, I am riding in *their* car, not driving one of my
        // own - flag it, so the peer seats my reproduced ped in the vehicle they
        // are driving instead of spawning a second copy of this car. The driver
        // seat (-1) does not count: if I somehow ended up driving the
        // reproduction, the snapshot stays an ordinary vehicle snapshot.
        if (seat >= 0 && game::exists(g_remoteVeh) && v == toHandle(g_remoteVeh))
            flags |= netproto::kFlagRidingRemote;
        s.vehModelKey = game::modelOf(ve);
        const Vector3 vp = game::coords(ve);
        s.vehPos[0] = vp.x; s.vehPos[1] = vp.y; s.vehPos[2] = vp.z;
        if (g_prevVehPosAt > 0) {
            const double dt = now - g_prevVehPosAt;
            if (dt > 0.001 && dt < 0.5) {
                s.vehVel[0] = float((vp.x - g_prevVehPos.x) / dt);
                s.vehVel[1] = float((vp.y - g_prevVehPos.y) / dt);
                s.vehVel[2] = float((vp.z - g_prevVehPos.z) / dt);
            }
        }
        g_prevVehPos = vp;
        g_prevVehPosAt = now;
        const Vector3 vr = ENTITY::GET_ENTITY_ROTATION(ve, 2);
        s.vehRot[0] = vr.x; s.vehRot[1] = vr.y; s.vehRot[2] = vr.z;
        s.vehSpeed = engine::entity::speed(v);
        // Vehicle damage state (protocol v4): burst tyres / broken windows as
        // bit masks plus the engine health, so the peer's reproduction of this
        // vehicle shows the same damage (see the vehicle damage section).
        int vehEngine = 0;
        scanVehicleDamage(ve, &s.vehTyreMask, &s.vehWindowMask, &vehEngine);
        s.vehEngineHealth = int16_t(vehEngine);
        s.vehStateFlags = netproto::kVehStateValid;
    } else {
        g_prevVehPosAt = 0;
    }
    // Combat state (protocol v3, PvP): the peer plays this back on the reproduced ped
    // so it does not stand idle while its owner is fighting. Also remembered locally
    // for damage attribution (see trackRemoteDamage).
    {
        uint8_t combat = 0;
        if (PED::IS_PED_IN_MELEE_COMBAT(me)) combat |= netproto::kCombatMelee;
        if (PED::IS_PED_SHOOTING(me)) combat |= netproto::kCombatShooting;
        s.combatFlags = combat;
        if (combat) g_lastLocalAttackAt = now;
    }
    // Game clock (protocol v2): both sides send their own; only the client applies
    // the host's (see applyPeerClock). Seconds of day from the CLOCK natives.
    {
        const int ch = CLOCK::GET_CLOCK_HOURS();
        const int cm = CLOCK::GET_CLOCK_MINUTES();
        const int cs = CLOCK::GET_CLOCK_SECONDS();
        if (ch >= 0 && ch < 24 && cm >= 0 && cm < 60 && cs >= 0 && cs < 60) {
            s.clockSecOfDay = uint32_t(ch * 3600 + cm * 60 + cs);
            flags |= netproto::kFlagClockValid;
        }
    }
    // Weather (protocol v3): both sides send their own; only the client applies the
    // host's (see applyPeerWeather).
    {
        const uint32_t w = currentWeatherHash();
        if (w) {
            s.weatherHash = w;
            flags |= netproto::kFlagWeatherValid;
        }
    }
    s.flags = flags;
    net::sendSnapshot(s);
}

// Dead reckoning guard (0.1.1): a peer slower than kStopSpeedMps counts as stopped, so
// its velocity is zeroed everywhere it would be extrapolated or used to keep the
// reproduced ped moving. Without this, velocity noise around zero integrated into a
// constant drift (field report: a stopped peer's character kept walking).
void killSlowVel(netproto::Snapshot* s) {
    if (horizSpeed(s->vel) < kStopSpeedMps) { s->vel[0] = 0; s->vel[1] = 0; s->vel[2] = 0; }
    if (horizSpeed(s->vehVel) < kStopSpeedMps) { s->vehVel[0] = 0; s->vehVel[1] = 0; s->vehVel[2] = 0; }
}

// ---- passenger sync: the local side (0.2.0) ---------------------------------------------------
// The local player gets into the *peer's* car with the ordinary enter-vehicle
// control - no menu, no extra key. The vehicle they walk up to on this side is
// the reproduced remote vehicle, whose driver's seat is taken by the reproduced
// ped; left alone, the game's own enter would aim at that seat and pull the ped
// out. So every tick we ask the game which vehicle the player is entering
// (GET_VEHICLE_PED_IS_ENTERING - the same "corroborated" SDK entry whose sibling
// GET_VEHICLE_PED_IS_USING the engine layer already calls with FALSE). If the
// answer is the reproduced vehicle, the enter is stopped and re-issued as a
// TASK_ENTER_VEHICLE at the first free passenger seat (the same call shape
// coop.cpp uses for its second player). The seat count comes from the game
// (GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS), never from a guess. If the re-issued
// task has not got the player in by its own timeout, the player is placed into
// the seat directly (SET_PED_INTO_VEHICLE via engine::ped::putInVehicle) - but
// only while the game still reports the enter as ongoing, so a player who
// changed their mind and walked away is never warped into the car.
// Once the player sits in the reproduced vehicle, buildAndSendSnapshot flags
// the ride (kFlagRidingRemote + seat); getting out is the game's own exit
// control, after which the flag simply clears. Both directions work the same
// way - either player can be the passenger.
void updateLocalRideState(double now) {
    Ped me = game::me();
    if (!game::exists(me) || !game::exists(g_remoteVeh)) {
        g_localEnterRedirect = false;
        return;
    }
    const engine::Handle mh = toHandle(me);
    if (engine::ped::inAnyVehicle(mh)) {
        // Seated (in this vehicle or any other): nothing to redirect. The ride
        // itself is detected from the seat scan in buildAndSendSnapshot.
        g_localEnterRedirect = false;
        return;
    }
    const Entity entering = PED::GET_VEHICLE_PED_IS_ENTERING(me, FALSE);
    const bool enteringRemote = entering.valid() && entering == g_remoteVeh;
    if (g_localEnterRedirect) {
        if (!enteringRemote) {
            // The game stopped reporting the enter: either a transient gap in
            // the task or the player cancelled. Only a sustained gap cancels.
            if (!g_localEnterLostAt) g_localEnterLostAt = now;
            if (now - g_localEnterLostAt >= kRideEnterLostSec) {
                g_localEnterRedirect = false;
                g_localEnterLostAt = 0;
            }
            return;
        }
        g_localEnterLostAt = 0;
        if (now - g_localEnterAt >= kRideEnterTimeoutSec) {
            g_localEnterRedirect = false;
            if (engine::ped::putInVehicle(mh, toHandle(g_remoteVeh), g_localEnterSeat))
                util::log("online: passenger sync: the enter task did not finish in %.0f s; placed into seat %d directly",
                          kRideEnterTimeoutSec, g_localEnterSeat);
            else
                util::log("online: passenger sync: the enter task did not finish and seat %d was no longer free; giving up",
                          g_localEnterSeat);
        }
        return;
    }
    if (!enteringRemote) return;
    // A fresh enter on the reproduced vehicle: pick the first free passenger
    // seat (0, 1, 2, ... up to the vehicle's own passenger count).
    const int maxPass = VEHICLE::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(g_remoteVeh);
    int seat = -2;
    for (int i = 0; i < maxPass && i < 8; ++i) {
        if (VEHICLE::IS_VEHICLE_SEAT_FREE(g_remoteVeh, i)) { seat = i; break; }
    }
    if (seat < 0) {
        util::log("online: passenger sync: no free passenger seat in the remote vehicle (max passengers %d)", maxPass);
        return;
    }
    engine::ped::clearTasks(mh, true);
    TASK::TASK_ENTER_VEHICLE(me, g_remoteVeh, 10000, seat, 2.0f, 1);
    g_localEnterRedirect = true;
    g_localEnterSeat = seat;
    g_localEnterAt = now;
    g_localEnterLostAt = 0;
    util::log("online: passenger sync: enter on the remote vehicle redirected to passenger seat %d", seat);
}

// ---- receiving: interpolation ------------------------------------------------------------------
// The position/rotation to show at local time `now`: interpolate between the two newest
// snapshots at (now - interp delay); past the newest one, extrapolate by its velocity for
// at most kDeadReckonMaxSec (foot and vehicle alike, 0.1.3). Returning the newest sample
// verbatim past its timestamp made the reproduced player advance in steps whenever a
// packet arrived late (field report: stuttery, frame-by-frame movement).
bool sampleRemote(double now, netproto::Snapshot* out, float* alpha) {
    if (!g_snapLast.valid) return false;
    const double delay = std::max(0, g_cfg.interpDelayMs) / 1000.0;
    const double t = now - delay;
    if (!g_snapPrev.valid || t >= g_snapLast.at) {
        *out = g_snapLast.s;
        killSlowVel(out);  // a (nearly) stopped peer extrapolates with zero velocity
        if (g_snapPrev.valid && t > g_snapLast.at) {
            double extra = t - g_snapLast.at;
            if (extra > kDeadReckonMaxSec) extra = kDeadReckonMaxSec;
            for (int i = 0; i < 3; ++i) {
                out->pos[i] += out->vel[i] * float(extra);
                out->vehPos[i] += out->vehVel[i] * float(extra);
            }
        }
        if (alpha) *alpha = 1.f;
        return true;
    }
    if (t <= g_snapPrev.at) {
        *out = g_snapPrev.s;
        killSlowVel(out);
        if (alpha) *alpha = 0.f;
        return true;
    }
    const double span = g_snapLast.at - g_snapPrev.at;
    const float a = span > 0.0001 ? float((t - g_snapPrev.at) / span) : 1.f;
    const netproto::Snapshot& A = g_snapPrev.s;
    const netproto::Snapshot& B = g_snapLast.s;
    *out = B;  // discrete fields (flags, models, weapon) always come from the newest
    for (int i = 0; i < 3; ++i) {
        out->pos[i] = A.pos[i] + (B.pos[i] - A.pos[i]) * a;
        out->vehPos[i] = A.vehPos[i] + (B.vehPos[i] - A.vehPos[i]) * a;
        out->rot[i] = lerpRot(A.rot[i], B.rot[i], a);
        out->vehRot[i] = lerpRot(A.vehRot[i], B.vehRot[i], a);
        out->vel[i] = B.vel[i];
        out->vehVel[i] = B.vehVel[i];
    }
    out->heading = lerpAngle(A.heading, B.heading, a);
    killSlowVel(out);
    if (alpha) *alpha = a;
    return true;
}

// ---- remote ped lifecycle: range gating + survival watch ------------------------------------
// Runs every tick while connected, before applyRemote(). Decides whether the reproduced
// ped (and vehicle) may exist at all, and respawns it when the game dropped it - the
// field report behind this is the other player silently vanishing mid-session.
// State transitions:
//   peer beyond kDespawnRangeM -> entities deleted, state OutOfRange (blip only)
//   peer inside kSpawnRangeM   -> ped must exist; missing or fallen -> (re)spawn
//   between the two ranges     -> hysteresis: keep what exists, spawn nothing new
void updateRemoteLifecycle(double now) {
    if (!g_snapLast.valid) return;
    Ped me = game::me();
    if (!game::exists(me)) return;
    const Vector3 mp = game::coords(me);
    const float mpArr[3] = {mp.x, mp.y, mp.z};
    const netproto::Snapshot& last = g_snapLast.s;
    const float d = dist3(mpArr, last.pos);
    g_dbgPeerDistM = d;

    if (d > kDespawnRangeM) {
        if (game::exists(g_remote) || game::exists(g_remoteVeh)) {
            deleteRemoteEntities(true);  // keep the blip: it follows the snapshot position
            util::log("online: peer out of range (%.0f m > %.0f m): removed the reproduced ped/vehicle",
                      d, kDespawnRangeM);
        }
        g_remoteOutOfRange = true;
        g_remoteState = RemoteState::OutOfRange;
        return;
    }
    g_remoteOutOfRange = d > kSpawnRangeM;
    if (g_remoteOutOfRange) return;  // hysteresis band

    // Inside spawn range the ped must exist. Watch for the game despawning it, and for
    // it falling out of the world (still "exists", but far below where the peer is).
    if (game::exists(g_remote)) {
        // PvP death/respawn: the reproduced ped here is dead, while the peer's own
        // snapshot says they are alive again - they have respawned on their side.
        // Drop the corpse and rebuild below, so the session recovers instead of
        // syncing a dead body forever.
        const bool deadHere = PED::IS_PED_DEAD_OR_DYING(g_remote, FALSE) != FALSE;
        if (deadHere && !(last.flags & netproto::kFlagDead)) {
            util::log("online: remote ped is dead but the peer is alive again: respawning it");
            g_remoteState = RemoteState::Lost;
            deleteRemotePedOnly();
        } else {
            const Vector3 rp = game::coords(g_remote);
            if (rp.z >= last.pos[2] - kLostBelowTargetM) return;  // alive and well
            util::log("online: remote ped fell out of the world (z %.1f vs target %.1f): respawning",
                      rp.z, last.pos[2]);
            g_remoteState = RemoteState::Lost;
            deleteRemotePedOnly();
        }
    }
    // (Re)spawn - only on a fresh snapshot stream, so a silent peer is not respawned
    // into a stale position (the 10 s timeout disconnects the session anyway).
    if (!g_remoteSpawnBusy && now - g_snapLast.at <= kRespawnFreshSec)
        spawnRemotePed(last);
}

// ---- receiving: apply to the reproduced entities ----------------------------------------------
void applyRemote(double now) {
    netproto::Snapshot cur;
    if (!sampleRemote(now, &cur, nullptr)) return;

    // Model first: a different model means a rebuild (worker fiber). The comparison is
    // against the key the ped was built *for*: with the fallback model in use the ped's
    // own model key differs from the peer's, and comparing that would rebuild every tick.
    if (cur.pedModelKey && (!game::exists(g_remote) || g_remoteBuiltForKey != cur.pedModelKey)) {
        spawnRemotePed(cur);
        if (!game::exists(g_remote)) return;  // still spawning
    }
    if (!game::exists(g_remote)) return;
    const engine::Handle h = toHandle(g_remote);

    // Weapon look: give + equip when it changes (worker fiber: the give waits).
    if (cur.weaponHash && cur.weaponHash != g_remoteWeapon) {
        g_remoteWeapon = cur.weaponHash;
        const uint32_t w = cur.weaponHash;
        Ped p = g_remote;
        jobs::post("Online: remote weapon", [p, w] {
            if (game::exists(p)) weapons::giveTo(p, w, true);
        });
    }

    // ---- passenger sync: the driver side (0.2.0) -------------------------------------------
    // The peer flagged that they are riding as a passenger in *their* copy of my
    // vehicle (kFlagRidingRemote). The reproduced ped then belongs in the
    // vehicle I am actually driving - never in a second copy of the car, which
    // is what the ordinary vehicle path below would spawn. This state has
    // priority over both the vehicle and the on-foot paths.
    const bool ridingMine = (cur.flags & netproto::kFlagRidingRemote) != 0;
    if (ridingMine) {
        deleteHitbox();  // the hitbox exists only while the peer is on foot (0.3.0)
        if (game::exists(g_remoteVeh)) dropRemoteVehicle();  // no second copy of the car
        g_remoteInVeh = false;
        Ped me = game::me();
        bool seated = false;
        if (game::exists(me)) {
            const engine::Handle mh = toHandle(me);
            const engine::Handle myVeh = engine::ped::vehicleUsing(mh);
            if (myVeh.valid() && engine::ped::inAnyVehicle(mh)) {
                const int seat = int(cur.seat);
                if (g_remoteRidingMine && g_remoteRideSeat == seat &&
                    engine::ped::vehicleUsing(h) == myVeh) {
                    seated = true;  // already sitting where they belong
                } else {
                    engine::ped::clearTasks(h, true);
                    if (engine::ped::putInVehicle(h, myVeh, seat)) {
                        if (!g_remoteRidingMine || g_remoteRideSeat != seat) {
                            util::log("online: passenger sync: seated the remote player in my vehicle, seat %d", seat);
                            g_myVehExploded = false;  // a new ride: this vehicle can explode again (0.4.0)
                        }
                        g_remoteRidingMine = true;
                        g_remoteRideSeat = seat;
                        seated = true;
                    } else if (g_remoteRidingMine) {
                        util::log("online: passenger sync: seat %d in my vehicle is not free; back to on-foot sync", seat);
                        g_remoteRidingMine = false;
                        g_remoteRideSeat = -2;
                    }
                }
            }
        }
        if (seated) {
            // Vehicle damage sync (0.4.0): the peer's snapshot carries the
            // damage state of *their* copy of this vehicle. My vehicle is the
            // entity that represents that car in this game, so the state is
            // applied to it (with its own applied-state tracker).
            Ped me2 = game::me();
            if (game::exists(me2)) {
                const engine::Handle mh2 = toHandle(me2);
                const engine::Handle mv = engine::ped::vehicleUsing(mh2);
                if (mv.valid() && engine::ped::inAnyVehicle(mh2))
                    applySnapshotVehicleState(toEntity(mv), cur, &g_myVehState);
            }
            g_syncState = SyncState::Riding;
            g_dbgErrM = 0;
            return;
        }
        // No seat for them here (I am not in a vehicle, or the seat is taken):
        // fall through to the on-foot path - the vehicle path is suppressed for
        // a riding snapshot below, so no duplicate car is spawned either.
        if (g_remoteRidingMine) {
            if (engine::ped::inAnyVehicle(h)) engine::ped::leaveVehicle(h);
            g_remoteRidingMine = false;
            g_remoteRideSeat = -2;
            util::log("online: passenger sync: peer is riding but I have no vehicle to seat them in; on-foot fallback");
        }
    } else if (g_remoteRidingMine) {
        // The peer got out (or their ride ended): take the reproduced ped out of
        // my vehicle and return to the ordinary on-foot sync below.
        if (engine::ped::inAnyVehicle(h)) engine::ped::leaveVehicle(h);
        g_remoteRidingMine = false;
        g_remoteRideSeat = -2;
        util::log("online: passenger sync: peer left my vehicle; back to on-foot sync");
    }

    const bool inVeh = (cur.flags & netproto::kFlagInVehicle) != 0 && !ridingMine;
    if (inVeh) {
        deleteHitbox();  // the hitbox exists only while the peer is on foot (0.3.0)
        // Vehicle path: make sure the reproduced vehicle exists, the ped sits in it,
        // and the vehicle (not the ped) is what we move.
        if (cur.vehModelKey && (!game::exists(g_remoteVeh) || g_remoteVehModel != cur.vehModelKey))
            spawnRemoteVehicle(cur);
        if (game::exists(g_remoteVeh)) {
            const engine::Handle vh = toHandle(g_remoteVeh);
            if (!g_remoteInVeh || engine::ped::vehicleUsing(h) != vh) {
                engine::ped::clearTasks(h, true);
                engine::ped::putInVehicle(h, vh, -1);
            }
            g_remoteInVeh = true;
            g_remoteStopped = false;
            g_peerSlowSince = 0;  // the full stop is an on-foot state (0.5.1)
            g_fullStop = false;
            invalidateTaskIssue();  // seating cleared the ped's tasks: no task survives the vehicle (0.5.2)
            g_syncState = SyncState::Vehicle;
            // Dead reckoning: target = newest vehPos + vel * (time since it was taken),
            // clamped; then snap or place directly (vehicles get no go-to task). A peer
            // slower than kStopSpeedMps extrapolates with zero velocity (no drift).
            netproto::Snapshot target = cur;
            if (g_snapLast.valid) {
                float vv[3] = {g_snapLast.s.vehVel[0], g_snapLast.s.vehVel[1], g_snapLast.s.vehVel[2]};
                if (horizSpeed(vv) < kStopSpeedMps) vv[0] = vv[1] = vv[2] = 0;
                target.vehVel[0] = vv[0]; target.vehVel[1] = vv[1]; target.vehVel[2] = vv[2];
                double extra = (now - std::max(0, g_cfg.interpDelayMs) / 1000.0) - g_snapLast.at;
                if (extra < 0) extra = 0;
                if (extra > kDeadReckonMaxSec) extra = kDeadReckonMaxSec;
                for (int i = 0; i < 3; ++i)
                    target.vehPos[i] = g_snapLast.s.vehPos[i] + vv[i] * float(extra);
            }
            const Vector3 vp = game::coords(toEntity(vh));
            const float curPos[3] = {vp.x, vp.y, vp.z};
            const float err = dist3(curPos, target.vehPos);
            g_dbgErrM = dist2D(curPos, target.vehPos);
            ENTITY::SET_ENTITY_ROTATION(toEntity(vh),
                                        game::vec(target.vehRot[0], target.vehRot[1], target.vehRot[2]), 2, TRUE);
            if (err > kVehSnapDistanceM) {
                // Logged (0.2.0) so a field report can separate real desync from a
                // threshold problem, same as the foot snap below.
                util::log("online: vehicle snap: dist %.2f m (reason: hard snap >= %.1f m)", err, kVehSnapDistanceM);
                // NO_OFFSET, not game::teleport: SET_ENTITY_COORDS adds a feet-based
                // offset, so a centre-coords Z from GET_ENTITY_COORDS landed ~1 m high
                // and the vehicle dropped after every snap (0.1.3 field report).
                ENTITY::SET_ENTITY_COORDS_NO_OFFSET(toEntity(vh),
                                                    game::vec(target.vehPos[0], target.vehPos[1], target.vehPos[2]),
                                                    FALSE, FALSE, FALSE, -1.0f);
            } else {
                // Nudge towards the target with the snapshot velocity plus a correction.
                Vector3 vel = game::vec(target.vehVel[0] + (target.vehPos[0] - vp.x) * 4.f,
                                        target.vehVel[1] + (target.vehPos[1] - vp.y) * 4.f,
                                        target.vehVel[2] + (target.vehPos[2] - vp.z) * 4.f);
                ENTITY::SET_ENTITY_VELOCITY(toEntity(vh), vel);
            }
            // Vehicle damage state (0.4.0): burst tyres, broken windows and the
            // engine health (hence the smoke/fire stages) of the peer's car,
            // applied to this reproduction as differences only.
            applySnapshotVehicleState(g_remoteVeh, cur, &g_remoteVehState);
            return;
        }
        // Vehicle not ready yet (spawning): fall through and place the ped on foot.
    } else if (g_remoteInVeh || game::exists(g_remoteVeh)) {
        // The peer got out: take our ped out too, then drop the reproduced vehicle.
        if (engine::ped::inAnyVehicle(h)) engine::ped::leaveVehicle(h);
        dropRemoteVehicle();
    }

    // On-foot path. The snap decision uses the full 3D error, as 0.1.0 did; the
    // stop control below uses the horizontal error and the peer's speed.
    const Vector3 my = game::coords(g_remote);
    const float myPos[3] = {my.x, my.y, my.z};
    const float err = dist3(myPos, cur.pos);
    const float errH = dist2D(myPos, cur.pos);
    g_dbgErrM = errH;
    const float peerSpeed = horizSpeed(cur.vel);

    // ---- PvP attack playback (0.1.5) ------------------------------------------------------
    // The peer's snapshot combat flags say what its owner is doing; play it back here
    // so the reproduced ped does not stand idle through a fight. Melee: turn the ped
    // to the local player and give it the game's own combat task against them for a
    // short window; while the window runs, the position placement below is skipped,
    // so Direct Lerp / the go-to task cannot cancel the swing at once. Shooting: a
    // zero-damage bullet effect towards the local player (the real damage arrives
    // separately, as a Damage EVENT - it is the authority, not this effect).
    if (g_cfg.pvpMode) {
        const bool meleeNow = (cur.combatFlags & netproto::kCombatMelee) != 0;
        const bool shootingNow = (cur.combatFlags & netproto::kCombatShooting) != 0;
        Ped me = game::me();
        if (shootingNow && cur.weaponHash && game::exists(me) &&
            now - g_lastShotFxAt >= kShotFxMinSec) {
            g_lastShotFxAt = now;
            const Vector3 from = game::offset(g_remote, 0.3f, 0.6f, 0.15f);
            const Vector3 mp = game::coords(me);
            MISC::SHOOT_SINGLE_BULLET_BETWEEN_COORDS(from, game::vec(mp.x, mp.y, mp.z + 1.0f),
                                                     0, TRUE, cur.weaponHash, g_remote,
                                                     TRUE, -1.f, FALSE);
        }
        if (meleeNow && !g_peerMeleeWas && !g_attackActive && game::exists(me)) {
            const Vector3 mp = game::coords(me);
            engine::entity::setHeading(h, std::atan2(mp.x - myPos[0], mp.y - myPos[1]));
            engine::ped::fight(h, toHandle(me));
            g_attackActive = true;
            g_attackUntil = now + kAttackWindowSec;
        }
        g_peerMeleeWas = meleeNow;
        if (g_attackActive) {
            if (now < g_attackUntil) {
                g_syncState = SyncState::Attack;
                return;  // let the fight task play: no placement, no go-to task
            }
            engine::ped::clearTasks(h, false);
            g_attackActive = false;
            invalidateTaskIssue();  // the fight task replaced the go-to task: issue fresh after a fight (0.5.2)
        }
    }

    // Direct Lerp mode (menu / move_mode=1): no tasks at all. The interpolated target
    // is placed verbatim every frame, so nothing can accumulate or wander; the target
    // itself glides at the peer's real speed - but the ped has no gait animation of
    // its own (it slides), which is why Animated (below) is the default.
    if (g_cfg.moveMode == 1) {
        if (!g_directCleared) {
            engine::ped::clearTasks(h, true);
            g_directCleared = true;
        }
        g_remoteStopped = false;
        g_peerSlowSince = 0;  // the full stop is an Animated-mode state (0.5.1)
        g_fullStop = false;
        ENTITY::SET_ENTITY_COORDS_NO_OFFSET(g_remote, game::vec(cur.pos[0], cur.pos[1], cur.pos[2]),
                                            FALSE, FALSE, FALSE, -1.0f);
        // Zero the velocity every frame: the placement above is authoritative, and any
        // gravity the game accumulated between frames would otherwise make the ped
        // bob up and down around the synced height.
        ENTITY::SET_ENTITY_VELOCITY(g_remote, game::vec(0.f, 0.f, 0.f));
        smoothHeading(h, g_remote, cur.heading);
        g_syncState = SyncState::Direct;
        return;
    }
    g_directCleared = false;

    // Animated (Task) mode (menu / move_mode=0): the 0.1.0 on-foot hybrid, restored
    // in 0.1.8 and given the warp-free catch-up in 0.1.9 (led task target plus an
    // error-based speed boost; the per-frame soft-lerp placement that 0.1.9 also
    // had was removed again in 0.1.10 - see the tuning-constants comment). Below
    // the hard-snap threshold the ped walks/runs itself towards the target with
    // TASK_GO_TO_COORD_ANY_MEANS, so the gait and the footwork are the game's own.
    if (err > kFootSnapDistanceM) {
        // Every foot snap is logged with its distance and reason (0.2.0), so a
        // field report can show whether warps still come from this branch at
        // all, and at what error they fire. Audit note (0.2.0): this is the only
        // snap left in the on-foot path - the only other NO_OFFSET writes in
        // this file are the vehicle snap above (also >= 5 m) and Direct Lerp
        // mode's per-frame placement, which is a different mode, not a snap.
        util::log("online: foot snap: dist %.2f m (horiz %.2f m, reason: hard snap >= %.1f m, Animated mode)",
                  err, errH, kFootSnapDistanceM);
        engine::ped::clearTasks(h, true);
        // Difference (1): NO_OFFSET placement instead of game::teleport (which is
        // SET_ENTITY_COORDS: a centre-coords Z landed ~1 m high and the ped fell
        // after every snap, and the fall pushed the error back over the
        // threshold, so snap -> float -> fall cycled forever).
        ENTITY::SET_ENTITY_COORDS_NO_OFFSET(g_remote, game::vec(cur.pos[0], cur.pos[1], cur.pos[2]),
                                            FALSE, FALSE, FALSE, -1.0f);
        engine::entity::setHeading(h, cur.heading);
        if (g_cfg.velocityAssist) {
            // Velocity Assist (0.2.1): on a snap frame the ped's physics velocity
            // restarts from the target's velocity too (cur.vel is already
            // dead-reckoning-guarded, so a stopped peer yields zero), so no stale
            // velocity can carry the ped away from the placement before the walk
            // task takes over.
            ENTITY::SET_ENTITY_VELOCITY(g_remote, game::vec(cur.vel[0], cur.vel[1], cur.vel[2]));
        }
        invalidateTaskIssue(TaskIssueReason::Snap);  // a snap restarts the task state from scratch (0.5.2); the reissue log calls it "snap" (0.5.3)
        g_remoteStopped = false;
        g_peerSlowSince = 0;  // a snap is a desync, not a stop: the full-stop streak restarts (0.5.1)
        g_fullStop = false;
        g_syncState = SyncState::Snap;
        return;
    }
    ENTITY::SET_ENTITY_ROTATION(g_remote, game::vec(cur.rot[0], cur.rot[1], cur.rot[2]), 2, TRUE);
    // Difference (2), unified into the full stop in 0.5.1. 0.1.0 put a timed
    // standStill task here when the peer's move state was idle; that left the
    // go-to task alive, so a stopped peer's character kept shuffling. 0.1.8
    // replaced it with an instantaneous deadzone: the first frame the peer
    // looked stopped and close, the tasks were cleared once and only the
    // heading followed. The 0.5.0 field test showed its two holes: a peer who
    // stopped while the ped was still mid-stride (or slightly further than
    // the deadzone) kept the walk cycle going, and the last bit of resting
    // error was never closed, so the reproduction stood a little off where
    // the peer stood. Now the whole stop is one timed mechanism:
    //   - the peer's speed staying below kStopSpeedMps starts a streak;
    //   - inside the streak's grace period (kFullStopHoldSec), the old
    //     deadzone still applies when the ped is already close (one task
    //     clear, heading only), and a ped still further out keeps walking
    //     the last stretch off on the task path below;
    //   - when the streak reaches kFullStopHoldSec, the full stop engages
    //     exactly once: tasks cleared, velocity zeroed, and - if a real
    //     error (kFullStopSettleErrM) is left - one settle placement onto
    //     the target, logged separately from the 5 m hard snap above;
    //   - while the full stop lasts, no walk task and no Velocity Assist is
    //     issued at all; only the heading follows. The peer moving again
    //     (speed back at/above kStopSpeedMps) ends it and the streak.
    if (peerSpeed < kStopSpeedMps) {
        if (g_peerSlowSince <= 0) g_peerSlowSince = now;
        if (!g_fullStop && now - g_peerSlowSince >= kFullStopHoldSec) {
            // One task clear per stop, shared with the grace-period deadzone
            // below: if that already cleared (the ped was close all along),
            // this entry does not clear again; if the ped walked the last
            // stretch in, this is the stop's one clear.
            if (!g_remoteStopped) engine::ped::clearTasks(h, false);
            // Zeroed unconditionally (the 0.1.8 deadzone did it only with
            // Velocity Assist on): a stopped ped must have no momentum left,
            // whatever produced it.
            ENTITY::SET_ENTITY_VELOCITY(g_remote, game::vec(0.f, 0.f, 0.f));
            if (err >= kFullStopSettleErrM) {
                // NO_OFFSET, like the snap: this is the one placement the
                // stop is allowed, and its log line is deliberately distinct
                // from the hard snap's, so a field report can tell a settle
                // from a warp.
                ENTITY::SET_ENTITY_COORDS_NO_OFFSET(g_remote, game::vec(cur.pos[0], cur.pos[1], cur.pos[2]),
                                                    FALSE, FALSE, FALSE, -1.0f);
                engine::entity::setHeading(h, cur.heading);
                util::log("online: full stop settle: err %.2f m", err);
            }
            g_fullStop = true;
            g_remoteStopped = true;  // the entry above did this stop's one task clear
            invalidateTaskIssue(TaskIssueReason::Resume);  // ... and cleared the go-to task with it: leaving the full stop issues a fresh one (0.5.2), logged as "resume" (0.5.3)
        }
        if (g_fullStop) {
            smoothHeading(h, g_remote, cur.heading);
            g_syncState = SyncState::Idle;
            return;
        }
        if (errH < kStopDeadzoneM) {
            // Grace period and already close: the pre-0.5.1 deadzone - clear
            // the tasks once, then only keep the heading aligned, so the ped
            // does not shuffle around its own position while the full-stop
            // timer runs down.
            if (!g_remoteStopped) {
                engine::ped::clearTasks(h, false);
                invalidateTaskIssue(TaskIssueReason::Resume);  // the clear above ended the go-to task too (0.5.2); leaving the stop is a "resume" in the reissue log (0.5.3)
                // Velocity Assist (0.2.1): entering the stop also zeroes the
                // ped's velocity once, alongside the one-time task clear
                // above, so assist momentum cannot keep a stopped peer
                // sliding. (The full stop above zeroes it unconditionally.)
                if (g_cfg.velocityAssist)
                    ENTITY::SET_ENTITY_VELOCITY(g_remote, game::vec(0.f, 0.f, 0.f));
                g_remoteStopped = true;
            }
            smoothHeading(h, g_remote, cur.heading);
            g_syncState = SyncState::Idle;
            return;
        }
        // Grace period but still out of deadzone range: fall through to the
        // task path below and let the ped walk the remaining distance; the
        // full stop (with its settle) engages when the streak matures.
    } else {
        g_peerSlowSince = 0;
        g_fullStop = false;
    }
    g_remoteStopped = false;
    // Near: let the game walk/run there so the animation and footwork are its own.
    // Below the 5 m hard snap the position is never written directly while the
    // peer is moving: 0.1.9's per-frame soft-lerp placement did exactly that
    // and the game answered by dropping the walk cycle, so the ped slid around
    // standing upright again (removed in 0.1.10). (The one exception is the
    // full stop's settle above: a single placement at the moment the peer is
    // judged fully stopped, when there is no walk cycle left to protect.)
    // Catching up is left entirely to the task below.
    // The task call is 0.1.0's (and the same call coop.cpp issues for its
    // second player); 0.1.9 changed only what it aims at and how fast: the
    // target is led ahead of the interpolated position along the peer's
    // velocity, and the move-state base speed is boosted in proportion to
    // the horizontal error, so a ped that fell behind hurries back on its
    // own feet instead of being warped. 0.2.0 lengthened the lead while the
    // peer is moving (see the lead block below): with the short lead the ped
    // kept arriving at its target, decelerating and falling behind again. The
    // boost is unchanged, so a sprinting peer (base 3.0) reaches the
    // kTaskSpeedMaxMps cap once the error passes 2.5 m. The reissue rule is
    // no longer 0.1.0's: 0.5.2 replaced it with the continuation rule at the
    // issue site below.
    float taskPos[3] = {cur.pos[0], cur.pos[1], cur.pos[2]};
    // Direction smoothing (0.5.3): this tick's interpolated velocity joins
    // the ring buffer before anything reads a direction, so the far target
    // below and the dir_change judgement at the issue site both work from
    // the same averaged direction.
    pushDirSample(cur.vel[0], cur.vel[1]);
    float smoothDirX = 0, smoothDirY = 0;
    const bool smoothDirOk = smoothedDir(&smoothDirX, &smoothDirY);
    // Far-target mode (0.5.3, see the constants block): entered when the
    // peer is moving at kTaskLeadMoveMinMps or faster in a walk/run/sprint
    // state, exited below kTaskFarExitMps or when the move state leaves
    // those states - the speed gap is the hysteresis that keeps the target
    // basis from flapping at the boundary.
    const bool peerMoveState = cur.moveState == netproto::kMoveWalk ||
                               cur.moveState == netproto::kMoveRun ||
                               cur.moveState == netproto::kMoveSprint;
    if (!g_taskFarMode && peerSpeed >= kTaskLeadMoveMinMps && peerMoveState)
        g_taskFarMode = true;
    else if (g_taskFarMode && (peerSpeed < kTaskFarExitMps || !peerMoveState))
        g_taskFarMode = false;
    const bool farNow = g_taskFarMode && smoothDirOk;
    if (farNow) {
        // The target sits kTaskFarLeadM ahead of the interpolated position
        // along the smoothed direction: far outside the go-to task's
        // arrival-deceleration zone, so a running ped never starts its
        // arrival slowdown at all. Z stays the target's own - the ground
        // 18 m ahead is the game's business, not this target's.
        taskPos[0] += smoothDirX * kTaskFarLeadM;
        taskPos[1] += smoothDirY * kTaskFarLeadM;
    } else {
        // Lead design (0.2.0, see the constants block): while the peer is moving,
        // the target sits peer-speed x kTaskLeadMoveSec ahead (about 3-5 m at a
        // run, clamped to kTaskLeadMoveMaxM), so the ped runs at full pace
        // towards a point it never reaches instead of arriving, decelerating
        // and falling behind until the next snap. At low speed / stopped, the
        // short 0.1.9 lead (at most kTaskLeadMaxM) applies.
        const bool peerMoving = peerSpeed >= kTaskLeadMoveMinMps && peerMoveState;
        const float leadSec = peerMoving ? kTaskLeadMoveSec : kTaskLeadSec;
        const float leadMax = peerMoving ? kTaskLeadMoveMaxM : kTaskLeadMaxM;
        float lx = cur.vel[0] * leadSec;
        float ly = cur.vel[1] * leadSec;
        const float leadLen = std::sqrt(lx * lx + ly * ly);
        if (leadLen > leadMax) {
            const float s = leadMax / leadLen;
            lx *= s;
            ly *= s;
        }
        taskPos[0] += lx;
        taskPos[1] += ly;
        taskPos[2] += cur.vel[2] * leadSec;
    }
    const float baseSpeed = cur.moveState == netproto::kMoveSprint ? 3.0f
                            : cur.moveState == netproto::kMoveRun ? 2.0f
                            : cur.moveState == netproto::kMoveWalk ? 1.0f : 2.0f;
    float speed = baseSpeed * (1.f + std::min(errH, kFootSnapDistanceM) * kTaskBoostPerMeter);
    if (speed > kTaskSpeedMaxMps) speed = kTaskSpeedMaxMps;
    if (speed < baseSpeed) speed = baseSpeed;
    // Issue rule (0.5.2, replacing 0.1.0's "the led target moved 0.4 m on an
    // axis, or 0.4 s passed"): the field test showed that rule re-issuing the
    // task several times a second while the peer ran, and every reissue
    // restarted the ped's gait, so the reproduction ran in bursts - move,
    // stop, move, stop. A running task is now CONTINUED while all of these
    // hold:
    //   - the ped still has the reissue distance or more to go to the target
    //     the running task was issued with (kTaskContinueDistM normally;
    //     kTaskFarReissueM in far mode, 0.5.3 - the far target sits 18 m
    //     ahead of a running peer, so the ped re-issues early at 9 m
    //     remaining and never nears the arrival zone);
    //   - the peer's direction of travel has not swung by more than 30
    //     degrees since the issue (directions are the SMOOTHED direction,
    //     0.5.3 - the averaged velocity above, with the issued one recorded
    //     below; when either side is too slow for a direction to exist, the
    //     direction counts as unchanged);
    //   - the task's target basis still matches: a task issued with a far
    //     target is not continued once far mode ends, nor the reverse (the
    //     target would be wrong by more than ten metres either way);
    //   - the full stop has not engaged - it cannot have: entering it clears
    //     the tasks and invalidates this issue state (as do the snap, the
    //     stop deadzone, an attack window, a vehicle transition and a ped
    //     rebuild), so reaching this code with a live issue state already
    //     means "not stopped since".
    // Every issue is logged with its reason (0.5.3, TaskIssueReason), so a
    // field report can separate the benign far-mode near_goal rhythm (one
    // re-issue per ~9 m of running) from a dir_change / stall misfiring on
    // packet jitter. A fresh task is therefore issued only when the ped
    // closes to within the reissue distance of its target, the smoothed
    // direction swings past 30 degrees, the far-mode basis flips, the issue
    // state was invalidated, or the task is judged stalled:
    //   The stall judgement is a HEURISTIC, not a task-status query.
    //   GET_SCRIPT_TASK_STATUS exists in natives.h but takes a task-type
    //   hash whose value nothing in this repository confirms, and an
    //   unconfirmed hash is not guessed. Instead the ped's own movement is
    //   measured from its coordinates between ticks: while the peer moves at
    //   kTaskStallPeerMinMps or faster with kTaskStallTargetMinM or more
    //   still to go, a ped that has not moved kTaskStallMoveM within
    //   kTaskStallSec is judged stalled (its task ended, or never took) and
    //   the task is re-issued. The window restarts whenever the ped moves
    //   or a task is issued, so a healthy run never trips it.
    const float remainX = g_lastTaskX - myPos[0];
    const float remainY = g_lastTaskY - myPos[1];
    const float remain = std::sqrt(remainX * remainX + remainY * remainY);
    bool dirChanged = false;
    if (g_lastTaskDirValid && smoothDirOk) {
        // Both directions are unit vectors (the smoothed one by
        // construction, the issued one recorded as such below).
        const float dot = smoothDirX * g_lastTaskDirX + smoothDirY * g_lastTaskDirY;
        dirChanged = dot < kTaskDirChangeCos;
    }
    bool taskStalled = false;
    {
        const float refDx = myPos[0] - g_taskStallRefX;
        const float refDy = myPos[1] - g_taskStallRefY;
        if (refDx * refDx + refDy * refDy > kTaskStallMoveM * kTaskStallMoveM) {
            g_taskStallRefX = myPos[0];  // the ped is moving: the window restarts here
            g_taskStallRefY = myPos[1];
            g_taskStallRefAt = now;
        } else if (g_taskStallRefAt > 0 && now - g_taskStallRefAt >= kTaskStallSec) {
            taskStalled = g_lastTaskAt > 0 && peerSpeed >= kTaskStallPeerMinMps &&
                          remain >= kTaskStallTargetMinM;
            g_taskStallRefX = myPos[0];  // judge again after another window, not every tick
            g_taskStallRefY = myPos[1];
            g_taskStallRefAt = now;
        }
    }
    // The reissue distance follows the target basis: in far mode the task
    // is re-issued early, at kTaskFarReissueM remaining, so the ped is
    // always chasing a point far outside its arrival zone; otherwise the
    // 0.5.2 continuation distance applies.
    const float reissueDist = farNow ? kTaskFarReissueM : kTaskContinueDistM;
    const bool farMismatch = g_lastTaskAt > 0 && farNow != g_lastTaskFar;
    TaskIssueReason reason = TaskIssueReason::None;
    if (g_lastTaskAt <= 0) reason = g_taskPendingReason;  // invalidated (or the very first issue)
    else if (taskStalled) reason = TaskIssueReason::Stall;
    else if (dirChanged) reason = TaskIssueReason::DirChange;
    else if (farMismatch) reason = TaskIssueReason::Reset;  // the target basis flipped under the running task
    else if (remain < reissueDist) reason = TaskIssueReason::NearGoal;
    if (reason != TaskIssueReason::None) {
        TASK::TASK_GO_TO_COORD_ANY_MEANS(g_remote, game::vec(taskPos[0], taskPos[1], taskPos[2]),
                                         speed, Entity{}, FALSE, 0, 0.f);
        // One log line per issue (0.5.3): the reason, and how long the
        // previous task ran before it. A healthy run shows near_goal at a
        // steady multi-second rhythm and little else.
        if (g_lastTaskCallAt > 0)
            util::log("online: task reissue: reason=%s after %lld ms", taskIssueReasonName(reason),
                      (long long)((now - g_lastTaskCallAt) * 1000.0));
        else
            util::log("online: task reissue: reason=%s (no previous issue)", taskIssueReasonName(reason));
        g_lastTaskCallAt = now;
        g_lastTaskAt = now;
        g_lastTaskX = taskPos[0];
        g_lastTaskY = taskPos[1];
        g_lastTaskFar = farNow;
        if (smoothDirOk) {
            g_lastTaskDirX = smoothDirX;
            g_lastTaskDirY = smoothDirY;
            g_lastTaskDirValid = true;
        } else if (peerSpeed > 0.05f) {
            g_lastTaskDirX = cur.vel[0] / peerSpeed;
            g_lastTaskDirY = cur.vel[1] / peerSpeed;
            g_lastTaskDirValid = true;
        } else {
            g_lastTaskDirValid = false;  // too slow for a direction: counts as unchanged later
        }
        g_taskPendingReason = TaskIssueReason::First;  // consumed: an unexplained fresh issue is a first
        g_taskStallRefX = myPos[0];
        g_taskStallRefY = myPos[1];
        g_taskStallRefAt = now;
    }
    // Velocity Assist (0.2.1, see the constants block): while the peer is moving,
    // the ped's physics velocity is set every frame to the peer's interpolated
    // velocity plus a capped, error-proportional correction. The walk task above
    // still owns the gait and the steering; the velocity only helps the ped's
    // body keep up with where the task is taking it, without ever writing the
    // position itself (the 0.1.9/0.1.10 lesson: per-frame placement kills the
    // walk cycle). With the toggle off, nothing here runs and the movement is
    // exactly 0.2.0's. 0.5.1 retuned the correction (gentler gain and cap, see
    // the constants) and added the kVelAssistDeadbandM deadband: inside it the
    // velocity is the peer's own, uncorrected, so the ped tracks without the
    // correction hunting around the target and overshooting.
    if (g_cfg.velocityAssist && peerSpeed >= kStopSpeedMps) {
        float cx = 0.f, cy = 0.f;
        if (errH >= kVelAssistDeadbandM) {
            cx = (cur.pos[0] - myPos[0]) * kVelAssistGain;
            cy = (cur.pos[1] - myPos[1]) * kVelAssistGain;
            const float cl = std::sqrt(cx * cx + cy * cy);
            if (cl > kVelAssistMaxCorrMps) {
                const float s = kVelAssistMaxCorrMps / cl;
                cx *= s;
                cy *= s;
            }
        }
        ENTITY::SET_ENTITY_VELOCITY(g_remote,
                                    game::vec(cur.vel[0] + cx, cur.vel[1] + cy, cur.vel[2]));
    }
    g_syncState = SyncState::Walk;
}

// ---- PvP damage tracking (sender side) ------------------------------------------------------
// While PvP damage can flow, watch the health of the ped that carries the damage
// in *this* game - the hitbox proxy while it exists, the reproduced ped itself
// otherwise (see the damage-setup section). Both carry a kPvpHealthBuffer HP
// pool (0.3.0): a drop is damage somebody here dealt to it, measured as a delta
// against the last tracked value, and the pool is topped straight back up to
// the buffer whatever dealt the damage, so the reproduction can never die on
// this side - it dies only when the peer's own player does, which arrives
// through the snapshot's dead flag and the lifecycle's respawn path. Only the
// part attributable to the local player is sent to the peer as a Damage EVENT
// (reliable, ACK + retransmit), capped at kDamageEventCap per hit - the peer
// applies it to their own player, whose health is the one that matters.
// Attribution: the game's damaged-by query for the local player, or (when it
// has no answer) the local player having been in melee combat / shooting
// within kDamageAttribSec. Environmental damage (a random car running the ped
// over, falls, NPCs) has neither and is dropped. The attribution record is
// cleared after every judged drop, so one hit cannot be counted twice.
void trackPedDamage(Ped p, int* lastHp, double now) {
    const int hp = ENTITY::GET_ENTITY_HEALTH(p);
    if (*lastHp < 0) {
        *lastHp = hp;
        return;
    }
    if (hp >= *lastHp) {
        *lastHp = hp;
        return;
    }
    const int dmg = *lastHp - hp;
    Ped me = game::me();
    bool mine = false;
    if (game::exists(me)) {
        mine = engine::entity::damagedBy(toHandle(p), toHandle(me)) ||
               now - g_lastLocalAttackAt <= kDamageAttribSec;
    }
    if (mine && dmg > 0) {
        const int send = std::min(dmg, kDamageEventCap);
        net::sendEvent(netproto::EventKind::Damage, uint64_t(send), 0);
        util::log("online: dealt %d damage to the remote player (sent %d, per-hit cap %d)",
                  dmg, send, kDamageEventCap);
    }
    ENTITY::CLEAR_ENTITY_LAST_DAMAGE_ENTITY(p);
    // Topped back up at once, whoever dealt it: the pool is a measuring device,
    // not a health bar (0.3.0).
    ENTITY::SET_ENTITY_HEALTH(p, kPvpHealthBuffer, Entity{}, FALSE, FALSE);
    *lastHp = kPvpHealthBuffer;
}

void trackRemoteDamage(double now) {
    if (!g_cfg.pvpMode || effectiveInvincible()) {
        // No damage path is live (PvP off, or the reproduction is invincible):
        // the buffer measurement is not run at all.
        g_remoteLastHp = -1;
        g_hitboxLastHp = -1;
        return;
    }
    // The hitbox carries the damage while the proxy is up; the visual's own HP
    // is scenery then and is not watched.
    if (hitboxProxyWanted() && game::exists(g_hitbox)) {
        trackPedDamage(g_hitbox, &g_hitboxLastHp, now);
        return;
    }
    if (!game::exists(g_remote)) {
        g_remoteLastHp = -1;
        return;
    }
    trackPedDamage(g_remote, &g_remoteLastHp, now);
}

// Blip + overhead name for the reproduced ped. While the peer is out of spawn range
// there is no ped: the blip alone keeps following the newest snapshot position, so the
// peer stays findable on the map (the overhead name needs a ped and is skipped then).
void drawRemoteMarkers() {
    const bool havePed = game::exists(g_remote);
    if (!havePed && !g_snapLast.valid) return;
    if (engine::blips::available()) {
        if (havePed) {
            const engine::Handle h = toHandle(g_remote);
            // Blip: attach once; if the game would not pin it, follow with moveTo each frame.
            if (!g_blip) {
                g_blip = engine::blips::addAt(engine::entity::position(h), util::joaat("blip_style_friendly"));
                if (g_blip) {
                    engine::blips::setIcon(g_blip, util::joaat("blip_npc"));
                    g_blipAttached = engine::blips::attach(g_blip, h);
                }
            } else if (!g_blipAttached || !engine::blips::exists(g_blip)) {
                engine::blips::moveTo(g_blip, engine::entity::position(h));
            }
        } else {
            // No ped: a plain coordinate blip on the snapshot position. A blip that was
            // attached to a now-deleted ped cannot be re-aimed with SET_BLIP_COORDS, so
            // it is recreated as a coordinate blip.
            const engine::Vec3 at{g_snapLast.s.pos[0], g_snapLast.s.pos[1], g_snapLast.s.pos[2]};
            if (g_blip && (g_blipAttached || !engine::blips::exists(g_blip))) {
                engine::blips::remove(g_blip);
                g_blipAttached = false;
            }
            if (!g_blip) {
                g_blip = engine::blips::addAt(at, util::joaat("blip_style_friendly"));
                if (g_blip) engine::blips::setIcon(g_blip, util::joaat("blip_npc"));
            } else {
                engine::blips::moveTo(g_blip, at);
            }
        }
    }
    if (!havePed) return;
    // Overhead name (ViceHook overlay via ui::, projected like npc.cpp's marker).
    if (ui::hidden()) return;
    Vector3 head = game::coords(g_remote);
    head.z += 2.2f;
    float sx, sy;
    if (!game::worldToScreen(head, &sx, &sy)) return;
    const float d = game::dist(game::coords(g_remote), game::coords(game::me()));
    const std::string label = util::fmt("%s  %.0f m", g_peerName.c_str(), d);
    const float lw = float(util::utf8Len(label)) * 0.0125f * 0.56f / ui::winAspect();
    ui::rect(sx - lw * 0.5f - ui::PX(6), sy - ui::PY(10), lw + ui::PX(12), ui::PY(20), 0x0A0713C8);
    ui::text(label, sx, sy, 0.0125f, 0xFFFFFFFF, 1);
}

void handleEvent(const net::Inbox& in) {
    using namespace netproto;
    switch (static_cast<EventKind>(in.event.kind)) {
    case EventKind::ModelChanged:
        // The snapshot stream carries the model too; the rebuild happens in applyRemote.
        util::log("online: peer changed model (event)");
        break;
    case EventKind::EnterVehicle:
    case EventKind::ExitVehicle:
        // Same: transitions are visible in the snapshot flags; nothing extra to do in MVP.
        break;
    case EventKind::Respawned:
        g_snapPrev.valid = false;  // force a snap to the respawn position
        break;
    case EventKind::Damage: {
        // PvP: the peer dealt this much damage to our player (they tracked it on the
        // reproduced ped in their game). Apply it to the local player; at 0 the
        // game's own death/respawn takes over, and the session recovers through the
        // usual snapshot flow (our kFlagDead clears when we are back).
        // Note: there is no SET_PED_TO_RAGDOLL-style native in this SDK's natives.h
        // (only IS_PED_RAGDOLL / SET_PED_CAN_RAGDOLL), so no forced hit reaction /
        // ragdoll is applied here - the health change itself is the sync.
        if (!g_cfg.pvpMode) break;
        Ped me = game::me();
        if (!game::exists(me)) break;
        const int dmg = int(in.event.a);
        if (dmg <= 0) break;
        const int hp = ENTITY::GET_ENTITY_HEALTH(me);
        int next = hp - dmg;
        if (next < 0) next = 0;
        ENTITY::SET_ENTITY_HEALTH(me, next, Entity{}, FALSE, FALSE);
        util::log("online: took %d damage from the remote player (hp %d -> %d)", dmg, hp, next);
        break;
    }
    case EventKind::VehicleExploded: {
        // Vehicle explosion sync (0.4.0): the vehicle the peer was driving died
        // in their game. Explode the entity that represents that vehicle here:
        // their reproduced vehicle, or - when they were riding in *my* car and
        // it was their copy of it that blew up - my own vehicle. Once per
        // reproduced vehicle / ride (the flags reset on respawn / a new ride):
        // the sender's watch fires once per vehicle already, but a fresh copy
        // must be able to explode again.
        // EXPLODE_VEHICLE's argument pattern follows the SDK declaration
        // (vehicle, audible, invisible, culprit entity) - no usage example of
        // it exists anywhere in this repository to copy from.
        if (game::exists(g_remoteVeh)) {
            if (!g_remoteVehExploded) {
                g_remoteVehExploded = true;
                VEHICLE::EXPLODE_VEHICLE(g_remoteVeh, TRUE, FALSE, Entity{});
                util::log("online: vehicle explosion sync: exploded the reproduced vehicle");
            }
        } else if (g_remoteRidingMine && !g_myVehExploded) {
            Ped me = game::me();
            if (game::exists(me)) {
                const engine::Handle mh = toHandle(me);
                const engine::Handle mv = engine::ped::vehicleUsing(mh);
                if (mv.valid() && engine::ped::inAnyVehicle(mh)) {
                    g_myVehExploded = true;
                    VEHICLE::EXPLODE_VEHICLE(toEntity(mv), TRUE, FALSE, Entity{});
                    util::log("online: vehicle explosion sync: the peer's copy of my vehicle blew up; exploded my vehicle");
                }
            }
        }
        break;
    }
    case EventKind::Bye:
        disconnect(false, "the other player left");
        break;
    }
}

// ---- time sync (the host's clock is the authority) ---------------------------------------------
// The client matches the host's time of day: unconditionally on the first snapshot of a
// session, after that only when the drift reaches kTimeSyncThresholdSec game seconds - the
// clock is never rewritten per frame (that would flicker shadows and lighting). The host
// ignores the client's clock entirely, and the Sync Time menu toggle turns applying off.
void applyPeerClock(const netproto::Snapshot& s) {
    if (g_isHost || !g_cfg.syncTime) return;
    if (!(s.flags & netproto::kFlagClockValid)) return;
    const int host = int(s.clockSecOfDay);
    if (host > 86399) return;
    const int mine = CLOCK::GET_CLOCK_HOURS() * 3600 + CLOCK::GET_CLOCK_MINUTES() * 60 +
                     CLOCK::GET_CLOCK_SECONDS();
    int diff = host - mine;  // circular difference, so 23:59 vs 00:01 is 2 minutes, not a day
    if (diff > 43200) diff -= 86400;
    if (diff < -43200) diff += 86400;
    const int adiff = diff < 0 ? -diff : diff;
    if (g_clockSynced && adiff < kTimeSyncThresholdSec) return;
    CLOCK::SET_CLOCK_TIME(host / 3600, (host % 3600) / 60, host % 60, FALSE);
    util::log("online: clock %s to the host's %02d:%02d:%02d (drift was %+d s)",
              g_clockSynced ? "re-synced" : "synced", host / 3600, (host % 3600) / 60,
              host % 60, diff);
    g_clockSynced = true;
}

// ---- weather sync (the host's weather is the authority, like the clock) -----------------------
// The client applies the host's weather on the first snapshot of a session and after
// that only when the received hash changes - never per frame. The apply call is the
// same one the base mod's Time & Weather page uses (world.cpp applyWeather).
void applyPeerWeather(const netproto::Snapshot& s) {
    if (g_isHost || !g_cfg.syncWeather) return;
    if (!(s.flags & netproto::kFlagWeatherValid) || !s.weatherHash) return;
    if (g_weatherSynced && s.weatherHash == g_weatherApplied) return;
    MISC::SET_WEATHER_TYPE(Hash(s.weatherHash), TRUE, FALSE, TRUE, 0.0f, FALSE, FALSE);
    util::log("online: weather %s to the host's 0x%08X", g_weatherSynced ? "changed" : "synced",
              unsigned(s.weatherHash));
    g_weatherApplied = s.weatherHash;
    g_weatherSynced = true;
}

void pollNet(double now) {
    // Snapshots (double buffer, latest seq wins - enforced in net.cpp too).
    netproto::Snapshot s;
    uint32_t seq = 0;
    if (net::latestSnapshot(&s, &seq) && seq != g_lastSnapSeq) {
        if (!g_lastSnapSeq || seq > g_lastSnapSeq) {
            g_snapPrev = g_snapLast;
            g_snapLast = TimedSnap{s, now, true};
            g_lastSnapSeq = seq;
            g_lastRecvAt = now;
            g_dbgPeerSpeed = (s.flags & netproto::kFlagInVehicle) ? horizSpeed(s.vehVel) : horizSpeed(s.vel);
            g_warned = false;
            if (g_state == State::Connected) {
                applyPeerClock(s);
                applyPeerWeather(s);
                if (s.pedModelKey && !game::exists(g_remote)) spawnRemotePed(s);
            }
        }
    }
    // Control packets.
    net::Inbox in;
    while (net::pollInbox(&in)) {
        g_lastRecvAt = now;
        switch (in.type) {
        case netproto::Type::Hello:
            if (g_state == State::Connected && in.fromNewPeer) {
                // Reconnect takeover (0.2.1): the peer restarted and is joining
                // again - from a new address, typically long before the old
                // session's 10 s silence timeout would fire. The net layer has
                // already replaced the session (new id, clean seq baselines);
                // do the same on this side and fall through to the fresh-join
                // path below, instead of ignoring the HELLO and leaving the
                // peer frozen in its old session (the reconnect bug).
                util::log("online: the peer reconnected from a new address (%s:%u); resetting the session",
                          in.fromIp.c_str(), unsigned(in.fromPort));
                deleteRemoteEntities();
                resetSessionState();
                g_state = State::Listening;
            }
            if (g_state == State::Listening) {
                char name[64];
                netproto::getName(in.hello.name, name, sizeof name);
                Ped me = game::me();
                net::sendWelcome(g_cfg.name, game::exists(me) ? game::modelOf(me) : 0);
                onConnected(name);
                if (in.hello.pedModelKey) {
                    netproto::Snapshot seed{};
                    seed.pedModelKey = in.hello.pedModelKey;
                    const Vector3 mp = game::exists(me) ? game::coords(me) : Vector3{};
                    seed.pos[0] = mp.x; seed.pos[1] = mp.y; seed.pos[2] = mp.z;
                    spawnRemotePed(seed);  // refined by the first real snapshot
                }
            } else if (g_state == State::Connected) {
                // A HELLO retransmit from the peer of the running session (same
                // address): our WELCOME never reached them. Answer it again -
                // ignoring it would leave them retrying until they give up,
                // while this side believes the session is up.
                Ped me = game::me();
                net::sendWelcome(g_cfg.name, game::exists(me) ? game::modelOf(me) : 0);
            }
            break;
        case netproto::Type::Welcome:
            if (g_state == State::Connecting) {
                char name[64];
                netproto::getName(in.welcome.name, name, sizeof name);
                onConnected(name);
                if (in.welcome.pedModelKey) {
                    netproto::Snapshot seed{};
                    seed.pedModelKey = in.welcome.pedModelKey;
                    Ped me = game::me();
                    const Vector3 mp = game::exists(me) ? game::coords(me) : Vector3{};
                    seed.pos[0] = mp.x; seed.pos[1] = mp.y; seed.pos[2] = mp.z;
                    spawnRemotePed(seed);
                }
            }
            break;
        case netproto::Type::Event:
            handleEvent(in);
            break;
        case netproto::Type::Pong:
            // RTT from our own game timer, echoed back by the peer's net thread.
            g_pingMs = int(uint32_t(MISC::GET_GAME_TIMER()) - in.pingTickMs);
            if (g_pingMs < 0 || g_pingMs > 60000) g_pingMs = -1;
            break;
        case netproto::Type::Bye:
            disconnect(false, "the other player left");
            return;
        default:
            break;
        }
    }
}

}  // namespace

int buildMenu() {
    if (!g_cfgLoaded) loadCfg();
    const int id = ui::create("Online Co-op");
    ui::get(id)
        .action("Host (Port)", "Wait for the other player on the port in online.ini (Host Port below). They join with your IP address (LAN or Tailscale).", [] {
            startHost();
        })
        .val([] { return util::fmt("UDP %d", g_cfg.hostPort); })
        .action("Join IP", "Type the host's IP and port, e.g. 192.168.1.20:27450 or 100.64.0.2:27450 (Tailscale).", [] {
            const std::string init = util::fmt("%s:%d", g_cfg.joinIp.c_str(), g_cfg.joinPort);
            ui::textInput("Host IP:Port", init, [](const std::string& v) {
                const size_t colon = v.rfind(':');
                std::string ip = util::trim(colon == std::string::npos ? v : v.substr(0, colon));
                int port = g_cfg.joinPort;
                if (colon != std::string::npos) {
                    const int p = std::atoi(v.substr(colon + 1).c_str());
                    if (p > 0 && p <= 65535) port = p;
                }
                if (ip.empty()) return util::notify("Online: no IP given");
                startJoin(ip, port);
            });
        })
        .action("Test: Mirror Bot", "One-PC test (loopback bot, connects over 127.0.0.1): a dummy player appears beside you and mirrors everything you do - walk, run, drive - 3 m to your right. It talks the real UDP/protocol path, so movement, PvP (Hitbox Proxy) and vehicle sync can be checked alone, with no second PC. Its model is your own (a protagonist model, like a real peer). Disconnect stops the bot.", [] {
            startBot(bot::Mode::Mirror);
        })
        .action("Test: Patrol Bot", "One-PC test (loopback bot, connects over 127.0.0.1): a dummy player walks to a point 10 m ahead of where you stand, sprints back and stops for 2 s, repeating, so you can stand still and watch its walking/running animation and test aiming, shooting and the one-shot fix at it (Hitbox Proxy). Disconnect stops the bot.", [] {
            startBot(bot::Mode::Patrol);
        })
        .action("Disconnect", "Leave the session and remove the other player's character from your game.", [] {
            disconnect(true, "disconnected");
        })
        .info("Status", "Session state, the other player's name, distance and ping, plus sync debug: error to the target position, the peer's speed and the current sync state.", [] {
            switch (g_state) {
            case State::Listening: return util::fmt("Hosting on UDP %d - waiting...", g_cfg.hostPort);
            case State::Connecting: return std::string("Joining...");
            case State::Connected: {
                float d = 0;
                if (game::exists(g_remote) && game::exists(game::me()))
                    d = game::dist(game::coords(g_remote), game::coords(game::me()));
                const std::string ping = g_pingMs >= 0 ? util::fmt("%d ms", g_pingMs) : std::string("-");
                return util::fmt("Connected: %s - %.0f m - ping %s | err %.2f m | peer %.2f m/s | %s",
                                 g_peerName.c_str(), d, ping.c_str(), g_dbgErrM, g_dbgPeerSpeed,
                                 syncStateName());
            }
            default: return std::string("Off");
            }
        })
        .info("RemotePed", "Debug for the other player's character in your game: whether it exists, its handle, the model key the peer asked for, its distance and its spawn state. If the other player vanishes, this row separates a network problem (Status stops updating) from a spawn problem (this row).", [] {
            const bool ex = game::exists(g_remote);
            const uint64_t want = g_snapLast.valid ? g_snapLast.s.pedModelKey : 0;
            float d = g_dbgPeerDistM;
            if (ex && game::exists(game::me()))
                d = game::dist(game::coords(g_remote), game::coords(game::me()));
            const char* st = remoteStateName();
            if (ex && (g_remoteState == RemoteState::Spawning || g_remoteState == RemoteState::None ||
                       g_remoteState == RemoteState::OutOfRange || g_remoteState == RemoteState::Lost))
                st = g_remoteUsingFallback ? "Fallback" : "Ok";
            std::string fb;
            if (g_remoteUsingFallback && ex)
                fb = util::fmt(" (fallback model 0x%016llX)", (unsigned long long)g_remoteModel);
            else if (g_remoteUsingGeneric && ex)
                fb = util::fmt(" (generic model 0x%016llX)", (unsigned long long)g_remoteModel);
            std::string hb;
            if (game::exists(g_hitbox))
                hb = util::fmt(" | hitbox placed (model 0x%016llX)", (unsigned long long)g_hitboxModel);
            else if (g_cfg.hitboxProxy && g_cfg.pvpMode)
                hb = " | hitbox not spawned";
            else
                hb = " | hitbox off";
            return util::fmt("%s | handle %llu | model 0x%016llX%s | %.0f m | %s%s",
                             ex ? "exists" : "missing",
                             (unsigned long long)(ex ? g_remote.a : 0),
                             (unsigned long long)want, fb.c_str(), d, st, hb.c_str());
        })
        .list("Movement Mode", &g_cfg.moveMode, {"Animated (Task)", "Direct Lerp"}, "Animated (default) walks/runs the other player's character with the game's own gait towards the synced position (the original 0.1.0 task hybrid, restored in 0.1.8); small errors are closed by the walk task itself - a led task target and an error-based speed boost - and it only snaps directly at 5 m or more of drift. Direct Lerp places it on the interpolated position every frame instead (smooth and exact, but it slides with no walking animation). Saved as move_mode in online.ini.", [] {
            saveCfg();
            invalidateTaskIssue();   // force a fresh task issue / placement next tick
            g_remoteStopped = false;
            g_directCleared = false;
        })
        .toggle("Velocity Assist", &g_cfg.velocityAssist, "Animated (Task) mode only: while the other player is moving, their character's physics velocity is set every frame to their synced velocity plus a small correction towards the target, so it keeps up without the position ever being written directly (writing it killed the walking animation in an earlier build). The walk/run animation still comes from the game's own movement task. On by default; turn it off to compare - off is exactly the previous build's movement. Saved as velocity_assist in online.ini.", [] {
            saveCfg();
        })
        .action("Player Name", "The name shown over your character on the other player's screen.", [] {
            ui::textInput("Player name", g_cfg.name, [](const std::string& v) {
                const std::string t = util::trim(v);
                if (!t.empty()) { g_cfg.name = t.substr(0, 24); saveCfg(); }
            });
        })
        .val([] { return g_cfg.name; })
        .integer("Host Port", &g_cfg.hostPort, 1, 65535, 1, "%d", "The UDP port Host listens on. Saved to online.ini.", [] { saveCfg(); })
        .toggle("PvP Mode", &g_cfg.pvpMode, "On (default): the two players can fight - attack animations are played back on the other player's character, and damage you deal to it is sent to them and applied to their player. Off: the other player's character is friendly and invincible in your game. Changing this rebuilds the other player's character.", [] {
            saveCfg();
            // Side and invincibility are set at spawn time, so rebuild the ped to be
            // sure the new mode is what the game actually runs.
            if (game::exists(g_remote)) deleteRemotePedOnly();
        })
        .toggle("Hitbox Proxy", &g_cfg.hitboxProxy, "On (default): the other player's character keeps their own model for looks, movement and vehicles, but the damage is carried by a second, invisible ped - an ordinary citizen model, made transparent (alpha 1) and placed just in front of their character, towards you - because some models (the protagonists) cannot be targeted or damaged directly. You aim and fight at the invisible citizen body; the damage you deal to it is what gets sent to the other player. The invisible ped exists only while they are on foot. While this is on it takes priority over Force Generic Ped Model below: their character is NOT rebuilt from the citizen model. Saved as hitbox_proxy in online.ini.", [] {
            saveCfg();
            if (!g_cfg.hitboxProxy) deleteHitbox();  // the visual takes its damage back (buffer mode)
            // Turning it on needs no action here: the next tick spawns and places the hitbox.
        })
        .toggle("Visual No Collision", &g_cfg.visualNoCollision, "A/B test for the peer who cannot be shot (on by default for the test): while Hitbox Proxy is on and the other player is on foot, the visible character's collision is switched off, so aim raycasts and bullets should pass through their (protagonist) model and reach the invisible hitbox in front of it. It is restored automatically whenever it does not apply - this off, Hitbox Proxy off, they get into a vehicle, their character is rebuilt, or you disconnect. Field check: with collision off their character might sink through the ground or its walking animation might change; if it does, turn this off and the offset hitbox alone carries the fix. Saved as visual_no_collision in online.ini.", [] {
            saveCfg();  // applyVisualCollision() picks the change up on the next tick, both ways
        })
        .toggle("Debug: Show Hitbox", &g_cfg.debugShowHitbox, "Debug aid for Hitbox Proxy: shows the invisible damage-carrying ped at half opacity (alpha 128) so you can see where it actually stands in front of the other player's character - and whether it is where your shots land. Off (default) it runs at alpha 1: invisible to the eye, but not alpha 0, which might have dropped it out of hit detection altogether. Saved as debug_show_hitbox in online.ini.", [] {
            saveCfg();  // updateHitboxProxy() applies the new alpha on the next tick
        })
        .toggle("Force Generic Ped Model", &g_cfg.forceGenericModel, "Test aid for the PvP target-lock problem: build the other player's character from an ordinary citizen model picked up from a nearby NPC, instead of the model they actually use. If they become targetable with this on, the lock belongs to their model (e.g. a protagonist model like Jason/Lucia); if nothing changes, the lock is not about the model. Changing this rebuilds the other player's character. Off by default. Has no effect while Hitbox Proxy (above) is on - the proxy takes priority.", [] {
            saveCfg();
            if (game::exists(g_remote)) deleteRemotePedOnly();  // rebuild with the new model choice
        })
        .toggle("Remote Player Invincible", &g_cfg.remoteInvincible, "Extra protection: the other player's character takes no damage in your game even with PvP Mode on. Off by default (and PvP Mode off also makes it invincible).", [] {
            saveCfg();
            if (game::exists(g_remote)) {
                if (effectiveInvincible()) deleteHitbox();  // no damage path at all while invincible
                applyVisualDamageMode();
            }
        })
        .toggle("Sync Time", &g_cfg.syncTime, "Client only: match the host's time of day when you connect, and re-sync when it drifts by a game minute or more. The host's clock is the authority - the host never takes yours. On by default.", [] {
            saveCfg();
        })
        .toggle("Sync Weather", &g_cfg.syncWeather, "Client only: match the host's weather when you connect, and again whenever the host's weather changes. The host's weather is the authority. On by default.", [] {
            saveCfg();
        })
        .toggle("Sync Nearby Traffic", &g_cfg.syncTraffic, "Off by default. While both players are near each other (within 150 m), the host sends the ambient vehicles around itself (up to 10 within 100 m, about 7 times a second) and the joining player's game stops spawning its own traffic and shows the host's cars instead, so the same vehicles are in the same places for both of you. Past 150 m apart it switches off and normal traffic returns; it resumes when you are back within 100 m. The host only sends the list while this is on on the host side too, so both players need it on. Saved as sync_traffic in online.ini.", [] {
            saveCfg();
            if (!g_cfg.syncTraffic) clearTrafficReplicas();
        })
        .info("How it works", "Both PCs run normal larp + ViceHook + Multiplay.asi. One hosts, the other joins by IP. Your characters and your vehicles are synced (no NPCs or missions; ambient traffic only with Sync Nearby Traffic on). To ride in the other player's car, walk up to it and press the usual enter-vehicle control: you are seated in a free passenger seat automatically, and you ride along in their car on their screen too.", [] { return std::string(); });
    return id;
}

void tick(double now) {
    if (!g_cfgLoaded) loadCfg();
    drainBotLogs();  // loopback bot (0.5.0): its lines reach ViceHook.log even between sessions
    if (g_state == State::Off) return;

    // Client: retransmit HELLO until the host answers (WELCOME flips us to Connected).
    if (g_state == State::Connecting) {
        if (g_helloTries < kHelloMaxTries && now - g_lastHelloAt >= kHelloRetrySec) {
            Ped me = game::me();
            net::sendHello(g_cfg.name, game::exists(me) ? game::modelOf(me) : 0);
            ++g_helloTries;
            g_lastHelloAt = now;
        }
        if (now - g_connectAt > kHelloMaxTries * kHelloRetrySec + 2.0) {
            disconnect(false, "no answer from the host (check IP, port and firewall)");
            return;
        }
    }

    pollNet(now);
    if (g_state == State::Off) return;  // a BYE may have disconnected us inside pollNet

    if (g_state == State::Connected) {
        // Timeout / silence handling.
        const double silent = now - g_lastRecvAt;
        if (silent > kTimeoutSec) {
            disconnect(false, "connection timed out (no packets for 10 s)");
            return;
        }
        if (silent > kWarnAfterSec && !g_warned) {
            g_warned = true;
            util::notify("Online: no packets from %s for 5 s...", g_peerName.c_str());
        }
        // Passenger sync: watch for the local player entering the reproduced
        // vehicle with the ordinary control (redirects the enter to a free
        // passenger seat). Runs every tick, before the snapshot build below.
        updateLocalRideState(now);
        // Explosion sync (0.4.0): watch the last vehicle I drove for its death,
        // so the peer's copy of it can be exploded via EVENT.
        watchLocalVehicleExplosion();
        // Outgoing snapshots at 20 Hz and a ping every second.
        if (now - g_lastSnapSentAt >= 1.0 / kSnapshotHz) {
            buildAndSendSnapshot();
            g_lastSnapSentAt = now;
        }
        if (now - g_lastPingSentAt >= 1.0) {
            g_pingSentTick = uint32_t(MISC::GET_GAME_TIMER());
            net::sendPing(g_pingSentTick);
            g_lastPingSentAt = now;
        }
        acquireGenericModel(now);
        updateRemoteLifecycle(now);
        applyRemote(now);
        updateTrafficSync(now);
        updateHitboxProxy(now);
        applyVisualCollision();  // 0.5.2: desired-state evaluation, restores itself on every transition
        maintainPvpGroups(now);
        trackRemoteDamage(now);
        drawRemoteMarkers();
    }
}

}  // namespace online
