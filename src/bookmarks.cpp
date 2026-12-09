// Kerosene - coordinate bookmarks: named X, Y, Z spots saved to Kerosene\bookmarks.txt.
#include "kerosene.h"

namespace bookmarks {
namespace {
struct Mark { std::string name; Vector3 pos; float heading; };
std::vector<Mark> g_marks;
int g_listMenu = -1, g_markMenu = -1, g_sel = -1;
double g_deleteArmed = 0;

// Undo Last Teleport: the spots you left, newest last.
struct Spot { Vector3 pos; float heading; };
std::vector<Spot> g_undo;
constexpr size_t kUndoDepth = 10;

std::wstring path() { return util::dataDir() + L"bookmarks.txt"; }

void save() {
    std::string out = "# Kerosene bookmarks: name|x|y|z|heading (radians). Edit freely while the game is closed.\n";
    for (const Mark& m : g_marks)
        out += util::fmt("%s|%.3f|%.3f|%.3f|%.4f\n", m.name.c_str(), m.pos.x, m.pos.y, m.pos.z, m.heading);
    if (!util::writeFile(path(), out)) util::notify("Couldn't save bookmarks.txt");
}

std::string clean(std::string s) {
    for (char& c : s) if (c == '|' || c == '\r' || c == '\n') c = ' ';
    s = util::trim(s);
    return s.empty() ? util::fmt("Spot %zu", g_marks.size() + 1) : s;
}

void teleportTo(Vector3 p, float heading, bool haveHeading) {
    Vector3 cam;
    if (freecam::position(&cam) && freecam::active()) {
        util::notify("Freecam is on: use Move Player to Camera, or turn it off first");
        return;
    }
    Entity e = game::mover();
    rememberSpot();
    STREAMING::REQUEST_COLLISION_AT_COORD(p);
    game::teleport(e, p);
    if (haveHeading) ENTITY::SET_ENTITY_HEADING(e, heading);
}

// Back to the last spot you teleported from. It's a place you were standing, so it's put back exactly,
// held there until the ground around it has streamed in (no fall through unloaded collision).
void undoTeleport() {
    if (g_undo.empty()) return util::notify("No teleport to undo");
    if (freecam::active()) return util::notify("Turn the freecam off first");
    const Spot s = g_undo.back();
    g_undo.pop_back();
    jobs::post("Going back", [s] {
        Entity e = game::mover();
        for (int t = 0; t < 3000; t += 50) {
            STREAMING::REQUEST_COLLISION_AT_COORD(s.pos);
            game::teleport(e, s.pos);
            ENTITY::SET_ENTITY_HEADING(e, s.heading);
            if (t >= 200 && ENTITY::HAS_COLLISION_LOADED_AROUND_ENTITY(e)) break;
            WAIT(50);
        }
        util::notify(g_undo.empty() ? "Back where you were" : "Back where you were (%zu more to undo)", g_undo.size());
    });
}

// Waypoint: go high, wait for the ground to stream in, then drop onto it (ViceMenu's tested approach).
void waypoint() {
    if (!HUD::IS_WAYPOINT_ACTIVE()) return util::notify("No waypoint set");
    if (freecam::active()) return util::notify("Turn the freecam off first");
    rememberSpot();
    jobs::post("Teleporting to waypoint", [] {
        Vector3 d = MAP::_GET_WAYPOINT_COORDS();
        Entity e = game::mover();
        for (int t = 0; t < 4000; t += 50) {
            STREAMING::REQUEST_COLLISION_AT_COORD(game::vec(d.x, d.y, 800.f));
            float z = 0;
            if (game::groundZ(d, &z)) {
                game::teleport(e, game::vec(d.x, d.y, z + 1.0f));
                return util::notify("Teleported to the waypoint");
            }
            game::teleport(e, game::vec(d.x, d.y, 800.f));
            WAIT(50);
        }
        if (d.z > 1.f) game::teleport(e, game::vec(d.x, d.y, d.z + 1.0f));
        util::notify("The ground didn't load: placed at the waypoint height");
    });
}

bool parseXYZ(const std::string& s, Vector3* out) {
    std::string t = s;
    for (char& c : t) if (c == ',' || c == ';') c = ' ';
    float x, y, z;
    if (sscanf(t.c_str(), "%f %f %f", &x, &y, &z) != 3) return false;
    *out = game::vec(x, y, z);
    return std::isfinite(x) && std::isfinite(y) && std::isfinite(z);
}
}  // namespace

void rememberSpot() {
    Entity e = game::mover();
    if (!game::exists(e)) return;
    g_undo.push_back({game::coords(e), game::heading(e)});
    if (g_undo.size() > kUndoDepth) g_undo.erase(g_undo.begin());
}

void undo() { undoTeleport(); }

void load() {
    g_marks.clear();
    for (const std::string& raw : util::readLines(path())) {
        std::string l = util::trim(raw);
        if (l.empty() || l[0] == '#') continue;
        std::vector<std::string> p = util::split(l, '|');
        if (p.size() < 4) continue;
        Mark m;
        m.name = util::trim(p[0]);
        m.pos = game::vec(strtof(p[1].c_str(), nullptr), strtof(p[2].c_str(), nullptr), strtof(p[3].c_str(), nullptr));
        m.heading = p.size() > 4 ? strtof(p[4].c_str(), nullptr) : 0.f;
        g_marks.push_back(m);
    }
    util::log("bookmarks: %zu loaded", g_marks.size());
}

int buildMenu() {
    g_listMenu = ui::create("Saved Locations", "saved_locations");
    g_markMenu = ui::create("Bookmark", "bookmark");

    ui::get(g_listMenu).rebuild = [](ui::Menu& m) {
        m.link("Locations", locations::menuId(), "1,400+ named places in Leonida: search, nearest, by region or category.");
        m.action("Save Current Location...", "Name it, and it's saved to bookmarks.txt (vehicle position when driving).", [] {
             ui::textInput("Name this location:", util::fmt("Spot %zu", g_marks.size() + 1), [](const std::string& s) {
                 Entity e = game::mover();
                 g_marks.push_back({clean(s), game::coords(e), game::heading(e)});
                 save();
                 util::notify("Saved \"%s\"", g_marks.back().name.c_str());
                 ui::refresh();
             });
         })
            .action("Save Camera Location...", "Save where the freecam is (freecam must be on).", [] {
                Vector3 p;
                if (!freecam::position(&p)) return util::notify("Turn the freecam on first");
                ui::textInput("Name this camera spot:", util::fmt("Shot %zu", g_marks.size() + 1), [p](const std::string& s) {
                    g_marks.push_back({clean(s), p, 0.f});
                    save();
                    util::notify("Saved \"%s\"", g_marks.back().name.c_str());
                    ui::refresh();
                });
            })
            .action("Teleport to Waypoint", "Waits for the ground to load before dropping you.", [] { waypoint(); })
            .action("Undo Last Teleport", "Go back to where you were before your last teleport (waypoint, bookmark, coordinates, "
                    "Go to Ped, Move Player to Camera, teleport gun). Press again to keep going back, up to 10 jumps.",
                    [] { undoTeleport(); })
            .val([] {
                if (g_undo.empty()) return std::string("none");
                const float d = game::dist(game::coords(game::mover()), g_undo.back().pos);
                return d < 1000.f ? util::fmt("%.0f m back", d) : util::fmt("%.1f km back", d / 1000.f);
            })
            .action("Go to Coordinates...", "Type X Y Z (spaces or commas).", [] {
                ui::textInput("Coordinates X Y Z:", "", [](const std::string& s) {
                    Vector3 p;
                    if (!parseXYZ(s, &p)) return util::notify("Type three numbers, e.g. 120.5 -340 21");
                    teleportTo(p, 0.f, false);
                });
            })
            .info("Current Position", "Where you are now.", [] {
                Vector3 p = game::coords(game::mover());
                return util::fmt("%.1f  %.1f  %.1f", p.x, p.y, p.z);
            });
        Vector3 here = game::coords(game::mover());
        for (size_t i = 0; i < g_marks.size(); ++i) {
            int idx = int(i);
            const Mark& mk = g_marks[i];
            float d = game::dist(here, mk.pos);
            m.link(mk.name, g_markMenu, util::fmt("%.1f, %.1f, %.1f", mk.pos.x, mk.pos.y, mk.pos.z), [idx] { g_sel = idx; })
                .val([d] { return d < 1000.f ? util::fmt("%.0f m", d) : util::fmt("%.1f km", d / 1000.f); });
        }
    };

    ui::get(g_markMenu).rebuild = [](ui::Menu& m) {
        if (g_sel < 0 || g_sel >= int(g_marks.size())) return;
        m.title = g_marks[size_t(g_sel)].name;
        m.action("Teleport Here", "Go to this bookmark (your vehicle comes with you).", [] {
             const Mark& mk = g_marks[size_t(g_sel)];
             teleportTo(mk.pos, mk.heading, true);
         })
            .action("Rename...", "Give it a new name.", [] {
                ui::textInput("New name:", g_marks[size_t(g_sel)].name, [](const std::string& s) {
                    g_marks[size_t(g_sel)].name = clean(s);
                    save();
                    ui::refresh();
                });
            })
            .action("Overwrite With Current Position", "Replace its coordinates with where you are now.", [] {
                Entity e = game::mover();
                g_marks[size_t(g_sel)].pos = game::coords(e);
                g_marks[size_t(g_sel)].heading = game::heading(e);
                save();
                util::notify("Updated \"%s\"", g_marks[size_t(g_sel)].name.c_str());
            })
            .action("Delete", "Press twice to delete this bookmark.", [] {
                double t = util::now();
                if (t > g_deleteArmed) { g_deleteArmed = t + 3.0; return util::notify("Press Delete again to confirm"); }
                g_deleteArmed = 0;
                std::string n = g_marks[size_t(g_sel)].name;
                g_marks.erase(g_marks.begin() + g_sel);
                g_sel = -1;
                save();
                util::notify("Deleted \"%s\"", n.c_str());
                ui::pop();
            })
            .info("Coordinates", "", [] {
                if (g_marks.empty()) return std::string();
                const Mark& mk = g_marks[size_t(std::max(0, std::min(g_sel, int(g_marks.size()) - 1)))];
                return util::fmt("%.2f  %.2f  %.2f", mk.pos.x, mk.pos.y, mk.pos.z);
            });
    };
    return g_listMenu;
}

}  // namespace bookmarks
