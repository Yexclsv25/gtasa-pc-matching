# GTA SA Port 1.0.6 — Cheats, User Track Player and Shadows

1.0.6 now brings the things testers asked for: a **cheat panel** on the touch
controls, your own music in the game, and a real shadow setting.

**This build is still called 1.0.6** (versionCode **24**, so it installs over
the earlier 1.0.6 builds), with the cheats added and the dance minigame fixed.

Everything from 1.0.5 is here: the official Discord button, the mouse-based
drag camera, D-pad conversations, the resume black-screen fix, retry/skip on
every mission, minimap waypoints, the FPS counter, an unmodded game and native
arm64 plugins.

**Join the server for builds, updates and support:**
**https://discord.gg/q7F2nTwqey**

The APK still contains **no game assets**. You supply your own PC GTA San
Andreas 1.0 folder.

---

## What changed

### User tracks: your own music

PC's own user track code now runs on Android. It scans the player's
**`User Tracks`** folder, writes the same `sa-ufiles.dat` and `sa-utrax.dat`
lists PC does, and the radio's **User Track Player** station plays them with
PC's play modes:

- **Radio** and **Random** choose a track at random (Random avoids repeating
  the last one).
- **Sequential** plays them in order.
- The skip button moves to the next user track.

The folder is **`<game folder>/user/User Tracks`**. It is rescanned at every
start, so a file copied in with a file manager is picked up the next time you
tap PLAY. The station only appears when the folder has at least one playable
track.

The launcher's new **MUSIC (USER TRACKS)** card has:

- **Add music** — pick one or more **MP3**, **OGG** or **WAV** files with the
  system file picker. They are copied into `User Tracks`. A name that is
  already there becomes `name (2).mp3` instead of overwriting the old song.
- **Music folder** — shows the exact path, with **Copy path**, for adding
  files with any file manager.

Decoding:

| Format | Decoder |
| --- | --- |
| `.mp3` | minimp3 (public domain), built into the APK |
| `.ogg` | the game's own Vorbis decoder (libvorbis, already in the APK) |
| `.wav` | the game's own PCM WAV decoder |

`.wma`, `.m4a`, `.aac`, `.flac` and the other formats PC's user track code
lists are still not playable on Android, and **Add music** skips them with a
count of what it skipped. Convert those to MP3, OGG or WAV first.

### Shadows: Low, Off, High

The launcher's **GRAPHICS** card has a **Shadows** row. The game itself has no
shadow option, so this is the only place it is set, and it is read at start.

| | Low (default) | Off | High |
| --- | --- | --- | --- |
| Map's baked shadows | skipped | none | drawn |
| Real-time casters (peds, cars) | 8 | 0 | 16 |
| Shadow camera update | every other frame | none | every frame |
| Shadow resample | 32 × 32, one blur pass | — | 64 × 64, four blur passes |

**Low** keeps the shadows people notice and drops the two heaviest costs: the
map's baked shadow polys and half the real-time casters. **Off** removes ground
shadows entirely and is the fastest. **High** is PC's path.

### Cheats on the touch controls

The on-screen pad has a **CHEATS** pill at the top centre, in play only. It
opens the game's own cheat codes, grouped:

- **Vehicles** — Rhino, Hydra, Hunter, Hotring Racer, jetpack-carrying cars and
  the rest.
- **Weapons & health** — the three weapon sets, infinite ammo, bulletproof CJ,
  adrenaline.
- **Money, stats & wanted** — money/health/armour, wanted level up or down,
  stats and body cheats.
- **Player** — jetpack, parachute, high jump, mega jump, drive-by.
- **World & weather** — every weather, time, riot, chaos and empty streets.
- **People & cars** — Elvises, clowns, gangs, traffic and car behaviour.

Tap a cheat and it activates a moment later, with the game's usual help bubble
and its **times cheated** stat, because the port types the code into the game's
own cheat string (one letter a frame), exactly as a keyboard would. Tapping an
active cheat again turns it off, as on PC.

**Type a code** accepts any PC San Andreas code for codes not in the list (the
PC codes differ from the console ones: `INEEDSOMEHELP`, not `HESOYAM`).

### Life's a Beach: the dance works on the D-pad

The dance challenge in **Life's a Beach** (and the dance floor in the clubs)
reads the **left analogue stick**, as on PC where the arrow keys are bound to
it — not the D-pad. The port's D-pad is wired to conversations and group
control, so the arrows on screen did nothing and the mission could not be
passed, while the same D-pad went on answering conversations in free roam.

Now, while a minigame is running, the on-screen D-pad also pushes the left
stick in the direction held, with full deflection. Press the arrow that the
game shows, as before, and the dance scores. Outside a minigame nothing
changes: the D-pad still answers conversations and drives the menus. Physical
controllers get the same help, and their left stick keeps working as it did.

### Saves

Saves still work exactly as before: the game's user folder is
**`<game folder>/user`**, and saves are `GTASAsf1.b` … `GTASAsf8.b` there. The
launcher's **SAVE FILES** card is removed for now, as asked; copy a save into
that folder with a file manager.

### Version

Version `1.0.6` (versionCode **24**). It installs straight over the earlier
1.0.6 builds and older 1.0.x builds — same signing key, no uninstall needed.

---

## Everything from 1.0.5

- **Official Discord.** Launcher button and address for builds, updates and
  support: <https://discord.gg/q7F2nTwqey>.
- **Drag-to-look camera**, sent as relative mouse motion, with sensitivity and
  separate invert X/Y. Nothing is drawn over the view.
- **D-pad conversations.** Right = yes, left = no, labelled YES/NO while the
  game waits; the D-pad also navigates the menus.
- **Resume without a black screen** after locking the phone or switching apps.
- **Retry and skip on every mission**, including the intro and the scripted
  bike ride.
- **Minimap waypoint** by tapping the radar.
- **FPS counter**, switchable in the launcher.
- **No modloader on Android.** Native arm64 plugins load; Windows `.asi`/CLEO
  cannot run.
- **Physical controllers** merge into pad 0.

---

## Install and quick checks

1. Install `GTA-SA-Port-1.0.6.apk` over the earlier 1.0.6 (same signing key).
2. Tap **PLAY**, start or load a game, then tap **CHEATS** at the top of the
   screen and pick one.
3. In the launcher, tap **Add music**, pick a few MP3s (or OGG/WAV files), then
   choose the **User Track Player** radio station in the game.

### Quick checks

- **Adding music:** after **Add music**, **Music folder** should show
  `<game folder>/user/User Tracks`, and that folder should contain the copied
  files. A second import of the same song should create `name (2).mp3`.
- **Playing music:** the User Track Player station should appear in the radio
  list; Sequential should advance through the songs, and skip should go to the
  next one.
- **Rescan:** add a song with a file manager while the game is closed, start
  the game again; the new song should be in the list.
- **Cheats:** tap **CHEATS**, choose Vehicles → Rhino tank; the tank should
  spawn next to CJ with the game's "cheat activated" message. Tap the same
  cheat again to turn it off.
- **Dance:** in Life's a Beach, the dance challenge should score when you
  press the on-screen D-pad arrows in time with the arrows on screen.
- **Saves:** LOAD GAME should list the saves in `<game folder>/user`.
- **Shadows:** set Off, walk a busy street; set High and compare. Takes effect
  on the next PLAY.
- **Camera, D-pad, resume, missions:** as in 1.0.5.
