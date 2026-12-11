// Private, experimental co-op for the Android port (platform/coop.cpp).
//
// Two players, freeroam only: each phone runs its own single-player game and
// sends its player (and the car it drives) to the other one. The game's two
// local player slots are not used, so the single-player scripts, missions and
// camera stay exactly as they are. This is not SA-MP: there is no server, no
// scripting, no synced traffic, peds, weather or mission progress.
//
// The launcher writes these into launcher.conf, and main.c turns them into the
// environment variables this file reads:
//
//   coop=off|host|join      (off by default)
//   coop_online=0|1         (1: meet on a public MQTT broker in a room code)
//   coop_room=<code>        (online only; both phones enter the same one)
//   coop_name=<name>        (shown in the HUD and in chat)
//   coop_addr=<IPv4|name>   (join only; a literal address or a DNS name, so a
//                            Tailscale MagicDNS/DDNS name works over the internet)
//   coop_port=<1-65535>     (default 7777; the host listens on it)
//
// $GTASA_PORT_COOP_BROKER overrides the online mode's broker host. Online mode
// has no encryption: the broker, and anyone who knows the room code, can read
// the packets. It is a test mode, not a private network.
//
// The socket and all game state are touched on the game's thread only
// (PortCoopInitialise from gtasa_main, PortCoopTick from CGame::Process). The
// UI thread reaches the module through PortCoopChat and PortCoopHud, which the
// small lock inside guards.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

// Reads the settings, opens the UDP socket and resolves the host address.
// Called once, after the game folder is known and before the window is made.
void PortCoopInitialise(void);

// One network + remote-player step. Called every frame from CGame::Process,
// after CWorld::Process, so the values it writes are the ones rendered.
void PortCoopTick(void);

// Queues a chat line for the network; the UI thread calls this. The text is
// copied, so the caller's string can go away at once.
void PortCoopChat(const char *text);

// The overlay's text: status line, then the last few chat lines. Safe to call
// from the UI thread; returns an empty string when co-op is off.
void PortCoopHud(char *out, int size);

// Whether this launch asked for co-op (off means the module does nothing).
int PortCoopEnabled(void);

#ifdef __cplusplus
}
#endif
