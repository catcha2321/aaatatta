// Kerosene - the game layer. Everything that touches natives in a non-obvious way lives here.
//
// Facts this file relies on (sources in README "Research notes"):
//  * Entities are 16-byte script references (two cells); "all zero" means none.
//  * Model keys are 64-bit. natives.h types model parameters as 32-bit Hash, which drops the high half,
//    so every model native below is called through vh::invoke with the full key.
//  * Headings are radians. Camera rotation units are not documented for VI, so they are learned in game
//    by comparing the gameplay camera's rotation with the direction from the camera to the player.
//  * Every native call is guarded by ViceHook (a fault is caught and returns zeros), so probing a native
//    whose layout is unknown cannot crash the game, but results are always validated before use.
#include "kerosene.h"

namespace game {

namespace id {
constexpr uint64_t GET_ENTITY_MODEL             = 0x6DEF2C9A2589560Cull;
constexpr uint64_t IS_MODEL_A_PED               = 0x292E82253C0F6216ull;
constexpr uint64_t IS_MODEL_A_VEHICLE           = 0xD21824F5CAB09D98ull;
constexpr uint64_t IS_MODEL_VALID               = 0xF848F103C6D37271ull;
constexpr uint64_t IS_THIS_MODEL_A_BOAT         = 0xA48BC4EA86630383ull;
constexpr uint64_t REQUEST_MODEL                = 0x9DB903CF05D701C5ull;
constexpr uint64_t HAS_MODEL_LOADED             = 0x622A2E49ED7C4747ull;
constexpr uint64_t SET_MODEL_AS_NO_LONGER_NEEDED = 0xD742B065B5269106ull;
constexpr uint64_t GET_PED_NEARBY_PEDS          = 0x8173B594DC070A03ull;
constexpr uint64_t GET_PED_NEARBY_VEHICLES      = 0x05DEF27D30079634ull;
constexpr uint64_t GET_SCREEN_COORD_FROM_WORLD  = 0x3374F13934AF2850ull;
}  // namespace id

// ---- natives available? -----------------------------------------------------------------------
bool nativeOk(uint64_t nid) {
    static std::vector<std::pair<uint64_t, bool>> cache;
    for (const auto& c : cache)
        if (c.first == nid) return c.second;
    bool ok = nativeExists(nid) != FALSE;
    cache.emplace_back(nid, ok);
    return ok;
}

static bool bool8(uint64_t cell) { return (cell & 0xFF) != 0; }

// ---- player & entities ----------------------------------------------------------------------------
Ped me() { return PLAYER::PLAYER_PED_ID(); }
int player() { return PLAYER::GET_PLAYER_INDEX(); }
Vehicle vehicle() { return PED::GET_VEHICLE_PED_IS_USING(me(), FALSE); }
Entity mover() {
    Vehicle v = vehicle();
    return v.valid() ? v : me();
}
bool exists(const Entity& e) { return e.valid() && ENTITY::DOES_ENTITY_EXIST(e); }
bool isPed(const Entity& e) { return exists(e) && ENTITY::IS_ENTITY_A_PED(e); }
Vector3 coords(const Entity& e) { return ENTITY::GET_ENTITY_COORDS(e, FALSE); }
float heading(const Entity& e) { return ENTITY::GET_ENTITY_HEADING(e); }
Vector3 vec(float x, float y, float z) { return Vector3{x, y, z, 0.f}; }
Vector3 offset(const Entity& e, float x, float y, float z) {
    return ENTITY::GET_OFFSET_FROM_ENTITY_IN_WORLD_COORDS(e, vec(x, y, z));
}
void teleport(const Entity& e, Vector3 p) { ENTITY::SET_ENTITY_COORDS(e, p, FALSE, FALSE, FALSE, FALSE, -1.0f); }
float dist(Vector3 a, Vector3 b) {
    float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// ---- 64-bit model natives ----------------------------------------------------------------------
uint64_t modelOf(const Entity& e) { return e.valid() ? vh::invoke<uint64_t>(id::GET_ENTITY_MODEL, e) : 0; }
bool modelIsPed(uint64_t k) { return k && bool8(vh::invoke<uint64_t>(id::IS_MODEL_A_PED, k)); }
bool modelIsVehicle(uint64_t k) { return k && bool8(vh::invoke<uint64_t>(id::IS_MODEL_A_VEHICLE, k)); }
bool modelIsBoat(uint64_t k) { return k && bool8(vh::invoke<uint64_t>(id::IS_THIS_MODEL_A_BOAT, k)); }
bool modelValid(uint64_t k) { return k && bool8(vh::invoke<uint64_t>(id::IS_MODEL_VALID, k)); }

bool loadModel(uint64_t k, int timeoutMs) {
    if (!k) return false;
    // No IS_MODEL_VALID gate: request it anyway and let HAS_MODEL_LOADED answer.
    vh::invoke<void>(id::REQUEST_MODEL, k, FALSE);
    for (int waited = 0; waited < timeoutMs; waited += 50) {
        if (bool8(vh::invoke<uint64_t>(id::HAS_MODEL_LOADED, k))) return true;
        WAIT(50);
        vh::invoke<void>(id::REQUEST_MODEL, k, FALSE);
    }
    return bool8(vh::invoke<uint64_t>(id::HAS_MODEL_LOADED, k));
}

void releaseModel(uint64_t k) {
    if (k) vh::invoke<void>(id::SET_MODEL_AS_NO_LONGER_NEEDED, k);
}

// ---- becoming another ped -------------------------------------------------------------------------
// How the model changer works (worked out in game 2026-12-02, see CHANGELOG 0.3.1):
//  * SET_PLAYER_MODEL only queues a request (16-entry ring at game+0x6D31698) that nothing in free roam
//    applies, so the player's own ped can't change model in place.
//  * CHANGE_PLAYER_PED is the unnamed native 0x0AB768C90340657C (int player, entity ped, bool, bool, bool)
//    -> bool. It moves the player's control and the gameplay camera to another ped (checked with Lucia and
//    with created peds: PLAYER_PED_ID and the camera follow).
//  * Peds made by the game's async create come out INVISIBLE (IS_ENTITY_VISIBLE false until a script shows
//    them). That was the "Jason vanishes and nothing spawns" bug: control moved into an invisible ped.
// So a model change = create the ped where you stand, show it, move control into it, put it where you were
// (and back in your seat), and hide your story character. Your story character is never deleted: it's kept
// invisible, frozen and without collision, and follows you around so the story system never parks it away
// and "Restore" is instant. Its reference is saved in state.ini so a hot reload doesn't lose it.
constexpr uint64_t kChangePlayerPed = 0x0AB768C90340657Cull;
static Ped g_original;
static uint32_t g_originalChar = 0;  // its persistent-character hash, to get it back if the game drops it

static void saveOriginal() {
    util::Ini ini;
    ini.load(util::dataDir() + L"state.ini");
    ini.set("original_ped", g_original.valid() ? util::fmt("%016llX:%016llX", (unsigned long long)g_original.a, (unsigned long long)g_original.b) : "");
    ini.set("original_char", g_original.valid() ? util::fmt("%08X", g_originalChar) : "");
    ini.save(util::dataDir() + L"state.ini", "# Kerosene runtime state (used to recover after a hot reload)\n");
}
static void loadOriginal() {
    static bool done = false;
    if (done) return;
    done = true;
    util::Ini ini;
    ini.load(util::dataDir() + L"state.ini");
    std::string v = ini.get("original_ped");
    if (v.size() == 33 && v[16] == ':') {
        Ped p;
        p.a = strtoull(v.substr(0, 16).c_str(), nullptr, 16);
        p.b = strtoull(v.substr(17).c_str(), nullptr, 16);
        if (exists(p) && p != me()) g_original = p;
        g_originalChar = uint32_t(strtoul(ini.get("original_char").c_str(), nullptr, 16));
    }
}
static void hide(const Ped& p, bool h) {
    ENTITY::SET_ENTITY_VISIBLE(p, h ? FALSE : TRUE);
    ENTITY::SET_ENTITY_COLLISION(p, h ? FALSE : TRUE, h ? FALSE : TRUE, FALSE);
    ENTITY::FREEZE_ENTITY_POSITION(p, h ? TRUE : FALSE);
    ENTITY::SET_ENTITY_INVINCIBLE(p, h ? TRUE : FALSE);
}
static void show(const Entity& e) {
    if (e.valid()) ENTITY::SET_ENTITY_VISIBLE(e, TRUE);
}
static bool takeControl(const Ped& p) {
    vh::invoke<uint64_t>(kChangePlayerPed, player(), p, TRUE, FALSE, FALSE);
    for (int i = 0; i < 30; ++i) {
        if (me() == p) return true;
        WAIT(50);
    }
    return me() == p;
}
// The seat a ped sits in (-1 driver, 0.. passengers), or -2 when it isn't in that vehicle.
static int seatOf(const Ped& p, const Vehicle& v) {
    if (!exists(v)) return -2;
    for (int s = -1; s < 16; ++s)
        if (VEHICLE::GET_PED_IN_VEHICLE_SEAT(v, s) == p) return s;
    return -2;
}
// Put `np` exactly where `from` is (or in its seat). Call after control has moved.
// On foot: a freshly spawned story character arrives before the ground under it has collision. Placed at once it
// dropped through into the water under the map (swimming, half in the ground). Hold it in place until the collision
// around it is loaded, drop whatever task it brought (the swim), then put it down where you stood.
static void placeLike(const Ped& np, Vector3 pos, float h, const Vehicle& veh, int seat) {
    if (seat >= -1 && exists(veh)) {
        PED::SET_PED_INTO_VEHICLE(np, veh, seat);
        return;
    }
    ENTITY::FREEZE_ENTITY_POSITION(np, TRUE);
    STREAMING::REQUEST_COLLISION_AT_COORD(pos);
    teleport(np, vec(pos.x, pos.y, pos.z + 0.25f));
    ENTITY::SET_ENTITY_HEADING(np, h);
    for (int i = 0; i < 60 && !ENTITY::HAS_COLLISION_LOADED_AROUND_ENTITY(np); ++i) {
        STREAMING::REQUEST_COLLISION_AT_COORD(pos);
        WAIT(25);
    }
    TASK::CLEAR_PED_TASKS_IMMEDIATELY(np, FALSE, FALSE);
    teleport(np, pos);
    ENTITY::SET_ENTITY_HEADING(np, h);
    ENTITY::FREEZE_ENTITY_POSITION(np, FALSE);
    if (PED::IS_PED_SWIMMING(np)) {  // still in the water: once more, a little higher
        WAIT(100);
        TASK::CLEAR_PED_TASKS_IMMEDIATELY(np, FALSE, FALSE);
        teleport(np, vec(pos.x, pos.y, pos.z + 0.5f));
    }
}
static double g_showUntil = 0;
static bool g_changing = false;  // a change or restore is running on the worker fiber (it waits)
struct Changing { Changing() { g_changing = true; } ~Changing() { g_changing = false; } };  // keep the new ped visible for a moment (the game may re-hide it once)

// Story character of a persistent-character hash (spawning it if the game parked it).
static Ped storyPed(uint32_t hash) {
    if (!hash) return Ped{};
    Entity pc = PERSCHAR::_CREATE_PERSISTENT_CHARACTER(hash);
    if (!pc.valid() || !PERSCHAR::_IS_PERSISTENT_CHARACTER_VALID(pc)) return Ped{};
    Ped ped = PERSCHAR::_GET_PERSCHAR_PED_INDEX(pc);
    if (exists(ped)) return ped;
    PERSCHAR::_FORCE_SPAWN_PERSCHAR(pc);
    for (int i = 0; i < 60; ++i) {
        ped = PERSCHAR::_GET_PERSCHAR_PED_INDEX(pc);
        if (exists(ped)) return ped;
        WAIT(50);
    }
    return Ped{};
}

// The wardrobe equip native updates worn flags and stops there: this build has no component native,
// and a story outfit (the prison jumpsuit, for example) keeps the old mesh. Spawning the persistent
// character again is what makes the game build the ped from the wardrobe.
bool rebuildStoryCharacter(uint32_t hash) {
    if (!hash) return false;
    Changing busy;
    loadOriginal();
    Entity pc = PERSCHAR::_CREATE_PERSISTENT_CHARACTER(hash);
    if (!pc.valid() || !PERSCHAR::_IS_PERSISTENT_CHARACTER_VALID(pc)) return false;
    Ped old = PERSCHAR::_GET_PERSCHAR_PED_INDEX(pc);
    const bool existed = exists(old);
    const bool playing = existed && me() == old;
    const bool hidden = transformed() && existed && old == g_original;
    Ped cur = me();
    const Vector3 pos = coords(playing ? cur : (existed ? old : cur));
    const float h = heading(playing ? cur : (existed ? old : cur));
    const Vehicle veh = playing ? PED::GET_VEHICLE_PED_IS_USING(cur, FALSE) : Vehicle{};
    const int seat = playing ? seatOf(cur, veh) : -2;
    const int hp = playing ? ENTITY::GET_ENTITY_HEALTH(cur) : 0;
    const uint64_t model = playing ? modelOf(cur) : 0;

    Ped temp;
    if (playing) {
        // Hold the model until the stand-in exists. Releasing it first lets the game unload it.
        if (model && !loadModel(model, 8000)) util::log("wardrobe rebuild: model didn't report loaded");
        const bool made = model && createPed(model, vec(pos.x, pos.y, pos.z + 0.5f), h, &temp);
        if (model) releaseModel(model);
        if (!made) return false;
        ENTITY::SET_ENTITY_AS_MISSION_ENTITY(temp, TRUE, TRUE);
        if (!takeControl(temp)) {
            deleteEntity(temp);
            return false;
        }
    }

    vh::invoke<void>(0x093C2D7884DFB077ull, pc);  // _FORCE_DESPAWN_PERSCHAR
    bool cleared = false;
    for (int i = 0; i < 40; ++i) {
        Ped still = PERSCHAR::_GET_PERSCHAR_PED_INDEX(pc);
        if (!exists(still)) { cleared = true; break; }
        WAIT(50);
    }
    if (!cleared) {
        util::log("wardrobe rebuild: despawn didn't drop 0x%08X", hash);
        if (playing && exists(old)) {
            if (!takeControl(old)) {
                placeLike(temp, pos, h, veh, seat);
                show(temp);
            } else {
                deleteEntity(temp);
            }
        }
        return false;
    }
    PERSCHAR::_FORCE_SPAWN_PERSCHAR(pc);
    Ped np;
    for (int i = 0; i < 60; ++i) {
        np = PERSCHAR::_GET_PERSCHAR_PED_INDEX(pc);
        if (exists(np)) break;
        WAIT(50);
    }
    if (!exists(np)) {
        util::log("wardrobe rebuild: story character 0x%08X did not respawn", hash);
        if (playing && temp.valid()) {
            placeLike(temp, pos, h, veh, seat);
            show(temp);
        }
        return false;
    }
    show(np);
    if (playing) {
        if (!takeControl(np)) {
            util::log("wardrobe rebuild: control didn't return to 0x%08X", hash);
            placeLike(temp, pos, h, veh, seat);
            show(temp);
            return false;
        }
        placeLike(np, pos, h, veh, seat);
        if (hp > 0) ENTITY::SET_ENTITY_HEALTH(np, std::max(hp, ENTITY::GET_ENTITY_MAX_HEALTH(np, FALSE)), Entity{}, FALSE, FALSE);
        deleteEntity(temp);
        g_showUntil = util::now() + 2.0;
    } else if (hidden) {
        g_original = np;
        saveOriginal();
        hide(np, true);
    } else if (existed) {
        teleport(np, pos);
        ENTITY::SET_ENTITY_HEADING(np, h);
    }
    for (int i = 0; i < 40; ++i) {  // IS_PED_READY_TO_RENDER: the mesh has finished building
        if (vh::invoke<BOOL>(0x273014C35F437051ull, np)) break;
        WAIT(50);
    }
    return true;
}

bool transformed() {
    loadOriginal();
    return g_original.valid() && me() != g_original;
}

uint32_t originalCharacter() {
    loadOriginal();
    return g_originalChar;
}

Ped basePed() {
    loadOriginal();
    if (g_original.valid() && exists(g_original) && me() != g_original) return g_original;
    return me();
}

bool setPlayerModel(uint64_t k) {
    Changing busy;
    loadOriginal();
    Ped cur = me();
    if (!cur.valid() || !k) return false;
    if (g_original.valid() && exists(g_original) && modelOf(g_original) == k && cur != g_original)
        return restoreOriginal();  // "becoming" your own character is just going back to it
    if (modelOf(cur) == k) return true;
    if (!loadModel(k, 8000)) util::log("model 0x%016llX didn't report loaded; creating anyway", (unsigned long long)k);

    const Vector3 pos = coords(cur);
    const float h = heading(cur);
    const Vehicle veh = PED::GET_VEHICLE_PED_IS_USING(cur, FALSE);
    const int seat = seatOf(cur, veh);
    const int hp = ENTITY::GET_ENTITY_HEALTH(cur);

    Ped np;
    // Made a little above you so it doesn't spawn inside your capsule; placed exactly after the switch.
    bool made = createPed(k, vec(pos.x, pos.y, pos.z + 0.5f), h, &np);
    releaseModel(k);
    if (!made || !exists(np)) {
        util::log("model change: couldn't create 0x%016llX", (unsigned long long)k);
        return false;
    }
    show(np);
    ENTITY::SET_ENTITY_AS_MISSION_ENTITY(np, TRUE, TRUE);

    const bool first = !g_original.valid() || !exists(g_original);
    if (first) {
        g_original = cur;
        g_originalChar = uint32_t(PERSCHAR::VI_GET_PERSCHAR_CHARACTER_HASH(cur));
        if (!g_originalChar) {  // that native wants the persistent record; ask Jason's and Lucia's records instead
            for (uint32_t hsh : {0x072B3FF4u, 0xD058819Fu}) {
                Entity pc = PERSCHAR::_CREATE_PERSISTENT_CHARACTER(hsh);
                if (pc.valid() && PERSCHAR::_GET_PERSCHAR_PED_INDEX(pc) == cur) { g_originalChar = hsh; break; }
            }
        }
        saveOriginal();
    }
    if (!takeControl(np)) {
        util::log("model change: control didn't move to the new ped");
        deleteEntity(np);
        if (first) { g_original = Ped{}; saveOriginal(); }
        return false;
    }
    // Free the spot first: your story character is hidden (collision off), a previous copy is deleted.
    if (cur == g_original) hide(cur, true);
    else deleteEntity(cur);
    placeLike(np, pos, h, veh, seat);
    show(np);
    if (hp > 0) ENTITY::SET_ENTITY_HEALTH(np, std::max(hp, ENTITY::GET_ENTITY_MAX_HEALTH(np, FALSE)), Entity{}, FALSE, FALSE);
    g_showUntil = util::now() + 2.0;
    util::log("model change: now 0x%016llX (%llX:%llX), story character 0x%08X kept hidden", (unsigned long long)k,
              (unsigned long long)np.a, (unsigned long long)np.b, g_originalChar);
    return true;
}

bool restoreOriginal() {
    Changing busy;
    loadOriginal();
    Ped cur = me();
    if (!g_original.valid()) return false;
    if (cur == g_original) { hide(g_original, false); return true; }
    if (!exists(g_original)) {  // the game dropped it: get the story character back from its persistent record
        Ped back = storyPed(g_originalChar);
        if (!exists(back)) {
            util::log("restore: your story character (0x%08X) is gone", g_originalChar);
            return false;
        }
        g_original = back;
    }
    const Vector3 pos = coords(cur);
    const float h = heading(cur);
    const Vehicle veh = PED::GET_VEHICLE_PED_IS_USING(cur, FALSE);
    const int seat = seatOf(cur, veh);
    hide(g_original, false);
    teleport(g_original, pos);
    ENTITY::SET_ENTITY_HEADING(g_original, h);
    if (!takeControl(g_original)) {
        hide(g_original, true);
        return false;
    }
    if (seat >= -1) {
        Ped temp = cur;
        deleteEntity(temp);  // frees the seat
        placeLike(g_original, pos, h, veh, seat);
    } else {
        deleteEntity(cur);
    }
    show(g_original);
    g_original = Ped{};
    g_originalChar = 0;
    saveOriginal();
    return true;
}

// Every frame (UI fiber): keep the new ped visible right after a change, keep your hidden story character
// next to you, and bring it back if the borrowed ped dies (the story's death flow expects a story ped).
void transformTick(double now) {
    static double nextFollow = 0, deadSince = 0;
    loadOriginal();
    if (!g_original.valid() || g_changing) return;
    Ped p = me();
    if (!p.valid()) return;
    if (p == g_original) {  // control came back some other way (a cutscene, the game's own switch)
        hide(g_original, false);
        g_original = Ped{};
        saveOriginal();
        return;
    }
    if (now < g_showUntil && !player::state().invisible && !freecam::ghostOn() && !ENTITY::IS_ENTITY_VISIBLE(p))
        show(p);
    if (now >= nextFollow && exists(g_original)) {
        nextFollow = now + 1.0;
        Vector3 c = coords(p);
        ENTITY::SET_ENTITY_COORDS_NO_OFFSET(g_original, vec(c.x, c.y, c.z - 25.f), TRUE, TRUE, FALSE, -1.0f);
        if (ENTITY::IS_ENTITY_VISIBLE(g_original)) hide(g_original, true);
    }
    if (ENTITY::IS_ENTITY_DEAD(p)) {
        if (deadSince == 0) deadSince = now;
        if (now - deadSince > 2.5 && !jobs::busy()) {
            deadSince = 0;
            jobs::post("Restoring your character", [] {
                if (restoreOriginal()) util::notify("Your ped died: back to your story character");
            });
        }
    } else {
        deadSince = 0;
    }
}

// ---- deletion -------------------------------------------------------------------------------------
bool deleteEntity(Entity& e) {
    if (!exists(e)) { e = Entity{}; return true; }
    if (e == me()) return false;  // never the player
    ENTITY::SET_ENTITY_AS_MISSION_ENTITY(e, TRUE, TRUE);
    Entity ref = e;  // the DELETE_* natives take the address of a reference and clear it
    if (ENTITY::IS_ENTITY_A_PED(ref)) PED::DELETE_PED(reinterpret_cast<Any>(&ref));
    else if (ENTITY::IS_ENTITY_A_VEHICLE(ref)) VEHICLE::DELETE_VEHICLE(reinterpret_cast<Any>(&ref));
    else ENTITY::DELETE_ENTITY(reinterpret_cast<Any>(&ref));
    if (ENTITY::DOES_ENTITY_EXIST(e)) {
        ref = e;  // second try through the generic native
        ENTITY::DELETE_ENTITY(reinterpret_cast<Any>(&ref));
    }
    bool gone = !ENTITY::DOES_ENTITY_EXIST(e);
    if (gone) e = Entity{};
    return gone;
}

// ---- creation ---------------------------------------------------------------------------------------
// What Kerosene made, so World's Clear Area can tell it from the game's own mission entities (Kerosene makes its
// spawns mission entities too, so they don't despawn). Pruned of what no longer exists as it grows.
static std::vector<Entity> g_ours;
static void remember(const Entity& e) {
    if (g_ours.size() >= 256)
        g_ours.erase(std::remove_if(g_ours.begin(), g_ours.end(), [](const Entity& o) { return !exists(o); }), g_ours.end());
    if (g_ours.size() < 512) g_ours.push_back(e);
}
bool spawnedByKerosene(const Entity& e) {
    for (const Entity& o : g_ours)
        if (o == e) return true;
    return false;
}

bool createVehicle(uint64_t key, Vector3 pos, float heading, Vehicle* out) {
    std::string why;
    if (vspawn::vehicle(key, pos, heading, out, &why)) { show(*out); remember(*out); return true; }
    util::log("create vehicle 0x%016llX: %s; trying ViceHook's spawnVehicle", (unsigned long long)key, why.c_str());
    if (!spawnVehicle(key, pos, heading, out) || !out->valid()) return false;
    show(*out);
    remember(*out);
    return true;
}
bool createPed(uint64_t key, Vector3 pos, float heading, Ped* out) {
    std::string why;
    // The game's async create leaves new peds invisible until a script shows them.
    if (vspawn::ped(key, pos, heading, out, &why)) { show(*out); remember(*out); return true; }
    util::log("create ped 0x%016llX: %s; trying ViceHook's spawnPed", (unsigned long long)key, why.c_str());
    if (!spawnPed(key, pos, heading, out) || !out->valid()) return false;
    show(*out);
    remember(*out);
    return true;
}

// ---- ground ---------------------------------------------------------------------------------------
bool groundZ(Vector3 at, float* z) {
    alignas(16) float found[4] = {};
    alignas(16) float normal[4] = {};
    at.z = 1000.f;
    if (!MISC::GET_GROUND_Z_AND_NORMAL_FOR_3D_COORD(at, reinterpret_cast<Any>(found), reinterpret_cast<Any>(normal)))
        return false;
    *z = found[0];
    return std::isfinite(*z);
}

Entity aimedEntity() {
    Entity target;
    if (!PLAYER::GET_ENTITY_PLAYER_IS_FREE_AIMING_AT(player(), reinterpret_cast<Any>(&target))) return Entity{};
    return target;
}

static Ped g_aimedPed;
static double g_aimedAt = 0;
void trackAim(double now) {
    Entity e = aimedEntity();
    if (isPed(e) && e != me() && !ENTITY::IS_ENTITY_DEAD(e) && !bodyguards::isBodyguard(e)) {
        g_aimedPed = e;
        g_aimedAt = now;
    }
}
Ped recentAimedPed(double maxAge) {
    Entity now = aimedEntity();
    if (isPed(now) && !bodyguards::isBodyguard(now)) return now;
    if (!g_aimedPed.valid() || util::now() - g_aimedAt > maxAge || !exists(g_aimedPed) || ENTITY::IS_ENTITY_DEAD(g_aimedPed)) return Ped{};
    return g_aimedPed;
}

// ---- nearby entities ------------------------------------------------------------------------------------
// GET_PED_NEARBY_PEDS / _VEHICLES don't fill the buffer you pass: they write a pointer to the game's own
// managed array into its first cell. Seen in game 2026-12-02: array object = {type, ?, count, ?, element type,
// then 16-byte entity references from qword 5}. Every reference is still checked with DOES_ENTITY_EXIST.
// If the array isn't there (another build), the scan falls back to GET_CLOSEST_* sampled on a ring.
namespace {
bool readablePtr(uint64_t p, size_t n) {
    if (p < 0x10000 || p + n < p) return false;
    MEMORY_BASIC_INFORMATION mi;
    for (uint64_t q = p & ~0xFFFull; q < p + n; q += 0x1000)
        if (!VirtualQuery(reinterpret_cast<void*>(q), &mi, sizeof(mi)) || mi.State != MEM_COMMIT ||
            (mi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(mi.Protect & 0xEE))
            return false;
    return true;
}

template <typename Fill, typename Accept>
bool scanManaged(Fill fill, Accept accept) {
    alignas(16) uint64_t buf[8] = {};
    fill(reinterpret_cast<Any>(buf));
    uint64_t arr = buf[0];
    if (!readablePtr(arr, 0x30)) return false;
    const uint64_t* q = reinterpret_cast<const uint64_t*>(arr);
    uint64_t count = q[2];
    if (count > 512) return false;
    if (count == 0) return true;
    if (!readablePtr(arr + 0x28, size_t(count) * 16)) return false;
    for (uint64_t i = 0; i < count; ++i) {
        Entity e;
        e.a = q[5 + i * 2];
        e.b = q[6 + i * 2];
        if (e.valid()) accept(e);
    }
    return true;
}
}  // namespace

std::vector<Ped> nearbyPeds(float radius, int max) {
    std::vector<Ped> out;
    Ped self = me();
    if (!self.valid()) return out;
    Vector3 c = coords(self);
    auto accept = [&](const Entity& e) {
        if ((int)out.size() >= max || e == self) return false;
        for (const Ped& o : out)
            if (o == e) return false;
        if (!ENTITY::DOES_ENTITY_EXIST(e) || !ENTITY::IS_ENTITY_A_PED(e) || PED::IS_PED_A_PLAYER(e)) return false;
        if (dist(coords(e), c) > radius) return false;
        out.push_back(e);
        return true;
    };
    bool managed = nativeOk(id::GET_PED_NEARBY_PEDS) &&
                   scanManaged([&](Any buf) { PED::GET_PED_NEARBY_PEDS(self, buf, -1); }, accept);
    // Ring sampling only when the game's list can't be read at all. An empty list is an answer, not a failure:
    // the GET_CLOSEST_* natives fault while the world is still loading (GET_CLOSEST_VEHICLE, 2026-12-05).
    if (!managed) {
        // Ring sampling: the closest ped to 9 points around the player.
        const float r = radius * 0.6f;
        for (int i = -1; i < 8 && (int)out.size() < max; ++i) {
            Vector3 p = c;
            if (i >= 0) { p.x += r * std::cos(i * 0.785398f); p.y += r * std::sin(i * 0.785398f); }
            Entity found;
            if (PED::GET_CLOSEST_PED(p, radius * 0.5f, TRUE, TRUE, reinterpret_cast<Any>(&found), FALSE, FALSE, FALSE, FALSE))
                accept(found);
        }
    }
    std::sort(out.begin(), out.end(), [&](const Ped& a, const Ped& b) { return dist(coords(a), c) < dist(coords(b), c); });
    return out;
}

std::vector<Vehicle> nearbyVehicles(float radius, int max) {
    std::vector<Vehicle> out;
    Ped self = me();
    if (!self.valid()) return out;
    Vector3 c = coords(self);
    Vehicle mine = vehicle();
    auto accept = [&](const Entity& e) {
        if ((int)out.size() >= max || e == mine) return false;
        for (const Vehicle& o : out)
            if (o == e) return false;
        if (!ENTITY::DOES_ENTITY_EXIST(e) || !ENTITY::IS_ENTITY_A_VEHICLE(e)) return false;
        if (dist(coords(e), c) > radius) return false;
        out.push_back(e);
        return true;
    };
    bool managed = nativeOk(id::GET_PED_NEARBY_VEHICLES) &&
                   scanManaged([&](Any buf) { PED::GET_PED_NEARBY_VEHICLES(self, buf); }, accept);
    if (!managed) {  // see nearbyPeds: GET_CLOSEST_VEHICLE faulted (0xC0000005) on load, 2026-12-05
        const float r = radius * 0.6f;
        for (int i = -1; i < 8 && (int)out.size() < max; ++i) {
            Vector3 p = c;
            if (i >= 0) { p.x += r * std::cos(i * 0.785398f); p.y += r * std::sin(i * 0.785398f); }
            // 70: the flags ViceMenu passes (tested in game, 2026-11-30).
            accept(VEHICLE::GET_CLOSEST_VEHICLE(p, radius * 0.5f, 0, 70));
        }
    }
    return out;
}

// The game's nearby list of any ped (what its AI knows is around it): the same managed array nearbyPeds reads for
// you. Every ped has one, so starting from yours and reading the lists of the peds found reaches past the
// player's own list (often about 16 entries). No radius here: callers filter by distance.
std::vector<Ped> pedsNear(const Ped& who, int max) {
    std::vector<Ped> out;
    if (!exists(who) || !nativeOk(id::GET_PED_NEARBY_PEDS)) return out;
    Ped self = me();
    scanManaged([&](Any buf) { PED::GET_PED_NEARBY_PEDS(who, buf, -1); }, [&](const Entity& e) {
        if ((int)out.size() >= max || e == self || e == who) return false;
        if (!ENTITY::DOES_ENTITY_EXIST(e) || !ENTITY::IS_ENTITY_A_PED(e) || PED::IS_PED_A_PLAYER(e)) return false;
        out.push_back(e);
        return true;
    });
    return out;
}
std::vector<Vehicle> vehiclesNear(const Ped& who, int max) {
    std::vector<Vehicle> out;
    if (!exists(who) || !nativeOk(id::GET_PED_NEARBY_VEHICLES)) return out;
    Vehicle mine = vehicle();
    scanManaged([&](Any buf) { PED::GET_PED_NEARBY_VEHICLES(who, buf); }, [&](const Entity& e) {
        if ((int)out.size() >= max || e == mine) return false;
        if (!ENTITY::DOES_ENTITY_EXIST(e) || !ENTITY::IS_ENTITY_A_VEHICLE(e)) return false;
        out.push_back(e);
        return true;
    });
    return out;
}
// ---- camera rotation units ---------------------------------------------------------------------------
namespace {
int g_degVotes = 0, g_radVotes = 0;
int g_units = 0;  // 0 unknown (assume radians, as GTA VI), 1 degrees, 2 radians

Vector3 dirFrom(Vector3 rot, bool degrees) {
    const float k = degrees ? 0.01745329252f : 1.0f;
    float px = rot.x * k, yz = rot.z * k;
    return vec(-std::sin(yz) * std::cos(px), std::cos(yz) * std::cos(px), std::sin(px));
}
float dot(Vector3 a, Vector3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
Vector3 norm(Vector3 v) {
    float l = std::sqrt(dot(v, v));
    return l > 1e-5f ? vec(v.x / l, v.y / l, v.z / l) : vec(0, 1, 0);
}
}  // namespace

// Until the gameplay camera shows which, assume radians: that is what GTA VI uses. (Assuming degrees made the
// co-op camera spin and flip upside down for the first minutes, until this was learned.)
bool rotIsDegrees() { return g_units == 1; }

void learnRotationUnits() {
    if (g_units != 0 || !CAM::IS_GAMEPLAY_CAM_RENDERING()) return;
    Ped p = me();
    if (!p.valid()) return;
    Vector3 cam = CAM::GET_GAMEPLAY_CAM_COORD();
    Vector3 rot = CAM::GET_GAMEPLAY_CAM_ROT(2);
    Vector3 tgt = coords(p);
    tgt.z += 0.4f;
    Vector3 d = norm(vec(tgt.x - cam.x, tgt.y - cam.y, tgt.z - cam.z));
    float dd = dot(dirFrom(rot, true), d), dr = dot(dirFrom(rot, false), d);
    if (std::fabs(dd - dr) < 0.4f) return;  // this angle can't tell them apart
    if (dd > 0.8f && dd > dr) ++g_degVotes;
    if (dr > 0.8f && dr > dd) ++g_radVotes;
    if (g_degVotes >= 12 && g_degVotes > g_radVotes * 4) { g_units = 1; util::log("camera rotations are degrees"); }
    if (g_radVotes >= 12 && g_radVotes > g_degVotes * 4) { g_units = 2; util::log("camera rotations are radians"); }
}

Vector3 rotToDir(Vector3 rot) { return dirFrom(rot, rotIsDegrees()); }

// ---- world to screen ---------------------------------------------------------------------------------
bool worldToScreen(Vector3 w, float* sx, float* sy) {
    static bool nativeWorked = false;
    static int nativeFails = 0;
    if (nativeOk(id::GET_SCREEN_COORD_FROM_WORLD) && nativeFails < 600) {
        alignas(16) float x[4] = {}, y[4] = {};
        BOOL on = GRAPHICS::GET_SCREEN_COORD_FROM_WORLD_COORD(w, reinterpret_cast<Any>(x), reinterpret_cast<Any>(y));
        if (on && x[0] >= 0.f && x[0] <= 1.f && y[0] >= 0.f && y[0] <= 1.f) {
            nativeWorked = true;
            *sx = x[0];
            *sy = y[0];
            return true;
        }
        if (nativeWorked) return false;  // the native works: this point is simply off screen
        ++nativeFails;                   // never worked yet: try our own projection
    }
    // Own projection from the rendered camera (vertical FOV in degrees, as in GTA V).
    Vector3 cam = CAM::GET_FINAL_RENDERED_CAM_COORD();
    Vector3 rot = CAM::GET_FINAL_RENDERED_CAM_ROT(2);
    float fov = CAM::GET_FINAL_RENDERED_CAM_FOV();
    if (!(fov > 1.f && fov < 170.f)) fov = 50.f;
    const float k = rotIsDegrees() ? 0.01745329252f : 1.0f;
    float yaw = rot.z * k, pitch = rot.x * k;
    Vector3 fwd = vec(-std::sin(yaw) * std::cos(pitch), std::cos(yaw) * std::cos(pitch), std::sin(pitch));
    Vector3 right = vec(std::cos(yaw), std::sin(yaw), 0.f);
    Vector3 up = vec(right.y * fwd.z - right.z * fwd.y, right.z * fwd.x - right.x * fwd.z, right.x * fwd.y - right.y * fwd.x);
    Vector3 d = vec(w.x - cam.x, w.y - cam.y, w.z - cam.z);
    float zf = dot(d, fwd);
    if (zf < 0.2f) return false;
    float th = std::tan(fov * 0.5f * 0.01745329252f);
    float aspect = ui::winAspect();
    float nx = dot(d, right) / (zf * th * aspect), ny = dot(d, up) / (zf * th);
    *sx = 0.5f + nx * 0.5f;
    *sy = 0.5f - ny * 0.5f;
    return *sx >= 0.f && *sx <= 1.f && *sy >= 0.f && *sy <= 1.f;
}

// ---- weapons -------------------------------------------------------------------------------------
// The game's cheat loadouts through the synchronous collection native (ViceMenu, tested in game
// 2026-11-30; ScriptHook VI runs 47 and 50). A collection replaces what the ped carries.
const char* const kWeaponSetNames[] = {"Basic", "Gunslinger", "Heavy", "Stealth"};
const int kWeaponSetCount = 4;
static const char* const kWeaponSets[] = {"LOADOUT_CHEAT_BASIC_WEAPONS", "LOADOUT_CHEAT_GUNSLINGER_WEAPONS",
                                          "LOADOUT_CHEAT_HEAVY_WEAPONS", "LOADOUT_CHEAT_STEALTH_WEAPONS"};
void giveWeaponSet(const Ped& p, int index) {
    if (!exists(p) || index < 0 || index >= kWeaponSetCount) return;
    WEAPON::_GIVE_WEAPON_COLLECTION_TO_PED(p, util::joaat(kWeaponSets[index]), util::joaat("loadout"));
}

}  // namespace game
