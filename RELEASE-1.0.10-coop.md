# GTA SA Port 1.0.10-coop — remote player animations

Private, experimental co-op test build. Version `1.0.10-coop` (versionCode **28**)
installs straight over 1.0.9, 1.0.8, 1.0.7 and 1.0.6 — same signing key, no
uninstall.

The APK contains **no game assets**. Each phone still supplies its own PC GTA
San Andreas 1.0 folder.

**Discord for test builds and reports:**
**https://discord.gg/q7F2nTwqey**

---

## What is new

### The other player's character now walks, runs and idles

Before, the remote player moved but stayed in a standing pose, sliding around.
The ghost is an ordinary pedestrian with no AI task, so the game kept its move
state and animation at "standing" even while the network moved it.

The ghost's animation is now driven by how fast it is actually moving on screen
(interpolated network position), and it is applied every frame, after the
world's update, so the frame that is drawn has the walking pose:

- stand still — idle stance
- walk — walking animation
- run — running animation
- sprint — sprint animation

The stride speed follows the sliding speed, so the feet no longer move at a
fixed rate. Nothing else about co-op changed: chat stays live, cars still show
as a copy of the other player's car, and both the same-Wi-Fi (UDP) and online
room (MQTT) modes are unchanged.

### A temporary debug line in the overlay

While the other player is on foot, the top-left overlay now has one extra line
after the status, for example:

`a1 w0.00 t0.00 os0 st4 v3.2`

- `a` — animation chosen (0 walk, 1 run, 2 sprint, 3 idle)
- `w` — its blend weight as the world left it before this build set it
- `t` — its playback time as the world left it
- `os` — whether the game had the ped flagged off screen
- `st` — the ped's move state as the world left it (4 walk, 6 run, 7 sprint)
- `v` — the ghost's measured speed in metres per second

If the character still does not animate, send a screenshot with this line while
the other player is walking: it says which part of the animation is stuck.
The line goes away in the next build once the fix is confirmed.

---

## How to test

1. Install on both phones (same build).
2. Same Wi-Fi: one phone **Host (same Wi-Fi)**, the other **Join (same Wi-Fi)**
   with the host address shown in the overlay.
   Anywhere: one phone **Host (online room)**, the other **Join (online room)**
   with the same **Room** code.
3. Both load a save, walk and run around each other, get in and out of cars, and
   open chat with the other player while moving.

What to check:

- the other player's legs move when they walk, run and sprint;
- they stand in an idle pose when they stop;
- when they drive, the car moves smoothly and the ghost is hidden;
- opening chat does not pause the game for either player.

Report anything odd in Discord with the debug line visible.
