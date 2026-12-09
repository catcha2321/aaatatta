// Kerosene - Peds: spawn any ped beside you, or become one. Story characters. Outfits.
//
// The spawner and the model changer share the ped list (peds.txt, every category). Spawning uses the same
// creation path as bodyguards (game::createPed). Clothing for Jason and Lucia is the Wardrobe.
//
// * Model changer: creates a ped with the model where you stand and moves your control into it
//   (CHANGE_PLAYER_PED, confirmed in game 2026-12-02); your story character is hidden and kept (game.cpp).
// * Story characters: the game's persistent characters (_CREATE_PERSISTENT_CHARACTER, _FORCE_SPAWN_PERSCHAR,
//   _GET_PERSCHAR_PED_INDEX). ScriptHook VI confirmed that path in game for player_jason (run 39).
// Clothing, hair and cosmetics for Jason and Lucia are the Wardrobe (wardrobe.cpp). Numbered outfit
// variants of any other ped (a_m_..._00 -> _01) are outfitVariant(), used by the NPC Inspector.
#include "kerosene.h"

namespace peds {
namespace {
int g_catMenu = -1, g_searchMenu = -1, g_charMenu = -1, g_spawnMenu = -1;
int g_cat = 0;
bool g_showRejected = false, g_spawnHere = false, g_despawnPrev = false;
int g_spawnAs = 0;      // 0 a normal ped, 1 a bodyguard (follows you, fights for you)
int g_spawnWeapon = 0;  // for a bodyguard: an index into bodyguards::weaponOptions()
std::vector<Ped> g_spawned;
Ped g_last;
std::string g_lastName;

struct Character { uint32_t hash; const char* name; };
// joaat hashes the shipped scripts pass to the persistent-character natives (ScriptHook VI's
// trainer_data.inc); names recovered by hashing the public GTA VI name list. Unnamed ones keep their hash.
const Character kCharacters[] = {
    {0x072B3FF4u, "Jason"}, {0xD058819Fu, "Lucia"}, {0x89F3B0F2u, "Chester"}, {0xBF1039AFu, "Shanese"},
    {0xE71C90BBu, "Vicki"}, {0x48AF935Au, "Vinny"}, {0x0862229Au, "dj_bd"}, {0x7793429Du, "dj_tipdollaz"},
    {0x262B0CC1u, nullptr}, {0x30758620u, nullptr}, {0x3C9CB639u, nullptr}, {0x02E1BBB1u, nullptr},
    {0x0DAA44C8u, nullptr}, {0x3B767561u, nullptr}, {0x5DB8F15Eu, nullptr}, {0x7E6527FFu, nullptr},
    {0xD22B5422u, nullptr}, {0x032E1164u, nullptr}, {0x187E483Au, nullptr}, {0x275465E6u, nullptr},
    {0x507456D5u, nullptr}, {0x72516FA9u, nullptr},
};
std::string charName(const Character& c) { return c.name ? std::string(c.name) : util::fmt("Character 0x%08X", c.hash); }

bool shown(const models::Model& m) { return m.state >= 0 || g_showRejected; }

void become(uint64_t key, const std::string& label) {
    jobs::post(("Changing model to " + label).c_str(), [key, label] {
        if (!game::modelIsPed(key)) return util::notify("%s is not a ped model in this game build", label.c_str());
        if (game::setPlayerModel(key)) util::notify("You are now %s", label.c_str());
        else util::notify("The game didn't switch to %s (ViceHook.log)", label.c_str());
    });
}

void pruneSpawned() {
    g_spawned.erase(std::remove_if(g_spawned.begin(), g_spawned.end(), [](const Ped& p) { return !game::exists(p); }), g_spawned.end());
}

// A ped of this model, on the ground in front of you, kept as a mission entity so it doesn't stream out.
void spawnBeside(uint64_t key, const std::string& label) {
    const bool dropPrev = g_despawnPrev;
    const int as = g_spawnAs, weapon = g_spawnWeapon;
    jobs::post(("Spawning " + label).c_str(), [key, label, dropPrev, as, weapon] {
        const bool loaded = game::loadModel(key, 6000);
        util::log("ped spawn \"%s\": key 0x%016llX loaded %d ped %d", label.c_str(), (unsigned long long)key, loaded, game::modelIsPed(key));
        if (!game::modelIsPed(key)) {
            game::releaseModel(key);
            return util::notify("%s is not a ped model in this game build", label.c_str());
        }
        Ped me = game::me();
        if (!game::exists(me)) { game::releaseModel(key); return; }
        Vector3 pos = game::offset(me, 0.f, 3.0f, 0.f);
        float z = 0;
        if (game::groundZ(pos, &z) && std::fabs(z - pos.z) < 4.f) pos.z = z;
        const float heading = game::heading(me) + 3.14159265f;  // facing you
        Ped old = g_last;
        Ped p;
        bool ok = game::createPed(key, pos, heading, &p);
        if (!ok) {
            util::log("ped spawn \"%s\": first attempt failed, retrying once", label.c_str());
            WAIT(250);
            game::loadModel(key, 2000);
            ok = game::createPed(key, pos, heading, &p);
        }
        game::releaseModel(key);
        if (!ok || !game::exists(p)) return util::notify("Couldn't spawn %s (ViceHook.log)", label.c_str());
        ENTITY::SET_ENTITY_AS_MISSION_ENTITY(p, TRUE, TRUE);
        ENTITY::SET_ENTITY_HEADING(p, heading);
        if (dropPrev && game::exists(old) && old != p && old != game::me() && !bodyguards::isBodyguard(old)) {
            game::deleteEntity(old);
            g_spawned.erase(std::remove(g_spawned.begin(), g_spawned.end(), old), g_spawned.end());
        }
        pruneSpawned();
        g_spawned.push_back(p);
        g_last = p;
        g_lastName = label;
        if (as == 1) {
            const std::string why = bodyguards::hire(toHandle(p), weapon, label);
            if (why.empty()) return util::notify("%s is your bodyguard now", label.c_str());
            return util::notify("Spawned %s, not a bodyguard: %s", label.c_str(), why.c_str());
        }
        util::notify("Spawned %s", label.c_str());
    });
}

// Spawned as a bodyguard too: it leaves the squad first (it used to be skipped, so Delete All left those standing).
void deleteSpawned(Ped p) {
    if (!game::exists(p) || p == game::me()) return;
    if (bodyguards::isBodyguard(p)) bodyguards::forget(toHandle(p));
    if (!game::deleteEntity(p)) util::log("ped spawner: couldn't delete a spawned ped");
}

// Story character: spawn (or find) the persistent character, return its ped.
Ped characterPed(const Character& c) {
    Entity pc = PERSCHAR::_CREATE_PERSISTENT_CHARACTER(c.hash);
    if (!pc.valid() || !PERSCHAR::_IS_PERSISTENT_CHARACTER_VALID(pc)) return Ped{};
    Ped ped = PERSCHAR::_GET_PERSCHAR_PED_INDEX(pc);
    if (game::exists(ped)) return ped;
    PERSCHAR::_FORCE_SPAWN_PERSCHAR(pc);
    for (int i = 0; i < 60; ++i) {  // up to ~3 s
        ped = PERSCHAR::_GET_PERSCHAR_PED_INDEX(pc);
        if (game::exists(ped)) return ped;
        WAIT(50);
    }
    return Ped{};
}

void addModelItems(ui::Menu& menu, const std::vector<int>& idx, const std::string& filter) {
    auto& all = models::list(models::PEDS);
    std::string f = util::lower(filter);
    std::vector<uint64_t> seen;
    for (int i : idx) {
        const models::Model& m = all[size_t(i)];
        if (!shown(m)) continue;
        if (!f.empty() && util::lower(m.name).find(f) == std::string::npos) continue;
        if (std::find(seen.begin(), seen.end(), m.key) != seen.end()) continue;
        seen.push_back(m.key);
        uint64_t key = m.key;
        std::string pretty = models::prettyName(m.name);
        const char* st = m.state > 0 ? "accepted by the game" : m.state < 0 ? "REJECTED by this game build" : "not checked yet";
        const bool spawn = g_spawnHere;
        menu.action(pretty, util::fmt("%s this ped. Model \"%s\", key 0x%016llX, %s.", spawn ? "Spawn" : "Become", m.name.c_str(), (unsigned long long)key, st),
                    [key, pretty, spawn] { if (spawn) spawnBeside(key, pretty); else become(key, pretty); });
        if (m.state < 0) menu.na();
    }
}

void search(int menuId) {
    ui::textInput("Search peds (part of a model name):", ui::get(menuId).filter, [menuId](const std::string& s) {
        ui::get(menuId).filter = s;
        ui::refresh();
    });
}

}  // namespace

std::string nameOf(uint64_t key) {
    const models::Model* m = models::find(models::PEDS, key);
    return m ? m->name : util::fmt("0x%016llX", (unsigned long long)key);
}

// Outfits of the same ped: first the numbered siblings (x_00, x_01...), else the same character family
// (the first five name parts: a_m_m_aa_bigshot_* holds every "bigshot" outfit). Only accepted models.
bool outfitVariant(uint64_t key, int dir, uint64_t* out, std::string* outName) {
    const models::Model* cur = models::find(models::PEDS, key);
    if (!cur) return false;
    const std::string& n = cur->name;
    auto collect = [&](auto match) {
        std::vector<const models::Model*> v;
        for (const models::Model& m : models::list(models::PEDS))
            if (m.state >= 0 && match(m.name) && std::find_if(v.begin(), v.end(), [&](const models::Model* o) { return o->key == m.key; }) == v.end())
                v.push_back(&m);
        std::sort(v.begin(), v.end(), [](const models::Model* x, const models::Model* y) { return x->name < y->name; });
        return v;
    };
    size_t d = n.size();
    while (d > 0 && n[d - 1] >= '0' && n[d - 1] <= '9') --d;
    std::vector<const models::Model*> fam;
    if (d < n.size() && d > 0) {
        const std::string base = n.substr(0, d);
        fam = collect([&](const std::string& m) {
            if (m.size() <= base.size() || m.compare(0, base.size(), base) != 0) return false;
            for (size_t i = base.size(); i < m.size(); ++i) if (m[i] < '0' || m[i] > '9') return false;
            return true;
        });
    }
    if (fam.size() < 2) {
        size_t cut = 0;
        int parts = 0;
        for (size_t i = 0; i < n.size() && parts < 5; ++i) if (n[i] == '_') { ++parts; cut = i + 1; }
        if (parts == 5) {
            const std::string prefix = n.substr(0, cut);
            fam = collect([&](const std::string& m) { return m.compare(0, prefix.size(), prefix) == 0; });
        }
    }
    if (fam.size() < 2) return false;
    size_t i = 0;
    while (i < fam.size() && fam[i]->key != key) ++i;
    if (i == fam.size()) i = 0;
    const models::Model* pick = fam[(i + fam.size() + size_t(dir > 0 ? 1 : fam.size() - 1)) % fam.size()];
    *out = pick->key;
    if (outName) *outName = pick->name;
    return true;
}

int buildMenu() {
    int id = ui::create("Peds", "ped_clothing");
    int changer = ui::create("Model Changer", "model_changer");
    g_spawnMenu = ui::create("Ped Spawner", "ped_spawner");
    g_catMenu = ui::create("Category", "ped_category");
    g_searchMenu = ui::create("Search Peds", "ped_search");
    g_charMenu = ui::create("Story Characters", "story_characters");

    ui::get(id)
        .link("Ped Spawner", g_spawnMenu, "Spawn any ped in front of you: every category in the list, from story characters to animals.")
        .link("Model Changer", changer, "Become any ped the game accepts: story characters, police, gangs, animals and more.")
        .link("Story Characters", g_charMenu, "Jason, Lucia and the other persistent story characters.")
        .action("Restore Original Character", "Back to your own story character, where you're standing now.", [] {
            jobs::post("Restoring your character", [] {
                if (!game::transformed()) return util::notify("You're already your own character");
                util::notify(game::restoreOriginal() ? "You're yourself again" : "Couldn't switch back (ViceHook.log)");
            });
        })
        .info("Current Model", "The model you're playing as.", [] { return nameOf(game::modelOf(game::me())); });

    auto fillCategories = [](ui::Menu& m, bool spawn) {
        m.link("Search All Peds", g_searchMenu, spawn ? "Find a ped by name and spawn it." : "Find a ped model by name.", [spawn] {
             g_spawnHere = spawn;
         });
        auto& cats = models::categories(models::PEDS);
        auto& all = models::list(models::PEDS);
        for (size_t c = 0; c < cats.size(); ++c) {
            int n = 0;
            for (int i : cats[c].items) n += shown(all[size_t(i)]) ? 1 : 0;
            if (n == 0) continue;
            int ci = int(c);
            m.link(cats[c].name, g_catMenu, util::fmt(spawn ? "%d peds. Select one to spawn it in front of you." : "%d models.", n), [ci, spawn] {
                 g_cat = ci;
                 g_spawnHere = spawn;
                 ui::get(g_catMenu).filter.clear();
             })
                .val([n] { return util::fmt("%d", n); });
        }
        m.toggle("Show Rejected Models", &g_showRejected, "Also list names the game rejected (they can't be used).", [] { ui::refresh(); })
            .info("Models Checked", "Every name is checked against the running game in the background; rejected ones are hidden.",
                  [] { return util::fmt("%d accepted / %d checked / %zu listed", models::accepted(models::PEDS), models::checked(models::PEDS),
                                        models::list(models::PEDS).size()); });
    };

    ui::get(g_spawnMenu).rebuild = [fillCategories](ui::Menu& m) {
        m.list("Spawn As", &g_spawnAs, {"Normal Ped", "Bodyguard"},
               "Bodyguard: the ped follows you, rides with you, and fights anyone who attacks you (Bodyguards menu for orders).")
            .list("Bodyguard Weapons", &g_spawnWeapon, bodyguards::weaponOptions(),
                  "What a ped spawned as a bodyguard carries.");
        m.toggle("Despawn Previous", &g_despawnPrev, "Delete the last ped this spawner made when you spawn the next one.")
            .action("Delete Last Spawned", "Remove the last ped this spawner made.", [] {
                pruneSpawned();
                if (!game::exists(g_last)) return util::notify("Nothing to delete");
                const std::string name = g_lastName;
                deleteSpawned(g_last);
                pruneSpawned();
                util::notify("Deleted %s", name.c_str());
            })
            .val([] {
                pruneSpawned();
                return game::exists(g_last) ? g_lastName : std::string();
            })
            .action("Delete All Spawned", "Remove every ped this spawner made that is still in the world.", [] {
                pruneSpawned();
                const int n = int(g_spawned.size());
                for (Ped p : g_spawned) deleteSpawned(p);
                g_spawned.clear();
                g_last = Ped{};
                util::notify(n ? "Deleted %d spawned peds" : "No spawned peds to delete", n);
            })
            .val([] {
                pruneSpawned();
                return g_spawned.empty() ? std::string() : util::fmt("%d", int(g_spawned.size()));
            })
            .action("Spawn by Model Name...",
                    "Type an internal model name (e.g. a_c_shark), or a 64-bit key (0x...).", [] {
                        ui::textInput("Model name or 0x key:", "", [](const std::string& typed) {
                            std::string s = util::trim(typed);
                            if (s.empty()) return;
                            bool hex = s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
                            spawnBeside(hex ? strtoull(s.c_str() + 2, nullptr, 16) : util::modelKey(s), s);
                        });
                    });
        fillCategories(m, true);
    };

    ui::get(changer).rebuild = [fillCategories](ui::Menu& m) {
        fillCategories(m, false);
    };
    ui::get(g_catMenu).rebuild = [](ui::Menu& m) {
        auto& cats = models::categories(models::PEDS);
        if (g_cat < 0 || g_cat >= int(cats.size())) return;
        m.title = cats[size_t(g_cat)].name;
        m.action("Search in " + m.title, "Filter this category by name.", [] { search(ui::currentMenu()); });
        if (!m.filter.empty()) m.action("Clear Search", "Show the whole category.", [] { ui::get(ui::currentMenu()).filter.clear(); ui::refresh(); });
        addModelItems(m, cats[size_t(g_cat)].items, m.filter);
    };
    ui::get(g_searchMenu).rebuild = [](ui::Menu& m) {
        m.action("Search...", "Type part of a model name, e.g. \"police\" or \"shark\".", [] { search(g_searchMenu); })
            .val([] { return ui::get(g_searchMenu).filter.empty() ? std::string("(type)") : "\"" + ui::get(g_searchMenu).filter + "\""; });
        if (ui::get(g_searchMenu).filter.empty()) return;
        std::vector<int> all(models::list(models::PEDS).size());
        for (size_t i = 0; i < all.size(); ++i) all[i] = int(i);
        addModelItems(m, all, m.filter);
    };

    ui::Menu& ch = ui::get(g_charMenu);
    for (const Character& c : kCharacters) {
        const Character cc = c;
        const std::string nm = charName(c);
        ch.action("Spawn " + nm, "Spawn this story character next to you (only while the game has the character loaded).", [cc, nm] {
              jobs::post(("Spawning " + nm).c_str(), [cc, nm] {
                  Ped p = characterPed(cc);
                  if (!game::exists(p)) return util::notify("%s isn't available at this point of the story", nm.c_str());
                  game::teleport(p, game::offset(game::me(), 0.f, 2.5f, 0.f));
                  util::notify("%s is here", nm.c_str());
              });
          }).exp();
        ch.action("Become " + nm, "Switch your model to this character's model.", [cc, nm] {
              jobs::post(("Becoming " + nm).c_str(), [cc, nm] {
                  Ped p = characterPed(cc);
                  uint64_t key = game::exists(p) ? game::modelOf(p) : 0;
                  if (!key) return util::notify("%s isn't available at this point of the story", nm.c_str());
                  if (game::setPlayerModel(key)) util::notify("You are now %s", nm.c_str());
                  else util::notify("The game didn't switch to %s", nm.c_str());
              });
          }).exp();
    }

    return id;
}

void tick() {}

void spawnNamed(const std::string& nameOrKey) {
    std::string s = util::trim(nameOrKey);
    if (s.empty()) return;
    const bool hex = s.size() > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X');
    spawnBeside(hex ? strtoull(s.c_str() + 2, nullptr, 16) : util::modelKey(s), s);
}

// Co-op: the story characters by name, and their ped (worker fiber when spawn is true).
std::vector<std::pair<uint32_t, std::string>> storyCharacters() {
    std::vector<std::pair<uint32_t, std::string>> out;
    for (const Character& c : kCharacters)
        if (c.name) out.emplace_back(c.hash, c.name);
    return out;
}
Ped storyCharacterPed(uint32_t hash, bool spawn) {
    Entity pc = PERSCHAR::_CREATE_PERSISTENT_CHARACTER(hash);
    if (!pc.valid() || !PERSCHAR::_IS_PERSISTENT_CHARACTER_VALID(pc)) return Ped{};
    Ped ped = PERSCHAR::_GET_PERSCHAR_PED_INDEX(pc);
    if (game::exists(ped) || !spawn) return ped;
    for (const Character& c : kCharacters)
        if (c.hash == hash) return characterPed(c);
    return Ped{};
}

}  // namespace peds
