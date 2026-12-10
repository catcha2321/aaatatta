// Multiplay - loopback test bot (0.5.0): a dummy peer for one-PC testing.
//
// The bot is an independent UDP endpoint bound to 127.0.0.1 on its own port,
// speaking the ordinary protocol v4 (netproto.h) from its own thread: it
// answers HELLO with WELCOME (issuing a session id), streams SNAPSHOTs at
// 20 Hz, echoes PING as PONG and ACKs EVENTs - the same server-side behaviour
// the real net layer shows as a host, reimplemented small in bot.cpp. The game
// side joins it through the completely ordinary client path (net::startClient
// to 127.0.0.1:<bot port>), so everything on the receiving side of online.cpp -
// interpolation, the walk task, Velocity Assist, the hitbox proxy, damage
// sending, vehicle state, reconnect handling - runs exactly as it does
// against a second PC. No ped is ever touched directly, and this layer never
// calls a game native (it does not even include the hook headers), exactly
// like net.cpp.
//
// Two behaviours:
//   Mirror: the newest SNAPSHOT received from the player is sent back with a
//           +3.0 m lateral (right-hand) offset applied to the position and
//           the vehicle position; everything else (model, velocity, heading,
//           move state, weapon, vehicle block, clock, weather) is copied
//           verbatim, so the dummy walks/drives beside the player doing the
//           same thing. Its model is the player's own - a protagonist model,
//           which is what makes it a Hitbox Proxy test.
//   Patrol: from the first SNAPSHOT received (point A, its heading), the bot
//           walks to a point B 10 m ahead, sprints back to A and stands there
//           for 2 s, repeating. Position, velocity, heading and move state
//           are computed by the bot itself at 20 Hz, at the same speeds the
//           walk-task table uses (walk 1.0 / sprint 3.0 m/s), so the player
//           can stand still and judge the reproduced gait and PvP behaviour.
//
// Log lines (connects, received EVENTs - a Damage EVENT is logged with its
// amount, so a test can be verified in ViceHook.log) are queued here and
// drained by the game thread via pollLog(); this file never logs itself.
#pragma once

#include <cstdint>
#include <string>

#include "netproto.h"

namespace bot {

enum class Mode { Mirror, Patrol };

// Start the bot endpoint on 127.0.0.1:udpPort. Returns false (and sets err)
// when Winsock or the bind fails, or when a bot is already running.
bool start(Mode mode, uint16_t udpPort, std::string* err);

// Stop the bot thread and close its socket. Blocking but bounded (the thread
// polls with a short receive timeout). Safe to call when not running.
void stop();
bool running();
Mode mode();  // meaningful only while running()

// Pop one queued log line (written by the bot thread, read by the game
// thread). Returns false when the queue is empty.
bool pollLog(std::string* out);

}  // namespace bot
