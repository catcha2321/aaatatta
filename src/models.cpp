// Kerosene - vehicle and ped model lists.
//
// Lists come from Kerosene\vehicles.txt and Kerosene\peds.txt ("category|name" or "category|name|0xKEY"),
// with a built-in copy as fallback. Each name becomes the game's 64-bit model key (util::modelKey).
// In game, every model is checked once (IS_MODEL_A_VEHICLE / IS_MODEL_A_PED with the full key, a few per
// frame); the menu hides models the game rejects, so the list on screen only holds models that exist in
// your game build. Checking starts only after a known-good model passes, so a check made while the game
// is still loading can't reject everything.
#include "kerosene.h"

#include "models_default.inc"

namespace models {
namespace {
std::vector<Model> g_list[2];
std::vector<Category> g_cats[2];
size_t g_next[2] = {0, 0};
int g_checked[2] = {0, 0}, g_accepted[2] = {0, 0};
bool g_calibrated[2] = {false, false};
constexpr uint64_t kKnownVehicle = 0x4A107770FE63D53Aull;  // "buffalo", from the game's model table
constexpr uint64_t kKnownPed = 0x6B13B6B43F959856ull;      // "player_story000_00", the protagonist

int categoryIndex(Kind k, const std::string& name) {
    auto& cats = g_cats[k];
    for (size_t i = 0; i < cats.size(); ++i)
        if (cats[i].name == name) return int(i);
    cats.push_back({name, {}});
    return int(cats.size() - 1);
}

void addLine(Kind k, const std::string& raw) {
    std::string l = util::trim(raw);
    if (l.empty() || l[0] == '#') return;
    std::vector<std::string> parts = util::split(l, '|');
    Model m;
    if (parts.size() == 1) {
        m.category = "Other";
        m.name = util::trim(parts[0]);
    } else {
        m.category = util::trim(parts[0]);
        m.name = util::trim(parts[1]);
    }
    if (m.name.empty()) return;
    if (parts.size() >= 3 && parts[2].size() > 2) m.key = strtoull(util::trim(parts[2]).c_str(), nullptr, 16);
    if (!m.key) m.key = util::modelKey(m.name);
    // A model may be listed under several categories (polmav: Helicopters and Emergency).
    for (const Model& o : g_list[k])
        if (o.key == m.key && o.category == m.category) return;
    g_list[k].push_back(m);
    g_cats[k][size_t(categoryIndex(k, m.category))].items.push_back(int(g_list[k].size() - 1));
}

template <size_t N>
void loadKind(Kind k, const wchar_t* file, const char* const (&fallback)[N]) {
    g_list[k].clear();
    g_cats[k].clear();
    std::wstring path = util::dataDir() + file;
    std::vector<std::string> lines = util::readLines(path);
    if (!lines.empty()) {
        for (const std::string& l : lines) addLine(k, l);
        util::log("%s: %zu models in %zu categories", util::toUtf8(path).c_str(), g_list[k].size(), g_cats[k].size());
    }
    if (g_list[k].empty()) {
        for (const char* l : fallback) addLine(k, l);
        util::log("%s missing or empty: using the built-in list (%zu models)", util::toUtf8(path).c_str(), g_list[k].size());
    }
    g_next[k] = 0;
    g_checked[k] = g_accepted[k] = 0;
    g_calibrated[k] = false;
}
}  // namespace

void load() {
    loadKind(VEHICLES, L"vehicles.txt", kDefaultVehicles);
    loadKind(PEDS, L"peds.txt", kDefaultPeds);
}

std::vector<Model>& list(Kind k) { return g_list[k]; }
std::vector<Category>& categories(Kind k) { return g_cats[k]; }
int checked(Kind k) { return g_checked[k]; }
int accepted(Kind k) { return g_accepted[k]; }
bool validationDone() { return g_next[VEHICLES] >= g_list[VEHICLES].size() && g_next[PEDS] >= g_list[PEDS].size(); }

const Model* find(Kind k, uint64_t key) {
    for (const Model& m : g_list[k])
        if (m.key == key) return &m;
    return nullptr;
}

void validateSome(int budget) {
    if (!game::me().valid()) return;  // not in the world yet
    for (int k = 0; k < 2 && budget > 0; ++k) {
        Kind kind = Kind(k);
        if (!g_calibrated[k]) {
            bool ok = kind == VEHICLES ? game::modelIsVehicle(kKnownVehicle) : game::modelIsPed(kKnownPed);
            if (!ok) continue;  // the game can't answer yet; try again next frame
            g_calibrated[k] = true;
            util::log("model check calibrated for %s", kind == VEHICLES ? "vehicles" : "peds");
        }
        auto& lst = g_list[k];
        while (budget > 0 && g_next[k] < lst.size()) {
            Model& m = lst[g_next[k]++];
            --budget;
            if (m.state != 0) continue;
            bool ok = kind == VEHICLES ? game::modelIsVehicle(m.key) : game::modelIsPed(m.key);
            // Duplicates (same model in two categories) share the verdict.
            for (Model& o : lst)
                if (o.key == m.key) o.state = ok ? 1 : -1;
            ++g_checked[k];
            if (ok) ++g_accepted[k];
            if (ok && kind == VEHICLES && m.category != "Boats" && game::modelIsBoat(m.key)) {
                // The game says it's a boat: list it under Boats too.
                Model copy = m;
                copy.category = "Boats";
                lst.push_back(copy);
                g_cats[k][size_t(categoryIndex(kind, "Boats"))].items.push_back(int(lst.size() - 1));
            }
        }
    }
}

std::string prettyName(const std::string& name) {
    std::string out;
    bool cap = true;
    for (char c : name) {
        if (c == '_') { out += ' '; cap = true; continue; }
        out += cap && c >= 'a' && c <= 'z' ? char(c - 32) : c;
        cap = false;
    }
    return out;
}

}  // namespace models
