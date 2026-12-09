// Friendzone - San Andreas cheats: a menu of them, and the real codes typed on the keyboard while playing
// (HESOYAM, AEZAKMI...). Each says "Cheat activated" like the original.
#include "kerosene.h"

#include <cctype>

namespace cheats {
namespace {

bool g_infAmmo = false, g_slowMo = false, g_lowGravity = false, g_typing = true;
std::string g_typed;
bool g_keyWas[26] = {};

void activated(const char* what) { util::notify("Cheat activated: %s", what); }

// One of each kind of weapon, through the game's inventory (worker fiber).
void giveKit(const std::vector<std::string>& kinds, const char* name) {
    jobs::post("Cheats: weapons", [kinds] {
        Ped me = game::me();
        for (uint32_t w : weapons::starterKit(kinds))
            if (game::exists(me)) weapons::giveTo(me, w, false);
    });
    activated(name);
}

struct Cheat {
    const char* code;   // typed on the keyboard
    const char* name;   // in the menu
    const char* what;   // its description
    void (*run)();
};

void healthArmourMoney() {
    Ped me = game::me();
    if (game::exists(me)) {
        const engine::Handle h = toHandle(me);
        engine::entity::setHealth(h, engine::entity::maxHealth(h));
        if (Vehicle v = game::vehicle(); game::exists(v)) {
            VEHICLE::SET_VEHICLE_FIXED(v);
            VEHICLE::SET_VEHICLE_ENGINE_HEALTH(v, 1000.f);
        }
    }
    wallet::add(250000, nullptr, nullptr, wallet::Bucket::Bank);
    activated("health, repair and $250,000");
}

const Cheat kCheats[] = {
    {"HESOYAM", "Health, Repair & $250k", "Full health, your vehicle fixed, and $250,000 in the bank.", healthArmourMoney},
    {"LXGIWYL", "Weapon Set 1 (Thug)", "A melee weapon, a pistol, a shotgun, an SMG and throwables.",
     [] { giveKit({"Melee", "Pistols", "Shotguns", "SMGs", "Throwables"}, "weapon set 1"); }},
    {"PROFESSIONALSKIT", "Weapon Set 2 (Professional)", "Revolver, assault rifle, sniper rifle and throwables.",
     [] { giveKit({"Revolvers", "Assault Rifles", "Sniper Rifles", "Throwables"}, "weapon set 2"); }},
    {"UZUMYMW", "Weapon Set 3 (Nutter)", "The heavy stuff: machine gun, launcher, rifle.",
     [] { giveKit({"Machine Guns", "Heavy & Launchers", "Assault Rifles", "Throwables"}, "weapon set 3"); }},
    {"TURNDOWNTHEHEAT", "Lose Wanted Level", "Clears your stars.",
     [] { PLAYER::CLEAR_PLAYER_WANTED_LEVEL(game::me()); activated("wanted level cleared"); }},
    {"AEZAKMI", "Never Wanted", "The cops never come (toggles).",
     [] { auto& s = player::state(); const auto before = s; s.neverWanted = !s.neverWanted; player::applyOffs(before); activated(s.neverWanted ? "never wanted on" : "never wanted off"); }},
    {"BAGUVIX", "Infinite Health", "You can't die (toggles).",
     [] { auto& s = player::state(); const auto before = s; s.god = !s.god; player::applyOffs(before); activated(s.god ? "infinite health on" : "infinite health off"); }},
    {"FULLCLIP", "Infinite Ammo", "Never reload (toggles).",
     [] { g_infAmmo = !g_infAmmo; if (!g_infAmmo) WEAPON::SET_PED_INFINITE_AMMO_CLIP(game::me(), FALSE); activated(g_infAmmo ? "infinite ammo on" : "infinite ammo off"); }},
    {"RIPAZHA", "Flying Cars", "Cars fly: go fast and pull back (toggles).",
     [] { const bool on = !friendzone::flying(); friendzone::setFlying(on); activated(on ? "flying cars on" : "flying cars off"); }},
    {"SLOWITDOWN", "Slow Motion", "Everything at half speed (toggles).",
     [] { g_slowMo = !g_slowMo; MISC::SET_TIME_SCALE(g_slowMo ? 0.5f : 1.f); activated(g_slowMo ? "slow motion on" : "slow motion off"); }},
    {"BUBBLECARS", "Low Gravity", "Cars and people float (toggles).",
     [] { g_lowGravity = !g_lowGravity; MISC::SET_GRAVITY_LEVEL(g_lowGravity ? 2 : 0); activated(g_lowGravity ? "low gravity on" : "low gravity off"); }},
    {"AIWPRTON", "Spawn Tank", "A Rhino tank, and you're in it.", [] { vehicles::spawnByName("rhino"); activated("tank"); }},
    {"OHDUDE", "Spawn Helicopter", "A Buzzard attack chopper.", [] { vehicles::spawnByName("buzzard"); activated("helicopter"); }},
    {"JUMPJET", "Spawn Jet", "A Lazer fighter jet (find a runway or a long road).", [] { vehicles::spawnByName("lazer"); activated("jet"); }},
};

}  // namespace

int buildMenu() {
    const int id = ui::create("San Andreas Cheats");
    ui::Menu& m = ui::get(id);
    m.toggle("Type Cheat Codes", &g_typing, "Type the real San Andreas codes on the keyboard while playing (HESOYAM, AEZAKMI...). Each one is listed below with its code.");
    for (const Cheat& c : kCheats) {
        void (*run)() = c.run;
        m.action(c.name, util::fmt("%s  Code: %s", c.what, c.code), [run] { run(); });
    }
    return id;
}

void tick(double) {
    if (g_infAmmo) WEAPON::SET_PED_INFINITE_AMMO_CLIP(game::me(), TRUE);
    if (!g_typing || ui::isOpen()) {
        for (bool& k : g_keyWas) k = false;
        return;
    }
    for (int i = 0; i < 26; ++i) {
        const bool down = (GetAsyncKeyState('A' + i) & 0x8000) != 0;
        if (down && !g_keyWas[i]) {
            g_typed.push_back(char('A' + i));
            if (g_typed.size() > 24) g_typed.erase(0, g_typed.size() - 24);
            for (const Cheat& c : kCheats) {
                const size_t n = strlen(c.code);
                if (g_typed.size() >= n && g_typed.compare(g_typed.size() - n, n, c.code) == 0) {
                    g_typed.clear();
                    c.run();
                    break;
                }
            }
        }
        g_keyWas[i] = down;
    }
}

}  // namespace cheats
