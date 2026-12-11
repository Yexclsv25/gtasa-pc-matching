# GTA SA Port 1.0.9-coop — play over the internet with a room code

Private, experimental co-op test build. Version `1.0.9-coop` (versionCode **27**)
installs straight over 1.0.8, 1.0.7 and 1.0.6 — same signing key, no uninstall.

The APK contains **no game assets**. Each phone still supplies its own PC GTA
San Andreas 1.0 folder.

**Discord for test builds and reports:**
**https://discord.gg/q7F2nTwqey**

---

## What is new

### Online rooms: two phones anywhere, no router setup

The co-op launcher now has two kinds of connection:

- **Host / Join (same Wi-Fi)** — the direct UDP mode from 1.0.7/1.0.8. Fastest;
  same router, the host's hotspot, a forwarded port or Tailscale.
- **Host / Join (online room)** — new. Both phones meet on a free public MQTT
  relay by entering the **same Room code**. No port forwarding, no account, no
  server to run; it works over Wi-Fi or mobile data, from different networks and
  different countries.

How to use an online room:

1. On the **host** phone, choose **Host (online room)**. The **Room** field can
   be left empty: the game generates a code (for example `K7Q4PZ`) and shows it
   in the top-left overlay as
   `CO-OP ONLINE K7Q4PZ | waiting for a player`.
2. On the **joining** phone, choose **Join (online room)**, type that same code
   in **Room**, and tap **PLAY**.
3. Both phones load a save. Within a few seconds the overlay changes to the
   other player's name and the ghost appears.

Both phones must use the same build and enter the room code in the same case
(codes are upper-cased automatically). The host may also type its own code, as
long as both phones use the same one.

**Why I could not do this without a relay:** two phones behind home routers or
mobile networks cannot accept an incoming connection from the internet by
themselves. Online rooms therefore use a public MQTT broker as a relay. That is
what makes it work with zero setup, and also why it is a test feature:

- The room is **not encrypted**. The broker (and anyone who knows the room
  code) can see the co-op packets. Do not use it for anything private.
- The relay is a **free public broker, meant for testing**. It can be busy or
  rate-limited, and the latency depends on the distance to it (from the
  Philippines it measured around 200–300 ms to the broker, so the other player
  may walk smoothly but a fast car will look delayed).
- If the broker is down, the overlay says so and retries; same-Wi-Fi play keeps
  working.

The direct modes stay the better choice when both phones are on the same
network, or when using Tailscale/port forwarding.

### Chat no longer pauses the game

From 1.0.8: opening the chat dialog used to take the window focus, freezing the
world behind the keyboard. The game now keeps running while you type.

### Joining by name (from 1.0.8)

The direct **Host address** field accepts a hostname as well as an IPv4 address
(Tailscale MagicDNS, DDNS), and the host overlay shows a `100.64.0.0/10`
tailnet address on a second line when the phone has one.

---

## The co-op itself

Two players, freeroam only. Each phone runs its own single-player game and
about 20 times a second sends its player — position, heading, walking/running
state, health, and the car it drives — to the other phone. The other phone
draws that player as a CJ pedestrian, and a copy of their car while they drive.

Shared:

- **The other player**, on foot or in a car.
- **Chat**, a few lines in the overlay.

Local to each phone:

- Traffic, pedestrians, police, weather, time of day.
- Mission progress, story, saves, money, stats.
- Weapons, damage and clothes. Neither player can hurt the other, and the other
  player's car is locked.

Both phones must be in game (not on the load screen or the main menu) for the
connection to stay up. A phone that leaves the game is dropped after about six
seconds and the ghost disappears; it comes back on the next HELLO/join.

---

## Everything from earlier builds

- **Cheat panel** on the touch controls, with the game's own PC cheat codes.
- **User Track Player** — your own MP3/OGG/WAV files as a radio station.
- **Shadows** — Off / Low / High in the launcher.
- Drag camera, D-pad conversations, resume without a black screen, retry/skip
  on every mission, minimap waypoint, FPS counter, native arm64 plugins.
- Life's a Beach's dance works on the on-screen D-pad.

---

## Quick checks for the test

- **Online host:** overlay shows `CO-OP ONLINE <code> | waiting for a player`,
  with no router setup.
- **Online join:** after typing the code, the overlay changes to the host's
  name and the ghost appears.
- **Chat:** the world keeps moving while the dialog is open; the message
  appears on both phones.
- **Direct modes:** unchanged from 1.0.8.
- **Leave:** closing one game makes the other say the player disconnected after
  a few seconds, and the ghost disappears.

If the overlay says `CO-OP ONLINE ... | service unavailable, retrying`, the
phone could not reach the public broker (try mobile data vs Wi-Fi, or another
network); the direct modes do not use it. If it says `enter the room code`, the
joining phone has no code in the Room field.

---

## Known limits (expected in this first build)

- Two players only (one host, one join).
- Freeroam only; story missions are separate on each phone.
- The other player is a visual ghost: no damage, no shared money or weapons,
  and their car cannot be entered.
- No traffic/ped/weather sync, so the two worlds differ around the players.
- The ghost uses CJ's default clothes/model.
- Online rooms relay through a public broker: plaintext, shared with anyone who
  knows the code, and latency depends on the distance to the broker.
- A bad link shows the other player stutter.
