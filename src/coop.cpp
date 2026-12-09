// Kerosene - Co-op (2 Players): a second controller plays a second character, like San Andreas on the PS2.
//
// larp (LARP_TRAINER=1, page version 2) publishes every pad slot's buttons on the "ZROX" page. When this menu
// writes coop_slot, larp hands that slot's whole state to us and the game sees that pad at rest, so Player 2's
// sticks never move Player 1. Player 2's character is a ped we drive with tasks:
//   Left stick  walk / run, relative to the camera     Cross (A)   held: sprint
//   Square (X)  jump                                   R2          attack the nearest ped in front
//   Triangle(Y) get in Player 1's vehicle / get out    Options     leave co-op
// The camera follows Player 1 (one screen, as in San Andreas), so Player 2 is kept close.
//
// Story Partner: in a mission where Jason and Lucia are together, Player 2 takes over the one you aren't. When
// Player 2 lets go of the stick, the story's own AI keeps him or her doing the mission.
#include "kerosene.h"

#include <cctype>
#include <cstdlib>
#include <cstring>

namespace coop {
namespace {

// ---- larp's shared page ------------------------------------------------------------------------
struct Page {
    volatile LONG magic, version, buttons, menuOpen, heartbeat;
    volatile LONG coopSlot, connected, slotButtons[4], coopButtons;
    volatile LONG coopAxes[6];  // f32 bits: LT, RT, LX, LY, RX, RY
    volatile LONG coopSeq;
    // Version 3 (larp's co-op aiming): every slot's axes, and an override of some of one slot's axes.
    volatile LONG slotAxes[4][6];  // f32 bits, same order as coopAxes
    volatile LONG ovrSlot, ovrMask;  // 1-4; bit i replaces axis i
    volatile LONG ovrAxes[6];
    volatile LONG split;  // version 4: split screen, bit 0 on, bit 1 swap the halves
    // Friendzone -> ViceHook (larp doesn't read it): bit 31 set = only the slots in bits 0-3 drive the menu,
    // so Player 2's pad never opens, closes or backs out of it. 0 = every pad, as normal.
    volatile LONG menuPads;
};
float bitsToF(LONG bits) {
    float f;
    memcpy(&f, &bits, sizeof f);
    return std::isfinite(f) ? f : 0.f;
}
LONG fToBits(float f) {
    LONG b;
    memcpy(&b, &f, sizeof b);
    return b;
}
constexpr uintptr_t kPageAt = 0x5A524F580000ull;
constexpr LONG kMagic = 0x5A524F58;
// larp's button bits
constexpr uint32_t B_MENU = 0x1, B_A = 0x4, B_B = 0x8, B_X = 0x10, B_Y = 0x20, B_L1 = 0x400, B_R1 = 0x800;

Page* page() {
    MEMORY_BASIC_INFORMATION mbi{};
    if (!VirtualQuery(reinterpret_cast<void*>(kPageAt), &mbi, sizeof mbi) || mbi.State != MEM_COMMIT) return nullptr;
    auto* p = reinterpret_cast<Page*>(kPageAt);
    if (p->magic != kMagic || p->version < 2) return nullptr;
    return p;
}
float axis(Page* p, int i) {
    LONG bits = p->coopAxes[i];
    float f;
    memcpy(&f, &bits, sizeof f);
    return std::isfinite(f) ? f : 0.f;
}

// ---- settings ----------------------------------------------------------------------------------
enum Mode { PARTNER, STORY, MODEL };
int g_as = 0;          // index into asOptions()
int g_padChoice = 0;   // 0 auto (press Cross), 1-4 a fixed controller
int g_weapon = 0;      // index into kArmNames
// Player 2's weapons. The game carries 2 handguns, 2 long guns, 1 melee and 1 throwable at most, so each kit fills
// those places with one weapon of each kind (later ones of a full kind replace earlier ones).
const std::vector<std::string> kArmNames = {"Full Arsenal", "Basic", "Gunslinger", "Heavy", "Stealth", "Unarmed"};
const std::vector<std::vector<std::string>> kArmKits = {
    {"Melee", "Throwables", "Pistols", "Revolvers", "SMGs", "Shotguns", "Assault Rifles"},  // Full Arsenal
    {"Melee", "Pistols", "SMGs"},                                                          // Basic
    {"Pistols", "Revolvers", "Shotguns", "Assault Rifles"},                                // Gunslinger
    {"Throwables", "Machine Guns", "Heavy & Launchers", "Assault Rifles"},                 // Heavy
    {"Melee", "Throwables", "Pistols", "SMGs"},                                            // Stealth
};
bool g_showHud = true;
int g_splitMode = 0;                         // Split Screen: 0 off, 1 always, 2 when apart (Lego style)
bool g_splitSwap = false;                     // Swap Halves
int g_splitLayout = 0;                        // Split Layout: 0 side by side, 1 top and bottom
bool g_splitPaired = false;                   // Frame Gen Friendly: only whole pairs are shown (halves the frame rate)
int g_splitQuality = 2;                       // Split Quality: 0 your own settings, 1 balanced, 2 performance, 3 ultra performance
bool g_p1WantsAim = false;                    // Player 1 holding L2 on foot (the shared view splits while she aims)
double g_p1AimUntil = 0;
bool g_aimSplit = false;                      // Aim Over The Shoulder: Player 1 aiming splits the shared view (heavier)
bool g_splitByAim = false;                    // split only because Player 1 aims (no quality change: no hitch)
bool g_splitSharp = false;                    // Split Picture: Sharp (DLSS fresh each frame, lower settings) / Smooth
int g_splitLeash = 1;                         // Split: keep you within 0 off, 1 about 5 cars (25 m), 2 about 10 cars (50 m)
bool g_splitBoost = true;                     // Split Screen Boost: thinner traffic and crowds while split
bool g_autoSplit = false;                     // "when apart" has split right now
bool g_splitActive = false;                 // split screen running this frame
bool g_p1StickTurned = false;               // split: Player 1's left stick turned for the camera shown
float g_p2CamYaw = 0, g_p2CamPitch = -12.f; // Player 2's own camera in split screen (right stick)
Vector3 g_p2CamPos;
bool g_p2CamSet = false;
bool g_p1AutoAim = false;  // Player 1 locks onto people when shooting without the L2 crosshair
bool g_invincible = false, g_keepClose = true, g_respawn = true, g_sharedCam = true;
uint64_t g_modelKey = 0;
std::string g_modelName;
int g_catMenu = -1, g_modelMenu = -1, g_cat = 0;

std::vector<std::pair<uint32_t, std::string>> stories() {
    static std::vector<std::pair<uint32_t, std::string>> s = peds::storyCharacters();
    return s;
}
std::vector<std::string> asOptions() {
    std::vector<std::string> o{"Story Partner (Jason / Lucia)"};
    for (auto& c : stories()) o.push_back(c.second);
    o.push_back("Ped Model (Choose Below)");
    return o;
}
Mode modeOf(int as) {
    if (as == 0) return PARTNER;
    if (as <= int(stories().size())) return STORY;
    return MODEL;
}

// ---- state -------------------------------------------------------------------------------------
enum State { OFF, JOINING, STARTING, ON };
State g_state = OFF;
int g_slot = 0;              // 1-4 while ON
int g_lastSlot = 0;          // the controller that last joined this session
int g_excludeSlot = -1;      // the slot that pressed "Start" (Player 1)
int g_menuSlot = -1;         // the pad that last worked the menu (Player 1's)
uint32_t g_menuPrev[4] = {};
uint32_t g_prevSlotButtons[4] = {};
double g_joinAt = 0;
bool g_r2Held = false;
Ped g_p2Lock, g_p1Lock;
double g_p2AimTaskAt = 0, g_p2ShotAt = 0;
float g_p2DirX = 0, g_p2DirY = 1;
bool g_p2HasDir = false;
Vector3 g_p2AimPoint, g_p2Go, g_p2AimSent;
Ped g_p2;
bool g_p2Ours = false;       // we made it (delete it on Stop); false: a story character we borrowed
std::string g_p2Name;
uint32_t g_prevButtons = 0;
double g_lastMove = 0, g_deadAt = 0;
float g_lastDirX = 0, g_lastDirY = 0;
int g_lastPace = 0;
bool g_moving = false;
bool g_follow = true, g_following = false, g_killReward = true;
double g_lastInputAt = 0, g_followAt = 0;
int g_p2Kills = 0;
Ped g_killWatch;
engine::Handle g_entering;   // the vehicle Player 2 is walking to and getting into
double g_enterAt = 0;
int g_enterSeat = 0;
int g_weaponIdx = -1;        // -1: fists
int g_driveAction = -1;
Vector3 g_vehPos;
double g_vehPosAt = 0;
double g_driveAt = 0;

void camOff();
void splitFlag(bool on);
bool rayHit(const Vector3& from, const Vector3& to, Entity ignore, Vector3* at, int flags = 1 | 2 | 16);
struct Crosshair {
    bool on = false;
    float x = 0.5f, y = 0.5f;
    Ped lock;
    Vector3 aim;
};
Crosshair g_x1, g_x2;

// A San Andreas style weapon wheel each player has of their own (the game's wheel doesn't open under our camera):
// hold L1, point the right stick at a weapon, let go of L1 to take it. A quick tap of L1 is the previous weapon.
struct Wheel {
    bool open = false;
    double heldAt = 0;
    int sel = 0;
    std::vector<std::pair<uint32_t, std::string>> items;  // fists first
};
Wheel g_wheel1, g_wheel2;
// Returns true while the wheel has the right stick (the caller keeps it from the camera / crosshair).
bool wheelTick(Wheel& w, Ped ped, bool held, float rsx, float rsy, float cx, uint32_t accent, const char* who, int* idx);
const std::vector<engine::Handle>& nearPeds(double now);
void updateCrosshair(Crosshair& c, Ped owner, float rsx, float rsy, float dt, double now);
void startCrosshair(Crosshair& c, Ped owner, Ped first);
void drawCrosshair(const Crosshair& c, uint32_t rgba, const char* who);
int p1Slot(Page* p);

void releasePad() {
    if (Page* p = page()) {
        InterlockedExchange(&p->coopSlot, 0);
        if (p->version >= 3) InterlockedExchange(&p->ovrMask, 0);
        InterlockedExchange(&p->menuPads, 0);
    }
    g_slot = 0;
}

bool alive(const Ped& p) { return game::exists(p) && !engine::entity::isDead(toHandle(p)); }

// Arms Player 2 with the chosen kit, one weapon of each kind through the game's inventory (worker fiber), with
// the game's own loadout on top where it has one for that kit.
void armP2() {
    const int kit = g_weapon;
    if (kit < 0 || kit >= int(kArmKits.size())) return;  // Unarmed
    jobs::post("Co-op: arming Player 2", [kit] {
        Ped p = g_p2;
        if (!game::exists(p)) return;
        if (kit >= 1 && kit <= 4) engine::ped::giveWeaponSet(toHandle(p), kit - 1);
        for (uint32_t w : weapons::starterKit(kArmKits[size_t(kit)])) {
            if (!game::exists(p)) return;
            weapons::giveTo(p, w, false);
        }
        g_weaponIdx = -1;
        const int n = int(weapons::owned(p).size());
        util::log("coop: Player 2 armed with %d weapons (%s)", n, kArmNames[size_t(kit)].c_str());
        if (n) util::toast("Player 2: %d weapons (L1 / R1 to switch)", n);
        else util::toast("Player 2 couldn't be given weapons (ViceHook.log)");
    });
}

void setUp(Ped p, bool ours) {
    const engine::Handle h = toHandle(p), me = toHandle(game::me());
    if (ours) {
        engine::entity::keep(h);
        engine::ped::setSide(h, engine::ped::side(me));
        engine::ped::stripLaw(h);
        engine::entity::setHealth(h, 400);
    }
    // A story character brought out of the story can still be hidden or ghosted: show it, solid, on the ground.
    ENTITY::SET_ENTITY_VISIBLE(p, TRUE);
    ENTITY::RESET_ENTITY_ALPHA(p);
    ENTITY::SET_ENTITY_COLLISION(p, TRUE, TRUE, TRUE);
    ENTITY::FREEZE_ENTITY_POSITION(p, FALSE);
    engine::ped::ignoreEvents(h);
    engine::entity::setInvincible(h, g_invincible);
    engine::ped::clearTasks(h, false);
}

// The other protagonist, if the story has him or her out right now (no spawning: that's the mission's).
Ped storyPartner() {
    Ped me = game::me();
    Ped best;
    float bestD = 200.f;
    for (auto& c : stories()) {
        if (c.second != "Jason" && c.second != "Lucia") continue;
        Ped p = peds::storyCharacterPed(c.first, false);
        if (!alive(p) || p == me) continue;
        const float d = engine::dist(toVec3(game::coords(p)), toVec3(game::coords(me)));
        if (d < bestD) { bestD = d; best = p; }
    }
    return best;
}

// Worker fiber: find or make Player 2's character next to Player 1.
void makeP2() {
    const bool queued = jobs::post("Co-op: Player 2's character", [] {
        Ped me = game::me();
        if (!game::exists(me)) { g_state = OFF; releasePad(); return; }
        const Mode mode = modeOf(g_as);
        Ped p;
        bool ours = false;
        std::string name;
        Vector3 pos = game::offset(me, 1.5f, -1.0f, 0.f);
        float z = 0;
        if (game::groundZ(pos, &z) && std::fabs(z - pos.z) < 4.f) pos.z = z;

        // A story character the game keeps "at home" isn't drawn: Player 2 gets a fresh ped with that model instead.
        // Only a partner who is really here (on a mission with you, close and visible) is taken over as is.
        uint64_t cloneKey = 0;
        if (mode == PARTNER) {
            Ped real = storyPartner();
            if (alive(real) && ENTITY::IS_ENTITY_VISIBLE(real) &&
                engine::dist(toVec3(game::coords(real)), toVec3(game::coords(me))) < 40.f) {
                p = real;
                name = "your story partner";
            } else {
                const uint64_t mine = game::modelOf(me);
                for (auto& c : stories()) {
                    if (c.second != "Jason" && c.second != "Lucia") continue;
                    Ped q = peds::storyCharacterPed(c.first, true);
                    const uint64_t key = game::exists(q) ? game::modelOf(q) : 0;
                    if (key && key != mine && q != me) { cloneKey = key; name = c.second; break; }
                }
                if (!cloneKey) { g_state = OFF; releasePad(); return util::notify("Couldn't find Jason / Lucia's model: pick a Ped Model"); }
            }
        } else if (mode == STORY) {
            auto c = stories()[size_t(g_as - 1)];
            Ped q = peds::storyCharacterPed(c.first, true);
            name = c.second;
            if (q == me || (game::exists(q) && game::modelOf(q) == game::modelOf(me))) {
                g_state = OFF; releasePad();
                return util::notify("Player 1 is %s already: pick someone else", name.c_str());
            }
            cloneKey = game::exists(q) ? game::modelOf(q) : 0;
            if (!cloneKey) { g_state = OFF; releasePad(); return util::notify("%s isn't loaded at this point of the story: pick Jason, Lucia or a Ped Model", name.c_str()); }
        }
        if (cloneKey) {
            game::loadModel(cloneKey, 6000);
            bool ok = game::createPed(cloneKey, pos, game::heading(me), &p);
            game::releaseModel(cloneKey);
            if (!ok) { g_state = OFF; releasePad(); return util::notify("Couldn't make %s (ViceHook.log)", name.c_str()); }
            ENTITY::SET_ENTITY_AS_MISSION_ENTITY(p, TRUE, TRUE);
            ours = true;
        } else if (mode == MODEL) {
            if (!g_modelKey) { g_state = OFF; releasePad(); return util::notify("Choose a ped model for Player 2 first"); }
            if (!game::loadModel(g_modelKey, 6000) || !game::modelIsPed(g_modelKey)) {
                game::releaseModel(g_modelKey);
                g_state = OFF; releasePad();
                return util::notify("%s isn't a ped this game build can make", g_modelName.c_str());
            }
            bool ok = game::createPed(g_modelKey, pos, game::heading(me), &p);
            game::releaseModel(g_modelKey);
            if (!ok) { g_state = OFF; releasePad(); return util::notify("Couldn't make Player 2 (ViceHook.log)"); }
            ENTITY::SET_ENTITY_AS_MISSION_ENTITY(p, TRUE, TRUE);
            ours = true;
            name = g_modelName;
        }
        if (!alive(p)) {
            g_state = OFF; releasePad();
            if (mode == PARTNER) return util::notify("Jason / Lucia isn't available right now");
            return util::notify("%s isn't loaded at this point of the story: pick Jason, Lucia or a Ped Model", mode == PARTNER ? "Jason / Lucia" : name.c_str());
        }
        // A story character we brought out ourselves still belongs to the story: never deleted, only let go.
        setUp(p, ours);
        g_p2 = p;
        g_p2Ours = ours;
        g_p2Name = name;
        g_prevButtons = ~0u;  // ignore whatever is held at the moment of joining
        g_r2Held = true;
        g_moving = false;
        g_deadAt = 0;
        g_entering = engine::Handle{};
        g_weaponIdx = -1;
        g_state = ON;
        g_lastSlot = g_slot;
        if (ours) armP2();
        util::notify("Co-op on: Player 2 (controller %d) is %s", g_slot, name.c_str());
    });
    if (!queued) { g_state = OFF; releasePad(); }
}

void stop(bool quiet = false) {
    const State was = g_state;
    g_splitActive = false;
    splitFlag(false);
    camOff();
    releasePad();
    g_state = OFF;
    if (was == OFF) return;
    Ped p = g_p2;
    const bool ours = g_p2Ours;
    g_p2 = Ped{};
    if (game::exists(p)) {
        engine::entity::setInvincible(toHandle(p), false);
        if (ours) {
            jobs::post("Co-op: removing Player 2", [p]() mutable { game::deleteEntity(p); });
        } else {
            engine::ped::clearTasks(toHandle(p), false);  // the story takes him / her back
        }
    }
    if (!quiet) util::notify("Co-op off");
}

void start();
// Changing who Player 2 plays while co-op is on: swap the character, keep the controller.
void restart() {
    if (g_state == JOINING || g_state == STARTING) return;
    const int slot = g_state == ON ? g_slot : g_lastSlot;
    if (!slot) return;  // nobody has joined yet: Start Co-op does that
    if (g_state == ON) stop(true);
    Page* p = page();
    if (!p || !(p->connected & (1 << (slot - 1)))) return;
    g_slot = slot;
    InterlockedExchange(&p->coopSlot, g_slot);
    g_state = STARTING;
    makeP2();
}

void start() {
    if (g_state != OFF) return util::notify("Co-op is on already (Stop first)");
    Page* p = page();
    if (!p) return util::notify("Co-op needs larp's trainer page: run larp with LARP_TRAINER=1 (Enable-Trainer.bat), then restart the game");
    g_excludeSlot = -1;
    for (int i = 0; i < 4; ++i) {
        g_prevSlotButtons[i] = uint32_t(p->slotButtons[i]);
        if (g_prevSlotButtons[i] & B_A) g_excludeSlot = i;  // the pad that just picked "Start" is Player 1's
    }
    // Else the pad that was working the menu.
    if (g_excludeSlot < 0 && g_menuSlot >= 0 && ((p->connected >> g_menuSlot) & 1)) g_excludeSlot = g_menuSlot;
    if (g_padChoice > 0) {
        if (!(p->connected & (1 << (g_padChoice - 1)))) return util::notify("No controller %d connected", g_padChoice);
        g_slot = g_padChoice;
        InterlockedExchange(&p->coopSlot, g_slot);
        g_state = STARTING;
        return makeP2();
    }
    int count = 0;
    for (int i = 0; i < 4; ++i) count += (p->connected >> i) & 1;
    util::log("coop: start, connected mask 0x%X, player 1's pad %d", unsigned(p->connected), g_excludeSlot + 1);
    if (count < 2) return util::notify("Only %d controller connected: turn on the second DualSense (hold PS) and try again", count);
    g_state = JOINING;
    g_joinAt = util::now();
    util::notify("Player 2: press Cross or Circle on the second controller to join");
}

void join(Page* p, double now) {
    const LONG conn = p->connected;
    int count = 0;
    for (int i = 0; i < 4; ++i) count += (conn >> i) & 1;
    for (int i = 0; i < 4; ++i) {
        const uint32_t b = uint32_t(p->slotButtons[i]);
        // Cross or Circle joins (a worn Cross button shouldn't lock anyone out).
        const bool pressed = (b & (B_A | B_B)) && !(g_prevSlotButtons[i] & (B_A | B_B));
        g_prevSlotButtons[i] = b;
        if (!pressed || now - g_joinAt < 0.3) continue;
        if (i == g_excludeSlot) continue;
        if (g_excludeSlot < 0 && i == 0 && count > 1) continue;  // Player 1's pad unknown: guess controller 1
        g_slot = i + 1;
        util::log("coop: controller %d joined", g_slot);
        InterlockedExchange(&p->coopSlot, g_slot);
        g_state = STARTING;
        return makeP2();
    }
    if (now - g_joinAt > 30.0) {
        g_state = OFF;
        util::log("coop: nobody joined, connected mask 0x%X", unsigned(conn));
        util::notify("Nobody joined (%d controllers connected): Co-op cancelled. Try Player 2 Controller: Controller 2", count);
    }
}

// The nearest ped in front of Player 2 that isn't on our side.
Ped targetFor(Ped p2) {
    const engine::Handle h2 = toHandle(p2), me = toHandle(game::me());
    const engine::Vec3 at = toVec3(game::coords(p2));
    engine::Handle best;
    float bestD = 30.f;
    for (const engine::Handle& o : engine::world::nearbyPeds(60.f, 40)) {
        if (o == h2 || o == me || engine::entity::isDead(o) || bodyguards::isBodyguard(o)) continue;
        const float d = engine::dist(engine::entity::position(o), at);
        if (d >= bestD) continue;
        if (!engine::ped::facing(h2, o, 70.f) && d > 4.f) continue;
        bestD = d;
        best = o;
    }
    return toEntity(best);
}

Ped targetAlong(Ped from, float dx, float dy);
bool wheelTick(Wheel& w, Ped ped, bool held, float rsx, float rsy, float cx, uint32_t accent, const char* who, int* idx) {
    const double now = util::now();
    if (held) {
        if (w.heldAt == 0) w.heldAt = now;
        if (!w.open && now - w.heldAt > 0.25 && game::exists(ped)) {
            w.open = true;
            w.items.clear();
            w.items.emplace_back(util::joaat("WEAPON_UNARMED"), "Fists");
            for (auto& o : weapons::owned(ped)) w.items.push_back(o);
            const uint32_t cur = weapons::current(ped);
            w.sel = 0;
            for (size_t i = 0; i < w.items.size(); ++i)
                if (w.items[i].first == cur) w.sel = int(i);
        }
    }
    if (w.open) {
        const int n = int(w.items.size());
        if (rsx * rsx + rsy * rsy > 0.3f && n > 1) {
            float a = std::atan2(rsx, rsy);  // 0 up, clockwise
            if (a < 0) a += 6.2831853f;
            w.sel = int(std::floor(a / (6.2831853f / float(n)) + 0.5f)) % n;
        }
        if (!ui::hidden()) {
            const float cy = 0.5f, r = 0.16f, rx = r / ui::winAspect();
            ui::rect(cx - rx * 1.25f, cy - r * 1.25f, rx * 2.5f, r * 2.5f, 0x000000A8);
            ui::text(who, cx, cy - ui::PY(14), 0.011f, accent, 1);
            if (w.sel >= 0 && w.sel < n) ui::text(w.items[size_t(w.sel)].second, cx, cy + ui::PY(10), 0.016f, 0xFFFFFFFF, 1);
            for (int i = 0; i < n; ++i) {
                const float a = 6.2831853f * float(i) / float(n);
                const float x = cx + std::sin(a) * rx, y = cy - std::cos(a) * r;
                const bool on = i == w.sel;
                if (on) ui::rect(x - ui::PX(70), y - ui::PY(15), ui::PX(140), ui::PY(30), (accent & 0xFFFFFF00) | 0xC0);
                std::string label = w.items[size_t(i)].second;
                if (label.size() > 16) label = label.substr(0, 15) + ".";
                ui::text(label, x, y, on ? 0.0125f : 0.011f, on ? 0xFFFFFFFF : 0xD8D8E8FF, 1);
            }
        }
    }
    if (!held) {
        if (w.open && w.sel >= 0 && w.sel < int(w.items.size()) && game::exists(ped)) {
            WEAPON::SET_CURRENT_PED_WEAPON(ped, w.items[size_t(w.sel)].first, TRUE, 0, FALSE, FALSE, 0);
            if (idx) *idx = w.sel - 1;  // -1: fists, else the owned list's index
            util::toast("%s: %s", who, w.items[size_t(w.sel)].second.c_str());
        }
        const bool tapped = !w.open && w.heldAt != 0 && now - w.heldAt <= 0.25;
        w.open = false;
        w.heldAt = 0;
        return tapped;  // the caller takes a quick tap as "previous weapon"
    }
    return w.open;
}

// The gun Player 2 picked last (0: fists). On a bike or in a car the game reports "unarmed" for a gun in hand (it
// only reports throwables there), so drive-bys go by this.
uint32_t g_p2Gun = 0;

// Player 2's weapons, previous / next (fists included).
void cycleP2Weapon(Ped p2, int dir) {
    const engine::Handle h = toHandle(p2);
    const auto owned = weapons::owned(p2);
    const int n = int(owned.size());
    if (n == 0) {
        if (g_weapon < int(kArmKits.size())) { util::toast("Arming Player 2..."); armP2(); }
        else util::toast("Player 2 Weapons is Unarmed (co-op menu)");
        return;
    }
    int i = g_weaponIdx + (dir);
    if (i >= n) i = -1;
    if (i < -1) i = n - 1;
    g_weaponIdx = i;
    const uint32_t w = i < 0 ? util::joaat("WEAPON_UNARMED") : owned[size_t(i)].first;
    g_p2Gun = i < 0 ? 0 : w;
    WEAPON::SET_CURRENT_PED_WEAPON(p2, w, TRUE, 0, FALSE, FALSE, 0);
    util::toast("Player 2: %s", i < 0 ? "Fists" : owned[size_t(i)].second.c_str());
}

// ---- Player 2's shots: from the gun's muzzle, at the gun's own pace -------------------------------------------
struct GunFeel { double every; int pellets; float spread; bool thrown; };
GunFeel feelOf(uint32_t w) {
    std::string up = weapons::nameOf(w);
    for (char& c : up) c = char(std::toupper(static_cast<unsigned char>(c)));
    const uint32_t g = WEAPON::GET_WEAPONTYPE_GROUP(w);
    auto has = [&](const char* k) { return up.find(k) != std::string::npos; };
    if (g == util::joaat("GROUP_THROWN") || has("GRENADE") || has("MOLOTOV") || has("FLASH") || has("BOMB") ||
        has("STICKY") || has("SMOKE") || has("PIPE") || has("BALL"))
        return {1.0, 1, 0.f, true};
    if (g == util::joaat("GROUP_SHOTGUN") || has("SHOTGUN")) return {0.85, 6, 0.05f, false};
    if (g == util::joaat("GROUP_SNIPER") || has("SNIPER") || has("MARKSMAN")) return {1.3, 1, 0.f, false};
    if (g == util::joaat("GROUP_HEAVY") || has("RPG") || has("LAUNCHER") || has("ROCKET")) return {1.6, 1, 0.f, false};
    if (g == util::joaat("GROUP_SMG") || has("SMG") || has("MICRO")) return {0.09, 1, 0.f, false};
    if (g == util::joaat("GROUP_MG") || has("MG") || has("MINIGUN")) return {0.1, 1, 0.f, false};
    if (g == util::joaat("GROUP_RIFLE") || has("RIFLE") || has("CARBINE")) return {0.13, 1, 0.f, false};
    if (g == util::joaat("GROUP_PISTOL") || has("PISTOL") || has("REVOLVER")) return {0.3, 1, 0.f, false};
    return {0.25, 1, 0.f, false};
}

// Fires (or throws) that ped's weapon at a point while R2 is held, from the gun itself, at the weapon's own pace.
void fireAt(Ped who, uint32_t w, const Vector3& aim, double now, double& last) {
    const GunFeel f = feelOf(w);
    if (now - last < f.every) return;
    // A clip at a time, then a reload (the game's own reload, and its time) before the next shot.
    static uint32_t clipWs[2] = {};
    static int lefts[2] = {};
    static double reloadUntils[2] = {};
    const int who_i = toHandle(who) == toHandle(game::me()) ? 0 : 1;
    uint32_t& clipW = clipWs[who_i];
    int& left = lefts[who_i];
    double& reloadUntil = reloadUntils[who_i];
    if (now < reloadUntil) return;
    if (!f.thrown) {
        if (w != clipW) {
            clipW = w;
            left = WEAPON::GET_MAX_AMMO_IN_CLIP(who, w);
            if (left <= 0 || left > 500) left = 30;
        }
        if (left <= 0) {
            WEAPON::MAKE_PED_RELOAD(who);
            reloadUntil = now + 1.8;
            left = WEAPON::GET_MAX_AMMO_IN_CLIP(who, w);
            if (left <= 0 || left > 500) left = 30;
            return;
        }
        --left;
    }
    last = now;
    if (f.thrown) {
        // Out of the hand, with a little lift so it arcs onto the crosshair.
        const Vector3 from = game::offset(who, 0.2f, 0.6f, 0.55f);
        const float d = std::sqrt((aim.x - from.x) * (aim.x - from.x) + (aim.y - from.y) * (aim.y - from.y));
        MISC::SHOOT_SINGLE_BULLET_BETWEEN_COORDS(from, Vector3{aim.x, aim.y, aim.z + d * 0.12f}, 0, TRUE, w, who, TRUE, -1.f, FALSE);
        return;
    }
    Vector3 from;
    const Entity gun = WEAPON::GET_CURRENT_PED_WEAPON_ENTITY_INDEX(who, 0);
    if (game::exists(gun)) {
        // The weapon in his hands, a little way along toward the target (out of the barrel, not the head).
        const Vector3 g = game::coords(gun);
        const float dx = aim.x - g.x, dy = aim.y - g.y, dz = aim.z - g.z, n = std::sqrt(dx * dx + dy * dy + dz * dz);
        from = n > 0.5f ? Vector3{g.x + dx / n * 0.45f, g.y + dy / n * 0.45f, g.z + dz / n * 0.45f} : g;
    } else {
        from = game::offset(who, 0.3f, 0.6f, 0.15f);
    }
    for (int i = 0; i < f.pellets; ++i) {
        Vector3 to = aim;
        if (f.spread > 0.f) {
            const float dist = std::sqrt((aim.x - from.x) * (aim.x - from.x) + (aim.y - from.y) * (aim.y - from.y));
            const float r = f.spread * dist;
            to.x += r * (float(std::rand() % 200) / 100.f - 1.f);
            to.y += r * (float(std::rand() % 200) / 100.f - 1.f);
            to.z += r * 0.5f * (float(std::rand() % 200) / 100.f - 1.f);
        }
        MISC::SHOOT_SINGLE_BULLET_BETWEEN_COORDS(from, to, 25, TRUE, w, who, TRUE, -1.f, FALSE);
    }
}

// Holds a ped's gun up and on a point with the game's go-to-while-aiming task. Walking: toward where the left
// stick points (by the camera on screen). Standing: the task is given a far goal it walks to at speed 0, so it
// never arrives (arriving ended it and the arms dropped) and the gun stays up. Given again only when the
// target or the walk changes (each new one raises the gun again).
struct AimTask { double at = 0; Vector3 go{}, aim{}; bool walking = false; float sig = 0; };
AimTask g_p1Aim, g_p2Aim;
void aimTask(Ped who, const Vector3& aim, float sx, float sy, float yaw, double now, AimTask& t) {
    const Vector3 at = game::coords(who);
    const bool walking = sx * sx + sy * sy > 0.08f;
    Vector3 go;
    float speed;
    if (walking) {
        const float fx = -std::sin(yaw), fy = std::cos(yaw), rx = std::cos(yaw), ry = std::sin(yaw);
        const float wd = tune::get("aim_walk_dist", 3.f);
        go = Vector3{at.x + (rx * sx + fx * sy) * wd, at.y + (ry * sx + fy * sy) * wd, at.z};
        speed = tune::get("aim_walk_speed", 1.f);
    } else {
        const float dx = aim.x - at.x, dy = aim.y - at.y, n = std::max(0.1f, std::sqrt(dx * dx + dy * dy));
        const float gd = tune::get("aim_stand_goal", 20.f);
        go = Vector3{at.x + dx / n * gd, at.y + dy / n * gd, at.z};
        speed = tune::get("aim_stand_speed", 0.f);
    }
    const bool moved = std::fabs(go.x - t.go.x) + std::fabs(go.y - t.go.y) > (walking ? 1.0f : 6.0f);
    const bool newAim = std::fabs(aim.x - t.aim.x) + std::fabs(aim.y - t.aim.y) + std::fabs(aim.z - t.aim.z) > 1.0f;
    // Ways to get the aim pose, switchable live from coop_tune.ini while testing (aim_mode, aim_p5, aim_p6,
    // aim_firing, aim_extra); the recording's screenshot shows whether her arms come up.
    const int mode = int(tune::get("aim_mode", 0.f)), p5 = int(tune::get("aim_p5", 0.f)), p6 = int(tune::get("aim_p6", 0.f));
    const int firing = int(tune::get("aim_firing", 0.f)), extra = int(tune::get("aim_extra", 1.f));  // 1: the game's own aim pose (found by testing: arms come up)
    const float sig = float(mode * 1000 + p5 * 100 + p6 * 10 + firing + extra * 7);
    const Hash pattern = firing == 1 ? util::joaat("FIRING_PATTERN_FULL_AUTO") : firing == 2 ? util::joaat("FIRING_PATTERN_SINGLE_SHOT") : 0;
    if (who == game::me()) {
        static int extraOn = 0;
        if (extra != extraOn) {  // switch the last one off first
            if (extraOn == 1) PLAYER::SET_PLAYER_SIMULATE_AIMING(game::player(), FALSE);
            if (extraOn == 2) PLAYER::SET_PLAYER_FORCED_AIM(game::player(), FALSE, Entity{}, 0, FALSE, FALSE);
            extraOn = extra;
        }
        if (extra == 1) PLAYER::SET_PLAYER_SIMULATE_AIMING(game::player(), TRUE);
        if (extra == 2) PLAYER::SET_PLAYER_FORCED_AIM(game::player(), TRUE, Entity{}, 0, FALSE, FALSE);
    } else if (int(tune::get("aim_p2_extra", 0.f)) == 1) {
        PED::SET_PED_CAN_ARM_IK(who, TRUE);
    }
    if (t.at == 0 || walking != t.walking || moved || newAim || sig != t.sig || now - t.at > tune::get("aim_retask_s", 4.f)) {
        t.sig = sig;
        if (mode == 1)
            TASK::TASK_GO_TO_ENTITY_WHILE_AIMING_AT_COORD(who, who, aim, speed, tune::get("aim_radius", 0.5f), p5, p6, pattern);
        else
            TASK::TASK_GO_TO_COORD_WHILE_AIMING_AT_COORD(who, go, aim, speed, tune::get("aim_radius", 0.5f), p5, p6, pattern, Entity{});
        t.at = now;
        t.go = go;
        t.aim = aim;
        t.walking = walking;
    }
}

// On a bike or scooter: the game's IS_PED_ON_ANY_BIKE said no for Player 2 on the back of Player 1's bike (seen in
// a recording), so a vehicle with room for at most one passenger counts too.
bool onBike(Ped who) {
    if (PED::IS_PED_ON_ANY_BIKE(who)) return true;
    const Entity v = PED::GET_VEHICLE_PED_IS_USING(who, FALSE);
    return game::exists(v) && VEHICLE::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(v) <= 1;
}

// A pistol, SMG, revolver or micro: the guns that fire one-handed (from a bike).
bool oneHanded(uint32_t w) {
    std::string up = weapons::nameOf(w);
    for (char& c : up) c = char(std::toupper(static_cast<unsigned char>(c)));
    for (const char* kind : {"PISTOL", "SMG", "REVOLVER", "MICRO"})
        if (up.find(kind) != std::string::npos) return true;
    return false;
}

// The gun Player 2 takes out for a drive-by when none is out: a pistol, SMG or revolver if owned, else any.
uint32_t driveByGun(Ped p2) {
    const auto owned = weapons::owned(p2);
    for (const char* kind : {"PISTOL", "SMG", "REVOLVER", "MICRO"})
        for (const auto& [hash, name] : owned) {
            std::string up = name;
            for (char& c : up) c = char(std::toupper(static_cast<unsigned char>(c)));
            if (up.find(kind) != std::string::npos) return hash;
        }
    return owned.empty() ? 0 : owned.front().first;
}

// Player 2 riding along (a car or the back of Player 1's bike): L2 / R2 bring up the crosshair (right stick moves
// it), R2 fires out of the window at it. The game's own drive-by puts the gun out; the shots go right away.
void passengerShoot(Page* p, Ped p2, double now, uint32_t down) {
    const engine::Handle h = toHandle(p2);
    if (down & B_R1) cycleP2Weapon(p2, 1);
    if (down & B_L1) cycleP2Weapon(p2, -1);
    const float r2 = axis(p, 1), l2 = tune::get("test_force_p2_aim", 0.f) >= 0.5f ? 1.f : axis(p, 0);
    static double lastT = now;
    const float dt = float(std::min(0.1, std::max(0.0, now - lastT)));
    lastT = now;
    if (r2 < 0.3f && l2 < 0.2f) {
        if (g_r2Held) {
            g_r2Held = false;
            g_x2.on = false;
            engine::ped::clearTasks(h, false);
        }
        return;
    }
    const bool fresh = !g_r2Held;
    g_r2Held = true;
    if (fresh || !g_x2.on) {
        const float hd = game::heading(p2);
        startCrosshair(g_x2, p2, targetAlong(p2, -std::sin(hd), std::cos(hd)));
        g_p2AimTaskAt = 0;
    }
    updateCrosshair(g_x2, p2, axis(p, 4), axis(p, 5), dt, now);
    g_p2Lock = g_x2.lock;
    if (game::exists(g_p2Lock)) g_killWatch = g_p2Lock;
    uint32_t w = weapons::current(p2);
    if (!w || w == util::joaat("WEAPON_UNARMED")) w = g_p2Gun;  // a gun in hand reads as "unarmed" while riding
    // On a bike only one-handed guns fire: a rifle or the like is swapped for a pistol / SMG by itself.
    if (w && fresh && onBike(p2) && !oneHanded(w)) {
        const uint32_t g = driveByGun(p2);
        if (g && oneHanded(g)) {
            w = g;
            g_p2Gun = g;
            WEAPON::SET_CURRENT_PED_WEAPON(p2, g, TRUE, 0, FALSE, FALSE, 0);
            util::toast("Player 2: %s (one hand on the bike)", weapons::nameOf(g).c_str());
        }
    }
    if (!w || w == util::joaat("WEAPON_UNARMED")) {
        // Got on with no gun out: one comes out by itself (a pistol or SMG first: they fit drive-bys).
        w = driveByGun(p2);
        g_p2Gun = w;
        if (!w) {
            if (fresh) cycleP2Weapon(p2, 1);  // nothing owned: arms Player 2
            return;
        }
        WEAPON::SET_CURRENT_PED_WEAPON(p2, w, TRUE, 0, FALSE, FALSE, 0);
        g_p2AimTaskAt = 0;
    }
    const Vector3 aim = g_x2.aim;
    // Aim only (the drive-by task fired by itself and pointed its own way): the gun follows the green crosshair, and
    // R2's shots below go to it.
    // Given once, and again only when the crosshair has moved well away and the last one has had time to raise
    // the gun (each new one raises it again: given often, he kept raising and lowering it). Locked on someone, he
    // follows them by himself.
    // Recordings showed the aim given again about every second (each time he lowers and raises the gun): a lock
    // that came and went, and a far aim point that moved metres for a small turn. Now: given once; again only for
    // a different person locked on, or (no lock) when the way he aims swings by more than bike_retask_deg.
    static Ped sentLock;
    const bool locked = game::exists(g_p2Lock);
    const Vector3 me2 = game::coords(p2);
    auto yawTo = [&](const Vector3& v) { return std::atan2(v.y - me2.y, v.x - me2.x) * 57.2957795f; };
    float turn = std::fabs(yawTo(aim) - yawTo(g_p2AimSent));
    if (turn > 180.f) turn = 360.f - turn;
    const bool lockChanged = locked && !(g_p2Lock == sentLock);
    const bool swung = !locked && (turn > tune::get("bike_retask_deg", 20.f) || !(sentLock == Ped{}));
    const double age = now - g_p2AimTaskAt;
    if (g_p2AimTaskAt == 0 || ((lockChanged || swung) && age > tune::get("bike_retask_s", 1.2f)) ||
        age > tune::get("bike_refresh_s", 8.f)) {
        if (locked) TASK::TASK_VEHICLE_AIM_AT_PED(p2, g_p2Lock);
        else TASK::TASK_VEHICLE_AIM_AT_COORD(p2, aim);
        g_p2AimTaskAt = now;
        g_p2AimSent = aim;
        sentLock = locked ? g_p2Lock : Ped{};
    }
    if (r2 > 0.5f) fireAt(p2, w, aim, now, g_p2ShotAt);
}

// The car nearest that ped within reach (any car, Player 1's included).
engine::Handle nearestCar(const engine::Handle& h, float reach) {
    engine::Handle best;
    float bestD = reach;
    const engine::Vec3 at = engine::entity::position(h);
    std::vector<engine::Handle> cars = engine::world::vehiclesNear(h, 16);
    const engine::Handle v1 = engine::world::playerVehicle();
    if (v1.valid()) cars.push_back(v1);
    for (const engine::Handle& c : cars) {
        const float d = engine::dist(engine::entity::position(c), at);
        if (d < bestD) { bestD = d; best = c; }
    }
    return best;
}

// The person nearest the line from that ped along (dx, dy) (unit), within 35 degrees and 40 m. Never behind.
Ped targetAlong(Ped from, float dx, float dy) {
    const engine::Handle hf = toHandle(from), me = toHandle(game::me());
    const Vector3 a = game::coords(from);
    engine::Handle best;
    float bestScore = 1e9f;
    for (const engine::Handle& o : engine::world::nearbyPeds(60.f, 48)) {
        if (o == hf || o == me || engine::entity::isDead(o) || bodyguards::isBodyguard(o)) continue;
        const engine::Vec3 b = engine::entity::position(o);
        const float ox = b.x - a.x, oy = b.y - a.y, d = std::sqrt(ox * ox + oy * oy);
        if (d < 0.5f || d > 40.f) continue;
        const float ang = std::acos(std::max(-1.f, std::min(1.f, (ox * dx + oy * dy) / d))) * 57.2957795f;
        if (ang > 35.f) continue;
        const float score = ang * 1.5f + d;
        if (score < bestScore) { bestScore = score; best = o; }
    }
    return toEntity(best);
}

// The way Player 2's stick is read: Player 2's own camera in split screen, else the shared view.
float p2Yaw() { return g_splitActive ? g_p2CamYaw : engine::screen::cameraYaw(); }

float lenSq(Page* p) {
    const float x = axis(p, 2), y = axis(p, 3);
    return x * x + y * y;
}

// Player 1 never takes the wheel from Player 2. While Player 2 drives, the car's doors are locked to the game's own
// entry (so Player 1's Triangle / F can't pull Player 2 out); Player 1 pressing it beside the car is put in a
// passenger seat instead. Should Player 1 still end up at the wheel, the two are swapped back.
engine::Handle g_p2Car;
double g_p1EnterAt = 0, g_p2DriveAt = 0, g_lockAt = 0, g_repairUntil = 0, g_repairLogAt = 0;
void lockForPlayers(const engine::Handle& v, bool on) {
    const Entity e = toEntity(v);
    VEHICLE::SET_VEHICLE_DOORS_LOCKED(e, on ? 2 : 1);
    VEHICLE::SET_VEHICLE_DOORS_LOCKED_FOR_ALL_PLAYERS(e, on ? TRUE : FALSE);
    VEHICLE::SET_DONT_ALLOW_PLAYER_TO_ENTER_VEHICLE_IF_LOCKED_FOR_PLAYER(e, on ? TRUE : FALSE);
}
void guardWheel(Page* p, const engine::Handle& h2, double now) {
    Ped me = game::me();
    if (!game::exists(me)) return;
    const engine::Handle h1 = toHandle(me);
    const engine::Handle v2 = engine::ped::vehicleUsing(h2);
    const bool p2Drives = v2.valid() && engine::ped::inAnyVehicle(h2) && engine::vehicle::pedInSeat(v2, -1) == h2;
    if (p2Drives && VEHICLE::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(toEntity(v2)) <= 1) {
        // A bike: no guard (see below). Player 1 getting on it: Player 2 slides to the back seat and Player 1 takes
        // the front, instead of the game throwing Player 2 off.
        const bool enter = (uint32_t(p->buttons) & B_Y) || (GetAsyncKeyState('F') & 0x8000) ||
                           PED::IS_PED_GETTING_INTO_A_VEHICLE(me);
        if (enter && !engine::ped::inAnyVehicle(h1) && now - g_p1EnterAt > 1.5 &&
            engine::dist(engine::entity::position(v2), engine::entity::position(h1)) < 6.f && engine::vehicle::seatFree(v2, 0)) {
            g_p1EnterAt = now;
            engine::ped::clearTasks(h1, true);
            engine::ped::clearTasks(h2, true);
            engine::ped::putInVehicle(h2, v2, 0);
            engine::ped::putInVehicle(h1, v2, -1);
            util::log("coop: bike: Player 1 on the front, Player 2 on the back");
        }
        return;
    }
    if (p2Drives) {
        if (v2 != g_p2Car) {
            if (g_p2Car.valid() && engine::entity::exists(g_p2Car)) lockForPlayers(g_p2Car, false);
            g_p2Car = v2;
            g_lockAt = 0;
        }
        g_p2DriveAt = now;
        if (now - g_lockAt > 1.0) { lockForPlayers(g_p2Car, true); g_lockAt = now; }  // the game may undo it
    }
    if (!g_p2Car.valid()) return;
    if (!engine::entity::exists(g_p2Car)) { g_p2Car = engine::Handle{}; return; }
    // A bike: one back seat, and the game slides Player 1 forward from it, so swapping back looped every 2 s (seen
    // in the log, Player 1 "jacking" Player 2 over and over). On a bike whoever gets on the front drives.
    // Anywhere else, a swap that keeps failing is given up after a few tries instead of looping.
    static int repairs = 0;
    static double repairsFrom = 0;
    {
        const Entity e = toEntity(g_p2Car);
        const bool bike = VEHICLE::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(e) <= 1;
        if (now - repairsFrom > 15.0) { repairs = 0; repairsFrom = now; }
        if (bike || repairs > 3) {
            if (repairs > 3) util::log("coop: wheel repair kept failing: Player 1 keeps the wheel");
            lockForPlayers(g_p2Car, false);
            g_p2Car = engine::Handle{};
            g_repairUntil = 0;
            repairs = 0;
            return;
        }
    }
    // Player 1 at the wheel of Player 2's car anyway (pulled Player 2 out): swap back, and keep it that way for a
    // few seconds. Both pull-out tasks are cleared first: left running, Player 2 climbed straight out again and
    // Player 1 slid back over to the empty wheel (every 3 s in the log).
    if (engine::vehicle::pedInSeat(g_p2Car, -1) == h1) g_repairUntil = now + 4.0;
    if (now < g_repairUntil) {
        const bool p2AtWheel = engine::vehicle::pedInSeat(g_p2Car, -1) == h2;
        const engine::Handle v1 = engine::ped::vehicleUsing(h1);
        const bool p1Passenger = engine::ped::inAnyVehicle(h1) && v1 == g_p2Car && engine::vehicle::pedInSeat(g_p2Car, -1) != h1;
        if (!p2AtWheel || !p1Passenger) {
            engine::ped::clearTasks(h1, true);
            engine::ped::clearTasks(h2, true);
            if (engine::vehicle::pedInSeat(g_p2Car, -1).valid() && engine::vehicle::pedInSeat(g_p2Car, -1) != h2)
                engine::entity::teleport(engine::vehicle::pedInSeat(g_p2Car, -1), engine::entity::offset(g_p2Car, -2.5f, 0.f, 0.f));
            engine::ped::putInVehicle(h2, g_p2Car, -1);
            ++repairs;
            for (int seat : {1, 2, 0, 3, 4, 5, 6})
                if (engine::vehicle::seatFree(g_p2Car, seat) && engine::ped::putInVehicle(h1, g_p2Car, seat)) break;
            if (now - g_repairLogAt > 1.0) {
                g_repairLogAt = now;
                util::log("coop: wheel repair: P2 at wheel %d, P1 passenger %d", int(engine::vehicle::pedInSeat(g_p2Car, -1) == h2),
                          int(engine::ped::vehicleUsing(h1) == g_p2Car));
            }
        }
        g_p2DriveAt = now;
        return;
    }
    // Player 2 out of it for a while (the pull-out animation counts as still in it): an ordinary car again.
    if (!p2Drives && now - g_p2DriveAt > 4.0) {
        lockForPlayers(g_p2Car, false);
        g_p2Car = engine::Handle{};
        return;
    }
    if (!p2Drives) return;
    // Player 1 trying to get in (Triangle / F, or the game's own try at the locked door): a passenger seat.
    const bool enterPressed = (uint32_t(p->buttons) & B_Y) || (GetAsyncKeyState('F') & 0x8000) ||
                              PED::IS_PED_TRYING_TO_ENTER_A_LOCKED_VEHICLE(me) ||
                              (PED::IS_PED_GETTING_INTO_A_VEHICLE(me) && engine::ped::vehicleUsing(h1) == g_p2Car);
    if (!enterPressed || engine::ped::inAnyVehicle(h1) || now - g_p1EnterAt < 1.0) return;
    if (engine::dist(engine::entity::position(g_p2Car), engine::entity::position(h1)) > 7.f) return;
    // A back seat first: from the front passenger seat the game kept sliding Player 1 over to the wheel.
    for (int seat : {1, 2, 0, 3, 4, 5, 6})
        if (engine::vehicle::seatFree(g_p2Car, seat)) {
            engine::ped::clearTasks(h1, true);
            engine::ped::putInVehicle(h1, g_p2Car, seat);
            util::log("coop: Player 1 put in Player 2's car, seat %d (%s)", seat,
                      engine::ped::vehicleUsing(h1) == g_p2Car ? "in" : "didn't take");
            g_p1EnterAt = now;
            g_repairUntil = now + 3.0;  // and kept there while the game's own try plays out
            return;
        }
    util::toast("No free seat in Player 2's car");
    g_p1EnterAt = now;
}

// Player 2's prompt over the car he or she can get into, like the game shows Player 1.
void drawPrompt(const engine::Handle& h2) {
    if (ui::hidden() || engine::ped::inAnyVehicle(h2)) return;
    const engine::Handle c = nearestCar(h2, 7.f);
    if (!c.valid()) return;
    const engine::Handle v1 = engine::world::playerVehicle();
    const engine::Handle driver = engine::vehicle::pedInSeat(c, -1);
    const char* what = c == v1 ? "Ride with Player 1" : driver.valid() ? "Steal" : "Get in";
    engine::Vec3 at = engine::entity::position(c);
    at.z += 1.2f;
    float x, y;
    if (!engine::screen::project(at, &x, &y)) return;
    const std::string s = util::fmt("P2  [Triangle]  %s", what);
    const float w = ui::PX(8.f * float(s.size()) + 20.f);
    ui::rect(x - w * 0.5f, y - ui::PY(14), w, ui::PY(28), 0x000000B0);
    ui::text(s, x, y, 0.0125f, 0xFFFFFFFF, 1);
}

void drive(Page* p, double now) {
    Ped p2 = g_p2;
    const engine::Handle h = toHandle(p2);
    Ped me = game::me();
    const uint32_t btn = uint32_t(p->coopButtons);
    const uint32_t down = btn & ~g_prevButtons;
    g_prevButtons = btn;
    const Mode mode = modeOf(g_as);

    if (down & B_MENU) return stop();
    {
        const bool l1 = (btn & B_L1) != 0;
        const bool had = g_wheel2.open || g_wheel2.heldAt != 0;
        const bool r = wheelTick(g_wheel2, p2, l1, axis(p, 4), axis(p, 5), 0.75f, 0x50E080FF, "Player 2", &g_weaponIdx);
        if (!l1 && had && r) cycleP2Weapon(p2, -1);  // a quick tap: previous weapon
        if (g_wheel2.open) return;                 // the wheel has Player 2's sticks
    }
    // A kill by Player 2 (the one locked on drops while Player 2 was shooting): counted, and a reward to the wallet
    // you two share.
    if (game::exists(g_killWatch) && engine::entity::isDead(toHandle(g_killWatch))) {
        if (now - g_p2ShotAt < 2.0) {
            ++g_p2Kills;
            if (g_killReward) {
                wallet::add(100);
                util::toast("Player 2: kill #%d, +$100", g_p2Kills);
            }
        }
        g_killWatch = Ped{};
    }
    guardWheel(p, h, now);

    const bool inVeh = engine::ped::inAnyVehicle(h);
    // Getting in: the game's own walk-up and door animation; a warp only if it hasn't worked in 8 s.
    if (g_entering.valid()) {
        if (inVeh || !engine::entity::exists(g_entering)) {
            g_entering = engine::Handle{};
        } else if (now - g_enterAt > 6.0) {
            // The walk-up didn't work out: put Player 2 in directly (a driver in the way is moved out first).
            if (g_enterSeat == -1) {
                const engine::Handle d = engine::vehicle::pedInSeat(g_entering, -1);
                if (d.valid() && d != toHandle(game::me())) {
                    engine::ped::clearTasks(d, true);
                    engine::entity::teleport(d, engine::entity::offset(g_entering, -2.5f, 0.f, 0.f));
                }
                if (!engine::ped::putInVehicle(h, g_entering, -1)) util::toast("Player 2 couldn't get in");
            } else {
                for (int seat = 0; seat < 7; ++seat)
                    if (engine::vehicle::seatFree(g_entering, seat) && engine::ped::putInVehicle(h, g_entering, seat)) break;
            }
            g_entering = engine::Handle{};
        } else if (lenSq(p) < 0.4f && !(down & B_Y)) {
            return;  // let the animation play
        } else {
            g_entering = engine::Handle{};  // Player 2 moved the stick: cancel
        }
    }
    if (down & B_Y) {
        if (inVeh) {
            engine::ped::leaveVehicle(h);
        } else {
            const engine::Handle nearCar = nearestCar(h, 7.f);
            const engine::Handle v1 = engine::world::playerVehicle();
            // Player 1's car only when it's the closest one, or no other car is right there.
            const engine::Handle v = (nearCar.valid() && nearCar != v1) ? engine::Handle{} : v1;
            // A bike with Player 1 on it or close by: straight onto the back seat (the walk-up often fails on bikes,
            // and taking the front left Player 1 pulling him off).
            const engine::Handle bk = v.valid() ? v : nearCar;
            if (bk.valid() && VEHICLE::GET_VEHICLE_MAX_NUMBER_OF_PASSENGERS(toEntity(bk)) <= 1 &&
                engine::dist(engine::entity::position(bk), engine::entity::position(h)) < 7.f &&
                engine::vehicle::pedInSeat(bk, -1) == toHandle(game::me()) && engine::vehicle::seatFree(bk, 0)) {
                // (Only with Player 1 on the front: on an empty bike Player 2 sat on the back with nobody to drive, and
                // couldn't pick a fallen bike up. He takes the front then, the normal way, which lifts it.)
                engine::ped::clearTasks(h, true);
                if (engine::ped::putInVehicle(h, bk, 0)) { util::log("coop: bike: Player 2 on the back"); g_moving = false; return; }
            }
            if (v.valid() && engine::dist(engine::entity::position(v), engine::entity::position(h)) < 25.f) {
                int free = -1;
                for (int seat = 0; seat < 7 && free < 0; ++seat)
                    if (engine::vehicle::seatFree(v, seat)) free = seat;
                if (free < 0) {
                    util::toast("No free seat for Player 2");
                } else {
                    TASK::TASK_ENTER_VEHICLE(p2, toEntity(v), 10000, free, 2.0f, 1);
                    g_entering = v;
                    g_enterSeat = free;
                    g_enterAt = now;
                    g_moving = false;
                }
            } else {
                // The car nearest Player 2: the driver's seat (the game pulls a driver out, as when you do it).
                const engine::Handle best = nearCar;
                if (!best.valid()) {
                    util::toast("Player 2: no vehicle close enough");
                } else {
                    // Parked cars are often locked: Player 2 gets in anyway, as Player 1 would by breaking in.
                    VEHICLE::SET_VEHICLE_DOORS_LOCKED(toEntity(best), 1);
                    TASK::TASK_ENTER_VEHICLE(p2, toEntity(best), 10000, -1, 2.0f, 1 | 8);  // resume, jack the driver
                    g_entering = best;
                    g_enterSeat = -1;
                    g_enterAt = now;
                    g_moving = false;
                }
            }
        }
        return;
    }
    if (inVeh) {
        // Player 2 at the wheel: R2 gas, L2 brake / reverse, left stick steers. A passenger has nothing to steer.
        const engine::Handle v = engine::ped::vehicleUsing(h);
        if (!v.valid()) return;
        if (engine::vehicle::pedInSeat(v, -1) != h) return passengerShoot(p, p2, now, down);  // riding along: drive-by
        const Entity ve = toEntity(v);
        const float gas = axis(p, 1), brake = axis(p, 0), steer = axis(p, 2);
        VEHICLE::SET_VEHICLE_STEER_BIAS(ve, std::fabs(steer) > 0.15f ? -steer : 0.f);
        const Vector3 vp = ENTITY::GET_ENTITY_COORDS(ve, TRUE), fw = ENTITY::GET_ENTITY_FORWARD_VECTOR(ve);
        float fwdSpeed = 0;  // m/s along the car's nose, negative when backing up
        if (g_vehPosAt > 0 && now > g_vehPosAt) fwdSpeed = ((vp.x - g_vehPos.x) * fw.x + (vp.y - g_vehPos.y) * fw.y) / float(now - g_vehPosAt);
        g_vehPos = vp;
        g_vehPosAt = now;
        int action = 0;
        if (gas > 0.15f) action = gas > 0.7f ? 23 : 9;  // strong / weak acceleration
        else if (brake > 0.15f && fwdSpeed > 1.5f) action = 6;  // braking
        else if (brake > 0.15f) {
            // Backing up: the game's AI reverse is unreliable here, so push the car back directly, gently.
            const float target = -(2.f + brake * 7.f);
            VEHICLE::SET_VEHICLE_FORWARD_SPEED(ve, std::max(target, std::min(fwdSpeed, 0.f) - 0.35f), FALSE);
            g_driveAction = -2;
            return;
        }
        if (action != g_driveAction || (action && now - g_driveAt > 0.15)) {
            if (action) TASK::TASK_VEHICLE_TEMP_ACTION(p2, ve, action, 250);
            else TASK::TASK_VEHICLE_TEMP_ACTION(p2, ve, 1, 100);  // let go: a light brake, then coast
            g_driveAction = action;
            g_driveAt = now;
        }
        return;
    }

    // L1 / R1: Player 2's weapons, previous / next (fists included).
    if (down & B_R1) return cycleP2Weapon(p2, 1);

    if (down & B_X) { TASK::TASK_JUMP(p2, FALSE); g_moving = false; return; }
    // San Andreas aiming. L2 raises the gun and locks onto the person nearest the way Player 2 aims (the right stick
    // points that way, relative to the camera; untouched, straight ahead of Player 2). R2 fires (with or without
    // L2), straight away, at the lock or straight ahead. The left stick strafes. Fists: R2 punches the person in front.
    const float r2 = axis(p, 1), l2 = tune::get("test_force_p2_aim", 0.f) >= 0.5f ? 1.f : axis(p, 0);  // test: aims with nobody on the pad
    if (r2 > 0.5f || l2 > 0.4f) {
        const bool fresh = !g_r2Held;
        g_r2Held = true;
        const Vector3 at = game::coords(p2);
        // Player 2's own crosshair: it starts on the nearest person in front of Player 2, the right stick moves it,
        // and it sticks to whoever it passes over.
        static double lastAimT = now;
        const float adt = float(std::min(0.1, std::max(0.0, now - lastAimT)));
        lastAimT = now;
        if (g_splitActive) {
            // Split screen: Player 2 aims at the middle of his own view, where the crosshair is; the right stick turns
            // and tilts that view. A person within a few degrees of the middle is locked onto (a soft lock).
            g_p2CamYaw -= axis(p, 4) * tune::get("p2_cam_turn", 1.6f) * adt;
            g_p2CamPitch = std::max(-45.f, std::min(25.f, g_p2CamPitch + axis(p, 5) * 50.f * adt));
            const float yaw = g_p2CamYaw, pr = g_p2CamPitch * 0.01745329252f;
            const float fx = -std::sin(yaw) * std::cos(pr), fy = std::cos(yaw) * std::cos(pr), fz = std::sin(pr);
            const Vector3 c = g_p2CamPos;
            Vector3 hit{c.x + fx * 120.f, c.y + fy * 120.f, c.z + fz * 120.f};
            rayHit(c, hit, p2, &hit);
            Ped best;
            float bestAng = 4.f;
            for (const engine::Handle& o : nearPeds(now)) {
                if (engine::entity::isDead(o) || bodyguards::isBodyguard(o)) continue;
                const engine::Vec3 t = engine::entity::position(o);
                const float dx = t.x - c.x, dy = t.y - c.y, dz = t.z + 0.35f - c.z, d = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (d < 1.f || d > 60.f) continue;
                const float ang = std::acos(std::max(-1.f, std::min(1.f, (dx * fx + dy * fy + dz * fz) / d))) * 57.2957795f;
                if (ang < bestAng) { bestAng = ang; best = toEntity(o); }
            }
            g_x2.lock = best;
            if (game::exists(best)) {
                const Vector3 t = game::coords(best);
                g_x2.aim = Vector3{t.x, t.y, t.z + 0.35f};
            } else {
                g_x2.aim = hit;
            }
            g_x2.on = false;
            if (fresh) g_p2AimTaskAt = 0;
        } else {
            if (fresh || !g_x2.on) {
                const float hd = game::heading(p2);
                startCrosshair(g_x2, p2, targetAlong(p2, -std::sin(hd), std::cos(hd)));
                g_p2AimTaskAt = 0;
            }
            updateCrosshair(g_x2, p2, axis(p, 4), axis(p, 5), adt, now);
        }
        g_p2Lock = g_x2.lock;
    if (game::exists(g_p2Lock)) g_killWatch = g_p2Lock;
        const uint32_t w = weapons::current(p2);
        const bool armed = w && w != util::joaat("WEAPON_UNARMED");
        if (!armed) {
            if (r2 > 0.5f && game::exists(g_p2Lock) && (fresh || now - g_p2AimTaskAt > 2.0)) {
                engine::ped::fight(h, toHandle(g_p2Lock));
                g_p2AimTaskAt = now;
            }
            g_moving = false;
            return;
        }
        const Vector3 aim = g_x2.aim;
        g_p2AimPoint = aim;
        ENTITY::SET_ENTITY_HEADING(p2, std::atan2(-(aim.x - at.x), aim.y - at.y));
        if (fresh) g_p2Aim = AimTask{};
        aimTask(p2, aim, axis(p, 2), axis(p, 3), p2Yaw(), now, g_p2Aim);
        if (r2 > 0.5f) fireAt(p2, w, aim, now, g_p2ShotAt);
        g_moving = false;
        return;
    }
    if (r2 < 0.3f && l2 < 0.2f && g_r2Held) {
        g_r2Held = false;
        g_p2HasDir = false;
        g_x2.on = false;
        g_p2Lock = Ped{};
        if (modeOf(g_as) != PARTNER) engine::ped::standStill(h);
        else engine::ped::clearTasks(h, false);
    }

    const float lx = axis(p, 2), ly = axis(p, 3);
    const float mag = std::sqrt(lx * lx + ly * ly);
    if (mag > 0.25f) {
        const float yaw = p2Yaw();
        const float fx = -std::sin(yaw), fy = std::cos(yaw);  // camera forward
        const float rx = std::cos(yaw), ry = std::sin(yaw);   // camera right
        float dx = rx * lx + fx * ly, dy = ry * lx + fy * ly;
        float n = std::sqrt(dx * dx + dy * dy);
        if (n < 1e-3f) return;
        dx /= n; dy /= n;
        // Split screen, kept together: at the limit, the part of the walk that takes him further away is dropped.
        if (g_splitActive && !g_splitByAim && g_splitLeash > 0) {
            const Vector3 a1 = game::coords(game::me()), a2 = game::coords(p2);
            const float ux = a2.x - a1.x, uy = a2.y - a1.y, d = std::sqrt(ux * ux + uy * uy);
            const float limit = g_splitLeash == 1 ? 25.f : 50.f;
            if (d > limit && d > 0.1f) {
                const float away = dx * ux / d + dy * uy / d;
                if (away > 0.f) {
                    dx -= away * ux / d; dy -= away * uy / d;
                    n = std::sqrt(dx * dx + dy * dy);
                    if (n < 0.2f) {
                        if (g_moving) { engine::ped::standStill(h); g_moving = false; }
                        return;
                    }
                    dx /= n; dy /= n;
                }
            }
        }
        // Sprint: hold Cross, or click the left stick (L3) to sprint until you stop.
        static bool l3Sprint = false;
        if (down & 0x1000) l3Sprint = !l3Sprint;
        if (mag < 0.3f) l3Sprint = false;
        const int pace = ((btn & B_A) || l3Sprint) ? 3 : mag > 0.7f ? 2 : 1;
        // The go-to task alone tops out near a run: a faster stride on top while sprinting.
        PED::SET_PED_MOVE_RATE_OVERRIDE(p2, pace == 3 ? 1.25f : 1.0f);
        // The go-to task runs at best: sprint speed comes from a push along the stick (on foot, on the ground).
        if (pace == 3 && !engine::ped::inAnyVehicle(h)) {
            // Its climb or fall, from how its height changed since the last tick.
            static Vector3 lastAt{};
            static double lastAtT = 0;
            const Vector3 at = game::coords(p2);
            const double gap = now - lastAtT;
            const float vz = (gap > 0.001 && gap < 0.2) ? float((at.z - lastAt.z) / gap) : 0.f;
            lastAt = at;
            lastAtT = now;
            if (std::fabs(vz) < 1.5f) {
                const float sp = tune::get("p2_sprint_push", 7.2f);
                ENTITY::SET_ENTITY_VELOCITY(p2, game::vec(dx * sp, dy * sp, vz));
            }
        }
        const float turn = dx * g_lastDirX + dy * g_lastDirY;  // cos of the change
        if (!g_moving || pace != g_lastPace || turn < 0.94f || now - g_lastMove > 0.4) {
            const Vector3 at = game::coords(p2);
            const Vector3 to{at.x + dx * 6.f, at.y + dy * 6.f, at.z};
            const float speed = pace == 3 ? 3.0f : pace == 2 ? 2.0f : 1.0f;
            TASK::TASK_GO_TO_COORD_ANY_MEANS(p2, to, speed, Entity{}, FALSE, 0, 0.f);
            g_lastMove = now; g_lastDirX = dx; g_lastDirY = dy; g_lastPace = pace; g_moving = true;
        }
    } else if (g_moving) {
        g_moving = false;
        PED::SET_PED_MOVE_RATE_OVERRIDE(p2, 1.0f);
        // Story Partner: the mission's AI carries on from here. Anyone else stops where they are.
        if (mode != PARTNER) engine::ped::standStill(h);
        else engine::ped::clearTasks(h, false);
    }

    // Player 2 left alone for 2 s follows you (to mission markers and all), and gets in when you drive off.
    if (btn || lenSq(p) > 0.06f) g_lastInputAt = now;
    if (g_follow && mode != PARTNER && now - g_lastInputAt > 2.0 && game::exists(me) && !g_entering.valid()) {
        const engine::Handle v1 = engine::world::playerVehicle();
        const float d = engine::dist(toVec3(game::coords(me)), toVec3(game::coords(p2)));
        if (v1.valid() && engine::dist(engine::entity::position(v1), engine::entity::position(h)) < 30.f) {
            for (int seat : {0, 1, 2, 3, 4, 5, 6})
                if (engine::vehicle::seatFree(v1, seat)) {
                    TASK::TASK_ENTER_VEHICLE(p2, toEntity(v1), 10000, seat, 2.0f, 1);
                    g_entering = v1; g_enterAt = now; g_enterSeat = seat;
                    break;
                }
        } else if (!v1.valid() && d > 6.f && now - g_followAt > 1.0) {
            TASK::TASK_GO_TO_COORD_ANY_MEANS(p2, game::offset(me, -1.2f, -1.5f, 0.f), d > 15.f ? 3.f : 2.f, Entity{}, FALSE, 0, 0.f);
            g_followAt = now;
            g_following = true;
        } else if (g_following && d < 3.5f) {
            engine::ped::standStill(h);
            g_following = false;
        }
    }


    // One screen: keep Player 2 near Player 1.
    if (g_keepClose && game::exists(me) && !engine::ped::inAnyVehicle(h)) {
        const float d = engine::dist(toVec3(game::coords(me)), toVec3(game::coords(p2)));
        const engine::Handle v = engine::world::playerVehicle();
        if (v.valid() && d > 40.f) {
            for (int seat = 0; seat < 7; ++seat)
                if (engine::vehicle::seatFree(v, seat) && engine::ped::putInVehicle(h, v, seat)) break;
        } else if (!v.valid() && d > (INTERIOR::GET_INTERIOR_FROM_ENTITY(me) != 0 ? 20.f : 60.f)) {
            game::teleport(p2, game::offset(me, 1.5f, -1.0f, 0.f));
        }
    }
}

// ---- shared camera: San Andreas style, one view that pulls back to fit both players --------------
int g_cam = -1;
bool g_camTried = false;
float g_camDist = 6.f;

float rotUnit(float deg) { return game::rotIsDegrees() ? deg : deg * 0.01745329252f; }

void camOff() {
    if (g_cam >= 0) {
        CAM::SET_CAM_ACTIVE(g_cam, FALSE);
        CAM::DESTROY_CAM(g_cam, FALSE);
        CAM::RENDER_SCRIPT_CAMS(FALSE, FALSE, 0, TRUE, FALSE, 0);
    }
    g_cam = -1;
}

double g_camRetryAt = 0;
float g_camYaw = 0, g_camPitchDeg = -20.f;
Vector3 g_camPos;
bool g_p1AimMode = false;
constexpr float kCamFov = 55.f;
bool camOn() {
    if (g_cam >= 0 && !CAM::DOES_CAM_EXIST(g_cam)) g_cam = -1;  // the game took it away (death, a cutscene)
    if (g_cam >= 0) {
        if (!CAM::IS_CAM_RENDERING(g_cam)) {
            CAM::SET_CAM_ACTIVE(g_cam, TRUE);
            CAM::RENDER_SCRIPT_CAMS(TRUE, FALSE, 0, TRUE, FALSE, 0);
        }
        return true;
    }
    if (util::now() < g_camRetryAt) return false;  // refused a moment ago: try again in a few seconds
    g_camRetryAt = util::now() + 3.0;
    if (!game::nativeOk(0x15B993B9A8320786ull)) return false;
    util::Ini ini;
    ini.load(util::dataDir() + L"settings.ini");
    std::vector<uint32_t> hashes;
    if (uint32_t saved = uint32_t(strtoul(ini.get("freecam_cam_hash", "0").c_str(), nullptr, 0))) hashes.push_back(saved);
    hashes.push_back(util::joaat("DEFAULT_SCRIPTED_CAMERA"));
    for (uint32_t h : hashes) {
        const int cam = CAM::CREATE_CAMERA(h, FALSE);
        if (cam < 0) continue;
        g_cam = cam;
        CAM::SET_CAM_ACTIVE(g_cam, TRUE);
        CAM::RENDER_SCRIPT_CAMS(TRUE, FALSE, 0, TRUE, FALSE, 0);
        util::log("coop: shared camera 0x%08X (handle %d)", h, cam);
        return true;
    }
    util::log("coop: no script camera type rendered; shared camera off");
    return false;
}

// Behind the middle of the two players, looking the way Player 1's camera looks (so Player 1's right stick
// still turns the view), further back and higher the further apart they are. Off while Player 1 aims or drives.
// Split screen (experimental, larp page version 4): the camera swaps between Player 1's and Player 2's every frame
// and larp shows the newest frame of each side by side (the middle half of each). Each side runs at half the frame
// rate. Frame generation must be off (larp's own is held off; NVIDIA's isn't).
void splitFlag(bool on) {
    Page* p = page();
    if (p && p->version >= 4) InterlockedExchange(&p->split, on ? (1 | (g_splitSwap ? 2 : 0) | (g_splitPaired ? 4 : 0) | (g_splitLayout == 1 ? 8 : 0) | (g_splitSharp ? 16 : 0) | ((g_splitByAim ? 0 : g_splitQuality & 3) << 5)) : 0);
}
// Split screen: the game walks Player 1 by the camera on screen, and every other frame that's Player 2's, so her
// "forward" swung around whenever Player 2 turned his view. On Player 2's frames her left stick is turned by the
// difference between the two views. Whether the game uses the camera set this tick or the one before is learned:
// if she keeps going a different way than the stick says, it switches.
// Player 1's camera in split screen, as of her last frame (radians).
float g_p1CamYaw = 0, g_p1CamPitch = 0;
Vector3 g_p1CamPos{};
bool g_p1CamSet = false;
int g_walkMode = 0;  // 0: the camera set this tick, 1: the one before
void splitWalk(Page* p, Ped me, bool p2Frame) {
    if (!p || p->version < 3 || !game::exists(me) || engine::ped::inAnyVehicle(toHandle(me)) || g_p1AimMode) {
        if (g_p1StickTurned && p) { g_p1StickTurned = false; InterlockedExchange(&p->ovrMask, 0); }
        return;
    }
    const int slot = p1Slot(p);
    const float k = game::rotIsDegrees() ? 0.01745329252f : 1.f;
    const float hers = CAM::GET_GAMEPLAY_CAM_ROT(2).z * k;
    auto wrap = [](float a) { while (a > 3.14159265f) a -= 6.2831853f; while (a < -3.14159265f) a += 6.2831853f; return a; };
    const float diff = wrap(hers - g_p2CamYaw);
    const int forced = int(tune::get("split_walk_mode", -1.f));  // -1 learn, 0 or 1 fixed
    if (forced == 0 || forced == 1) g_walkMode = forced;
    const bool turn = g_walkMode == 0 ? p2Frame : !p2Frame;
    const float th = turn ? diff : 0.f;
    const float sx = bitsToF(p->slotAxes[slot][2]), sy = bitsToF(p->slotAxes[slot][3]);
    p->ovrAxes[2] = fToBits(sx * std::cos(th) - sy * std::sin(th));
    p->ovrAxes[3] = fToBits(sx * std::sin(th) + sy * std::cos(th));
    InterlockedExchange(&p->ovrSlot, slot + 1);
    InterlockedExchange(&p->ovrMask, 4 | 8);
    g_p1StickTurned = true;
    // Learning: where she actually went over half a second, against where the stick (in her own view) says.
    static Vector3 from{};
    static double fromAt = 0;
    static int wrong = 0;
    const double now = util::now();
    const Vector3 at = game::coords(me);
    if (sx * sx + sy * sy < 0.5f || std::fabs(diff) < 0.7f) { fromAt = 0; return; }
    if (fromAt == 0) { from = at; fromAt = now; return; }
    if (now - fromAt < 0.5) return;
    const float mx = at.x - from.x, my = at.y - from.y, m = std::sqrt(mx * mx + my * my);
    from = at;
    fromAt = now;
    if (m < 0.8f) return;
    const float fx = -std::sin(hers), fy = std::cos(hers), rx = std::cos(hers), ry = std::sin(hers);
    const float wx = rx * sx + fx * sy, wy = ry * sx + fy * sy, wn = std::sqrt(wx * wx + wy * wy);
    const float cosErr = (mx * wx + my * wy) / (m * std::max(0.01f, wn));
    if (cosErr < 0.6f) {
        if (++wrong >= 3) {
            wrong = 0;
            g_walkMode ^= 1;
            util::log("coop: split walk: she went another way than the stick, now turning by the camera %s", g_walkMode ? "before" : "set this tick");
        }
    } else {
        wrong = 0;
    }
}

bool splitTick(Ped me, Ped p2, float dt) {
    Page* p = page();
    // When apart (Lego style): splits once you're far apart, or one of you is inside and the other isn't; joins
    // back into the one shared view when you come together again.
    if (g_splitMode == 2 && game::exists(me) && game::exists(p2)) {
        const float sep = engine::dist(toVec3(game::coords(me)), toVec3(game::coords(p2)));
        const bool in1 = INTERIOR::GET_INTERIOR_FROM_ENTITY(me) != 0, in2 = INTERIOR::GET_INTERIOR_FROM_ENTITY(p2) != 0;
        if (!g_autoSplit && (sep > 30.f || (in1 != in2 && sep > 5.f))) g_autoSplit = true;
        else if (g_autoSplit && sep < 16.f && in1 == in2) g_autoSplit = false;
    }
    // Player 1 aiming splits the shared view too: her half is the game's own aim camera (so she aims like the
    // normal game) and Player 2 keeps his own view and can aim and shoot at the same time.
    const bool aimSplit = g_aimSplit && (g_p1WantsAim || util::now() < g_p1AimUntil);
    const bool chosen = g_splitMode == 1 || (g_splitMode == 2 && g_autoSplit);
    g_splitByAim = aimSplit && !chosen;
    const bool on = (chosen || aimSplit) && p && p->version >= 4;
    if (!on) {
        if (g_splitActive) { g_splitActive = false; splitFlag(false); }
        if (g_p1StickTurned && p) { g_p1StickTurned = false; InterlockedExchange(&p->ovrMask, 0); }
        return false;
    }
    if (!g_splitActive) {
        g_splitActive = true;
        if (!g_p2CamSet) { g_p2CamYaw = game::heading(p2); g_p2CamSet = true; }
        util::log("coop: split screen on");
    }
    splitFlag(true);
    // Kept together: Player 1 got too far ahead, Player 2 is brought back beside her (on foot only).
    if (g_splitLeash > 0 && !g_splitByAim && game::exists(me) && game::exists(p2)) {
        const float limit = (g_splitLeash == 1 ? 25.f : 50.f) + tune::get("leash_extra", 12.f);
        const float sep = engine::dist(toVec3(game::coords(me)), toVec3(game::coords(p2)));
        const bool foot = !engine::ped::inAnyVehicle(toHandle(me)) && !engine::ped::inAnyVehicle(toHandle(p2));
        static double toldAt = 0;
        if (sep > (foot ? limit : limit * 2.5f) && !engine::ped::inAnyVehicle(toHandle(p2))) {
            game::teleport(p2, game::offset(me, 1.5f, -1.5f, 0.f));
            if (util::now() - toldAt > 10.0) { toldAt = util::now(); util::toast("Too far apart: Player 2 is back beside you"); }
        }
    }
    // Two places streamed and drawn every frame: fewer cars and people around keeps the frame rate up.
    if (g_splitBoost) {
        VEHICLE::SET_VEHICLE_DENSITY_MULTIPLIER_THIS_FRAME(0.35f);
        PED::SET_PED_DENSITY_MULTIPLIER_THIS_FRAME(0.35f);
    }
    // Player 2's camera: the right stick turns it while not aiming (aiming turns it in drive()).
    const float rsx = axis(p, 4), rsy = axis(p, 5);
    if (!g_r2Held && !g_wheel2.open) {
        g_p2CamYaw -= rsx * 2.2f * dt;
        g_p2CamPitch = std::max(-45.f, std::min(25.f, g_p2CamPitch + rsy * 70.f * dt));
        // Like the game's own camera: while he moves and the right stick is let go, it swings round behind him.
        const float speed = ENTITY::GET_ENTITY_SPEED(p2);
        if (std::fabs(rsx) < 0.15f && speed > 1.2f) {
            float d = game::heading(p2) - g_p2CamYaw;
            while (d > 3.14159265f) d -= 6.2831853f;
            while (d < -3.14159265f) d += 6.2831853f;
            const float rate = std::min(1.f, dt * (engine::ped::inAnyVehicle(toHandle(p2)) ? tune::get("p2_cam_follow_car", 3.f) : tune::get("p2_cam_follow", 1.6f)));
            g_p2CamYaw += d * rate;
        }
    }
    // The side by the game's own frame count (larp shows sides by the title's frame number): a skipped or doubled
    // script tick no longer swaps the sides back and forth.
    // Every tick swaps the camera (larp tells Player 2's frames by their zoom, so a missed or doubled tick no longer
    // swaps the halves, and both sides keep updating even when the script runs slower than the frames).
    static bool odd = false;
    odd = !odd;
    splitWalk(p, me, odd);
    // Player 1's frames are the game's own camera exactly (position, angle, zoom): the game's crosshair in the
    // middle of Player 1's half is then where Lucia really aims, and her aim pose follows the camera she sees.
    if (!odd) {
        const Vector3 gc = CAM::GET_GAMEPLAY_CAM_COORD(), gr = CAM::GET_GAMEPLAY_CAM_ROT(2);
        {   // Player 1's own camera, read only on her frames (on Player 2's frames the game reports his camera)
            const float k = game::rotIsDegrees() ? 0.01745329252f : 1.f;
            g_p1CamYaw = gr.z * k;
            g_p1CamPitch = gr.x * k;
            g_p1CamPos = gc;
            g_p1CamSet = true;
        }
        float fov = CAM::GET_GAMEPLAY_CAM_FOV();
        if (!(fov > 10.f && fov < 130.f)) fov = 55.f;
        g_camPos = gc;
        CAM::SET_CAM_COORD(g_cam, gc, FALSE);
        CAM::SET_CAM_ROT(g_cam, gr, 2, FALSE);
        CAM::SET_CAM_FOV(g_cam, fov);
        return true;
    }
    const Ped who = p2;
    float yaw, pitch;
    if (odd) {
        yaw = g_p2CamYaw;
        pitch = g_p2CamPitch;
    } else {
        const Vector3 gr = CAM::GET_GAMEPLAY_CAM_ROT(2);
        const float k = game::rotIsDegrees() ? 0.01745329252f : 1.f;
        yaw = gr.z * k;
        pitch = std::max(-45.f, std::min(25.f, gr.x * k * 57.2957795f));
    }
    const bool indoors = INTERIOR::GET_INTERIOR_FROM_ENTITY(who) != 0;
    const bool inCar = engine::ped::inAnyVehicle(toHandle(who));
    const float dist = indoors ? 2.6f : inCar ? 7.5f : 4.2f;
    const Vector3 c = game::coords(who);
    const Vector3 look{c.x, c.y, c.z + 0.6f};
    const float pr = pitch * 0.01745329252f;
    const float fx = -std::sin(yaw) * std::cos(pr), fy = std::cos(yaw) * std::cos(pr), fz = std::sin(pr);
    Vector3 pos{look.x - fx * dist, look.y - fy * dist, look.z - fz * dist + 0.35f};
    Vector3 hit;
    if (rayHit(look, pos, me, &hit, 1 | 16)) {
        const float ddx = pos.x - look.x, ddy = pos.y - look.y, ddz = pos.z - look.z;
        const float len = std::sqrt(ddx * ddx + ddy * ddy + ddz * ddz);
        const float hx = hit.x - look.x, hy = hit.y - look.y, hz = hit.z - look.z;
        const float to = std::max(0.5f, std::sqrt(hx * hx + hy * hy + hz * hz) - 0.3f);
        if (len > 0.01f && to < len) pos = Vector3{look.x + ddx / len * to, look.y + ddy / len * to, look.z + ddz / len * to};
    }
    g_camPos = pos;
    g_camPitchDeg = pitch;
    g_p2CamPos = pos;  // Player 2 aims through the middle of this view
    CAM::SET_CAM_COORD(g_cam, pos, FALSE);
    CAM::SET_CAM_ROT(g_cam, game::vec(rotUnit(pitch), 0.f, rotUnit(yaw * 57.2957795f)), 2, FALSE);
    // Each side shows the middle half of its frame: wider so it isn't cramped. 77.7 exactly: larp tells Player 2's
    // frames by this zoom, so each frame goes to the right half.
    CAM::SET_CAM_FOV(g_cam, 77.7f);
    return true;
}

void camTick(Ped p2, float dt) {
    Ped me = game::me();
    // Stays put while Player 1 aims too: Player 1's shots lock onto the nearest target instead (p1Tick).
    const engine::Handle v1 = engine::world::playerVehicle();
    const bool p1Drives = v1.valid() && engine::vehicle::pedInSeat(v1, -1) == toHandle(me);
    const bool sameCar = v1.valid() && engine::ped::vehicleUsing(toHandle(p2)) == v1;
    // Off while Player 1 is dead or being switched (the game's own death and switch cameras run then), and for a few
    // seconds after, so the respawn isn't fought over.
    static double holdUntil = 0;
    const double t = util::now();
    if (!game::exists(me) || engine::entity::isDead(toHandle(me)) || PLAYER::IS_PLAYER_DEAD(game::player()) ||
        CAM::IS_SCREEN_FADED_OUT() || STREAMING::IS_PLAYER_SWITCH_IN_PROGRESS())
        holdUntil = t + 6.0;
    // Player 1 is back after dying: Player 2 comes along to wherever Player 1 woke up.
    static bool wasHeld = false;
    const bool held = t <= holdUntil;
    if (wasHeld && !held && game::exists(me) && game::exists(p2) &&
        engine::dist(toVec3(game::coords(me)), toVec3(game::coords(p2))) > 15.f) {
        if (engine::ped::inAnyVehicle(toHandle(p2))) engine::ped::clearTasks(toHandle(p2), true);
        game::teleport(p2, game::offset(me, 1.5f, -1.0f, 0.f));
        util::toast("Player 2 is back with you");
    }
    wasHeld = held;
    // Riding together, one view is enough, unless split screen is set to Always.
    const bool want = g_sharedCam && t > holdUntil && game::exists(p2) && game::exists(me) && (!(p1Drives && sameCar) || g_splitMode == 1);
    const bool driving = v1.valid() || engine::ped::inAnyVehicle(toHandle(p2));
    if (!want) { g_splitActive = false; splitFlag(false); return camOff(); }
    if (!camOn()) return;
    if (splitTick(me, p2, dt)) return;
    if (false) {
        // (Replaced: aiming now splits the view; see splitTick.)
        const Vector3 gc = CAM::GET_GAMEPLAY_CAM_COORD(), gr = CAM::GET_GAMEPLAY_CAM_ROT(2);
        float fov = CAM::GET_GAMEPLAY_CAM_FOV();
        if (!(fov > 10.f && fov < 130.f)) fov = 50.f;
        g_camPos = gc;
        CAM::SET_CAM_COORD(g_cam, gc, FALSE);
        CAM::SET_CAM_ROT(g_cam, gr, 2, FALSE);
        CAM::SET_CAM_FOV(g_cam, fov);
        return;
    }
    const Vector3 a = game::coords(me), b = game::coords(p2);
    const float sep = std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y));
    const Vector3 mid{(a.x + b.x) * 0.5f, (a.y + b.y) * 0.5f, std::max(a.z, b.z) + 0.6f};
    // Inside a building the far, high camera only sees roof and walls: come in close and low.
    const bool in1 = INTERIOR::GET_INTERIOR_FROM_ENTITY(me) != 0, in2 = INTERIOR::GET_INTERIOR_FROM_ENTITY(p2) != 0;
    // The close indoor camera only when you're both inside, or together: one inside and one out is framed as outside.
    const bool indoors = (in1 && in2) || ((in1 || in2) && sep < 8.f);
    const float target = indoors ? std::min(2.2f + sep * 0.35f, 5.f) : std::min((driving ? 10.f : 6.f) + sep * 0.9f, 60.f);
    g_camDist += (target - g_camDist) * std::min(1.f, dt * 3.f);
    // Looks the way the game's own camera looks (Player 1's right stick turns it), except while Player 1 aims: the
    // view holds still then and the right stick moves Player 1's crosshair (the game's camera is steered to it).
    if (!g_p1AimMode) {
        const Vector3 gr = CAM::GET_GAMEPLAY_CAM_ROT(2);
        g_camYaw = game::rotIsDegrees() ? gr.z * 0.01745329252f : gr.z;
    }
    const float yaw = g_camYaw;  // radians; forward = (-sin, cos)
    const float fx = -std::sin(yaw), fy = std::cos(yaw);
    const float height = indoors ? 0.45f + g_camDist * 0.15f : 1.5f + g_camDist * 0.45f;
    Vector3 pos{mid.x - fx * g_camDist, mid.y - fy * g_camDist, mid.z + height};
    // A wall, ceiling or roof between you and the camera: the camera comes in to just this side of it.
    Vector3 hit;
    if (rayHit(mid, pos, me, &hit, 1 | 16)) {  // map and objects (not your own car)
        const float ddx = pos.x - mid.x, ddy = pos.y - mid.y, ddz = pos.z - mid.z;
        const float len = std::sqrt(ddx * ddx + ddy * ddy + ddz * ddz);
        const float hx = hit.x - mid.x, hy = hit.y - mid.y, hz = hit.z - mid.z;
        const float to = std::max(0.6f, std::sqrt(hx * hx + hy * hy + hz * hz) - 0.35f);
        if (len > 0.01f && to < len) pos = Vector3{mid.x + ddx / len * to, mid.y + ddy / len * to, mid.z + ddz / len * to};
    }
    const float pitch = -std::atan2(height, g_camDist) * 57.2957795f;
    g_camPos = pos;
    g_camPitchDeg = pitch;
    CAM::SET_CAM_COORD(g_cam, pos, FALSE);
    CAM::SET_CAM_ROT(g_cam, game::vec(rotUnit(pitch), 0.f, rotUnit(yaw * 57.2957795f)), 2, FALSE);
    CAM::SET_CAM_FOV(g_cam, 55.f);
}

// ---- Player 1, San Andreas style, while the shared camera is on ----------------------------------------------------
// L1 / R1 switch weapon (the game's wheel doesn't open under this camera). Aiming or shooting locks onto the nearest
// ped in front (the marker shows which), and each shot is also sent straight at it. Player 1 aims along the view.
uint32_t g_p1PrevButtons = 0;
int g_p1WeaponIdx = -1;
double g_p1ShotAt = 0, g_p1SearchAt = 0, g_p1AimTaskAt = 0;
bool g_p1OnTarget = false;
bool g_p1Walking = false;
Vector3 g_p1Stand{};
bool g_p1WheelHeld = false;
Vector3 g_p1Go, g_p1AimSent;

Ped nearestTarget(Ped from, Ped keep, float reach) {
    if (game::exists(keep) && !engine::entity::isDead(toHandle(keep)) &&
        engine::dist(toVec3(game::coords(keep)), toVec3(game::coords(from))) < reach + 10.f)
        return keep;  // stay on the one already locked
    const engine::Handle hf = toHandle(from), h2 = toHandle(g_p2), me = toHandle(game::me());
    const engine::Vec3 at = toVec3(game::coords(from));
    engine::Handle best;
    float bestScore = 1e9f;
    for (const engine::Handle& o : nearPeds(util::now())) {
        if (o == hf || o == h2 || o == me || engine::entity::isDead(o) || bodyguards::isBodyguard(o)) continue;
        const float d = engine::dist(engine::entity::position(o), at);
        if (d > reach) continue;
        // In front counts most; someone already fighting you comes first.
        float score = d * (engine::ped::facing(hf, o, 60.f) ? 1.f : 2.5f);
        if (score < bestScore) { bestScore = score; best = o; }
    }
    return toEntity(best);
}

// Player 1's lock: the ped closest to the line Player 1 aims along (the game's own camera direction, which is
// where Lucia points the gun), so the body, the gun and the shots all go the same way. Kept while it stays near
// that line; dropped when Player 1 turns away from it.
Ped aimTarget(Ped from, Ped keep, float reach) {
    const Vector3 gr = CAM::GET_GAMEPLAY_CAM_ROT(2);
    const float yaw = game::rotIsDegrees() ? gr.z * 0.01745329252f : gr.z;
    const float fx = -std::sin(yaw), fy = std::cos(yaw);
    const Vector3 a = game::coords(from);
    auto offAxis = [&](const Vector3& b) {  // degrees between the aim line and that ped
        const float dx = b.x - a.x, dy = b.y - a.y, d = std::sqrt(dx * dx + dy * dy);
        if (d < 0.5f) return 0.f;
        const float c = std::max(-1.f, std::min(1.f, (dx * fx + dy * fy) / d));
        return std::acos(c) * 57.2957795f;
    };
    if (game::exists(keep) && !engine::entity::isDead(toHandle(keep)) && offAxis(game::coords(keep)) < 25.f &&
        engine::dist(toVec3(game::coords(keep)), toVec3(a)) < reach + 10.f)
        return keep;
    const engine::Handle hf = toHandle(from), h2 = toHandle(g_p2);
    engine::Handle best;
    float bestScore = 1e9f;
    for (const engine::Handle& o : nearPeds(util::now())) {
        if (o == hf || o == h2 || engine::entity::isDead(o) || bodyguards::isBodyguard(o)) continue;
        const Vector3 b = toVector3(engine::entity::position(o));
        const float d = engine::dist(toVec3(b), toVec3(a));
        const float ang = offAxis(b);
        if (d > reach || ang > 18.f) continue;
        const float score = ang * 2.f + d * 0.3f;  // on the line first, then nearer
        if (score < bestScore) { bestScore = score; best = o; }
    }
    return toEntity(best);
}

void drawLock(Ped t, uint32_t rgba, const char* who) {
    if (ui::hidden() || !game::exists(t)) return;
    engine::Vec3 at = toVec3(game::coords(t));
    at.z += 1.1f;
    float x, y;
    if (!engine::screen::project(at, &x, &y)) return;
    ui::text(util::fmt("[ %s ]", who), x, y, 0.0125f, rgba, 1);
}

// ---- detached crosshairs (each player's right stick moves his or her own) -----------------------------------------
// The point on the ground (at height z) under a screen position, through the shared camera.
// A line probe (map, vehicles and objects; not the given ped): where it first hits.
bool rayHit(const Vector3& from, const Vector3& to, Entity ignore, Vector3* at, int flags) {
    const int h = SHAPETEST::START_EXPENSIVE_SYNCHRONOUS_SHAPE_TEST_LOS_PROBE(from, to, flags, ignore, 7);
    alignas(16) uint64_t hit[2] = {}, end[2] = {}, normal[2] = {}, ent[2] = {};
    const uint32_t st = vh::invoke<uint32_t>(0xAEF704E212175383ull, h, hit, end, normal, ent, FALSE);
    if (st != 2 || !(hit[0] & 0xFF)) return false;
    memcpy(at, end, sizeof(Vector3));
    return true;
}

// What's under a screen position, through the camera the game is actually showing (the shared one or the game's
// own, e.g. on your bike): the first thing the line hits, else the ground plane at height z.
Vector3 screenToWorld(float sx, float sy, float z) {
    const Vector3 c = CAM::GET_FINAL_RENDERED_CAM_COORD(), r = CAM::GET_FINAL_RENDERED_CAM_ROT(2);
    const float k = game::rotIsDegrees() ? 0.01745329252f : 1.f;
    const float yaw = r.z * k, pitch = r.x * k;
    float fov = CAM::GET_FINAL_RENDERED_CAM_FOV();
    if (!(fov > 5.f && fov < 150.f)) fov = kCamFov;
    const float fx = -std::sin(yaw) * std::cos(pitch), fy = std::cos(yaw) * std::cos(pitch), fz = std::sin(pitch);
    const float rx = std::cos(yaw), ry = std::sin(yaw), rz = 0.f;
    const float ux = ry * fz - rz * fy, uy = rz * fx - rx * fz, uz = rx * fy - ry * fx;  // up = right x forward
    const float tv = std::tan(fov * 0.5f * 0.01745329252f), th = tv * ui::winAspect();
    const float nx = (sx - 0.5f) * 2.f * th, ny = (0.5f - sy) * 2.f * tv;
    float dx = fx + rx * nx + ux * ny, dy = fy + ry * nx + uy * ny, dz = fz + rz * nx + uz * ny;
    const float n = std::sqrt(dx * dx + dy * dy + dz * dz);
    dx /= n; dy /= n; dz /= n;
    Vector3 hit;
    if (rayHit(c, Vector3{c.x + dx * 150.f, c.y + dy * 150.f, c.z + dz * 150.f}, game::me(), &hit)) return hit;
    float t = 40.f;
    if (dz < -0.01f) t = std::min(150.f, (z - c.z) / dz);
    if (t < 0) t = 40.f;
    return Vector3{c.x + dx * t, c.y + dy * t, c.z + dz * t};
}

// Peds near either player, refreshed a few times a second (the per-frame walk lagged the game).
std::vector<engine::Handle> g_nearPeds;
double g_nearAt = 0;
const std::vector<engine::Handle>& nearPeds(double now) {
    if (now - g_nearAt > 0.25) {
        g_nearAt = now;
        g_nearPeds.clear();
        const engine::Handle me = toHandle(game::me()), h2 = toHandle(g_p2);
        auto add = [&](const std::vector<engine::Handle>& v) {
            for (const auto& o : v)
                if (o != me && o != h2 && std::find(g_nearPeds.begin(), g_nearPeds.end(), o) == g_nearPeds.end())
                    g_nearPeds.push_back(o);
        };
        add(engine::world::pedsNear(me, 24));
        if (game::exists(g_p2)) add(engine::world::pedsNear(h2, 24));
    }
    return g_nearPeds;
}


// Moves a crosshair with a right stick and works out what it points at: a ped near it on screen (soft lock), else
// the ground under it.
void updateCrosshair(Crosshair& c, Ped owner, float rsx, float rsy, float dt, double now) {
    const float speed = tune::get("crosshair_speed", 0.55f);
    if (rsx * rsx + rsy * rsy > 0.02f) {
        c.x = std::max(0.03f, std::min(0.97f, c.x + rsx * speed * dt / ui::winAspect() * 1.6f));
        c.y = std::max(0.05f, std::min(0.95f, c.y - rsy * speed * dt));
    }
    Ped best;
    float bestD = 0.06f;
    const engine::Handle hMe = toHandle(game::me()), hP2 = toHandle(g_p2), hOwner = toHandle(owner);
    for (const engine::Handle& o : nearPeds(now)) {
        // Never the players themselves (Player 1's crosshair passing over Player 2 locked onto him).
        if (o == hMe || o == hP2 || o == hOwner) continue;
        if (engine::entity::isDead(o) || bodyguards::isBodyguard(o)) continue;
        engine::Vec3 t = engine::entity::position(o);
        t.z += 0.3f;
        float x, y;
        if (!engine::screen::project(t, &x, &y)) continue;
        const float d = std::sqrt((x - c.x) * (x - c.x) * ui::winAspect() * ui::winAspect() + (y - c.y) * (y - c.y));
        if (d < bestD) { bestD = d; best = toEntity(o); }
    }
    c.lock = best;
    if (game::exists(best)) {
        const Vector3 t = game::coords(best);
        c.aim = Vector3{t.x, t.y, t.z + 0.35f};
    } else {
        const Vector3 o = game::coords(owner);
        c.aim = screenToWorld(c.x, c.y, o.z + 0.6f);
    }
}

// Starts a crosshair on the nearest ped in front of its owner, else a little ahead of the owner.
void startCrosshair(Crosshair& c, Ped owner, Ped first) {
    engine::Vec3 at = game::exists(first) ? toVec3(game::coords(first)) : toVec3(game::offset(owner, 0.f, 10.f, 0.f));
    at.z += 0.3f;
    float x, y;
    if (engine::screen::project(at, &x, &y)) { c.x = x; c.y = y; }
    else { c.x = 0.5f; c.y = 0.45f; }
    c.on = true;
}

void drawCrosshair(const Crosshair& c, uint32_t rgba, const char* who) {
    if (ui::hidden() || !c.on) return;
    if (game::exists(c.lock)) drawLock(c.lock, rgba, who);
    const float a = ui::PX(10), b = ui::PY(10), t = ui::PX(2), u = ui::PY(2);
    ui::rect(c.x - a - ui::PX(4), c.y - u * 0.5f, a, u, rgba);
    ui::rect(c.x + ui::PX(4), c.y - u * 0.5f, a, u, rgba);
    ui::rect(c.x - t * 0.5f, c.y - b - ui::PY(4), t, b, rgba);
    ui::rect(c.x - t * 0.5f, c.y + ui::PY(4), t, b, rgba);
}

// Player 1's pad slot (0-3): the first connected one that isn't Player 2's.
int p1Slot(Page* p) {
    // The pad that picked "Start Co-op" is Player 1's.
    if (g_excludeSlot >= 0 && g_excludeSlot != g_slot - 1 && ((p->connected >> g_excludeSlot) & 1)) return g_excludeSlot;
    for (int i = 0; i < 4; ++i)
        if ((p->connected >> i) & 1 && i != g_slot - 1) return i;
    return 0;
}

// Steers the game's own (hidden) camera at a point by standing in for Player 1's right stick, so Lucia aims and
// shoots there with the game's own aim. Returns the angle still off, in degrees.
float g_signYaw = 1.f, g_signPitch = 1.f, g_lastErr = 0;
double g_errAt = 0;
int g_errWorse = 0;
float wrap180(float a) {
    while (a > 180.f) a -= 360.f;
    while (a < -180.f) a += 360.f;
    return a;
}
float g_prevYaw = 0, g_prevPitch = 0, g_prevRx = 0, g_prevRy = 0, g_respYaw = 0, g_respPitch = 0;
double g_respAt = 0, g_steerLogAt = 0;
bool g_steerPrimed = false;
float steerGameCam(Page* p, int slot, const Vector3& at, double now, bool gameFires) {
    const Vector3 g = CAM::GET_GAMEPLAY_CAM_COORD(), r = CAM::GET_GAMEPLAY_CAM_ROT(2);
    const float k = game::rotIsDegrees() ? 1.f : 57.2957795f;
    const float curYaw = r.z * k, curPitch = r.x * k;
    // How the camera answered last frame's stick: stick right (positive) should turn it right (yaw down), stick up
    // should look up (pitch up). Summed for 0.4 s; if it answers the other way, that axis is flipped.
    if (g_steerPrimed) {
        const float dy = wrap180(curYaw - g_prevYaw), dp = curPitch - g_prevPitch;
        if (std::fabs(g_prevRx) > 0.3f) g_respYaw += dy * (g_prevRx > 0 ? 1.f : -1.f);
        if (std::fabs(g_prevRy) > 0.3f) g_respPitch += dp * (g_prevRy > 0 ? 1.f : -1.f);
        if (now - g_respAt > 0.4) {
            // (No flipping: the game answers stick right with yaw down and stick up with pitch up, as assumed; the
            // flips this used to do were set off by noise and then steered her to the floor.)
            if (now - g_steerLogAt > 2.0) {
                g_steerLogAt = now;
                util::log("coop: aim steering: yaw response %.1f, pitch response %.1f (0 = the game's camera isn't turning)", g_respYaw, g_respPitch);
            }
            g_respYaw = g_respPitch = 0;
            g_respAt = now;
        }
    }
    const float dx = at.x - g.x, dy = at.y - g.y, dz = at.z - g.z;
    const float wantYaw = std::atan2(-dx, dy) * 57.2957795f;
    const float wantPitch = std::atan2(dz, std::sqrt(dx * dx + dy * dy)) * 57.2957795f;
    const float eYaw = wrap180(wantYaw - curYaw), ePitch = wantPitch - curPitch;
    auto stick = [](float err, float sign) {
        if (std::fabs(err) < 0.4f) return 0.f;
        const float v = 0.16f + std::min(1.f, std::fabs(err) / 20.f) * 0.84f;  // past the game's dead zone
        return (err > 0 ? 1.f : -1.f) * v * sign;
    };
    const float rx = stick(-eYaw, g_signYaw), ry = stick(ePitch, g_signPitch);
    p->ovrAxes[1] = fToBits(0.f);
    p->ovrAxes[4] = fToBits(rx);
    p->ovrAxes[5] = fToBits(ry);
    InterlockedExchange(&p->ovrSlot, slot + 1);
    InterlockedExchange(&p->ovrMask, 16 | 32 | (gameFires ? 0 : 2));
    g_prevYaw = curYaw; g_prevPitch = curPitch; g_prevRx = rx; g_prevRy = ry; g_steerPrimed = true;
    return std::max(std::fabs(eYaw), std::fabs(ePitch));
}
// Where the gun in that ped's hand points (yaw, pitch in degrees; muzzle position). The weapon model's barrel
// axis is whichever of its own axes lies closest to the way the ped faces.
bool gunAim(Ped ped, float* yaw, float* pitch, Vector3* muzzle) {
    const Entity wpn = WEAPON::GET_CURRENT_PED_WEAPON_ENTITY_INDEX(ped, 0);
    if (!game::exists(wpn)) return false;
    const Vector3 o = game::coords(wpn);
    const float hd = game::heading(ped);
    const float pfx = -std::sin(hd), pfy = std::cos(hd);
    Vector3 best{};
    float bestDot = -2.f;
    for (const Vector3& d : {Vector3{1, 0, 0}, Vector3{-1, 0, 0}, Vector3{0, 1, 0}, Vector3{0, -1, 0}}) {
        const Vector3 t = game::offset(wpn, d.x, d.y, d.z);
        const Vector3 v{t.x - o.x, t.y - o.y, t.z - o.z};
        const float dot = v.x * pfx + v.y * pfy;
        if (dot > bestDot) { bestDot = dot; best = v; }
    }
    if (bestDot < 0.2f) return false;
    *yaw = std::atan2(-best.x, best.y) * 57.2957795f;
    *pitch = std::atan2(best.z, std::sqrt(best.x * best.x + best.y * best.y)) * 57.2957795f;
    *muzzle = o;
    return true;
}

// Like steerGameCam, but the error is measured on the gun itself. Falls back to the camera when there's no gun
// model to read.
float steerGun(Page* p, int slot, Ped me, const Vector3& at, double now, bool gameFires) {
    float gy, gp;
    Vector3 m;
    if (!gunAim(me, &gy, &gp, &m)) return steerGameCam(p, slot, at, now, gameFires);
    const float dx = at.x - m.x, dy = at.y - m.y, dz = at.z - m.z;
    const float wantYaw = std::atan2(-dx, dy) * 57.2957795f;
    const float wantPitch = std::atan2(dz, std::sqrt(dx * dx + dy * dy)) * 57.2957795f;
    const float eYaw = wrap180(wantYaw - gy), ePitch = wantPitch - gp;
    auto stick = [](float err) {
        if (std::fabs(err) < 0.6f) return 0.f;
        const float v = 0.16f + std::min(1.f, std::fabs(err) / 25.f) * 0.84f;  // past the game's dead zone
        return (err > 0 ? 1.f : -1.f) * v;
    };
    // Stick right turns her right (yaw down); stick up raises the aim.
    const float rx = stick(-eYaw), ry = stick(ePitch);
    p->ovrAxes[1] = fToBits(0.f);
    p->ovrAxes[4] = fToBits(rx);
    p->ovrAxes[5] = fToBits(ry);
    InterlockedExchange(&p->ovrSlot, slot + 1);
    InterlockedExchange(&p->ovrMask, 16 | 32 | (gameFires ? 0 : 2));
    static double logAt = 0;
    if (now - logAt > 2.0) {
        logAt = now;
        util::log("coop: gun aim off by yaw %.1f, pitch %.1f (stick %.2f, %.2f)", eYaw, ePitch, rx, ry);
    }
    return std::max(std::fabs(eYaw), std::fabs(ePitch));
}

void stopSteer(Page* p) {
    g_steerPrimed = false;
    if (p->version >= 3) InterlockedExchange(&p->ovrMask, 0);
}

void p1Tick(Page* p, double now) {
    Ped me = game::me();
    if (!game::exists(me) || g_cam < 0) { g_p1Lock = Ped{}; return; }  // only while the shared camera is on
    const engine::Handle h1 = toHandle(me);
    const uint32_t btn = uint32_t(p->buttons);
    uint32_t down = btn & ~g_p1PrevButtons;
    g_p1PrevButtons = btn;

    if (!ui::isOpen() && !engine::ped::inAnyVehicle(h1) && p->version >= 3) {
        const int slot = p1Slot(p);
        const bool l1 = (btn & B_L1) != 0;
        const bool had = g_wheel1.open || g_wheel1.heldAt != 0;
        const bool r = wheelTick(g_wheel1, me, l1, bitsToF(p->slotAxes[slot][4]), bitsToF(p->slotAxes[slot][5]), 0.25f, 0xFF4F8BFF, "Player 1", &g_p1WeaponIdx);
        if (g_wheel1.open) {
            p->ovrAxes[4] = fToBits(0.f);
            p->ovrAxes[5] = fToBits(0.f);
            InterlockedExchange(&p->ovrSlot, slot + 1);
            InterlockedExchange(&p->ovrMask, 16 | 32);
            g_p1WheelHeld = true;
            return;
        }
        if (g_p1WheelHeld) { g_p1WheelHeld = false; InterlockedExchange(&p->ovrMask, 0); }
        if (!l1 && had && r) down |= B_L1;  // a quick tap: previous weapon (below)
        else down &= ~B_L1;
    }
    if ((down & (B_L1 | B_R1)) && !ui::isOpen() && !engine::ped::inAnyVehicle(h1)) {
        const auto owned = weapons::owned(me);
        const int n = int(owned.size());
        int i = g_p1WeaponIdx + ((down & B_R1) ? 1 : -1);
        if (i >= n) i = -1;
        if (i < -1) i = n - 1;
        g_p1WeaponIdx = i;
        const uint32_t w = i < 0 ? util::joaat("WEAPON_UNARMED") : owned[size_t(i)].first;
        WEAPON::SET_CURRENT_PED_WEAPON(me, w, TRUE, 0, FALSE, FALSE, 0);
        util::toast("Player 1: %s", i < 0 ? "Fists" : owned[size_t(i)].second.c_str());
    }

    const bool aiming = engine::world::playerAiming(), shooting = engine::world::playerShooting();
    // Detached crosshair (larp page version 3): L2 on Player 1's pad. The view holds still, Player 1's right stick
    // moves the pink crosshair, and the game's own aim is steered onto what it points at.
    static double lastT = now;
    const float dt = float(std::min(0.1, std::max(0.0, now - lastT)));
    lastT = now;
    {
        const bool armed1 = [&] { const uint32_t w = weapons::current(me); return w && w != util::joaat("WEAPON_UNARMED"); }();
        g_p1WantsAim = p->version >= 4 && !engine::ped::inAnyVehicle(h1) && armed1 && bitsToF(p->slotAxes[p1Slot(p)][0]) > 0.3f;
        if (g_p1WantsAim) g_p1AimUntil = util::now() + 0.6;  // stays split a moment after letting go (no flicker)
    }
    // Split screen, aiming: her half is the game's own camera, so the aim, crosshair and shots are right; but every
    // other frame shows Player 2's camera and the game swings her body toward it. Her body is held to her own aim.
    if (g_splitActive && p->version >= 3 && !engine::ped::inAnyVehicle(h1) &&
        bitsToF(p->slotAxes[p1Slot(p)][0]) > 0.3f) {
        if (tune::get("split_p1_own_aim", 1.f) < 0.5f || !g_p1CamSet) {
            const Vector3 gr = CAM::GET_GAMEPLAY_CAM_ROT(2);
            ENTITY::SET_ENTITY_HEADING(me, game::rotIsDegrees() ? gr.z * 0.01745329252f : gr.z);
        } else {
            // Recordings showed the game turning her toward whichever camera is on screen, so every other frame
            // toward Player 2's. Like Player 2: the game doesn't see her triggers or left stick while she aims (her
            // right stick still turns her camera), and a task holds her gun on what the middle of HER view points
            // at, from her own camera as of her own last frame. The left stick walks her, R2 fires.
            const int slot = p1Slot(p);
            if (!g_p1AimMode) { g_p1AimMode = true; g_p1Aim = AimTask{}; }
            g_p1StickTurned = false;  // the split walk mustn't hand her stick back to the game this tick
            for (int k = 0; k < 4; ++k) p->ovrAxes[k] = fToBits(0.f);
            InterlockedExchange(&p->ovrSlot, slot + 1);
            InterlockedExchange(&p->ovrMask, 1 | 2 | 4 | 8);
            const float y = g_p1CamYaw, pt = g_p1CamPitch;
            const Vector3 fwd{-std::sin(y) * std::cos(pt), std::cos(y) * std::cos(pt), std::sin(pt)};
            const Vector3 farPt{g_p1CamPos.x + fwd.x * 150.f, g_p1CamPos.y + fwd.y * 150.f, g_p1CamPos.z + fwd.z * 150.f};
            Vector3 hit;
            g_x1.aim = rayHit(g_p1CamPos, farPt, me, &hit) ? hit : farPt;
            if (!ui::hidden()) {
                Crosshair c = g_x1;
                const bool p2First = g_splitSwap;
                c.x = g_splitLayout == 1 ? 0.5f : (p2First ? 0.75f : 0.25f);
                c.y = g_splitLayout == 1 ? (p2First ? 0.75f : 0.25f) : 0.5f;
                c.on = true;
                drawCrosshair(c, 0xFF4F8BFF, "P1");
            }
            const uint32_t w = weapons::current(me);
            if (!w || w == util::joaat("WEAPON_UNARMED")) return;
            aimTask(me, g_x1.aim, bitsToF(p->slotAxes[slot][2]), bitsToF(p->slotAxes[slot][3]), g_p1CamYaw, now, g_p1Aim);
            if (bitsToF(p->slotAxes[slot][1]) > 0.5f) fireAt(me, w, g_x1.aim, now, g_p1ShotAt);
            return;
        }
    }
    if (p->version >= 3 && !engine::ped::inAnyVehicle(h1) && !g_splitActive) {
        const int slot = p1Slot(p);
        const float l2 = tune::get("test_force_p1_aim", 0.f) >= 0.5f ? 1.f : bitsToF(p->slotAxes[slot][0]);  // test: aims with nobody on the pad
        if (l2 > 0.3f) {
            // The pink crosshair (right stick moves it, it sticks to people it passes over). Lucia faces it with her
            // gun raised and pointed at it, held there by a task: the game doesn't see her sticks or triggers while
            // L2 is held (else its own aim would pull the gun toward the middle of the screen). The left stick walks
            // her; R2 fires her gun at the crosshair, from the muzzle, at the gun's pace, reloading.
            if (!g_p1AimMode) {
                g_p1AimMode = true;
                g_p1AimTaskAt = 0;
                startCrosshair(g_x1, me, nearestTarget(me, Ped{}, 40.f));
            }
            const float r2 = bitsToF(p->slotAxes[slot][1]);
            updateCrosshair(g_x1, me, bitsToF(p->slotAxes[slot][4]), bitsToF(p->slotAxes[slot][5]), dt, now);
            drawCrosshair(g_x1, 0xFF4F8BFF, "P1");
            for (int k = 0; k < 6; ++k) p->ovrAxes[k] = fToBits(0.f);
            InterlockedExchange(&p->ovrSlot, slot + 1);
            InterlockedExchange(&p->ovrMask, 0x3F);
            const uint32_t w = weapons::current(me);
            if (!w || w == util::joaat("WEAPON_UNARMED")) return;
            aimTask(me, g_x1.aim, bitsToF(p->slotAxes[slot][2]), bitsToF(p->slotAxes[slot][3]), engine::screen::cameraYaw(), now, g_p1Aim);
            if (r2 > 0.5f) fireAt(me, w, g_x1.aim, now, g_p1ShotAt);
            return;
        }
    }
    if (g_p1AimMode) {
        g_p1AimMode = false;
        g_x1.on = false;
        stopSteer(p);
        g_p1Aim = AimTask{};
        PLAYER::SET_PLAYER_SIMULATE_AIMING(game::player(), FALSE);
        PLAYER::SET_PLAYER_FORCED_AIM(game::player(), FALSE, Entity{}, 0, FALSE, FALSE);
        engine::ped::clearTasks(h1, false);  // her own control back
    }
    if (!g_p1AutoAim || (!aiming && !shooting)) { g_p1Lock = Ped{}; return; }
    // The search walks every ped near you: 5 times a second, not every frame (it lagged the game while aiming).
    if (now - g_p1SearchAt > 0.2 || !game::exists(g_p1Lock)) {
        g_p1SearchAt = now;
        // Whoever is close to where Lucia's gun points comes first (so the gun and the shots agree); else the
        // nearest one in front.
        Ped onLine = aimTarget(me, g_p1Lock, 45.f);
        g_p1Lock = game::exists(onLine) ? onLine : nearestTarget(me, g_p1Lock, 40.f);
    }
    if (!game::exists(g_p1Lock)) return;
    const Vector3 b = game::coords(g_p1Lock);
    drawLock(g_p1Lock, 0xFF5050FF, "P1");
    if (shooting && now - g_p1ShotAt > 0.1) {
        g_p1ShotAt = now;
        const uint32_t w = weapons::current(me);
        if (w && w != util::joaat("WEAPON_UNARMED")) {
            const Vector3 from = game::offset(me, 0.25f, 0.7f, 0.45f);
            const Vector3 to{b.x, b.y, b.z + 0.35f};
            MISC::SHOOT_SINGLE_BULLET_BETWEEN_COORDS(from, to, 30, TRUE, w, me, FALSE, -1.f, TRUE);
        }
    }
}

// ---- San Andreas style weapon panels: Player 1 on the left, Player 2 on the right ----------------------------------
struct WeaponHud { uint32_t w = 0; std::string name, ammo; double at = 0; int tex = -1; float health = 1.f; };
// A picture for the weapon, when there is one: Kerosene\weapon_icons\<weapon name>.png (or <HASH>.png, 8 hex digits).
int iconFor(uint32_t w, const std::string& name) {
    static std::vector<std::pair<uint32_t, int>> cache;
    for (auto& c : cache)
        if (c.first == w) return c.second;
    int t = -1;
    for (const std::wstring& f : {util::dataDir() + L"weapon_icons\\" + util::toWide(name) + L".png",
                                  util::dataDir() + L"weapon_icons\\" + util::toWide(util::fmt("%08X", w)) + L".png"})
        if (t < 0 && util::fileExists(f)) t = createTexture(util::toUtf8(f).c_str());
    cache.emplace_back(w, t);
    return t;
}
WeaponHud g_hud1, g_hud2;

void drawPanel(Ped p, WeaponHud& c, bool left, const char* tag, uint32_t accent, double now) {
    if (!game::exists(p)) return;
    if (now - c.at > 0.25) {  // the name lookup walks the weapon list: a few times a second is plenty
        c.at = now;
        const uint32_t w = weapons::current(p);
        if (w != c.w) {
            c.w = w;
            c.name = (!w || w == util::joaat("WEAPON_UNARMED")) ? std::string("Fists") : weapons::nameOf(w);
            if (c.name.empty()) c.name = "Weapon";
            c.tex = iconFor(w, c.name);
        }
        c.ammo.clear();
        if (c.w && c.name != "Fists") {
            const uint32_t type = WEAPON::GET_PED_AMMO_TYPE_FROM_WEAPON(p, c.w);
            const int total = type ? WEAPON::GET_PED_AMMO_BY_TYPE(p, type) : -1;
            if (total >= 0) c.ammo = util::fmt("%d", total);
        }
        const engine::Handle hh = toHandle(p);
        const int mx = std::max(1, engine::entity::maxHealth(hh));
        c.health = std::max(0.f, std::min(1.f, float(engine::entity::health(hh)) / float(mx)));
    }
    const float w = ui::PX(250), h = ui::PY(92);
    const float x = left ? ui::PX(24) : 1.f - w - ui::PX(24);
    const float y = left ? ui::PY(24) : 0.36f;
    ui::rect(x, y, w, h, 0x000000A0);
    ui::rect(x, y, ui::PX(6), h, accent);
    const float tx = x + ui::PX(18);
    ui::text(tag, tx, y + ui::PY(16), 0.0115f, accent, 0);
    if (c.tex >= 0) {
        drawImage(c.tex, tx + ui::PX(70), y + ui::PY(26), ui::PX(120), ui::PY(44), 1.f);
    } else {
        ui::text(c.name, tx, y + ui::PY(42), 0.018f, 0xFFFFFFFF, 0);
    }
    if (!c.ammo.empty()) ui::text(c.ammo, x + w - ui::PX(14), y + ui::PY(16), 0.0125f, 0xFFFFFFFF, 2);
    // Health
    const float frac = c.health;
    const float bx = tx, by = y + h - ui::PY(20), bw = w - ui::PX(34), bh = ui::PY(8);
    ui::rect(bx, by, bw, bh, 0x40404090);
    ui::rect(bx, by, bw * frac, bh, frac > 0.35f ? 0x4CD964FF : 0xFF5050FF);
}

void drawHuds(double now) {
    if (ui::hidden() || !g_showHud) return;
    drawPanel(game::me(), g_hud1, true, "PLAYER 1", 0xFF4F8BFF, now);
    static std::string tag2;
    tag2 = g_p2Kills ? util::fmt("PLAYER 2  -  %d KILLS", g_p2Kills) : std::string("PLAYER 2");
    drawPanel(g_p2, g_hud2, false, tag2.c_str(), 0x50E080FF, now);
}

void buildModelMenus() {
    ui::get(g_catMenu).rebuild = [](ui::Menu& m) {
        auto& cats = models::categories(models::PEDS);
        for (size_t i = 0; i < cats.size(); ++i) {
            const int ci = int(i);
            m.link(cats[i].name, g_modelMenu, "Pick Player 2's ped from this category.", [ci] { g_cat = ci; });
        }
    };
    ui::get(g_modelMenu).rebuild = [](ui::Menu& m) {
        auto& cats = models::categories(models::PEDS);
        if (g_cat < 0 || g_cat >= int(cats.size())) return;
        m.title = cats[size_t(g_cat)].name;
        auto& all = models::list(models::PEDS);
        std::vector<uint64_t> seen;
        for (int i : cats[size_t(g_cat)].items) {
            const models::Model& md = all[size_t(i)];
            if (md.state < 0 || std::find(seen.begin(), seen.end(), md.key) != seen.end()) continue;
            seen.push_back(md.key);
            const uint64_t key = md.key;
            const std::string pretty = models::prettyName(md.name);
            m.action(pretty, "Player 2 plays as this ped (\"" + md.name + "\").", [key, pretty] {
                g_modelKey = key;
                g_modelName = pretty;
                g_as = int(asOptions().size()) - 1;
                util::notify("Player 2 will be %s", pretty.c_str());
                restart();
                ui::pop();
                ui::pop();
            });
        }
    };
}

}  // namespace

bool sharedCamOn() { return g_cam >= 0; }

// Player 1's pad axes (LT, RT, LX, LY, RX, RY; up positive) through larp's page, whether or not co-op is on.
bool p1Pad(float out[6]) {
    Page* p = page();
    if (!p || p->version < 3) return false;
    const int slot = p1Slot(p);
    for (int i = 0; i < 6; ++i) out[i] = bitsToF(p->slotAxes[slot][i]);
    return true;
}

int buildMenu() {
    const int id = ui::create("Co-op (2 Players)");
    g_catMenu = ui::create("Player 2 Ped");
    g_modelMenu = ui::create("Player 2 Ped");
    buildModelMenus();
    ui::get(id)
        .action("Start Co-op", "Player 2 joins with the second controller.", [] { start(); })
        .action("Stop Co-op", "Player 2's pad goes back to the game. A spawned Player 2 is removed; a story character is handed back to the story.", [] { stop(); })
        .info("Status", "Co-op needs larp started with LARP_TRAINER=1 and a second controller.", [] {
            switch (g_state) {
            case JOINING: {
                int n = 0;
                if (Page* pg = page()) for (int i = 0; i < 4; ++i) n += (pg->connected >> i) & 1;
                return util::fmt("Waiting: P2 press Cross / Circle (%d pads)", n);
            }
            case STARTING: return std::string("Starting...");
            case ON: return util::fmt("On: pad %d is %s", g_slot, g_p2Name.c_str());
            default: return std::string(page() ? "Off" : "Off (no larp page)");
            }
        })
        .list("Player 2 Plays As", &g_as, asOptions(),
              "Story Partner: on a mission with Jason and Lucia together, Player 2 takes over the one you aren't "
              "(outside missions, he or she is brought out). Or pick a story character, or any ped model.",
              [] { restart(); })
        .link("Choose Ped Model", g_catMenu, "Any ped from the Peds lists, by category.")
        .val([] { return g_modelName.empty() ? std::string("(none)") : g_modelName; })
        .list("Player 2 Controller", &g_padChoice, {"Auto (Press Cross)", "Controller 1", "Controller 2", "Controller 3", "Controller 4"},
              "Auto: after Start, Player 2 presses Cross to join (controller 1 is left to Player 1).")
        .list("Player 2 Weapons", &g_weapon, kArmNames, "What Player 2 carries (given right away while co-op is on): one of each kind, as many as the game lets a ped carry. L1 / R1 switch.",
              [] {
                  if (g_state == ON && game::exists(g_p2)) armP2();
              })
        .toggle("Player 2 Invincible", &g_invincible, "Player 2 takes no damage.", [] {
            if (g_state == ON && game::exists(g_p2)) engine::entity::setInvincible(toHandle(g_p2), g_invincible);
        })
        .toggle("Keep Player 2 Close", &g_keepClose, "One screen, as in San Andreas: Player 2 is brought back when too far, and into your vehicle when you drive off.")
        .list("Split Screen", &g_splitMode, {"Off", "Always", "When Apart (Lego)"}, "Experimental: Player 1 on the left, Player 2 on the right, each with a camera of their own (Player 2's right stick turns his). When Apart: one shared view while you're together, split when you're far apart or one of you goes inside. Each side runs at half the frame rate; turn frame generation off. Wrong way round: Swap Halves.", [] {
            if (g_splitMode == 0) { g_splitActive = false; splitFlag(false); }
        }).exp()
        .toggle("Aim Over The Shoulder", &g_aimSplit, "For later, when split screen runs smooth: Player 1 aiming splits the shared view, her half is the game's own aim camera and Player 2 keeps his. Off: she aims at the pink crosshair on the shared view.")
        .list("Split Quality", &g_splitQuality, {"Your Own Settings", "Balanced", "Performance", "Ultra Performance"}, "Picture quality while split, for more frames: DLSS draws smaller (each half only shows half a frame anyway); Performance and Ultra Performance also shorten draw distance, grass, fog and particles. Your settings come back when split ends. Changing DLSS costs one short hitch.")
        .toggle("Sharp Split Picture", &g_splitSharp, "On: no ghosting between the halves (DLSS starts fresh every frame): sharper but a little choppier. Off (the first version): smoother, with some boiling.")
        .list("Keep Together (Split)", &g_splitLeash, {"Off", "About 5 Cars", "About 10 Cars"}, "While split, how far apart you can get: the game struggles to draw two places far apart. Player 2 can't walk further away, and is brought back if Player 1 gets too far.")
        .toggle("Frame Gen Friendly", &g_splitPaired, "Split screen shows a picture only when both sides are new (so the same rate, but every picture is whole). Then turn on NVIDIA Smooth Motion for larp.exe in the NVIDIA app: it fills in frames between them and makes it smooth. Larp's own / DLSS frame generation can't (it follows one camera).")
        .toggle("Split Screen Boost", &g_splitBoost, "More frames while split: fewer cars and people around (each side is drawn in its own place every other frame).")
        .list("Split Layout", &g_splitLayout, {"Side by Side", "Top and Bottom"}, "How the screen is split: left and right halves, or top and bottom.")
        .toggle("Swap Halves", &g_splitSwap, "Split screen showing Player 2 on the left: this puts the halves the right way round.")
        .toggle("Shared Camera", &g_sharedCam, "San Andreas style: one view behind both players that pulls back as you split up. Player 1's right stick still turns it. Off while Player 1 aims or drives.", [] {
            if (!g_sharedCam) camOff();
        }).exp()
        .info("Weapon Wheels", "Each player: hold L1 for your own weapon wheel (right stick picks, let go to take it); tap L1 for the previous weapon, R1 for the next.")
        .info("Player 1 (Shared Camera)", "L1 / R1 switch weapon; hold L2 for your own crosshair (right stick moves it, R2 fires).")
        .toggle("Player 1 Auto-Aim", &g_p1AutoAim, "Without L2: your shots lock onto the nearest person in front. Off by default.")
        .action("Bring Player 2 Here", "Puts Player 2 right beside you.", [] {
            if (g_state == ON && game::exists(g_p2)) game::teleport(g_p2, game::offset(game::me(), 1.5f, -1.0f, 0.f));
        })
        .toggle("Weapon Panels", &g_showHud, "San Andreas style: each player's weapon, ammo and health, Player 1 on the left, Player 2 on the right.")
        .toggle("Player 2 Follows You", &g_follow, "Left alone for 2 seconds, Player 2 follows you (missions too) and gets in when you drive off.")
        .toggle("Kill Rewards", &g_killReward, "$100 into the wallet you share for each person Player 2 takes down.")
        .toggle("Respawn Player 2", &g_respawn, "When Player 2 dies, he or she comes back beside you after 5 seconds.")
        .info("Player 2 Controls", "Left stick move (relative to the camera), Cross held sprint, Square jump, L2 aim (locks onto whoever the right stick points at), R2 shoot, L1 / R1 switch weapon, Triangle get in / out (Player 1's vehicle as a passenger, or drive any car near you: R2 gas, L2 brake, left stick steer), Options leave co-op.");
    return id;
}

void tick(double now) {
    if (g_state == OFF) {
        // A menu copy that was reloaded mid co-op leaves larp splitting the screen and holding the pad: clear it.
        static bool cleared = false;
        if (!cleared) {
            cleared = true;
            if (Page* q = page()) {
                if (q->version >= 4 && q->split) InterlockedExchange(&q->split, 0);
                InterlockedExchange(&q->ovrMask, 0);
                InterlockedExchange(&q->ovrSlot, 0);
            }
        }
        // Player 1's pad is the one working the menu: whichever pad last pressed something while the menu is
        // open (USB or Bluetooth, whatever number the system gave it).
        if (ui::isOpen())
            if (Page* q = page())
                for (int i = 0; i < 4; ++i) {
                    const uint32_t b = uint32_t(q->slotButtons[i]);
                    if (b & ~g_menuPrev[i] & 0xFFF) g_menuSlot = i;
                    g_menuPrev[i] = b;
                }
        return;
    }
    Page* p = page();
    if (!p) { stop(true); return util::notify("Co-op stopped: larp's page went away"); }
    InterlockedIncrement(&p->heartbeat);  // larp only hands us the pad while this moves
    {   // keep Player 2's pad out of the menu: while joining only Player 1's pad, after that every pad but P2's
        LONG mask;
        if (g_state == JOINING) mask = 1 << (g_excludeSlot >= 0 ? g_excludeSlot : 0);
        else mask = 0xF & ~(g_slot ? 1 << (g_slot - 1) : 0);
        InterlockedExchange(&p->menuPads, LONG(0x80000000u | uint32_t(mask)));
    }
    if (g_state == JOINING) return join(p, now);
    if (g_state != ON) return;
    if (!(p->connected & (1 << (g_slot - 1)))) { stop(true); return util::notify("Co-op stopped: Player 2's controller disconnected"); }
    if (!game::exists(g_p2)) { stop(true); return util::notify("Co-op stopped: Player 2's character is gone"); }
    if (engine::entity::isDead(toHandle(g_p2))) {
        if (!g_deadAt) { g_deadAt = now; util::notify("Player 2 is down"); }
        if (now - g_deadAt > 5.0) {
            if (g_respawn && g_p2Ours) {
                Ped old = g_p2;
                g_p2 = Ped{};
                jobs::post("Co-op: clearing Player 2", [old]() mutable { game::deleteEntity(old); });
                g_state = STARTING;
                makeP2();
            } else {
                stop();
            }
        }
        return;
    }
    drive(p, now);
    if (record::active()) {  // recording (L3+R3): one line per tick, for working out what went wrong
        const Ped me = game::me();
        const Vector3 a = game::coords(me), b = game::coords(g_p2);
        const int s1 = p1Slot(p), s2 = g_slot - 1;
        auto ax = [&](int slot, int i) { return slot >= 0 && slot < 4 ? bitsToF(p->slotAxes[slot][i]) : 0.f; };
        record::line(util::fmt(
            "t=%.3f split=%d walkMode=%d camYaw=%.1f p1CamYaw=%.1f p2CamYaw=%.1f p1Aim=%d | P1 slot%d at=%.1f,%.1f,%.1f hd=%.1f L2=%.2f R2=%.2f L=%.2f,%.2f R=%.2f,%.2f "
            "| P2 slot%d at=%.1f,%.1f,%.1f hd=%.1f L2=%.2f R2=%.2f L=%.2f,%.2f R=%.2f,%.2f lock=%d x1=%.2f,%.2f x2=%.2f,%.2f | p2car=%d p2bike=%d p2gun=%08X p2shooting=%d aimTaskAge=%.1f",
            now, g_splitActive ? 1 : 0, g_walkMode, engine::screen::cameraYaw() * 57.2958f, g_p1CamYaw * 57.2958f, g_p2CamYaw * 57.2958f, g_p1AimMode ? 1 : 0,
            s1, a.x, a.y, a.z, game::heading(me) * 57.2958f, ax(s1, 0), ax(s1, 1), ax(s1, 2), ax(s1, 3), ax(s1, 4), ax(s1, 5),
            s2, b.x, b.y, b.z, game::heading(g_p2) * 57.2958f, ax(s2, 0), ax(s2, 1), ax(s2, 2), ax(s2, 3), ax(s2, 4), ax(s2, 5),
            game::exists(g_p2Lock) ? 1 : 0, g_x1.x, g_x1.y, g_x2.x, g_x2.y,
            engine::ped::inAnyVehicle(toHandle(g_p2)) ? 1 : 0, onBike(g_p2) ? 1 : 0, weapons::current(g_p2),
            PED::IS_PED_SHOOTING(g_p2) ? 1 : 0, g_p2AimTaskAt > 0 ? now - g_p2AimTaskAt : -1.0));
    }
    if (g_state == ON && game::exists(g_p2)) {
        if (!g_splitActive) {
            drawPrompt(toHandle(g_p2));
            if (g_r2Held) drawCrosshair(g_x2, 0x50E080FF, "P2");
        } else if (g_r2Held && !ui::hidden()) {
            // Split screen: Player 2 aims at the middle of his own view, so his crosshair sits in the middle of his half.
            Crosshair c = g_x2;
            const bool p2First = g_splitSwap;
            c.x = g_splitLayout == 1 ? 0.5f : (p2First ? 0.25f : 0.75f);
            c.y = g_splitLayout == 1 ? (p2First ? 0.25f : 0.75f) : 0.5f;
            c.on = true;
            drawCrosshair(c, 0x50E080FF, "P2");
        }
        p1Tick(p, now);
        drawHuds(now);
    }
    static double last = now;
    const float dt = float(std::min(0.1, std::max(0.0, now - last)));
    last = now;
    if (g_state == ON) camTick(g_p2, dt);
}

}  // namespace coop
