// Friendzone - extras on top of Kerosene: the game's aim assist (off by default) and San Andreas flying cars.
// Settings live in Kerosene\friendzone.ini.
#include "kerosene.h"

namespace friendzone {
namespace {

std::wstring iniPath() { return util::dataDir() + L"friendzone.ini"; }

// ---- aim assist ------------------------------------------------------------------------------------------
// The game snaps your aim onto targets (console target assist). It's off unless you turn it on here; the
// choice is put back every few seconds since the game can reset it (loading a save, a mission).
// GTA's targeting modes: 0 assisted, 1 assisted full, 2 assisted partial, 3 free aim.
int g_aimAssist = 0;  // 0 Off (free aim), 1 Partial, 2 Full, 3 the game's own setting
const int kModes[] = {3, 2, 1, -1};
double g_aimAt = 0;

void applyAim() {
    const int mode = kModes[std::max(0, std::min(3, g_aimAssist))];
    if (mode >= 0) PLAYER::SET_PLAYER_TARGETING_MODE(mode, FALSE);
}

// ---- flying cars -----------------------------------------------------------------------------------------
// San Andreas "cars fly": at speed, pull back on the left stick (or hold Up arrow) and the car takes off. In
// the air: gas / brake for speed, left stick (or arrows) to pitch and turn, it banks into turns. Touch down
// and it's a car again.
bool g_fly = false;
bool g_flying = false;
float g_pitch = 0, g_yaw = 0, g_roll = 0, g_speed = 0;
Vector3 g_lastPos;
double g_lastAt = 0;
engine::Handle g_car;

void save() {
    util::Ini ini;
    ini.load(iniPath());
    ini.seti("aim_assist", g_aimAssist);
    ini.seti("flying_cars", g_fly ? 1 : 0);
    ini.save(iniPath(), "# Friendzone extras (written by the menu)\n");
}

float rad(float deg) { return deg * 0.01745329252f; }

void flyTick(double now) {
    Ped me = game::me();
    const engine::Handle v = engine::world::playerVehicle();
    const double dtD = now - g_lastAt;
    const float dt = float(std::min(0.1, std::max(0.0, dtD)));
    g_lastAt = now;
    if (!g_fly || !game::exists(me) || !v.valid() || engine::vehicle::pedInSeat(v, -1) != toHandle(me)) {
        g_flying = false;
        g_car = engine::Handle{};
        return;
    }
    const Entity ve = toEntity(v);
    const Vector3 pos = ENTITY::GET_ENTITY_COORDS(ve, TRUE);
    float measured = 0;
    if (v == g_car && dtD > 0.0001 && dtD < 0.5) {
        const float dx = pos.x - g_lastPos.x, dy = pos.y - g_lastPos.y, dz = pos.z - g_lastPos.z;
        measured = std::sqrt(dx * dx + dy * dy + dz * dz) / float(dtD);
    }
    g_lastPos = pos;
    g_car = v;

    // Inputs: Player 1's pad through larp (triggers and left stick), else the keyboard.
    float pad[6] = {};
    const bool havePad = coop::p1Pad(pad);
    float gas = havePad ? pad[1] : 0.f, brake = havePad ? pad[0] : 0.f, turn = havePad ? pad[2] : 0.f, climb = havePad ? -pad[3] : 0.f;
    if (GetAsyncKeyState('W') & 0x8000) gas = 1.f;
    if (GetAsyncKeyState('S') & 0x8000) brake = 1.f;
    if (GetAsyncKeyState('A') & 0x8000) turn = -1.f;
    if (GetAsyncKeyState('D') & 0x8000) turn = 1.f;
    if (GetAsyncKeyState(VK_UP) & 0x8000) climb = 1.f;    // nose up
    if (GetAsyncKeyState(VK_DOWN) & 0x8000) climb = -1.f;  // nose down

    const float k = game::rotIsDegrees() ? 1.f : 57.2957795f;
    if (!g_flying) {
        // Take off: fast, on its wheels, pulling back.
        if (measured > 20.f && climb > 0.5f && VEHICLE::IS_VEHICLE_ON_ALL_WHEELS(ve)) {
            const Vector3 r = ENTITY::GET_ENTITY_ROTATION(ve, 2);
            g_pitch = 8.f;
            g_yaw = r.z * k;
            g_roll = 0;
            g_speed = measured;
            g_flying = true;
            util::toast("Flying!");
        }
        return;
    }
    // Landed: wheels down, slow, close to the ground.
    if (VEHICLE::IS_VEHICLE_ON_ALL_WHEELS(ve) && ENTITY::GET_ENTITY_HEIGHT_ABOVE_GROUND(ve, FALSE) < 1.5f && g_pitch < 10.f) {
        g_flying = false;
        return;
    }
    g_speed += (gas * 14.f - brake * 18.f - 1.5f) * dt;
    g_speed = std::max(0.f, std::min(75.f, g_speed));
    g_pitch += climb * 45.f * dt;
    if (g_speed < 14.f) g_pitch -= (14.f - g_speed) * 3.f * dt;  // too slow: the nose drops (a stall)
    g_pitch = std::max(-60.f, std::min(60.f, g_pitch));
    g_yaw -= turn * 55.f * dt;  // stick right turns right (heading goes down)
    g_roll += (turn * 35.f - g_roll) * std::min(1.f, dt * 4.f);
    const float p = rad(g_pitch), y = rad(g_yaw);
    const Vector3 vel{-std::sin(y) * std::cos(p) * g_speed, std::cos(y) * std::cos(p) * g_speed, std::sin(p) * g_speed - (g_speed < 8.f ? 6.f : 0.f)};
    ENTITY::SET_ENTITY_ROTATION(ve, game::vec(g_pitch / k, g_roll / k, g_yaw / k), 2, TRUE);
    ENTITY::SET_ENTITY_VELOCITY(ve, vel);
}

}  // namespace

void addWeapons(ui::Menu& m) {
    m.list("Aim Assist", &g_aimAssist, {"Off (Free Aim)", "Partial", "Full", "Game's Setting"},
           "The game snapping your aim onto people. Off by default (it also made aiming lag); put back every few seconds.",
           [] { applyAim(); save(); });
}

void addVehicle(ui::Menu& m) {
    m.toggle("Flying Cars", &g_fly,
             "San Andreas cheat: go fast and pull back on the left stick (or hold Up) to take off. In the air: R2 / W speed, L2 / S slow down, left stick or arrows to climb, dive and turn. Land on your wheels to drive again.",
             [] { g_flying = false; save(); util::toast(g_fly ? "Flying cars on" : "Flying cars off"); });
}

bool flying() { return g_fly; }
void setFlying(bool on) { g_fly = on; g_flying = false; save(); }

void load() {
    util::Ini ini;
    if (ini.load(iniPath())) {
        g_aimAssist = std::max(0, std::min(3, ini.geti("aim_assist", 0)));
        g_fly = ini.geti("flying_cars", 0) != 0;
    }
}

void tick(double now) {
    if (now - g_aimAt > 5.0) {
        g_aimAt = now;
        applyAim();
    }
    flyTick(now);
}

}  // namespace friendzone
