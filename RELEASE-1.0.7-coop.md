# GTA SA Port 1.0.7-coop — private LAN co-op (experimental)

**This is a private, experimental test build for the two phones testing
multiplayer.** It is not a public release, and it is not SA-MP: there is no
server, no script, and no shared mission. It is the normal single-player port
with a second player shown from another phone over your own Wi-Fi.

Version `1.0.7-coop` (versionCode **25**) installs straight over 1.0.6 — same
signing key, no uninstall needed.

The APK contains **no game assets**. Each phone still supplies its own PC GTA
San Andreas 1.0 folder.

**Discord for test builds and reports:**
**https://discord.gg/q7F2nTwqey**

---

## What this build adds

### A second player on LAN

Each phone runs its own single-player game, and about 20 times a second it
sends its player — position, heading, health, the walking/running animation,
and the car it is driving — to the other phone. The other phone draws that
player as a CJ pedestrian that follows the network, and, when they are in a
car, a copy of that car.

What is shared:

- **The other player**, on foot or in a car.
- **Chat**, a few lines in the overlay.

What stays local to each phone (first version):

- Traffic, pedestrians, police, weather, time of day.
- Mission progress, story, saves, money, stats.
- Weapons, damage and clothes. Neither player can hurt the other; the other
  player cannot be shot or run over.
- The other player's car is locked, so you cannot steal it.

### How to use it

On **both phones**, install this same APK, put your game folder in the
launcher, and open **CO-OP (EXPERIMENTAL, PRIVATE)**.

1. **Host phone:** Mode = **Host (this phone)**, choose a **Name**, leave
   **Port** at 7777. Tap **PLAY** and start or load a game. The overlay at the
   top left shows `CO-OP HOST 192.168.x.x:7777 | waiting for a player` — that
   address is what the other phone joins.
2. **Join phone:** Mode = **Join a host**, enter the host's **Host address**
   and **Port** 7777, choose a **Name**. Tap **PLAY** and start or load a
   game. The overlay should change to `CO-OP JOIN ... | <name>`.
3. The **CHAT** button at the top of the screen sends a message to the other
   phone. Received lines appear in the overlay for a few seconds.

Both phones must be on the **same Wi-Fi network** and both must be **in game**
(not on the load screen or the main menu) for the connection to stay up.

The overlay names the mode and address, and repeats the last four chat lines.

### Bandwidth and ports

UDP on port **7777** by default (the launcher can change it). The host
listens; the join phone uses an ephemeral local port. No internet server, no
account, no external service. If the phones cannot see each other, check that
the Wi-Fi network is not an "isolated"/guest network and that Android's
battery saver is not killing the game when the screen turns off.

---

## Everything from 1.0.6

This build is 1.0.6 with the co-op added. 1.0.6 brought:

- **Cheat panel** on the touch controls, with the game's own PC cheat codes.
- **User Track Player** — your own MP3/OGG/WAV files as a radio station.
- **Shadows** — Off / Low / High in the launcher.
- **Life's a Beach's dance** works on the on-screen D-pad (minigames read the
  left stick).
- Drag camera, D-pad conversations, resume without a black screen, retry/skip
  on every mission, minimap waypoint, FPS counter, native arm64 plugins.

---

## Quick checks for the test

- **Host:** the overlay shows the host's Wi-Fi address and `waiting for a
  player`.
- **Join:** the overlay switches to the host's name within a few seconds.
- **On foot:** the other player is a CJ standing/walking/running where their
  phone says they are, on both screens.
- **In a car:** the other player's car appears and moves with them; the
  pedestrian is hidden inside it.
- **Chat:** a message typed on one phone appears on the other's overlay, and on
  the sender's.
- **Leave:** closing one game makes the other say the player disconnected after
  a few seconds, and the ghost disappears.

If the overlay says `port busy`, pick another port on the host and set the same
port on the join phone. If it says `lost the host, retrying`, the join phone
keeps retrying, and the host starts accepting again once both are back in game.

---

## Known limits (expected in this first build)

- Two players only (one host, one join).
- Freeroam only; story missions are separate on each phone.
- The other player is a visual ghost: no damage, no shared money or weapons,
  and their car cannot be entered.
- No traffic/ped/weather sync, so the two worlds differ around the players.
- No interpolation beyond the built-in smoothing; a bad Wi-Fi link shows the
  other player stutter.
- The ghost uses CJ's default clothes/model.
