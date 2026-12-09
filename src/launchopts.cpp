// Kerosene - launch options: larp switches read at startup, saved as user environment variables so the next launch
// (from the desktop launcher or anywhere) picks them up. Shown in Menu Settings.
#include "kerosene.h"

#pragma comment(lib, "advapi32.lib")

#include <thread>

namespace launchopts {
namespace {
int g_skip = 0;  // 0 off, 1 the intro only, 2 every logo and intro movie

std::wstring readVar(const wchar_t* name) {
    wchar_t buf[64] = {};
    DWORD size = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, L"Environment", name, RRF_RT_REG_SZ, nullptr, buf, &size) != ERROR_SUCCESS) return L"";
    return buf;
}
void writeVar(const wchar_t* name, const wchar_t* value) {
    if (value) RegSetKeyValueW(HKEY_CURRENT_USER, L"Environment", name, REG_SZ, value, DWORD((wcslen(value) + 1) * sizeof(wchar_t)));
    else RegDeleteKeyValueW(HKEY_CURRENT_USER, L"Environment", name);
}

void apply() {
    writeVar(L"LARP_SKIP_INTRO", g_skip == 1 ? L"1" : nullptr);
    writeVar(L"LARP_SKIP_BINK", g_skip == 2 ? L"1" : nullptr);
    // Tell Explorer (and so the desktop launcher) about the change; off the game's thread, it can take a moment.
    std::thread([] {
        SendMessageTimeoutW(HWND_BROADCAST, WM_SETTINGCHANGE, 0, reinterpret_cast<LPARAM>(L"Environment"), SMTO_ABORTIFHUNG, 3000, nullptr);
    }).detach();
    static const char* const kSaid[] = {"Intro movies play again from the next launch",
                                        "The intro movie is skipped from the next launch",
                                        "Every logo and intro movie is skipped from the next launch"};
    util::notify("%s", kSaid[g_skip]);
}
}  // namespace

void addTo(ui::Menu& m) {
    g_skip = readVar(L"LARP_SKIP_BINK") == L"1" ? 2 : readVar(L"LARP_SKIP_INTRO") == L"1" ? 1 : 0;
    m.list("Skip Intro Movies", &g_skip, {"Off", "Intro Only", "All Logos & Intros"},
           "larp's LARP_SKIP_INTRO / LARP_SKIP_BINK, saved for the next launch: straight to the menu. Not mission cutscenes.",
           [] { apply(); });
}
}  // namespace launchopts
