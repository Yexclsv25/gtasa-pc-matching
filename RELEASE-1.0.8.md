# GTA SA Port 1.0.8 — fights, car seats and a shared start

Private, experimental co-op test build. Version `1.0.8` (versionCode **30**)
installs straight over 1.0.7, 1.0.10-coop and earlier — same signing key, no
uninstall.

The APK contains **no game assets**. Each phone still supplies its own PC GTA
San Andreas 1.0 folder.

**Discord for test builds and reports:**
**https://discord.gg/q7F2nTwqey**

---

## What is new

### Punch and kick animations

The other player's melee animation is now sent with the position, so punches,
kicks, blocks and melee-weapon swings are played on the ghost at the same point
in the animation. The move comes from the animation the attacker is actually
playing, not from a guessed state; the receiving phone falls back to the default
fighting style if it has not streamed a trained style yet.

### The driver is visible in the car

The ghost used to be hidden while its player drove, leaving an empty car. It is
now placed in the front seat and given the car's own sitting animation (bike,
boat and low-car poses are handled too), so CJ is visible behind the wheel.

### Joining puts you in the host's area

The first time a player joins, if their loaded save is far from the host, they
are moved next to the host. The host's clock and weather are copied at the same
moment, so both phones look like the same session instead of two unrelated
saves. This only happens in freeroam, on foot, and not inside an interior; a
mission is never disturbed.

### Cars can no longer be hijacked

The door-lock state of the ghost car is now set properly (the old flag only
kept the AI away). Trying to get into the other player's car does nothing, so
the crash/death from being dragged around by a network-driven car is gone.

### Lag readout

The overlay now shows `net <ms> | <m>`: the round-trip time to the other phone
(including the relay in an online room) and the distance between you. It is
easy to tell a slow relay from a stutter on one phone.

### Movement sync kept from 1.0.7

30 snapshots a second, prediction between packets, out-of-order packets
dropped, car heading predicted, and the stride follows the speed.

**Both phones must run 1.0.8:** the network protocol and the room topic both
changed, so 1.0.7 and 1.0.8 cannot see each other.

---

## About a SA-MP-style lobby

SA-MP is one server running one world: the server owns the traffic, pedestrians,
police, missions and every player's position, and every phone is a viewer.
This port has no game server; each phone runs its own single-player world and
they exchange their two players. That is why the map, the cars you drive, the
fighting and the clock now match, while traffic, street pedestrians and police
remain local to each phone: they cannot be made identical without moving the
whole game simulation onto a server.

For now the co-op model is "two players in the same place on the same map".
A real shared lobby is a much larger project and would not fit in this test
build.

---

## How to test

1. Install 1.0.8 on both phones (same build).
2. Same Wi-Fi: one phone **Host (same Wi-Fi)**, the other **Join (same Wi-Fi)**
   with the host address shown in the overlay.
   Anywhere: one phone **Host (online room)**, the other **Join (online room)**
   with the same **Room** code.
3. Both load a save. The joining player should appear next to the host.

What to check:

- punch, kick and block near each other: the ghost moves its arms and legs;
- get in a car, bike or boat: the other phone shows CJ in the driver's seat;
- try to enter the other player's car: the door stays locked, nobody dies;
- join from a save on the other side of the map: you arrive next to the host,
  at the host's time and weather;
- watch `net` in the overlay while playing; report the number in Discord;
- chat while moving — the game keeps running for both players.

Report anything odd in Discord.
