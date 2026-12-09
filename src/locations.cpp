// Kerosene - Locations: teleport to 1,400+ named places in Leonida (Teleport > Locations).
//
// Data: Kerosene\locations.txt (id | x | y | z | region | district | category | flags | name | area). The shipped
// list comes from the "GTA VI Landmarks Data" (CC BY 4.0, gtadb.org and contributors). Those positions are placed by
// the community on the map and are approximate, so:
//  - z 0 means "find the ground": we go up to 800 m, let the collision stream in, then drop onto the ground (the
//    waypoint teleport's tested approach). Buildings are landed on, interiors need a fixed spot.
//  - Fix Last Location saves where you really are as that place's exact spot (locations_fixes.txt, with height),
//    and every fixed place also calibrates the rest: one fix shifts all positions, two or more far apart fit a
//    shift + scale + rotation (least squares), so a handful of fixes corrects the whole map.
#include "kerosene.h"

#include <map>

namespace locations {
namespace {
struct Loc {
    std::string id, region, sub, cat, flags, name, area, key;  // key: lower-case name + area, for search
    float x = 0, y = 0, z = 0;                                 // as in the file
    bool fixed = false;                                        // exact spot from locations_fixes.txt
    float fx = 0, fy = 0, fz = 0;
};
std::vector<Loc> g_locs;
std::vector<std::string> g_regions, g_cats;
std::map<std::string, std::vector<std::string>> g_subs;
float g_a = 1.f, g_b = 0.f, g_tx = 0.f, g_ty = 0.f;  // map -> game: x' = a x - b y + tx, y' = b x + a y + ty
int g_calPoints = 0;
float g_calError = 0.f;  // mean distance of fixed places from the calibrated prediction
enum Kind { SUB, CAT, INTERIORS, SEARCH, NEAREST, RECENT };
Kind g_kind = SUB;
std::string g_region, g_sub, g_cat, g_search;
std::vector<int> g_recent;
int g_last = -1;
int g_root = -1, g_regionsMenu = -1, g_subMenu = -1, g_catsMenu = -1, g_list = -1;

std::wstring dataPath() { return util::dataDir() + L"locations.txt"; }
std::wstring fixesPath() { return util::dataDir() + L"locations_fixes.txt"; }
bool hasFlag(const Loc& l, const char* f) { return l.flags.find(f) != std::string::npos; }

Vector3 target(const Loc& l) {
    if (l.fixed) return game::vec(l.fx, l.fy, l.fz);
    return game::vec(g_a * l.x - g_b * l.y + g_tx, g_b * l.x + g_a * l.y + g_ty, l.z);
}

// Fit map -> game from the fixed places.
void calibrate() {
    g_a = 1.f; g_b = 0.f; g_tx = g_ty = 0.f; g_calError = 0.f;
    std::vector<const Loc*> pts;
    for (const Loc& l : g_locs) if (l.fixed) pts.push_back(&l);
    g_calPoints = int(pts.size());
    if (pts.empty()) return;
    double px = 0, py = 0, qx = 0, qy = 0;
    for (const Loc* l : pts) { px += l->x; py += l->y; qx += l->fx; qy += l->fy; }
    const double n = double(pts.size());
    px /= n; py /= n; qx /= n; qy /= n;
    double sxx = 0, sa = 0, sb = 0;
    for (const Loc* l : pts) {
        const double dx = l->x - px, dy = l->y - py, ex = l->fx - qx, ey = l->fy - qy;
        sxx += dx * dx + dy * dy;
        sa += dx * ex + dy * ey;
        sb += dx * ey - dy * ex;
    }
    double a = 1, b = 0;
    if (pts.size() >= 2 && sxx > 500.0 * 500.0) {  // spread enough to trust a scale / rotation
        a = sa / sxx;
        b = sb / sxx;
        const double s = std::sqrt(a * a + b * b);
        if (s < 0.8 || s > 1.25) { a = 1; b = 0; util::log("locations: fixes disagree on scale (%.2f): using a shift only", s); }
    }
    g_a = float(a); g_b = float(b);
    g_tx = float(qx - (a * px - b * py));
    g_ty = float(qy - (b * px + a * py));
    for (const Loc* l : pts) {
        const float x = g_a * l->x - g_b * l->y + g_tx, y = g_b * l->x + g_a * l->y + g_ty;
        g_calError += std::sqrt((x - l->fx) * (x - l->fx) + (y - l->fy) * (y - l->fy));
    }
    g_calError /= float(pts.size());
    util::log("locations: calibrated from %d fixes: scale %.4f, rotation %.3f deg, shift %.1f %.1f, mean error %.1f m",
              g_calPoints, std::sqrt(a * a + b * b), std::atan2(b, a) * 57.2958, g_tx, g_ty, g_calError);
}

void saveFixes() {
    std::string out = "# Kerosene: exact spots you saved with Locations > Fix Last Location (id | x | y | z)\n";
    for (const Loc& l : g_locs)
        if (l.fixed) out += util::fmt("%s|%.2f|%.2f|%.2f\n", l.id.c_str(), l.fx, l.fy, l.fz);
    util::writeFile(fixesPath(), out);
}

void addRecent(int i) {
    g_recent.erase(std::remove(g_recent.begin(), g_recent.end(), i), g_recent.end());
    g_recent.insert(g_recent.begin(), i);
    if (g_recent.size() > 15) g_recent.resize(15);
}

void go(int i) {
    if (i < 0 || i >= int(g_locs.size())) return;
    if (freecam::active()) return util::notify("Turn the freecam off first");
    const Loc& l = g_locs[size_t(i)];
    const Vector3 d = target(l);
    const std::string name = l.name;
    const bool exact = l.fixed || l.z > 1.f;
    bookmarks::rememberSpot();
    g_last = i;
    addRecent(i);
    jobs::post("Teleporting", [d, name, exact] {
        Entity e = game::mover();
        if (exact) {  // a checked spot: put it there and hold it while the collision streams in
            for (int t = 0; t < 3000; t += 50) {
                STREAMING::REQUEST_COLLISION_AT_COORD(d);
                game::teleport(e, d);
                if (t >= 200 && ENTITY::HAS_COLLISION_LOADED_AROUND_ENTITY(e)) break;
                WAIT(50);
            }
            return util::notify("Teleported to %s", name.c_str());
        }
        for (int t = 0; t < 5000; t += 50) {
            STREAMING::REQUEST_COLLISION_AT_COORD(game::vec(d.x, d.y, 800.f));
            float z = 0;
            if (game::groundZ(d, &z)) {
                game::teleport(e, game::vec(d.x, d.y, z + 1.0f));
                util::log("locations: %s -> %.1f %.1f, ground %.1f", name.c_str(), d.x, d.y, z);
                return util::notify("Teleported to %s", name.c_str());
            }
            game::teleport(e, game::vec(d.x, d.y, 800.f));  // hold high while the area loads
            WAIT(50);
        }
        game::teleport(e, game::vec(d.x, d.y, 5.f));
        util::notify("%s: no ground found (water?), placed near sea level", name.c_str());
    });
}

std::string describe(const Loc& l) {
    std::string s = l.area.empty() ? l.region : l.area;
    s += "  |  " + l.cat;
    if (l.fixed) s += "  |  Exact spot (checked in game).";
    else s += g_calPoints ? util::fmt("  |  Map position, calibrated from %d checked place%s.", g_calPoints, g_calPoints == 1 ? "" : "s")
                          : std::string("  |  Approximate map position: if you land off, go to the right spot and use Fix Last Location.");
    if (hasFlag(l, "enterable")) s += " Has an interior (you land outside or on the roof until fixed).";
    if (hasFlag(l, "unconfirmed") || hasFlag(l, "may-not-exist")) s += " Not confirmed by the mappers.";
    if (hasFlag(l, "closed")) s += " Closed in game.";
    if (hasFlag(l, "demolished")) s += " Demolished in game.";
    return s;
}

void addRow(ui::Menu& m, int i, const std::string& value) {
    const Loc& l = g_locs[size_t(i)];
    m.action(l.name, describe(l), [i] { go(i); });
    if (!value.empty()) m.val([value] { return value; });
}

void searchPrompt() {
    ui::textInput("Search locations (name, street or area):", g_search, [](const std::string& s) {
        g_search = util::trim(s);
        g_kind = SEARCH;
        ui::refresh();
    });
}

void rebuildList(ui::Menu& m) {
    std::vector<int> idx;
    std::string q = util::lower(g_search);
    switch (g_kind) {
    case SUB:
        m.title = g_sub;
        for (size_t i = 0; i < g_locs.size(); ++i) if (g_locs[i].region == g_region && g_locs[i].sub == g_sub) idx.push_back(int(i));
        break;
    case CAT:
        m.title = g_cat;
        for (size_t i = 0; i < g_locs.size(); ++i) if (g_locs[i].cat == g_cat) idx.push_back(int(i));
        break;
    case INTERIORS:
        m.title = "Interiors";
        for (size_t i = 0; i < g_locs.size(); ++i) if (hasFlag(g_locs[i], "enterable")) idx.push_back(int(i));
        break;
    case SEARCH:
        m.title = "Search Locations";
        m.action("Search...", "Type part of a name, street or area, e.g. \"ocean beach\" or \"gas\".", [] { searchPrompt(); })
            .val([] { return g_search.empty() ? std::string("(type)") : "\"" + g_search + "\""; });
        if (q.empty()) return;
        for (size_t i = 0; i < g_locs.size(); ++i) if (g_locs[i].key.find(q) != std::string::npos) idx.push_back(int(i));
        if (idx.empty()) { m.info("No matches", "Nothing in locations.txt matches that."); return; }
        break;
    case NEAREST: {
        m.title = "Nearest to You";
        const Vector3 me = game::coords(game::mover());
        std::vector<std::pair<float, int>> d;
        d.reserve(g_locs.size());
        for (size_t i = 0; i < g_locs.size(); ++i) {
            const Vector3 t = target(g_locs[i]);
            d.push_back({std::sqrt((t.x - me.x) * (t.x - me.x) + (t.y - me.y) * (t.y - me.y)), int(i)});
        }
        std::partial_sort(d.begin(), d.begin() + std::min<size_t>(40, d.size()), d.end());
        for (size_t k = 0; k < std::min<size_t>(40, d.size()); ++k)
            addRow(m, d[k].second, d[k].first < 1000.f ? util::fmt("%.0f m", d[k].first) : util::fmt("%.1f km", d[k].first / 1000.f));
        return;
    }
    case RECENT:
        m.title = "Recent";
        if (g_recent.empty()) { m.info("Nothing yet", "Places you teleport to this session show up here."); return; }
        for (int i : g_recent) addRow(m, i, g_locs[size_t(i)].sub);
        return;
    }
    std::sort(idx.begin(), idx.end(), [](int a, int b) { return util::lower(g_locs[size_t(a)].name) < util::lower(g_locs[size_t(b)].name); });
    for (int i : idx) addRow(m, i, g_kind == SUB ? std::string() : g_locs[size_t(i)].sub);
}

int countIf(const std::function<bool(const Loc&)>& f) {
    int n = 0;
    for (const Loc& l : g_locs) n += f(l) ? 1 : 0;
    return n;
}
}  // namespace

void load() {
    g_locs.clear(); g_regions.clear(); g_cats.clear(); g_subs.clear();
    for (const std::string& raw : util::readLines(dataPath())) {
        const std::string line = util::trim(raw);
        if (line.empty() || line[0] == '#') continue;
        std::vector<std::string> p = util::split(line, '|');
        if (p.size() < 9) continue;
        Loc l;
        l.id = util::trim(p[0]);
        l.x = strtof(p[1].c_str(), nullptr);
        l.y = strtof(p[2].c_str(), nullptr);
        l.z = strtof(p[3].c_str(), nullptr);
        l.region = util::trim(p[4]);
        l.sub = util::trim(p[5]);
        l.cat = util::trim(p[6]);
        l.flags = util::trim(p[7]);
        l.name = util::trim(p[8]);
        l.area = p.size() > 9 ? util::trim(p[9]) : "";
        if (l.name.empty() || !std::isfinite(l.x) || !std::isfinite(l.y)) continue;
        if (l.region.empty()) l.region = "Other";
        if (l.sub.empty()) l.sub = l.region;
        if (l.cat.empty()) l.cat = "Businesses & Other";
        l.key = util::lower(l.name + " " + l.area + " " + l.sub + " " + l.cat);
        if (std::find(g_regions.begin(), g_regions.end(), l.region) == g_regions.end()) g_regions.push_back(l.region);
        auto& subs = g_subs[l.region];
        if (std::find(subs.begin(), subs.end(), l.sub) == subs.end()) subs.push_back(l.sub);
        if (std::find(g_cats.begin(), g_cats.end(), l.cat) == g_cats.end()) g_cats.push_back(l.cat);
        g_locs.push_back(l);
    }
    for (auto& kv : g_subs) std::sort(kv.second.begin(), kv.second.end());
    std::sort(g_cats.begin(), g_cats.end());
    for (const std::string& raw : util::readLines(fixesPath())) {
        std::vector<std::string> p = util::split(util::trim(raw), '|');
        if (p.size() < 4 || p[0].empty() || p[0][0] == '#') continue;
        for (Loc& l : g_locs)
            if (l.id == util::trim(p[0])) {
                l.fixed = true;
                l.fx = strtof(p[1].c_str(), nullptr);
                l.fy = strtof(p[2].c_str(), nullptr);
                l.fz = strtof(p[3].c_str(), nullptr);
            }
    }
    calibrate();
    g_recent.clear();
    g_last = -1;
    util::log("locations: %zu loaded, %zu regions, %zu categories, %d checked in game", g_locs.size(), g_regions.size(), g_cats.size(), g_calPoints);
}

int menuId() { return g_root; }

int buildMenu() {
    g_root = ui::create("Locations", "locations");
    g_regionsMenu = ui::create("By Region", "locations_region");
    g_subMenu = ui::create("Region", "locations_region");
    g_catsMenu = ui::create("By Category", "locations_category");
    g_list = ui::create("Locations", "locations");
    ui::get(g_list).rebuild = rebuildList;

    ui::get(g_regionsMenu).rebuild = [](ui::Menu& m) {
        for (const std::string& r : g_regions) {
            const std::string reg = r;
            const int n = countIf([&](const Loc& l) { return l.region == reg; });
            m.link(r, g_subMenu, util::fmt("%d places, by district or town.", n), [reg] { g_region = reg; });
            m.val([n] { return std::to_string(n); });
        }
    };
    ui::get(g_subMenu).rebuild = [](ui::Menu& m) {
        m.title = g_region;
        for (const std::string& s : g_subs[g_region]) {
            const std::string sub = s;
            const std::string reg = g_region;
            const int n = countIf([&](const Loc& l) { return l.region == reg && l.sub == sub; });
            m.link(s, g_list, util::fmt("%d places in %s.", n, s.c_str()), [sub] { g_sub = sub; g_kind = SUB; });
            m.val([n] { return std::to_string(n); });
        }
    };
    ui::get(g_catsMenu).rebuild = [](ui::Menu& m) {
        for (const std::string& c : g_cats) {
            const std::string cat = c;
            const int n = countIf([&](const Loc& l) { return l.cat == cat; });
            m.link(c, g_list, util::fmt("%d places, A to Z.", n), [cat] { g_cat = cat; g_kind = CAT; });
            m.val([n] { return std::to_string(n); });
        }
    };
    ui::get(g_root).rebuild = [](ui::Menu& m) {
        m.link("Search All Locations", g_list, "Find any of them by name, street or area.", [] { g_kind = SEARCH; })
            .link("Nearest to You", g_list, "The 40 closest places, with distances.", [] { g_kind = NEAREST; })
            .link("Recent", g_list, "Where you've teleported this session.", [] { g_kind = RECENT; })
            .link("By Region", g_regionsMenu, "Vice City and Vice Beach by district, the towns, the counties, the keys.")
            .link("By Category", g_catsMenu, "Hotels, food, shops, gas stations, transport, landmarks and more.")
            .link("Interiors", g_list, "Buildings with an interior. You land at the building (often the roof) until its spot is fixed.",
                  [] { g_kind = INTERIORS; })
            .val([] { return std::to_string(countIf([](const Loc& l) { return l.flags.find("enterable") != std::string::npos; })); })
            .action("Fix Last Location",
                    "Landed off? Go to the right spot (on foot or in your vehicle), then press this: it becomes that place's exact "
                    "spot, height included, and recalibrates every other place. Saved to locations_fixes.txt.", [] {
                if (g_last < 0) return util::notify("Teleport to a location first");
                Loc& l = g_locs[size_t(g_last)];
                const Vector3 here = game::coords(game::mover());
                const Vector3 was = target(l);
                const float off = std::sqrt((here.x - was.x) * (here.x - was.x) + (here.y - was.y) * (here.y - was.y));
                if (off > 1500.f) return util::notify("You're %.1f km from %s: go there first", off / 1000.f, l.name.c_str());
                l.fixed = true;
                l.fx = here.x; l.fy = here.y; l.fz = here.z;
                saveFixes();
                calibrate();
                util::notify("%s fixed (%.0f m from the map position). %d checked place%s now calibrate the rest.", l.name.c_str(), off,
                             g_calPoints, g_calPoints == 1 ? "" : "s");
            })
            .val([] { return g_last >= 0 ? g_locs[size_t(g_last)].name : std::string(); })
            .action("Clear Fix for Last Location", "Back to its map position.", [] {
                if (g_last < 0 || !g_locs[size_t(g_last)].fixed) return util::notify("The last location has no fix");
                g_locs[size_t(g_last)].fixed = false;
                saveFixes();
                calibrate();
                util::notify("Fix cleared");
            })
            .info("Accuracy", "Places checked in game (exact) and the calibration's mean error on them. Positions come from the "
                  "GTA VI Landmarks Data (CC BY 4.0) by gtadb.org and contributors.", [] {
                return g_calPoints ? util::fmt("%d checked, ~%.0f m", g_calPoints, g_calError) : std::string("map positions");
            })
            .action("Reload Locations", "Re-read locations.txt and locations_fixes.txt.", [] {
                load();
                util::notify("%zu locations loaded", g_locs.size());
            })
            .info("Total", "Every place in locations.txt.", [] { return std::to_string(g_locs.size()); });
    };
    return g_root;
}
}  // namespace locations
