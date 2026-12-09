// Kerosene - vehicle parts, read through the game's own code (research; used by the lab command `vmod`).
//
// Why: the natives that fit / remove / read a vehicle's mod items (0xF8D9..., 0xBAF4..., 0x5F92...) ran from a plugin
// but changed nothing in the 2026-12-04 tests (research\paint\NOTES.md). Their stubs resolve the car and its
// "CVehicleModComponent" and quietly do nothing when either is missing, so a no-op could mean "this car has no
// component" rather than "the game blocks plugins". letilav0/VISE (MIT, plugins/vise-menu/src/scarlett_runtime.cpp)
// shows the game's own functions that resolve the car, find its mod component and read a slot. Calling those
// (read only) says which case it is. Same build only (PE timestamp 1794606036), every call under SEH, nothing
// written, and nothing runs unless the lab file asks.
#include "kerosene.h"

#include <cstring>

namespace vmods {

#if defined(_WIN32) && defined(_MSC_VER)
namespace {
constexpr uint32_t kImageSize = 0x0B06D000u;
constexpr uint64_t kEntityResolveRva = 0x007BA630;  // entity* (const guid16*)
constexpr uint64_t kVehicleResolveRva = 0x00D35050; // CVehicle* (const guid16*)
constexpr uint64_t kModCompRva = 0x04E681D0;        // CVehicleModComponent* (uint32 ecs handle), the one VISE reads through
constexpr uint64_t kModCompC1ERva = 0x04E68150;     // the same component through the ECS accessor
constexpr uint64_t kPartGetRva = 0x01244DC0;        // void (uint32* out, uint32 ecs handle, uint32 slot hash)

using ResolveFn = uint64_t(__fastcall*)(const void*);
using CompFn = uint64_t(__fastcall*)(uint32_t);
using PartGetFn = void(__fastcall*)(uint32_t*, uint32_t, uint32_t);

uint64_t g_base = 0;
int g_state = 0;

bool readable(uint64_t p, size_t n) {
    if (p < 0x10000 || p + n < p) return false;
    MEMORY_BASIC_INFORMATION mi;
    for (uint64_t q = p & ~0xFFFull; q < p + n; q += 0x1000)
        if (!VirtualQuery(reinterpret_cast<void*>(q), &mi, sizeof(mi)) || mi.State != MEM_COMMIT ||
            (mi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(mi.Protect & 0xEE))
            return false;
    return true;
}
bool peek(uint64_t p, void* out, size_t n) {
    if (!readable(p, n)) return false;
    memcpy(out, reinterpret_cast<const void*>(p), n);
    return true;
}
bool executable(uint64_t rva) {
    MEMORY_BASIC_INFORMATION mi;
    return VirtualQuery(reinterpret_cast<void*>(g_base + rva), &mi, sizeof(mi)) && mi.State == MEM_COMMIT &&
           (mi.Protect & (PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY));
}

bool check() {
    if (g_state) return g_state > 0;
    g_state = -1;
    g_base = reinterpret_cast<uint64_t>(getGameBase());
    uint32_t pe = 0, stamp = 0, size = 0;
    if (!g_base || !peek(g_base + 0x3C, &pe, 4) || pe < 0x40 || pe > 0x1000 || !peek(g_base + pe + 8, &stamp, 4) ||
        !peek(g_base + pe + 0x18 + 0x38, &size, 4))
        return false;
    if (stamp != KEROSENE_GAME_BUILD || size != kImageSize) return false;
    for (uint64_t rva : {kEntityResolveRva, kVehicleResolveRva, kModCompRva, kModCompC1ERva, kPartGetRva})
        if (!executable(rva)) return false;
    g_state = 1;
    return true;
}

uint64_t guardedResolve(uint64_t rva, uint64_t a, uint64_t b) {
    alignas(16) uint64_t guid[2] = {a, b};
    __try {
        return reinterpret_cast<ResolveFn>(g_base + rva)(guid);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}
uint64_t guardedComp(uint64_t rva, uint32_t ecs) {
    __try {
        return reinterpret_cast<CompFn>(g_base + rva)(ecs);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}
bool guardedPartGet(uint32_t ecs, uint32_t slot, uint32_t* out) {
    *out = 0;
    __try {
        reinterpret_cast<PartGetFn>(g_base + kPartGetRva)(out, ecs, slot);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *out = 0;
        return false;
    }
}
}  // namespace

bool inspect(const Entity& veh, Info* out) {
    *out = Info{};
    if (!check()) return false;
    out->entity = guardedResolve(kEntityResolveRva, veh.a, veh.b);
    out->vehicle = guardedResolve(kVehicleResolveRva, veh.a, veh.b);
    const uint64_t at = out->vehicle ? out->vehicle : out->entity;
    uint32_t ecs = 0;
    if (at && peek(at + 0x9C, &ecs, 4)) out->ecs = ecs;
    if (out->ecs) {
        out->comp = guardedComp(kModCompRva, out->ecs);
        out->compC1E = guardedComp(kModCompC1ERva, out->ecs);
    }
    return true;
}

bool slot(const Info& info, uint32_t slotHash, uint32_t* out) {
    *out = 0;
    if (!check() || !info.ecs || !info.comp) return false;
    return guardedPartGet(info.ecs, slotHash, out);
}

#else  // the simulator, and builds that aren't MSVC
bool inspect(const Entity&, Info* out) {
    *out = Info{};
    return false;
}
bool slot(const Info&, uint32_t, uint32_t* out) {
    *out = 0;
    return false;
}
#endif

}  // namespace vmods
