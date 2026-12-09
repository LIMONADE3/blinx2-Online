/*
 * netplay_pad.h - which pad each of the title's four ports reads in an
 * online session (netplay_net.h), called from cat_pad_get_state and
 * cat_pad_connected_mask (pad_input.c).
 *
 * In a session this machine has one player, on the port the host gave it
 * (the host is port 0). The local pad is whatever the title would read on
 * port 0 (a lone pad, or the keyboard); it is sent to the others and given
 * to this machine's own port instead. Every other port with a player reads
 * the pad that player's machine sent, and the empty ports read unplugged.
 * So every machine's title sees the same players on the same ports, and
 * the menus (joining, character and stage select) follow every player.
 *
 * During a VS match netplay_mod.c says so (netplay_pad_set_match): the
 * remote ports then read released unless mods."netplay.match_input" is
 * relay, since their characters come from the state their machines send,
 * not from their pads.
 *
 * Outside a session (no RECOMP_NETPLAY, or a client not yet welcomed)
 * everything passes through unchanged.
 */
#ifndef CAT_NETPLAY_PAD_H
#define CAT_NETPLAY_PAD_H

#include <stdint.h>

/* Non-zero while a session gives this machine a port. */
int netplay_pad_active(void);

/* raw: the 18-byte pad the title would get on port (in), the one it gets
 * (out). Returns the port's connected flag. Call under the pad lock. */
int netplay_pad(uint32_t port, uint8_t raw[18], int connected);

/* The ports the title sees plugged: the session's, or local_mask outside
 * one. */
uint32_t netplay_pad_mask(uint32_t local_mask);

/* Button presses the title has read on any port since the session began
 * (a digital button going down, an analog one passing 32): every machine
 * reads the same presses in the same order, so the count matches between
 * them at the poll that reads a press. netplay_mod.c seeds the menus' rand
 * from it. */
uint32_t netplay_pad_presses(void);

/* netplay_mod.c: a VS match runs (1) or not (0); relay: the remote ports
 * keep their pads during it. */
void netplay_pad_set_match(int in_match, int relay);

/* netplay_mod.c: fn() non-zero while the title is on a screen only the
 * host drives (the VS mode screen); every other port then reads released.
 * Called at each pad read, under the pad lock. NULL: none. */
void netplay_pad_set_host_only(int (*fn)(void));

/* netplay_mod.c: on in an online VS round. START is then taken out of the
 * local pad (the title's pause would stop this machine's world alone);
 * netplay_pad_take_pause() returns 1 once for each press, for the mod's
 * own pause menu. */
void netplay_pad_set_own_pause(int on);
int netplay_pad_take_pause(void);

/* netplay_mod.c: a START down now (the menu's) asks for no pause until it
 * has been seen released. */
void netplay_pad_latch_start(void);

/* netplay_mod.c: ports kept plugged (reading released) when their player
 * is gone, the session even over: the match's ports, till the title has
 * left the stage. 0: none. */
void netplay_pad_set_ghost(uint32_t ports);

#endif
