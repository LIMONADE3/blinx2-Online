/*
 * netplay_mod.h - the online VS mode, milestone 1: lobbies over TCP and
 * client-authoritative movement (docs/netplay.md).
 *
 * Without the layer, or with a toolkit before mod API v7, netplay_mod is
 * NULL and there is no online play.
 */
#ifndef CAT_NETPLAY_MOD_H
#define CAT_NETPLAY_MOD_H

/* The table entry main.c registers before xbox_enhance_init. */
const void *netplay_mod(void);

/* From recomp_manual.c's stage_area_setup wrapper (sub_000606F0), before
 * the game's own body: puts back the camera set the own-view mode changed
 * (netplay_mod.c), so the stage builds its views from the stock state. */
void netplay_stage_setup(void);

#endif
