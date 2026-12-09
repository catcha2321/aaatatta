// Kerosene - the wallet: read and change story-mode cash through the game's own inventory code.
//
// Why this and not a native: GTA VI has no MONEY:: natives, SET_PED_MONEY writes a separate 16-bit carried-cash
// field, and scanning memory for the wallet froze the game (research\cash\NOTES.md). The balance is an int64 on
// the player's cash inventory item. Two open projects found how to reach that item without scanning: ask the game
// itself, by walking the player's inventory with the game's own functions, then write the one number.
//   KillianG/gta6-mod-sdk, src/game/wallet.cpp (MIT)   - the walk, the item checks, the HUD update call
//   letilav0/VISE, plugins/vise-menu/src/scarlett_runtime.cpp (MIT) - the same item and RVAs, and the bucket hashes
// Both are for this exact build (PE timestamp 0x6AF783D4 = 1794606036, Xbox Series 1.0.2.1), and so is this file.
//
// What keeps it from hurting anything:
//  - nothing is called unless the image has this build's timestamp and size, AND the first bytes of every game
//    function used match what the two projects recorded;
//  - every call into the game and every raw read is under SEH, and a fault switches the feature off for the session;
//  - the item is checked before anything is written (its definition's type hash is the cash item, the balance is
//    plausible), and the write is read back;
//  - nothing here runs until you press a menu row (or a lab command). No hooks, no scanning, no timer.
// The cash on the HUD redraws on the next real purchase; the game's own bookkeeping (the four balance getters)
// is re-read after a write and the HUD's "wallet updated" message is posted, as the game's own handler does.
#include "kerosene.h"

#include <algorithm>
#include <cstddef>
#include <cstring>

namespace wallet {

const char* text(Result r) {
    switch (r) {
        case Result::Ok: return "ok";
        case Result::Unsupported: return "not available on this game build";
        case Result::NoPlayer: return "no player character right now";
        case Result::NotReady: return "the inventory isn't ready yet";
        case Result::NoCashItem: return "no cash item in your wallet (it may be empty at $0): get some money any normal way first";
        case Result::Invalid: return "that amount can't be applied (it has to leave at least $1)";
        case Result::AtLimit: return "already full (the wallet holds at most $20,000)";
        case Result::Faulted: return "the game code faulted; cash editing is off until you restart";
    }
    return "?";
}

#if defined(_WIN32) && defined(_MSC_VER)
namespace {
constexpr uint32_t kImageSize = 0x0B06D000u;
constexpr uint32_t kMoneyItem = 0x7C407083u;      // joaat("currency_cash"): the item's type
constexpr uint32_t kBucketHash[3] = {0x96F2DE61u, 0x545AA73Au, 0xA1768710u};  // wallet, bank, stash (VISE's PATHSET_PLAYER_CURRENCY[_BANK|_STASH])
constexpr uint64_t kQtyOff = 0x18, kDefOff = 0x38, kDefHashOff = 0x08;  // item: int64 quantity, -> definition, whose +8 is the type
constexpr uint64_t kInfoRva = 0x0AB56E38;         // the local player's physical entity; +0x9C is its ped handle
constexpr uint64_t kPedHandleOff = 0x9C;
constexpr uint64_t kEntityFromHandleRva = 0x050AB0D0;  // entity* (uint32 handle)
constexpr uint64_t kBankRva = 0x00B7C910, kStashRva = 0x00B7C990, kCashRva = 0x00B7C9E0, kTotalRva = 0x00B7CA30;  // int64 ()
constexpr uint64_t kReadyRva = 0x00129270;        // uint32 (uint32 ped[+0x0C], uint64 ped[+0x10]): the inventory is usable
constexpr uint64_t kCurrencyDefRva = 0x03338D40;  // void* (uint32 currency hash)
constexpr uint64_t kForEachRva = 0x02EB7360;      // void (ped, currency definition, callback*)
constexpr uint64_t kItemLookupRva = 0x02EB6CA0;   // item* (items, uint16 count, uint32 type, uint32 variant)
constexpr uint64_t kCopy16Rva = 0x008D04C0, kNoopRva = 0x00004380;  // the game's in-place callback copy / destroy
constexpr uint64_t kHudRva = 0x00B7CA60;          // void (int64 total, cash, stash, bank): the HUD's "wallet updated"
constexpr int64_t kMaxCash = 2000000000LL;        // clear of any 32-bit arithmetic on the HUD side

struct Sig { uint32_t rva; uint8_t b[12]; };
const Sig kSigs[] = {
    {uint32_t(kHudRva), {0x48, 0x83, 0xEC, 0x48, 0x48, 0x8D, 0x44, 0x24, 0x40, 0x4C, 0x8D, 0x5C}},
    {uint32_t(kBankRva), {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x05, 0x1D, 0xA5, 0xFD, 0x09, 0x48}},
    {uint32_t(kStashRva), {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x05, 0x9D, 0xA4, 0xFD, 0x09, 0x48}},
    {uint32_t(kCashRva), {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x05, 0x4D, 0xA4, 0xFD, 0x09, 0x48}},
    {uint32_t(kTotalRva), {0x48, 0x83, 0xEC, 0x28, 0x48, 0x8B, 0x05, 0xFD, 0xA3, 0xFD, 0x09, 0x48}},
    {uint32_t(kReadyRva), {0x48, 0x89, 0xD0, 0x48, 0x85, 0xD2, 0x74, 0x0A, 0x89, 0xCA, 0x48, 0x89}},
    {uint32_t(kCurrencyDefRva), {0x56, 0x48, 0x8B, 0x05, 0x58, 0xE8, 0x87, 0x07, 0x48, 0x85, 0xC0, 0x74}},
    {uint32_t(kForEachRva), {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x81, 0xEC, 0xF8, 0x00, 0x00, 0x00}},
    {uint32_t(kItemLookupRva), {0x56, 0x57, 0x66, 0x85, 0xD2, 0x74, 0x6D, 0x0F, 0xB7, 0xD2, 0xC1, 0xE2}},
    {uint32_t(kCopy16Rva), {0x48, 0x85, 0xC9, 0x74, 0x08, 0xC5, 0xF8, 0x10, 0x02, 0xC5, 0xF8, 0x11}},
    {uint32_t(kNoopRva), {0xC3, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC, 0xCC}},
    {uint32_t(kEntityFromHandleRva), {0x48, 0x83, 0xEC, 0x28, 0xE8, 0x17, 0x00, 0x00, 0x00, 0x48, 0x85, 0xC0}},
};

using BalanceFn = int64_t(__fastcall*)();
using ReadyFn = uint32_t(__fastcall*)(uint32_t id, uint64_t storage);
using CurrencyDefFn = void*(__fastcall*)(uint32_t hash);
using ForEachFn = void(__fastcall*)(uint64_t owner, void* definition, void* callback);
using ItemLookupFn = uint64_t(__fastcall*)(uint64_t items, uint16_t count, uint32_t type, uint32_t variant);
using HudFn = void(__fastcall*)(int64_t total, int64_t cash, int64_t stash, int64_t bank);
using EntityFn = uint64_t(__fastcall*)(uint32_t handle);

// The game's in-place callback object: a 0x50-byte buffer whose payload starts at the first 16-byte boundary,
// then invoke / copy / destroy pointers. invoke(payload, element, variant) returns nonzero to keep going.
struct alignas(16) Callback {
    void* payload[10];
    void* invoke;
    void* copy;
    void* destroy;
};
static_assert(offsetof(Callback, invoke) == 0x50, "callback layout");
static_assert(offsetof(Callback, destroy) == 0x60, "callback layout");

struct Scan {
    ItemLookupFn lookup;
    uint32_t count;
    uint64_t items[8];
};

uint64_t g_base = 0;
int g_state = 0;  // 0 not checked, 1 usable, -1 not usable
bool g_faulted = false;
std::string g_why;

bool readable(uint64_t p, size_t n) {
    if (p < 0x10000 || p + n < p) return false;
    MEMORY_BASIC_INFORMATION mi;
    for (uint64_t q = p & ~0xFFFull; q < p + n; q += 0x1000)
        if (!VirtualQuery(reinterpret_cast<void*>(q), &mi, sizeof(mi)) || mi.State != MEM_COMMIT ||
            (mi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(mi.Protect & 0xEE))
            return false;
    return true;
}
bool writable(uint64_t p, size_t n) {
    if (p < 0x10000 || p + n < p) return false;
    MEMORY_BASIC_INFORMATION mi;
    for (uint64_t q = p & ~0xFFFull; q < p + n; q += 0x1000)
        if (!VirtualQuery(reinterpret_cast<void*>(q), &mi, sizeof(mi)) || mi.State != MEM_COMMIT ||
            (mi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) || !(mi.Protect & (PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY)))
            return false;
    return true;
}
bool peek(uint64_t p, void* out, size_t n) {
    if (!readable(p, n)) return false;
    memcpy(out, reinterpret_cast<const void*>(p), n);
    return true;
}

// Is this the build the addresses are for, and does every function start with the bytes recorded for it?
bool check() {
    if (g_state) return g_state > 0;
    g_state = -1;
    g_base = reinterpret_cast<uint64_t>(getGameBase());
    uint32_t pe = 0, stamp = 0, size = 0;
    if (!g_base || !peek(g_base + 0x3C, &pe, 4) || pe < 0x40 || pe > 0x1000 || !peek(g_base + pe + 8, &stamp, 4) ||
        !peek(g_base + pe + 0x18 + 0x38, &size, 4)) {
        g_why = "the game image can't be read";
        return false;
    }
    if (stamp != KEROSENE_GAME_BUILD || size != kImageSize) {
        g_why = util::fmt("needs game build 1.0.2.1 (this one is %08X)", stamp);
        return false;
    }
    for (const Sig& s : kSigs) {
        uint8_t now[12] = {};
        if (!peek(g_base + s.rva, now, 12) || memcmp(now, s.b, 12) != 0) {
            g_why = util::fmt("the game's code at %08X isn't the expected one", s.rva);
            util::log("wallet: locked: the bytes at RVA %08X don't match", s.rva);
            return false;
        }
    }
    g_state = 1;
    util::log("wallet: bound (image %llX)", static_cast<unsigned long long>(g_base));
    return true;
}

// ---- guarded calls into the game. No C++ objects live in these functions (SEH rules). ---------------------
bool guardedBalance(uint64_t rva, int64_t* out) {
    __try {
        *out = reinterpret_cast<BalanceFn>(g_base + rva)();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool guardedHud(int64_t total, int64_t cash, int64_t stash, int64_t bank) {
    __try {
        reinterpret_cast<HudFn>(g_base + kHudRva)(total, cash, stash, bank);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

bool guardedPed(uint64_t* out) {
    *out = 0;
    __try {
        const uint64_t info = *reinterpret_cast<const uint64_t*>(g_base + kInfoRva);
        if (!info) return false;
        const uint32_t handle = *reinterpret_cast<const uint32_t*>(info + kPedHandleOff);
        if (!handle) return false;
        *out = reinterpret_cast<EntityFn>(g_base + kEntityFromHandleRva)(handle);
        return *out != 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *out = 0;
        return false;
    }
}

uint32_t __fastcall collectItem(void* payload, uint64_t element, uint32_t variant) {
    Scan* scan = *static_cast<Scan**>(payload);
    const uint64_t list = *reinterpret_cast<const uint64_t*>(element + 0x08);
    const uint16_t count = *reinterpret_cast<const uint16_t*>(element + 0x10);
    const uint64_t item = scan->lookup(list, count, kMoneyItem, variant);
    if (item && scan->count < 8) scan->items[scan->count++] = item;
    return 1;
}

// 0 ok, 1 inventory not ready, 2 currency unknown, 3 fault.
int guardedCollect(uint64_t ped, uint32_t bucketHash, Scan* scan) {
    __try {
        const uint32_t id = *reinterpret_cast<const uint32_t*>(ped + 0x0C);
        const uint64_t storage = *reinterpret_cast<const uint64_t*>(ped + 0x10);
        if (!reinterpret_cast<ReadyFn>(g_base + kReadyRva)(id, storage)) return 1;
        void* def = reinterpret_cast<CurrencyDefFn>(g_base + kCurrencyDefRva)(bucketHash);
        if (!def) return 2;
        Callback cb{};
        cb.payload[0] = scan;
        cb.invoke = reinterpret_cast<void*>(&collectItem);
        cb.copy = reinterpret_cast<void*>(g_base + kCopy16Rva);
        cb.destroy = reinterpret_cast<void*>(g_base + kNoopRva);
        reinterpret_cast<ForEachFn>(g_base + kForEachRva)(ped, def, &cb);
        return 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 3;
    }
}

bool guardedWrite64(uint64_t address, int64_t value) {
    __try {
        *reinterpret_cast<volatile int64_t*>(address) = value;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

Result faulted(const char* where) {
    g_faulted = true;
    util::log("wallet: %s faulted; cash editing is off for this session", where);
    return Result::Faulted;
}

// Add `v` to a bucket (absolute = false) or make it exactly `v` (absolute = true). `before` / `after` are what the game's own getter
// reports (cash for the wallet, bank for BuckMe, whose total counts every bank stack); the wallet is held to kWalletCap, bank to kBuckMeCap.
Result apply(Bucket bucket, bool absolute, int64_t v, int64_t* beforeOut, int64_t* afterOut) {
    if (g_faulted) return Result::Faulted;
    if (!check()) return Result::Unsupported;
    if (v < 1) return Result::Invalid;  // never ask for 0: the game may delete an emptied item, and then there is nothing left to change
    const bool isWallet = bucket == Bucket::Wallet;
    const int64_t limit = isWallet ? kWalletCap : kBuckMeCap;
    if (v > limit && absolute) v = limit;

    uint64_t ped = 0;
    if (!guardedPed(&ped)) return Result::NoPlayer;
    Scan scan{};
    scan.lookup = reinterpret_cast<ItemLookupFn>(g_base + kItemLookupRva);
    const int walked = guardedCollect(ped, kBucketHash[int(bucket)], &scan);
    if (walked == 3) return faulted("the inventory walk");
    if (walked != 0) return Result::NotReady;
    if (scan.count == 0) return Result::NoCashItem;

    // Every stack must be what we think it is before a byte is written.
    int64_t q[8] = {};
    for (uint32_t k = 0; k < scan.count; ++k) {
        uint64_t def = 0;
        uint32_t type = 0;
        if (!peek(scan.items[k] + kDefOff, &def, 8) || !def || !peek(def + kDefHashOff, &type, 4) || type != kMoneyItem ||
            !peek(scan.items[k] + kQtyOff, &q[k], 8) || q[k] < 0 || q[k] > 1000000000000LL) {
            util::log("wallet: blocked: a cash item failed its checks (type %08X)", type);
            return Result::Invalid;
        }
    }
    int64_t qty = q[0], sum = 0;
    for (uint32_t k = 0; k < scan.count; ++k) sum += q[k];
    // What the bucket holds now, as the game counts it: the game's own getter for the wallet and for bank (it sums every stack,
    // and for bank also counts a little the stacks don't hold), so "set" ends with the game showing exactly the amount.
    int64_t now = qty, extra = 0;
    if (isWallet && !guardedBalance(kCashRva, &now)) return faulted("the balance getter");
    if (!isWallet && bucket == Bucket::Bank) {
        if (!guardedBalance(kBankRva, &now)) return faulted("the balance getter");
        extra = now - sum;  // not in any stack; left alone
    }
    if (beforeOut) *beforeOut = now;

    if (!absolute && now >= limit) return Result::AtLimit;
    int64_t target = absolute ? v : now + v;
    if (target > limit) target = limit;
    // Change the first stack by the difference. Bank (BuckMe plus any savings stack): when "set" is below what the other stacks
    // hold, they are lowered too (each keeps at least 1) so the total the game shows is the amount.
    int64_t nq[8] = {};
    for (uint32_t k = 0; k < scan.count; ++k) nq[k] = q[k];
    int64_t delta = target - now;
    if (delta >= 0 || isWallet) {
        nq[0] = qty + delta;
        if (nq[0] < 1) return Result::Invalid;  // would empty the stack (the game may delete it) or take away more than it holds
    } else {
        int64_t cut = -delta;
        for (int k = int(scan.count) - 1; k >= 0 && cut > 0; --k) {
            const int64_t take = std::min(nq[k] - 1, cut);
            if (take > 0) { nq[k] -= take; cut -= take; }
        }
        if (cut > 0) return Result::Invalid;
    }
    for (uint32_t k = 0; k < scan.count; ++k) {
        if (nq[k] == q[k]) continue;
        if (!writable(scan.items[k] + kQtyOff, 8) || !guardedWrite64(scan.items[k] + kQtyOff, nq[k])) return faulted("the balance write");
    }
    const int64_t newQty = nq[0];

    int64_t after = newQty, cash = -1, bank = 0, stash = 0, total = 0;
    bool hud = false;
    if (guardedBalance(kCashRva, &cash) && guardedBalance(kBankRva, &bank) && guardedBalance(kStashRva, &stash) &&
        guardedBalance(kTotalRva, &total)) {
        if (isWallet) after = cash;
        else if (bucket == Bucket::Bank) after = bank;
        // The "wallet updated" message is only posted for the wallet. After a bank change the screens showed about double the
        // balance (2026-12-05) while the game's getters read it right; the message is the suspect, so the bank is left to the game.
        if (isWallet) hud = guardedHud(total, cash, stash, bank);
    }
    if (afterOut) *afterOut = after;
    std::string stacks;  // every stack of this container, first one is the one changed (BuckMe is the first Bank stack)
    for (uint32_t i = 0; i < scan.count; ++i) {
        int64_t sq = -1;
        peek(scan.items[i] + kQtyOff, &sq, 8);
        stacks += (i ? "," : "") + std::to_string(sq);
    }
    util::log("wallet: %s %s %lld: %u item(s) [%s], stack %lld -> %lld; game cash %lld bank %lld stash %lld total %lld; HUD message %s",
              isWallet ? "wallet" : (bucket == Bucket::Bank ? "bank" : "stash"), absolute ? "set" : "add", static_cast<long long>(v), scan.count,
              stacks.c_str(), static_cast<long long>(qty), static_cast<long long>(newQty), static_cast<long long>(cash), static_cast<long long>(bank),
              static_cast<long long>(stash), static_cast<long long>(total), hud ? "posted" : "not posted");
    if ((isWallet || bucket == Bucket::Bank) && after != target) util::log("wallet: the game reports %lld, not the %lld that was written", static_cast<long long>(after), static_cast<long long>(target));
    return Result::Ok;
}
}  // namespace

bool supported(std::string* why) {
    if (g_faulted) {
        if (why) *why = "switched off after a fault";
        return false;
    }
    const bool ok = check();
    if (!ok && why) *why = g_why;
    return ok;
}

Result read(int64_t* cash) {
    if (g_faulted) return Result::Faulted;
    if (!check()) return Result::Unsupported;
    int64_t v = 0;
    uint64_t ped = 0;
    if (!guardedPed(&ped)) return Result::NoPlayer;
    if (!guardedBalance(kCashRva, &v)) return faulted("the balance getter");
    if (cash) *cash = v;
    return Result::Ok;
}

Result readBucket(Bucket bucket, int64_t* quantity, int* stacks) {
    if (g_faulted) return Result::Faulted;
    if (!check()) return Result::Unsupported;
    uint64_t ped = 0;
    if (!guardedPed(&ped)) return Result::NoPlayer;
    Scan scan{};
    scan.lookup = reinterpret_cast<ItemLookupFn>(g_base + kItemLookupRva);
    const int walked = guardedCollect(ped, kBucketHash[int(bucket)], &scan);
    if (walked == 3) return faulted("the inventory walk");
    if (walked != 0) return Result::NotReady;
    if (stacks) *stacks = static_cast<int>(scan.count);
    if (scan.count == 0) return Result::NoCashItem;
    uint64_t def = 0;
    uint32_t type = 0;
    int64_t qty = 0;
    if (!peek(scan.items[0] + kDefOff, &def, 8) || !def || !peek(def + kDefHashOff, &type, 4) || type != kMoneyItem ||
        !peek(scan.items[0] + kQtyOff, &qty, 8) || qty < 0)
        return Result::Invalid;
    if (quantity) *quantity = qty;
    return Result::Ok;
}

Result balances(int64_t out[4]) {
    if (g_faulted) return Result::Faulted;
    if (!check()) return Result::Unsupported;
    static const uint64_t kRvas[4] = {kCashRva, kBankRva, kStashRva, kTotalRva};
    for (int i = 0; i < 4; ++i) {
        out[i] = 0;
        if (!guardedBalance(kRvas[i], &out[i])) return faulted("the balance getter");
    }
    return Result::Ok;
}

Result add(int64_t amount, int64_t* before, int64_t* after, Bucket bucket) { return apply(bucket, false, amount, before, after); }
Result set(int64_t value, int64_t* before, int64_t* after, Bucket bucket) { return apply(bucket, true, value, before, after); }

#else  // the simulator, and builds that aren't MSVC: nothing to call
bool supported(std::string* why) {
    if (why) *why = "needs the MSVC build on Windows";
    return false;
}
Result readBucket(Bucket, int64_t*, int*) { return Result::Unsupported; }
Result balances(int64_t*) { return Result::Unsupported; }
Result read(int64_t*) { return Result::Unsupported; }
Result add(int64_t, int64_t*, int64_t*, Bucket) { return Result::Unsupported; }
Result set(int64_t, int64_t*, int64_t*, Bucket) { return Result::Unsupported; }
#endif

}  // namespace wallet
