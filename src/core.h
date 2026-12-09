// Kerosene - core: the parts of Kerosene that don't touch the game hook (strings, files, logging, the slow-work
// fiber, the model lists, the menu engine), plus the public API of features moved onto the engine.
//
// A feature that includes only "core.h" and "engine.h" cannot call the hook's natives: that is the point.
// See src/ENGINE.md.
#pragma once

#define WIN32_LEAN_AND_MEAN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "engine.h"
#include "version.h"

// Xbox pad keys as ViceHook reports them (winuser.h guards these behind _WIN32_WINNT >= 0x0604).
#ifndef VK_GAMEPAD_A
#define VK_GAMEPAD_A 0xC3
#define VK_GAMEPAD_B 0xC4
#define VK_GAMEPAD_X 0xC5
#define VK_GAMEPAD_Y 0xC6
#define VK_GAMEPAD_RIGHT_SHOULDER 0xC7
#define VK_GAMEPAD_LEFT_SHOULDER 0xC8
#define VK_GAMEPAD_LEFT_TRIGGER 0xC9
#define VK_GAMEPAD_RIGHT_TRIGGER 0xCA
#define VK_GAMEPAD_DPAD_UP 0xCB
#define VK_GAMEPAD_DPAD_DOWN 0xCC
#define VK_GAMEPAD_DPAD_LEFT 0xCD
#define VK_GAMEPAD_DPAD_RIGHT 0xCE
#define VK_GAMEPAD_MENU 0xCF
#define VK_GAMEPAD_VIEW 0xD0
#define VK_GAMEPAD_LEFT_THUMBSTICK_BUTTON 0xD1
#define VK_GAMEPAD_RIGHT_THUMBSTICK_BUTTON 0xD2
#define VK_GAMEPAD_RIGHT_THUMBSTICK_LEFT 0xDE
#endif

// ============================================================================================
//  util
// ============================================================================================
namespace util {
std::string fmt(const char* f, ...);
void notify(const char* f, ...);  // corner notification (skipped in clean recording mode) + one log line
void toast(const char* f, ...);   // corner notification only: for when the same event already has its own log line
void log(const char* f, ...);     // ViceHook.log, prefixed "[Kerosene]"
std::string upper(std::string s);
std::string lower(std::string s);
std::string trim(const std::string& s);
size_t utf8Len(const std::string& s);
std::string utf8Prefix(const std::string& s, size_t chars);
std::vector<std::string> split(const std::string& s, char sep);
uint32_t joaat(const char* s);                // the game's 32-bit name hash (weather, weapons, groups)
uint64_t modelKey(const std::string& name);   // the game's 64-bit model key: MurmurHash3_x64_128 lo64
std::string toUtf8(const std::wstring& w);
std::wstring toWide(const std::string& s);
bool fileExists(const std::wstring& p);
std::wstring moduleDir();                      // folder of Kerosene.asi (the mods folder)
std::wstring dataDir();                        // <mods>\Multiplay\  (created on first use)
std::vector<std::string> readLines(const std::wstring& path);
bool writeFile(const std::wstring& path, const std::string& text);
double now();                                  // seconds, high resolution
// Every pad, merged, in XINPUT_GAMEPAD's layout: buttons (XINPUT_GAMEPAD_* bits), triggers 0..255, sticks with up
// positive. From ViceHook's getPadState when it has one (XInput pads, and under larp the pads larp reads through
// SDL, PlayStation pads included), else from XInput. False without a pad.
struct Pad { WORD buttons; BYTE leftTrigger, rightTrigger; SHORT lx, ly, rx, ry; };
bool padState(Pad* out);

// key=value file with [no sections]; keeps unknown keys when saving.
struct Ini {
    std::vector<std::pair<std::string, std::string>> kv;
    bool load(const std::wstring& path);
    bool save(const std::wstring& path, const char* header) const;
    std::string get(const std::string& k, const std::string& def = "") const;
    float getf(const std::string& k, float def) const;
    int geti(const std::string& k, int def) const;
    void set(const std::string& k, const std::string& v);
    void setf(const std::string& k, float v);
    void seti(const std::string& k, int v);
};
}  // namespace util

// ============================================================================================
//  jobs: slow work runs on a second script fiber, so the menu keeps drawing while a spawn waits
// ============================================================================================
namespace jobs {
bool post(const char* label, std::function<void()> fn);  // false: the queue is full (the user was told)
bool busy();
const char* current();
void workerMain();  // script entry of the worker fiber
}  // namespace jobs

// ============================================================================================
//  models: data\vehicles.txt and data\peds.txt
// ============================================================================================
namespace models {
struct Model {
    std::string name;
    std::string category;
    uint64_t key = 0;
    int8_t state = 0;  // 0 unchecked, 1 the game accepts it, -1 rejected
};
struct Category {
    std::string name;
    std::vector<int> items;  // indexes into list()
};
enum Kind { VEHICLES, PEDS };
void load();
std::vector<Model>& list(Kind k);
std::vector<Category>& categories(Kind k);
void validateSome(int budget);   // a few model checks per frame until done
int checked(Kind k);
int accepted(Kind k);
bool validationDone();
const Model* find(Kind k, uint64_t key);
std::string prettyName(const std::string& name);  // "sandking_4dr" -> "Sandking 4dr"
}  // namespace models

// ============================================================================================
//  ui
// ============================================================================================
namespace ui {
enum class Type : uint8_t { Action, Toggle, Int, Float, List, Link, Info };
enum class Badge : uint8_t { None, Exp, NA };

struct Item {
    Type type = Type::Action;
    std::string label, desc;
    std::function<void()> fn;  // Action: on select. Toggle/Int/Float/List: after a change. Link: before entering.
    bool* b = nullptr;
    int* i = nullptr;
    float* f = nullptr;
    int imin = 0, imax = 0, istep = 1;
    float fmin = 0, fmax = 0, fstep = 0.1f;
    const char* fmt = nullptr;
    std::vector<std::string> opts;
    int target = -1;
    Badge badge = Badge::None;
    std::function<std::string()> value;  // optional right-hand text (Action/Info/Link)
    bool adjustable() const { return type == Type::Toggle || type == Type::Int || type == Type::Float || type == Type::List; }
};

struct Menu {
    std::string title;
    std::string image;      // Pricedown title image name (Kerosene\titles\<image>.png), optional
    int tex = -2;
    std::vector<Item> items;
    std::function<void(Menu&)> rebuild;  // dynamic menus: run on enter and on ui::refresh()
    std::string filter;                  // search text for long lists

    Menu& action(std::string label, std::string desc, std::function<void()> fn);
    Menu& toggle(std::string label, bool* v, std::string desc, std::function<void()> onChange = {});
    Menu& integer(std::string label, int* v, int mn, int mx, int step, const char* fmt, std::string desc,
                  std::function<void()> onChange = {});
    Menu& real(std::string label, float* v, float mn, float mx, float step, const char* fmt, std::string desc,
               std::function<void()> onChange = {});
    Menu& list(std::string label, int* idx, std::vector<std::string> opts, std::string desc,
               std::function<void()> onChange = {});
    Menu& link(std::string label, int target, std::string desc, std::function<void()> before = {});
    Menu& info(std::string label, std::string desc, std::function<std::string()> value = {});
    Menu& exp();                       // marks the last item experimental (EXP badge)
    Menu& na();                        // marks the last item unavailable (N/A badge, does nothing)
    Menu& val(std::function<std::string()> v);  // right-hand text for the last item
};

int create(const char* title, const char* image = nullptr);
Menu& get(int id);
void push(int id);
void pop();
void open();
void close();
bool isOpen();
void refresh();  // re-run the current menu's rebuild()
int currentMenu();
void textInput(const std::string& prompt, const std::string& initial, std::function<void(const std::string&)> done);
bool textInputActive();

// Input as ViceHook reports it to plugins (keeps working while the game's input is blocked).
void onKeyboard(DWORD key, WORD repeats, BYTE scan, BOOL ext, BOOL alt, BOOL wasDown, BOOL isUp);
bool keyDown(int vk);
bool keyPressed(int vk);  // went down this frame

void tick(double now, float dt);  // input, navigation, menu drawing
bool hidden();                    // clean recording mode: draw nothing
// Hide From Capture: ask Windows to leave ViceHook's overlay window (the menu, HUDs and visuals) out of screen
// capture (OBS display capture, screenshots, screen sharing) while you still see it. Windows 10 2004 or later.
// Re-applied every 2 s, as ViceHook can recreate the window.
void hideFromCapture(bool on);
int captureState();               // 1: hidden from capture, 0: off (or no overlay yet), -1: Windows refused (logged)

// Drawing helpers for HUD elements (fade-free, pixel-snapped).
float PX(float px);
float PY(float py);
float winAspect();  // width / height
void rect(float x, float y, float w, float h, uint32_t rgba);
void text(const std::string& s, float x, float cy, float size, uint32_t rgba, int align);
uint32_t accent();
uint32_t accent2();

struct Settings {
    float x = 0.030f, y = 0.070f, width = 0.250f;
    int accent = 6;             // Friendzone, the default look
    bool showLogo = true;
    bool snow = true;           // Christmas (and themes with snow=1): falling snow in the banner
    float textNudge = 0.0f;
    bool experimental = true;   // allow features built on unverified natives
    bool cleanMode = false;     // clean recording: hide all Kerosene drawing and notifications
    bool showHints = true;      // footer key hints
    bool pricedown = true;      // page titles in Pricedown (Kerosene\pricedown letter images)
    int keys[5] = {0, 0, 0, 0, 0}; // hotkeys by ui::Hotkey; 0: automatic (see hotkey())
};
extern Settings settings;

// Hotkeys, set in Menu Settings > Hotkeys or settings.ini (menu_key, clean_key, ghost_key, noclip_key, first_person_key: a key
// name such as F6, or auto). Automatic: F7 / F8 / F9 / F11 / F5, but F6 / F10 / F9 / F11 / F5 under darner, which uses F1-F3,
// F7 and F8 itself, and F5 / F8 / F4 / F11 / F12 under larp, which uses F6, F7, F9 and F10 (GIMZZY's build F2 too). A key
// the emulator uses can't be a hotkey; an automatic key that one you picked has moves to a spare one.
enum class Hotkey : uint8_t { Menu, CleanMode, Ghost, Noclip, FirstPerson, Count };
int hotkey(Hotkey h);                       // the key in effect
int autoHotkey(Hotkey h);                   // the automatic key on this emulator
const char* hotkeyLabel(Hotkey h);          // "Open / Close Menu"
const char* hotkeyIniKey(Hotkey h);         // "menu_key"
std::string keyName(int vk);                // "F6", "Page Up"; "" for a key that can't be a hotkey
int keyFromName(const std::string& name);   // keyName's inverse (case ignored; also 0x75); 0 if unknown
bool reservedKey(int vk, std::string* who); // used by the emulator: who says by what; can't be a hotkey
enum class Layer : uint8_t { Victory, Darner, Larp };
Layer layer();                              // the layer the game runs in, by its program's name
bool underDarner();                         // the game runs in darner (not VIctory)
const char* layerName();                    // "VIctory", "darner", "larp (CNF)"
// The next key pressed goes to `done` (0: Esc, cancelled), not to the menu. Runs on the UI fiber.
void captureKey(std::function<void(int)> done);
bool capturingKey();
// Themes: the built-in ones (kAccentNames, by settings.accent 0..kAccentCount-1), then every
// Kerosene\themes\*.ini file, in name order. settings.accent indexes this combined list.
std::vector<std::string> themeNames();
int themeCount();
std::string themeFile(int idx);           // "" for a built-in theme
int themeByFile(const std::string& file); // -1 if that file isn't there
int reloadThemes();                       // re-scan themes\ (also done whenever the menu opens); returns how many
extern const char* const kAccentNames[];
extern const int kAccentCount;
extern const int kChristmasAccent;
}  // namespace ui

// ============================================================================================
//  features on the engine (no hook types in their API)
// ============================================================================================
namespace bodyguards {
int buildMenu();
void tick(double now);
bool isBodyguard(const engine::Handle& e);
void spawnSquad(int n);
void dismissAll();
std::vector<std::string> weaponOptions();  // the guards' weapon sets, then "Unarmed"
void forget(const engine::Handle& e);      // no longer one of your guards (about to be deleted)
// Makes an existing ped one of your bodyguards (follows you, fights for you). weaponSet: an index into
// weaponOptions() (the last, "Unarmed", gives nothing). Empty on success, else why not (worker fiber).
std::string hire(const engine::Handle& t, int weaponSet, const std::string& name);
void logState();
void labTrace(bool on);  // lab bg trace on|off: what each guard does in a fight, in ViceHook.log
  // lab: each guard's group, relationship, distance, combat state
}  // namespace bodyguards
namespace coop {
bool sharedCamOn();  // the co-op shared camera is what the game shows right now
}  // namespace coop
namespace peds {
std::string nameOf(uint64_t key);  // model name if it's in the lists, else "0x..."
}  // namespace peds
// Speedometer: the speed of the vehicle you're in, on screen (speedometer.cpp).
namespace speedometer {
void load();       // settings.ini: speedo_on, speedo_units, speedo_pos
int buildMenu();   // linked from Vehicle Options
void tick(double now);
void draw();
bool enabled();
}  // namespace speedometer
// Visuals: ped and vehicle ESP, waypoint marker, crosshair, radar, info panel (visuals.cpp).
namespace visuals {
void load();       // settings.ini: vis_*
int buildMenu();
void tick(double now);
void draw();
void reset();      // Turn Everything Off / Unload: every visual off, Hide From Capture off
void dumpMinimap();  // lab mmdump: what Game Minimap Blips sees (every police ped, and the counts) to ViceHook.log
}  // namespace visuals
