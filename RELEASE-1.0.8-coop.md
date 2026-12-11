# GTA SA Port 1.0.8-coop — chat fix + play across the internet

Private, experimental co-op test build. Version `1.0.8-coop` (versionCode **26**)
installs straight over 1.0.7 and 1.0.6 — same signing key, no uninstall.

The APK contains **no game assets**. Each phone still supplies its own PC GTA
San Andreas 1.0 folder.

**Discord for test builds and reports:**
**https://discord.gg/q7F2nTwqey**

---

## What changed since 1.0.7-coop

### Chat no longer pauses the game

Opening the chat dialog used to take the window focus, which made the game treat
the phone as backgrounded and freeze the world. The chat window now tells the
game to keep running while you type, so the world, traffic and the other player
keep going behind the keyboard. Closing the dialog resumes the controls
normally.

### Joining by name, and addresses that work over the internet

- The **Host address** field now accepts a **hostname** as well as an IPv4
  address (it is resolved with DNS at launch). That covers a DDNS name, a
  private-network name, or a Tailscale MagicDNS name.
- If the host phone has a **Tailscale-style address** (`100.64.0.0/10`), the
  in-game overlay shows it as a second line:

  ```
  CO-OP HOST 192.168.1.5:7777 | waiting for a player
  CO-OP INTERNET 100.101.1.2:7777
  ```

  The first line is for a phone on the same Wi-Fi (or the host's hotspot); the
  second is the one to type when the two players are on different networks.
- The launcher's co-op note now explains the internet setup.

### How to play across the internet

Direct connections need a route from one phone to the other. Two ways:

1. **Free private network (recommended, no router setup).** Install
   **Tailscale** on both phones, sign in (same account, or share a device from
   the admin console), and turn it on. The host's overlay then shows the
   `CO-OP INTERNET 100.x.y.z:7777` line — the joining phone types that address.
   Works over Wi-Fi or mobile data, with no port forwarding, because Tailscale
   puts both phones on the same private network.
2. **Port forwarding.** On the host's router, forward **UDP 7777** to the host
   phone's Wi-Fi address, and have the joining phone enter the host's public
   IPv4 address (or a DDNS name) instead. This does not work on carrier-grade
   NAT/mobile data.

There is still **no matchmaking server and no public server list**: this is a
private two-player connection, not SA-MP. A "join random people worldwide"
list would need a relay server, which this test build does not have.

---

## The co-op itself (from 1.0.7)

Two players, freeroam only. Each phone runs its own single-player game and
about 20 times a second sends its player — position, heading, walking/running
state, health, and the car it drives — to the other phone. The other phone
draws that player as a CJ pedestrian, and a copy of their car while they drive.

What is shared:

- **The other player**, on foot or in a car.
- **Chat**, a few lines in the overlay.

What stays local to each phone:

- Traffic, pedestrians, police, weather, time of day.
- Mission progress, story, saves, money, stats.
- Weapons, damage and clothes. Neither player can hurt the other, and the other
  player's car is locked.

Both phones must be in game (not on the load screen or the main menu) for the
connection to stay up. The host listens on UDP **7777** by default (changeable
in the launcher); the joining phone uses an ephemeral local port.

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

- **Chat:** tap **CHAT**, type, send — the world keeps moving while the dialog
  is open, and the message appears on both overlays.
- **Host:** the overlay shows the Wi-Fi address and, when Tailscale is on, the
  `CO-OP INTERNET` line.
- **Join by name:** type the Tailscale MagicDNS name (or the 100.x address) and
  it connects the same as a numeric IP.
- **On foot / in a car / disconnect:** as in 1.0.7.

If the overlay says `cannot find the host address`, DNS did not resolve the
name on that phone; use the numeric address instead. If it says `port busy`,
pick another port on the host and set the same port on the joining phone.

---

## Known limits (expected in this first build)

- Two players only (one host, one join).
- Freeroam only; story missions are separate on each phone.
- The other player is a visual ghost: no damage, no shared money or weapons,
  and their car cannot be entered.
- No traffic/ped/weather sync, so the two worlds differ around the players.
- The ghost uses CJ's default clothes/model.
- A bad link shows the other player stutter.
- No matchmaking or public server list; connect by address (LAN, hotspot,
  Tailscale, or a forwarded port).
