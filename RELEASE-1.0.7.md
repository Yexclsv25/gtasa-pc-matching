# GTA SA Port 1.0.7 — smoother co-op

Private, experimental co-op test build. Version `1.0.7` (versionCode **29**)
installs straight over 1.0.10-coop, 1.0.9, 1.0.8, 1.0.7 and earlier — same
signing key, no uninstall.

The APK contains **no game assets**. Each phone still supplies its own PC GTA
San Andreas 1.0 folder.

**Discord for test builds and reports:**
**https://discord.gg/q7F2nTwqey**

---

## What is new

### Smoother movement sync

- **30 snapshots a second** instead of 20, so the ghost gets fresh positions
  more often.
- **Prediction between packets.** The ghost's position and heading now keep
  moving at the speed and turn rate measured from the last packets, instead of
  standing still until the next one arrives. Late or lost packets no longer
  make it stop-start; prediction is capped at 120 ms and at 90 m/s, so a
  respawn or a warp does not slide the ghost across the map.
- **Out-of-order packets are dropped.** The online relay can deliver an older
  packet after a newer one; the ghost no longer jumps back when that happens.
- **Tighter smoothing** (about 70 ms instead of 80 ms), which makes walking and
  driving feel more direct.
- **Car turns are predicted too**, using the measured turn rate, not only the
  car's position.
- The ghost's stride follows the predicted speed, and entering or leaving a car
  resets it so a car's speed never becomes the first walking step.

The temporary debug line from 1.0.10-coop is gone.

Everything else is unchanged: online rooms over the MQTT relay, direct UDP on
the same Wi-Fi, chat that stays live, and the other player's car shown as a
copy.

---

## How to test

1. Install on both phones (same build).
2. Same Wi-Fi: one phone **Host (same Wi-Fi)**, the other **Join (same Wi-Fi)**
   with the host address shown in the overlay.
   Anywhere: one phone **Host (online room)**, the other **Join (online room)**
   with the same **Room** code.
3. Both load a save.

What to check:

- the other player walks, runs and stops smoothly, with feet in step;
- walk close to them, then have them stop suddenly — no visible rubber-banding;
- drive fast, brake hard and turn sharply while the other player watches;
- get in and out of cars;
- open chat while moving — the game keeps running for both players.

The online room goes through a free public relay, which adds some latency; on
the same Wi-Fi or over Tailscale the direct UDP mode is quicker.

Report anything odd in Discord.
