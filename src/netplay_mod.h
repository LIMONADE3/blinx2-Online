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

#endif
