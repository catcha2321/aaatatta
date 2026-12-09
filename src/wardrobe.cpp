// Kerosene - wardrobe: the story characters' clothing, hair and cosmetics through the game's own inventory.
//
// GTA VI keeps Jason's and Lucia's clothes as inventory items (the same item database the shops sell from):
//   root ─ character (item 0x4F31C2D3, one per story character) ─ wardrobe (0x350BCC77 in slot 0x3DABBFA7)
//        ─ every clothing / cosmetic item the character owns, in its category slot, flag byte +0x28 = worn.
// Reading that tree tells exactly what the character has on; _INVENTORY_EQUIP_ITEM_WITH_GUID puts an owned item
// on, and VI_GIVE_ITEM_TO_PED_ASYNC adds one the character doesn't own yet.
#include "kerosene.h"

namespace wardrobe {
namespace {
struct CatCategory { const char* name; int group; };  // group 0 clothing, 1 hair & body
struct CatItem { uint32_t id; uint16_t cat; uint16_t name, variant; uint8_t gender; };  // gender 0 any, 1 male, 2 female
#include "wardrobe_catalog.inc"
}  // namespace
}  // namespace wardrobe

namespace wardrobe {
namespace {
constexpr uint64_t kGetInventoryId = 0x5C09919CEC2DCB5Dull;  // (Ped) -> int
constexpr uint64_t kGuidFromItem = 0xE7A37576779202C1ull;    // (inv, parent*, item, slot, out*) -> BOOL
constexpr uint64_t kGetItem = 0x3B546F7668FF1710ull;         // (inv, guid*, out*) -> BOOL
constexpr uint64_t kGetChild = 0xD4C7C4BB3265B7A0ull;        // (inv, guid*, index, out*) -> BOOL
constexpr uint64_t kEquip = 0x7AD89F2F8CBCEE1Dull;           // (inv, guid*, BOOL on, Hash reason) -> int
constexpr uint32_t kCharacterItem = 0x4F31C2D3u, kWardrobeItem = 0x350BCC77u, kWardrobeSlot = 0x3DABBFA7u;
constexpr uint32_t kMale = 0x28B9713Fu, kFemale = 0xF31883A7u;  // the body item every wardrobe holds

// INVENTORY_GET_INVENTORY_ITEM's record: +0x00 GUID, +0x10 item, +0x14 parent GUID, +0x24 slot, +0x28 worn,
// +0x30 quantity, +0x38 child count.
struct Rec {
    alignas(16) uint8_t b[128] = {};
    const uint64_t* guid() const { return reinterpret_cast<const uint64_t*>(b); }
    uint32_t u32(int o) const { uint32_t v; memcpy(&v, b + o, 4); return v; }
    uint32_t item() const { return u32(0x10); }
    uint32_t slot() const { return u32(0x24); }
    bool worn() const { return b[0x28] != 0; }
    uint32_t kids() const { return u32(0x38); }
    bool hasParent() const { return u32(0x14) | u32(0x18) | u32(0x1C) | u32(0x20); }
};

bool get(int inv, const uint64_t* guid, Rec* r) {
    *r = Rec{};
    return vh::invoke<BOOL>(kGetItem, inv, guid, r->b, FALSE) != FALSE;
}
bool child(int inv, const uint64_t* guid, int i, Rec* r) {
    *r = Rec{};
    return vh::invoke<BOOL>(kGetChild, inv, guid, i, r->b) != FALSE;
}
}  // namespace

int inventoryOf(const Ped& p) { return game::exists(p) ? vh::invoke<int>(kGetInventoryId, p) : -1; }

bool load(const Ped& p, Contents* out, std::string* why, int want) {
    *out = Contents{};
    const int inv = inventoryOf(p);
    out->inv = inv;
    if (inv == -1) {
        if (why) *why = "this ped has no wardrobe (only the story characters do)";
        return false;
    }
    // Any wardrobe, then up to the root.
    alignas(16) uint64_t zero[4] = {}, g[4] = {};
    if (!vh::invoke<BOOL>(kGuidFromItem, inv, zero, kWardrobeItem, kWardrobeSlot, g)) {
        if (why) *why = "no wardrobe in this character's inventory";
        return false;
    }
    Rec r;
    for (int up = 0; up < 8 && get(inv, g, &r) && r.hasParent(); ++up) memcpy(g, r.b + 0x14, 16);
    // Which story character: asked for (1 Jason, 0 Lucia), else the ped's own persistent character.
    int male = want;
    if (male < 0) {
        const uint32_t ch = uint32_t(vh::invoke<int>(0xE14D40F7F7B2B95Dull, p));
        male = ch == 0xD058819Fu ? 0 : 1;  // Lucia, else Jason
    }
    // Each character under the root: pick the one whose body item matches the ped.
    Rec root;
    if (!get(inv, g, &root)) {
        if (why) *why = "inventory root unreadable";
        return false;
    }
    std::vector<Contents> found;
    for (uint32_t i = 0; i < root.kids() && i < 64; ++i) {
        Rec c;
        if (!child(inv, g, int(i), &c) || c.item() != kCharacterItem) continue;
        for (uint32_t j = 0; j < c.kids() && j < 256; ++j) {
            Rec w;
            if (!child(inv, c.guid(), int(j), &w) || w.item() != kWardrobeItem) continue;
            Contents k;
            k.inv = inv;
            k.characterSlot = c.slot();
            memcpy(k.wardrobe, w.b, 16);
            for (uint32_t n = 0; n < w.kids() && n < 8192; ++n) {
                Rec e;
                if (!child(inv, w.guid(), int(n), &e)) continue;
                if (e.item() == kMale) k.male = 1;
                if (e.item() == kFemale) k.male = 0;
                Owned o;
                o.item = e.item();
                o.slot = e.slot();
                o.worn = e.worn();
                memcpy(o.guid, e.b, 16);
                k.items.push_back(o);
            }
            found.push_back(std::move(k));
        }
    }
    if (found.empty()) {
        if (why) *why = "no character wardrobe found";
        return false;
    }
    size_t best = 0;
    for (size_t i = 0; i < found.size(); ++i)
        if (found[i].male == male) { best = i; break; }
    *out = std::move(found[best]);
    return true;
}

int equip(int inv, const uint64_t guid[2], bool on, uint32_t reason) {
    alignas(16) uint64_t g[4] = {guid[0], guid[1], 0, 0};
    return vh::invoke<int>(kEquip, inv, g, on ? TRUE : FALSE, reason);
}

// ============================================================================================
//  Menu
// ============================================================================================
namespace {
constexpr uint32_t kJason = 0x072B3FF4u, kLucia = 0xD058819Fu;
int g_who = 0;                 // 0 automatic (the character you are), 1 Jason, 2 Lucia
bool g_ownedOnly = true, g_allGenders = false;
int g_catMenu = -1, g_cat = 0, g_wearingMenu = -1, g_outfitsMenu = -1;
Contents g_c;                  // the last wardrobe read
bool g_cOk = false;
int g_male = 1;                // whoMale() as of the last reload()
std::string g_cWhy;
const int kCatCount = int(sizeof(kCats) / sizeof(kCats[0]));
const int kItemCount = int(sizeof(kItems) / sizeof(kItems[0]));

const CatItem* catalog(uint32_t id) {
    // kItems is sorted by category then name; a linear scan of 6k entries is fast enough for menu building,
    // but lookups happen per owned item, so keep an index.
    static std::vector<std::pair<uint32_t, int>> idx;
    if (idx.empty()) {
        idx.reserve(size_t(kItemCount));
        for (int i = 0; i < kItemCount; ++i) idx.emplace_back(kItems[i].id, i);
        std::sort(idx.begin(), idx.end());
    }
    auto it = std::lower_bound(idx.begin(), idx.end(), std::make_pair(id, -1));
    return it != idx.end() && it->first == id ? &kItems[it->second] : nullptr;
}

std::string label(const CatItem& c) {
    std::string n = kStr[c.name];
    if (n.empty()) n = util::fmt(std::string(kCats[c.cat].name) == "Outfits & Uniforms" ? "Outfit %08X" : "Item %08X", c.id);
    if (c.variant && kStr[c.variant][0]) n += " (" + std::string(kStr[c.variant]) + ")";
    return n;
}

// 1 Jason, 0 Lucia, for the character the menu works on.
int whoMale() {
    if (g_who == 1) return 1;
    if (g_who == 2) return 0;
    // The story character whose ped you are (or were before a model change).
    const Ped base = game::basePed();
    for (uint32_t h : {kLucia, kJason}) {
        Ped sp = PERSCHAR::_GET_PERSCHAR_PED_INDEX(PERSCHAR::VI_GET_PERSISTENT_CHARACTER(h));
        if (game::exists(sp) && sp == base) return h == kJason ? 1 : 0;
    }
    return game::originalCharacter() == kLucia ? 0 : 1;
}
const char* whoName() { return whoMale() ? "Jason" : "Lucia"; }

Ped storyPed() {
    Entity pc = PERSCHAR::VI_GET_PERSISTENT_CHARACTER(whoMale() ? kJason : kLucia);
    Ped p = PERSCHAR::_GET_PERSCHAR_PED_INDEX(pc);
    return game::exists(p) ? p : game::basePed();
}

bool reload() {
    g_cWhy.clear();
    g_male = whoMale();
    g_cOk = load(storyPed(), &g_c, &g_cWhy, g_male);
    return g_cOk;
}

const Owned* owned(uint32_t id) {
    for (const Owned& o : g_c.items)
        if (o.item == id) return &o;
    return nullptr;
}

bool fits(const CatItem& c) {
    if (g_allGenders || c.gender == 0) return true;
    return (c.gender == 1) == (g_male == 1);
}

std::string wornIn(int cat) {
    std::string out;
    for (const Owned& o : g_c.items) {
        if (!o.worn) continue;
        const CatItem* c = catalog(o.item);
        if (c && c->cat == cat) out += (out.empty() ? "" : ", ") + label(*c);
    }
    return out;
}

// Outfits: lists of worn item ids per character, in Kerosene\outfits.ini.
std::wstring outfitsPath() { return util::dataDir() + L"outfits.ini"; }
void saveOutfits(const util::Ini& ini) {
    util::Ini clean;  // only jason_* / lucia_* keys (an early 0.4.0 build wrote its header without a newline)
    for (const auto& kv : ini.kv) {
        const std::string& k = kv.first;
        if ((k.rfind("jason_", 0) == 0 || k.rfind("lucia_", 0) == 0) && k.find(' ') == std::string::npos) clean.set(k, kv.second);
    }
    clean.save(outfitsPath(), "# Kerosene saved outfits: the item ids each character wears (Wardrobe > Outfits)\n");
}
void clearStoryOutfit();
uint32_t charHash();
std::string wornList() {
    std::string s;
    for (const Owned& o : g_c.items)
        if (o.worn) s += util::fmt("%s%08X", s.empty() ? "" : ",", o.item);
    return s;
}
void applyList(const std::string& list, std::string what) {
    jobs::post(("Changing into " + what).c_str(), [list, what] {
        if (!reload()) return util::notify("Wardrobe unavailable: %s", g_cWhy.c_str());
        int n = 0;
        std::vector<uint32_t> want;
        for (const std::string& h : util::split(list, ','))
            if (uint32_t id = uint32_t(strtoul(h.c_str(), nullptr, 16))) want.push_back(id);
        // Take off what the outfit doesn't have (a hat, glasses...), then put on what it does.
        const std::vector<Owned> before = g_c.items;
        for (const Owned& o : before) {
            if (!o.worn || std::find(want.begin(), want.end(), o.item) != want.end() || !catalog(o.item)) continue;
            const uint64_t g[2] = {o.guid[0], o.guid[1]};
            equip(g_c.inv, g, false);
            ++n;
            WAIT(0);
        }
        for (uint32_t id : want) {
            const Owned* o = owned(id);
            if (!o || o->worn) continue;
            const uint64_t g[2] = {o->guid[0], o->guid[1]};
            equip(g_c.inv, g, true);
            ++n;
            WAIT(0);
        }
        clearStoryOutfit();
        const bool built = game::rebuildStoryCharacter(charHash());
        WAIT(200);
        reload();
        util::notify(built ? "%s: %s (%d item%s changed)" : "%s: %s saved in the wardrobe (%d) but the character didn't rebuild",
                     whoName(), what.c_str(), n, n == 1 ? "" : "s");
        ui::refresh();
    });
}
void rememberOriginal() {
    util::Ini ini;
    ini.load(outfitsPath());
    const std::string k = util::fmt("%s_original", whoMale() ? "jason" : "lucia");
    if (ini.get(k).empty() && g_cOk) {
        ini.set(k, wornList());
        saveOutfits(ini);
    }
}

// The equip native only flips the worn flag. A story outfit (prison jumpsuit and the like) keeps the
// old mesh until the character is spawned again, so every change clears that override and rebuilds.
constexpr uint64_t kGetOutfit = 0x8213FCAC2369AA2Bull;
constexpr uint64_t kSetOutfit = 0x12E2F421D207632Dull;
uint32_t charHash() { return whoMale() ? kJason : kLucia; }
uint32_t storyOutfit() { return uint32_t(vh::invoke<int>(kGetOutfit, charHash())); }
std::string storyKey() { return util::fmt("%s_story", whoMale() ? "jason" : "lucia"); }
void clearStoryOutfit() {
    const uint32_t cur = storyOutfit();
    if (!cur) return;
    util::Ini ini;
    ini.load(outfitsPath());
    if (ini.get(storyKey()).empty()) {
        ini.set(storyKey(), util::fmt("%08X", cur));
        saveOutfits(ini);
    }
    vh::invoke<void>(kSetOutfit, charHash(), 0u);
}
bool ensureOwned(uint32_t id) {
    if (owned(id)) return true;
    std::string why;
    const bool ok = vspawn::giveItem(storyPed(), id, 1, &why);
    for (int i = 0; i < 20; ++i) {
        WAIT(i ? 50 : 0);
        reload();
        if (owned(id)) return true;
    }
    util::log("wardrobe: give %08X -> %d %s", id, ok ? 1 : 0, why.c_str());
    return false;
}
bool waitWorn(uint32_t id, bool on) {
    for (int i = 0; i < 30; ++i) {
        WAIT(50);
        reload();
        const Owned* n = owned(id);
        if (on ? (n && n->worn) : (!n || !n->worn)) return true;
    }
    const Owned* n = owned(id);
    return on ? (n && n->worn) : (!n || !n->worn);
}
void unequipCategory(int cat, uint32_t keep) {
    if (cat < 0) return;
    const std::vector<Owned> before = g_c.items;
    for (const Owned& o : before) {
        if (!o.worn || o.item == keep) continue;
        const CatItem* c = catalog(o.item);
        if (!c || c->cat != cat) continue;
        const uint64_t g[2] = {o.guid[0], o.guid[1]};
        equip(g_c.inv, g, false);
        WAIT(0);
    }
}
bool finishLook() {
    clearStoryOutfit();
    const bool built = game::rebuildStoryCharacter(charHash());
    reload();
    if (!built) util::log("wardrobe: %s's ped did not rebuild", whoName());
    return built;
}
// on: put it on, adding it to the wardrobe first when it isn't owned yet. Worker fiber.
void setPiece(uint32_t id, std::string name, bool on) {
    jobs::post((on ? "Wearing " + name : "Taking off " + name).c_str(), [id, name, on] {
        if (!reload()) return util::notify("Wardrobe unavailable: %s", g_cWhy.c_str());
        if (on) {
            if (!ensureOwned(id)) return util::notify("%s: the game wouldn't add %s", whoName(), name.c_str());
            const CatItem* c = catalog(id);
            unequipCategory(c ? c->cat : -1, id);
            reload();
            const Owned* o = owned(id);
            if (!o) return util::notify("%s: %s left the wardrobe", whoName(), name.c_str());
            if (!o->worn) {
                const uint64_t g[2] = {o->guid[0], o->guid[1]};
                equip(g_c.inv, g, true);
                waitWorn(id, true);
            }
        } else {
            const Owned* o = owned(id);
            if (!o || !o->worn) return util::notify("%s isn't wearing %s", whoName(), name.c_str());
            const uint64_t g[2] = {o->guid[0], o->guid[1]};
            equip(g_c.inv, g, false);
            waitWorn(id, false);
        }
        const bool built = finishLook();
        const Owned* n = owned(id);
        const bool now = n && n->worn;
        if (!built) util::notify("%s: the wardrobe changed, but the character didn't rebuild", whoName());
        else if (on && now) util::notify("%s: %s", whoName(), name.c_str());
        else if (!on && !now) util::notify("%s took off %s", whoName(), name.c_str());
        else if (on) util::notify("%s: the game didn't put on %s", whoName(), name.c_str());
        else util::notify("%s can't go without %s (that slot stays filled)", whoName(), name.c_str());
        ui::refresh();
    });
}
void takeAll() {
    jobs::post("Removing clothes", [] {
        if (!reload()) return util::notify("Wardrobe unavailable: %s", g_cWhy.c_str());
        int n = 0;
        const std::vector<Owned> before = g_c.items;
        for (const Owned& o : before) {
            if (!o.worn || !catalog(o.item)) continue;  // the body item has no catalog entry and stays
            const uint64_t g[2] = {o.guid[0], o.guid[1]};
            equip(g_c.inv, g, false);
            ++n;
            WAIT(0);
        }
        const bool built = finishLook();
        int still = 0;
        for (const Owned& o : g_c.items)
            if (o.worn && catalog(o.item)) ++still;
        util::notify(built ? "%s: %d removed, %d still on" : "%s: %d removed in the wardrobe, but the character didn't rebuild",
                     whoName(), n, still);
        ui::refresh();
    });
}
void restoreStoryOutfit() {
    jobs::post("Restoring the story outfit", [] {
        util::Ini ini;
        ini.load(outfitsPath());
        const std::string saved = ini.get(storyKey());
        if (saved.empty()) return util::notify("No story outfit was replaced yet");
        vh::invoke<void>(kSetOutfit, charHash(), uint32_t(strtoul(saved.c_str(), nullptr, 16)));
        const bool built = game::rebuildStoryCharacter(charHash());
        util::notify(built ? "%s is back in the story outfit" : "%s: the story outfit was set, but the character didn't rebuild", whoName());
        ui::refresh();
    });
}

void search(int menuId) {
    ui::textInput("Search (part of a name or colour):", ui::get(menuId).filter, [menuId](const std::string& s) {
        ui::get(menuId).filter = s;
        ui::refresh();
    });
}

void header(ui::Menu& m) {
    if (!g_cOk) {
        m.info("Wardrobe", g_cWhy.empty() ? "Not read yet." : g_cWhy, [] { return std::string("unavailable"); });
    }
}

void addCategories(ui::Menu& m, int group) {
    for (int c = 0; c < kCatCount; ++c) {
        if (kCats[c].group != group) continue;
        int n = 0, own = 0;
        for (int i = 0; i < kItemCount; ++i)
            if (kItems[i].cat == c && fits(kItems[i])) { ++n; own += owned(kItems[i].id) ? 1 : 0; }
        if (!n || (g_ownedOnly && !own)) continue;
        // Merge categories with the same name (two "Other" types).
        bool dup = false;
        for (int d = 0; d < c; ++d) dup |= kCats[d].group == group && std::string(kCats[d].name) == kCats[c].name;
        if (dup) continue;
        const int ci = c;
        std::string worn = wornIn(c);
        m.link(kCats[c].name, g_catMenu,
               util::fmt("%d items, %d in the wardrobe. Wearing: %s", n, own, worn.empty() ? "nothing" : worn.c_str()),
               [ci] { g_cat = ci; ui::get(g_catMenu).filter.clear(); })
            .val([n, own] { return g_ownedOnly ? util::fmt("%d", own) : util::fmt("%d", n); });
    }
}
}  // namespace

int buildMenu() {
    int id = ui::create("Wardrobe", "wardrobe");
    int clothing = ui::create("Clothing", "wardrobe_clothing");
    int body = ui::create("Hair & Body", "wardrobe_body");
    g_catMenu = ui::create("Category", "wardrobe_category");
    g_wearingMenu = ui::create("Wearing Now", "wardrobe_wearing");
    g_outfitsMenu = ui::create("Outfits", "wardrobe_outfits");

    ui::get(id).rebuild = [clothing, body](ui::Menu& m) {
        reload();
        if (g_cOk) rememberOriginal();
        header(m);
        static const std::vector<std::string> kWho = {"Automatic", "Jason", "Lucia"};
        m.list("Character", &g_who, kWho, "Whose wardrobe: automatic is the story character you are (or were before a model change).",
               [] { ui::refresh(); })
            .val([] { return std::string(whoName()); });
        m.link("Wearing Now", g_wearingMenu, "Everything the character has on. Select an item to take it off.")
            .val([] { int n = 0; for (auto& o : g_c.items) n += o.worn; return util::fmt("%d", n); });
        m.action("Take Off Everything", "Remove every clothing, hair and cosmetic piece. The body stays. Required slots may fill themselves back in.",
                 [] { takeAll(); });
        m.link("Clothing", clothing, "Every top, jacket, pair of pants, shoes, hat, glasses, jewellery... Select any piece to put it on, owned or not.");
        m.link("Hair & Body", body, "Hairstyles, hair colour, facial hair, makeup, nails, tattoos, piercings, grills. Select any one to put it on.");
        m.link("Outfits", g_outfitsMenu, "Save what you're wearing, change back, or go back to the original outfit.");
        m.action("Restore Story Outfit", "Put back the mission outfit that was on before the first wardrobe change (the prison jumpsuit, for example).",
                 [] { restoreStoryOutfit(); });
        m.toggle("Wardrobe Items Only", &g_ownedOnly, "On: list what the character owns. Off: the whole catalog. Selecting a piece adds it if needed, then puts it on or takes it off.",
                 [] {});
        m.toggle("Both Genders", &g_allGenders, "Also list items tagged for the other gender (they may not fit).", [] {});
        m.info("Items Owned", "Clothing and cosmetic items in the character's wardrobe.",
               [] { return g_cOk ? util::fmt("%zu", g_c.items.size()) : std::string("-"); });
        m.info("Note", "Putting a piece on or taking it off updates the wardrobe, drops a mission outfit that would hide the change, "
               "and respawns the character so the new clothes show. The first mission outfit is kept for Restore Story Outfit.",
               [] { return std::string("EXP"); });
        m.info("Catalog", "Clothing and cosmetics the game sells, with names from its own text tables.",
               [] { return util::fmt("%d items", kItemCount); });
    };
    ui::get(clothing).rebuild = [](ui::Menu& m) { reload(); header(m); addCategories(m, 0); };
    ui::get(body).rebuild = [](ui::Menu& m) { reload(); header(m); addCategories(m, 1); };

    ui::get(g_catMenu).rebuild = [](ui::Menu& m) {
        if (g_cat < 0 || g_cat >= kCatCount) return;
        reload();
        m.title = kCats[g_cat].name;
        m.action("Search in " + m.title, "Filter by name or colour.", [] { search(ui::currentMenu()); });
        if (!m.filter.empty()) m.action("Clear Search", "Show the whole category.", [] { ui::get(ui::currentMenu()).filter.clear(); ui::refresh(); });
        const std::string f = util::lower(m.filter);
        const std::string catName = kCats[g_cat].name;
        for (int i = 0; i < kItemCount; ++i) {
            const CatItem& c = kItems[i];
            if (std::string(kCats[c.cat].name) != catName || kCats[c.cat].group != kCats[g_cat].group) continue;
            if (!fits(c)) continue;
            const Owned* o = owned(c.id);
            if (g_ownedOnly && !o) continue;
            std::string l = label(c);
            if (!f.empty() && util::lower(l).find(f) == std::string::npos) continue;
            const uint32_t idv = c.id;
            const bool worn = o && o->worn;
            const bool has = o != nullptr;
            m.action(l,
                     util::fmt("%s. Item 0x%08X.%s", worn ? "Wearing it now (select to take it off)" : has ? "Select to put it on"
                                                                                                          : "Not in the wardrobe yet: select to add it and put it on",
                               idv, c.gender == 1 ? " Men's." : c.gender == 2 ? " Women's." : ""),
                     [idv, l, worn] { setPiece(idv, l, !worn); })
                .val([worn, has] { return std::string(worn ? "Wearing" : has ? "Owned" : "Add"); });
        }
    };

    ui::get(g_wearingMenu).rebuild = [](ui::Menu& m) {
        reload();
        header(m);
        for (const Owned& o : g_c.items) {
            if (!o.worn) continue;
            const CatItem* c = catalog(o.item);
            if (!c) continue;
            std::string l = label(*c);
            const uint32_t idv = o.item;
            m.action(l, util::fmt("%s. Select to take it off. Item 0x%08X.", kCats[c->cat].name, idv), [idv, l] { setPiece(idv, l, false); })
                .val([c] { return std::string(kCats[c->cat].name); });
        }
    };

    ui::get(g_outfitsMenu).rebuild = [](ui::Menu& m) {
        reload();
        header(m);
        util::Ini ini;
        ini.load(outfitsPath());
        const std::string who = whoMale() ? "jason" : "lucia";
        const std::string orig = ini.get(who + "_original");
        m.action("Original Outfit", "What the character wore when you first opened the Wardrobe.", [orig] {
            if (orig.empty()) return util::notify("No original outfit saved yet");
            applyList(orig, "the original outfit");
        });
        for (int s = 1; s <= 5; ++s) {
            const std::string key = util::fmt("%s_%d", who.c_str(), s), cur = ini.get(key);
            m.action(util::fmt("Wear Outfit %d", s), cur.empty() ? "Empty: save one first." : "Change into this saved outfit.",
                     [cur, s] { if (cur.empty()) return util::notify("Outfit %d is empty", s); applyList(cur, util::fmt("outfit %d", s)); })
                .val([cur] { return std::string(cur.empty() ? "empty" : "saved"); });
        }
        for (int s = 1; s <= 5; ++s) {
            const std::string key = util::fmt("%s_%d", who.c_str(), s);
            m.action(util::fmt("Save Current As Outfit %d", s), "Remember everything the character is wearing now.", [key, s] {
                if (!reload()) return util::notify("Wardrobe unavailable");
                util::Ini in2;
                in2.load(outfitsPath());
                in2.set(key, wornList());
                saveOutfits(in2);
                util::notify("Saved outfit %d", s);
                ui::refresh();
            });
        }
    };
    return id;
}

void tick(double) {}

void testWear(uint32_t id) {
    const CatItem* c = catalog(id);
    setPiece(id, c ? label(*c) : util::fmt("%08X", id), true);
}

}  // namespace wardrobe
