# Multiplay — 2-player online co-op for larp (GTA VI) — MVP 0.1.0

Two PCs, each running its own copy of **larp** (GTA VI, Xbox Series build **1.0.2.1**) with
ViceHook, connect **directly by IP address** and free-roam together: each player sees the
other player's character and the vehicle they are driving, synced over UDP.

Multiplay is based on [Friendzone](https://github.com/Galacticlink/Friendzone) (MIT), which is
itself built on [Kerosene](https://github.com/ACDevkit/Kerosene) (MIT) and the
[ViceHook](https://github.com/0x000NULL/vicehook) SDK. **No patched `larp.exe` is used** —
normal larp + `ViceHook.dll` + `Multiplay.asi` only. No `LARP_TRAINER=1`, no split screen.

## Scope (MVP)

**In:** host / join-by-IP, one remote player character + their current vehicle reproduced in
your game, on-foot and driving sync (hybrid interpolation, see below), player name over the
remote character's head, a map blip for the remote player, ping + distance display,
disconnect / 10 s timeout cleanup.

**Out (by design):** NPCs and traffic, mission progress, shooting / damage sync (weapons are
visual only), physics-accurate collisions between the two players' vehicles, riding as a
passenger in the *other* player's car (each vehicle is reproduced independently), NAT
traversal (use a LAN or a virtual LAN such as Tailscale), 3+ players, voice.

## How sync works

- Winsock2 **UDP**, no external libraries. Snapshots at **20 Hz** (~120 bytes: position,
  velocity derived from position deltas — this game build has no `GET_ENTITY_VELOCITY`
  native — rotation, heading, weapon hash, move state, and the vehicle block when driving).
- Reliable **EVENT** packets (model change / enter / exit vehicle / respawn / bye) use
  ACK + retransmit, at most 3 sends.
- All socket work runs on a dedicated net thread; game natives are only ever called from the
  script fiber (`online::tick`), with received snapshots handed over through a
  mutex-guarded double buffer. Entity creation goes through the worker fiber (`jobs::post`).
- Reproduction: the remote ped is a locally spawned ped (same setup as the base mod's local
  co-op Player 2: mission entity, law flags stripped, 400 HP). With PvP off it joins your
  relationship group, ignores events and is invincible; with PvP on it is made a neutral,
  targetable ped instead (see the PvP section below). The ped is only kept within **180 m** of
  you (removed past **200 m**, where its area may not be loaded and it would fall through
  the ground; the map blip keeps following the peer's position meanwhile). A per-tick
  watch respawns it if the game despawns it or it falls out of the world. If the peer's
  model does not load within 2 s, the ped is built from **your own model** as a fallback
  (the failed key is logged to `ViceHook.log` and not retried until the peer's model
  changes). The menu's **RemotePed** row shows the ped's existence, handle, model key,
  distance and spawn state for debugging. On foot the default **Animated** movement
  (`move_mode=0`) is the original 0.1.0 hybrid, restored in 0.1.8: the ped
  walks/runs itself to the interpolated target with `TASK_GO_TO_COORD_ANY_MEANS` —
  the exact call the base mod's local co-op walks its second player with — at a
  task speed taken from the peer's move state (walk 1.0 / run 2.0 / sprint 3.0 m/s),
  reissued when the target moved 0.4 m or every 0.4 s; only an error over 3 m is
  snapped, with `SET_ENTITY_COORDS_NO_OFFSET` so the Z stays exact, and a stopped
  peer (speed under 0.15 m/s, error under 0.4 m) is halted with a one-time task
  clear. The alternative **Direct Lerp** mode
  (`move_mode=1`) places the ped on the interpolated position every frame instead —
  exact, but it slides with no walking animation. Vehicles are placed by rotation + velocity with
  **dead reckoning** (extrapolation capped at 250 ms), snapping past 5 m of error. All
  heading/rotation interpolation is **shortest-angle** (wrapped, so crossing 0°/360° never
  spins the long way around).
- When the other player gets out of a car, the reproduced vehicle is **deleted** (keeping it
  would leave a diverging duplicate once they drive off in their own game).

## Building

### Locally (Windows)

1. Install Visual Studio 2022 (or Build Tools) with the **Desktop development with C++**
   workload.
2. Run `build.bat`. It produces `build\Multiplay.asi` (MSVC, `/std:c++17`, links
   `ViceHook.lib` generated from `sdk\vicehook\ViceHook.def`, plus `ws2_32.lib`).

### CI (GitHub Actions)

`.github/workflows/build.yml` (windows-2022) builds the `.asi`, builds and **runs** the net
loopback test, fetches ViceHook (next section), stages the install layout and uploads it as
the **`multiplaymod-mvp`** artifact.

## ViceHook.dll — where it comes from (pinned)

`sdk/vicehook` in this repository contains only the SDK (headers + `ViceHook.def`); the DLL
source is not included, so the DLL cannot be built from this repository. The DLL is
therefore taken from the **official Kerosene release**, pinned exactly:

- Release: Kerosene **v0.10.0-alpha**, file `Kerosene-0.10.0-alpha-larp.zip`
- URL: <https://github.com/ACDevkit/Kerosene/releases/download/v0.10.0-alpha/Kerosene-0.10.0-alpha-larp.zip>
- SHA-256: `f744fc508268ba6d8e7d875f1c4e5b081852be67b29f5144a224059421a824fc`

CI downloads that zip, **fails the job if the SHA-256 does not match**, and extracts
`mods\ViceHook.dll` and `bin\xinput1_4.dll` (ViceHook's larp loader) from it. The DLLs are
**not committed to this repository**. The Friendzone redistribution of these binaries is
deliberately not used (it is not verifiable from source).

## Install (from the CI artifact)

The artifact is staged as:

```
bin\xinput1_4.dll        (ViceHook's larp loader, from the pinned Kerosene release)
mods\ViceHook.dll        (from the pinned Kerosene release)
mods\Multiplay.asi       (built from this repository)
mods\Multiplay\          (the data files + online.ini template)
```

Copy the artifact's `bin` and `mods` folders into your larp folder as-is — no renaming
anywhere. The mod's data folder is `mods\Multiplay\` (`util::dataDir()` returns exactly
that), and its settings, model lists and `online.ini` all live there. If you installed an
earlier MVP build whose data lived in `mods\Kerosene\`, the mod moves that folder to
`mods\Multiplay\` on first start, so your settings and `online.ini` carry over.

Final layout inside the larp folder:

```
bin\xinput1_4.dll
mods\ViceHook.dll
mods\Multiplay.asi
mods\Multiplay\           (data files; online.ini is created/updated here by the menu)
```

Start the game as usual (`series-x.cmd`). Press **F5** for the menu.

## Playing

1. Both players install as above and start the game.
2. Player 1: **F5 → Online Co-op → Host (Port)** (default UDP **27450**). Allow the port in
   Windows Firewall when asked (or add a UDP inbound rule for 27450).
3. Player 2: **F5 → Online Co-op → Join IP**, type `host-ip:27450`
   (e.g. `192.168.1.20:27450` on a LAN, or the host's `100.x.y.z` Tailscale address).
4. The Status row shows the session state, the other player's name, distance and ping.
   The other player's name also floats over their character, and they get a friendly blip
   on your map.
5. **Disconnect** removes the other player's character and vehicle from your game. If no
   packets arrive for 5 s a warning is shown; after 10 s the session disconnects itself.

**Time of day:** the host's clock is the authority. Every snapshot carries the sender's
game clock, and the client matches the host's time of day as soon as it connects, then
re-syncs only when the drift reaches a game minute (never per frame, so shadows and
lighting don't flicker). The host never takes the client's clock. Turn it off with
**Online Co-op → Sync Time** (on by default, `sync_time` in `online.ini`).

**Weather:** also host-authoritative, the same way. Snapshots carry the sender's
weather, and the client applies the host's weather on connect and whenever it changes
(never per frame). Turn it off with **Online Co-op → Sync Weather** (on by default,
`sync_weather` in `online.ini`).

**PvP:** on by default (**Online Co-op → PvP Mode**, `pvp_mode` in `online.ini`). With
PvP on, the other player's character is a normal, damageable ped in your game (it does
not join your relationship group), its attack animations are played back when its owner
fights (melee swings via the game's combat task, gunfire as a visual bullet effect), and
damage *you* deal to it is sent to the other player as a reliable event and applied to
their own player - environmental damage (traffic, falls, NPCs) is not forwarded. Turn
PvP off and the character is friendly and invincible again. The separate **Remote
Player Invincible** toggle (off by default, `remote_invincible`) adds invincibility on
top: the reproduced player is invincible exactly when that toggle is on *or* PvP Mode
is off. Note there is no forced hit-reaction/ragdoll on the receiving side - this build's
native list has no `SET_PED_TO_RAGDOLL`-style native - so a synced hit only changes
health.

Since 0.1.6, PvP on also runs an explicit **friendly-lock washout** on the reproduced
ped at spawn (and on every PvP toggle, which rebuilds the ped): it is removed from
your ped group (`REMOVE_PED_FROM_GROUP`), its relationship group *and* default group
are overwritten with the neutral civilian group `CIVMALE`, non-temporary events are
un-blocked, and damage/ragdoll are explicitly allowed (`SET_ENTITY_CAN_BE_DAMAGED`,
`SET_PED_CAN_RAGDOLL`). This is needed because the base spawn setup otherwise leaves
the ped a protected friendly (your relationship group, events blocked) that cannot be
targeted or grappled. There is **no friendly-fire switch to flip instead**: this
build's native list has no `SET_CAN_ATTACK_FRIENDLY`, no
`NETWORK_SET_FRIENDLY_FIRE_OPTION`, and no `SET_PED_CAN_BE_TARGETTED(_BY_PLAYER)` —
making the remote ped itself neutral and damageable is the whole mechanism. The
before/after group hashes and the ped's relation to you are written to `ViceHook.log`
(`online: pvp unlock: ...`) on every spawn. Whether the protagonist models (Jason /
Lucia) carry an extra hard lock beyond their relationship group cannot be decided
from code; if the log shows the ped's original group already equalled yours, the
overwrite above is the fix — if it still cannot be targeted with a neutral group,
check that log line and report it.

The 0.1.6 field test did report back: the unlock log showed the group read-back
*unchanged* by the overwrite (the ped kept its own group, neither yours nor
`CIVMALE`), so since 0.1.7 the groups are also **re-checked every second** while
PvP is on: on drift from `CIVMALE` they are re-applied and read back in the same
tick, logged as `online: pvp group upkeep: ...` — sparingly (a new drift value, a
change in whether the set sticks, then at most every 10 s). The read-back wording
separates the two remaining explanations: "the re-apply took, so the game had
restored it" versus "the set does not stick on this ped".

For the model question there is a dedicated test switch, **Force Generic Ped
Model** (menu, off by default, `force_generic_model`): while it is on, the other
player's character is built from an **ordinary citizen model** instead of the
model they actually use. The citizen key is never guessed — it is read at runtime
from a real NPC near you once you are connected (and logged to `ViceHook.log`).
If the other player becomes targetable with this on, the lock belongs to their
model (e.g. a protagonist model); if nothing changes, the lock is not about the
model. It is a diagnostic aid, not a gameplay feature.

## Testing

- **Net layer only (one PC, no game):** `tests\netloop\build_net_test.bat` builds
  `build\net_test.exe` from `src\net.cpp` + `tests\netloop\net_test.cpp` and runs it. One
  endpoint is the real net layer as a client; the other is a hand-rolled raw-socket host in
  the same process. It verifies the HELLO→WELCOME handshake, session adoption, snapshot
  sequence numbers both ways (stale sequences are dropped), the clock / weather / combat
  snapshot fields, EVENT/ACK (no retransmit after ACK), the Damage EVENT, PING/PONG and
  BYE. CI runs this on every build.
- **In game:** you need **two PCs** (or two machines on a LAN / Tailscale) — one hosts, one
  joins, as above. Running two game windows on one PC is **not** supported or guaranteed
  (one `.asi` per game process; larp/GPU constraints), and is not a substitute for the
  two-machine test.

## online.ini

Live copy: `larp\mods\Multiplay\online.ini` (a template also sits at the repository root and
in the artifact). Keys:

| Key | Meaning | Default |
|---|---|---|
| `name` | Your player name, shown over your character on the other PC | `Player` |
| `host_port` | UDP port used by **Host (Port)** | `27450` |
| `join_ip` / `join_port` | Last join target (the Join dialog's initial value) | `10.12.24.233` / `27450` |
| `remote_invincible` | `1`: the reproduced player takes no damage in your game. Effective invincibility is this OR PvP Mode off | `0` (since 0.1.5) |
| `interp_delay_ms` | Receive-side interpolation delay | `100` |
| `move_mode` | `0`: Animated (Task) — the game walks/runs the reproduced player to the synced position (the 0.1.0 task hybrid, restored in 0.1.8; a snap only corrects a drift over 3 m), `1`: Direct Lerp (placed on the interpolated position every frame; smooth and exact, but slides with no walking animation) | `0` (Animated) |
| `sync_time` | `1`: the client matches the host's time of day (on connect, then whenever the drift reaches a game minute) | `1` |
| `sync_weather` | `1`: the client matches the host's weather (on connect, then whenever it changes) | `1` |
| `pvp_mode` | `1`: players can fight and damage each other; attack animations and damage are synced | `1` |
| `force_generic_model` | `1`: test aid — build the other player's character from an ordinary citizen model found nearby instead of their actual model (isolates a model-specific target lock, e.g. protagonist models) | `0` |

## Notes / known limits of the MVP

- Only game build 1.0.2.1 (PE timestamp 1794606036) is targeted, like the base mod.
- The base mod's **local** co-op (second controller, split screen) is disabled in the menu
  and not ticked: it depends on a patched larp shared page that normal larp does not have.
  Its code remains in `src/coop.cpp` as the reference the online reproduction is built on.
- The rest of the Friendzone/Kerosene menu (player, vehicles, weapons, world, …) is intact
  and works as in the base mod.
- Two-machine gameplay was field-tested on 0.1.0 (connect + basic sync OK). 0.1.1 fixes
  the drift / never-stops issues found there (stop deadzone, slower task reissue, tighter
  snap, optional Direct Lerp mode, sync debug in the Status row). 0.1.2 fixes the remote
  player vanishing (per-tick survival watch + auto-respawn, 180 m / 200 m spawn-range
  gating with a blip-only mode beyond it, and a fallback model when the peer's model
  fails to load, plus a RemotePed debug row). 0.1.3 fixes the stuttery, warp-like
  movement and the ~1 m float-then-fall on every snap: all coordinate placement in the
  online reproduction now uses `SET_ENTITY_COORDS_NO_OFFSET` (the old `SET_ENTITY_COORDS`
  path added a feet-based offset to centre coordinates), snapshots extrapolate by
  velocity (max 250 ms) instead of freezing at the newest sample, and Direct Lerp is
  the default movement mode. 0.1.4 adds host-authoritative time-of-day sync (protocol
  v2: snapshots carry the sender's clock; the client syncs on connect and re-syncs at
  60 game-seconds of drift; **both sides must run 0.1.4+** - the protocol version
  changed, so a 0.1.3 client cannot join a 0.1.4 host). 0.1.5 adds host-authoritative
  weather sync and PvP (attack-animation playback and damage sync; PvP Mode on and
  Remote Player Invincible off by default), and raises the protocol to **v3 -
  both sides must run 0.1.5**; a 0.1.4-or-older build cannot join a 0.1.5 session.
  0.1.6 (protocol unchanged, still v3) replaces the on-foot Hybrid Task mode with the
  new **Animated (Task)** mode as the default — the ped walks/runs with its own gait
  to a predicted point instead of sliding under per-frame placement — and adds the
  PvP friendly-lock washout described above (a field test had shown the other player
  stuck as an untargetable friendly). 0.1.7 (protocol unchanged, still v3) reverts
  the Animated walk task from `TASK_GO_STRAIGHT_TO_COORD` — which never moved the
  ped in the field, leaving it standing still until the 1.5 m correction warped it —
  back to `TASK_GO_TO_COORD_ANY_MEANS`, the call the base mod's local co-op walks
  its second player with, keeping the stop deadzone / reissue discipline on top;
  and, because the 0.1.6 field log showed the relationship-group overwrite not
  sticking (read-back unchanged), it adds the per-second group upkeep and the
  **Force Generic Ped Model** diagnostic toggle described above. 0.1.8 (protocol
  unchanged, still v3) restores the Animated on-foot movement to the 0.1.0 build's
  implementation verbatim — in the field its gait felt the most natural — keeping
  only three later fixes on top: the snap uses `SET_ENTITY_COORDS_NO_OFFSET`
  (no more floating after a warp), the stop is velocity-based with a one-time
  task clear (no more shuffling after the peer stops), and the existence watch /
  range gating / model fallback lifecycle stays in place. All still need a two-machine
  re-check; the CI-verified parts are the build and the net-layer loopback test.
- Note for existing installs: if your `mods\Multiplay\online.ini` already contains a
  `move_mode=1` line (written by 0.1.3–0.1.5, when Direct Lerp was the default), the
  new Animated default does not apply - switch it in the menu (Online Co-op →
  Movement Mode) or delete that line.

## Credits and licence

Multiplay is a derivative of Friendzone by Julio and the Kerosene contributors, built on
Kerosene by ACDevkit and the Kerosene contributors, and on the ViceHook SDK by 0x000NULL.
Native names/signatures come from ScriptHook VI's GTA VI NativeDB (CC BY 4.0) via ViceHook's
`natives.h`. See `LICENSE` (MIT) and `release/THIRD-PARTY.txt` for the full credits, which
carry their own terms. Not affiliated with Rockstar Games or Take-Two. Story mode only;
this repository contains no game files.
