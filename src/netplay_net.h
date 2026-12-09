/*
 * netplay_net.h - the online VS mode's session: a UDP star on ENet (the host is
 * port 0 and relays; clients get ports 1..3), run on its own thread, with
 * the latest pad and player state of every port kept for the game's
 * thread. The wire format is netplay_proto.h.
 *
 * No guest state here: scripts/test_netplay.py runs a host and clients on
 * loopback. Every call below is safe from any thread.
 */
#ifndef CAT_NETPLAY_NET_H
#define CAT_NETPLAY_NET_H

#include <stddef.h>
#include <stdint.h>
#include "netplay_proto.h"

enum np_role { NP_OFF = 0, NP_HOST = 1, NP_JOIN = 2 };

struct np_config {
    int role;                   /* enum np_role */
    char addr[128];             /* NP_JOIN: the host's name or address */
    uint16_t port;              /* UDP port; 0 for NP_DEFAULT_PORT */
    char name[NP_NAME];         /* shown to the others */
};

/* "host", "host:27016", "join:192.168.1.5", "join:my.host:27016", "off" or
 * empty. Returns 0 on a bad string (cfg is then role NP_OFF). */
int np_config_parse(const char *text, struct np_config *cfg);

/* Starts the session thread; 0 when it cannot (sockets, a second start).
 * The host listens at once; a client connects (each try gives up after 5
 * seconds) and keeps retrying every two seconds until the host answers or
 * refuses. np_stop returns within a quarter second even mid-connect, so
 * the game's thread may call both. */
int np_start(const struct np_config *cfg);

/* Says goodbye and ends the thread. */
void np_stop(void);

int np_role(void);              /* enum np_role */
int np_my_port(void);           /* 0 on the host; 1..3 once welcomed; -1 before */
uint32_t np_ports(void);        /* ports with a player, mine included */
void np_name(int port, char out[NP_NAME]);

/* The host: start the game. The clients get NP_GO, the lobby closes to
 * new players (they are refused: the game started). */
void np_go(uint32_t seed);

/* The seed the host started with (np_go's; a client's from NP_GO), or 0
 * before the start. */
uint32_t np_seed(void);

/* Whether the host started (on the host, after np_go; on a client, once
 * NP_GO arrived). Cleared when the link to the host drops. */
int np_started(void);

/* This machine's pad, once a frame: sent when it changes and every 15
 * calls as a keep-alive. */
void np_send_pad(const uint8_t pad[NP_PAD_BYTES]);

/* The last pad port's player sent; 0 (zeros) when none. */
int np_get_pad(int port, uint8_t out[NP_PAD_BYTES]);

/* This machine's player state (a np_state_pack blob), once a frame. */
void np_send_state(uint32_t seq, const uint8_t *blob, size_t n);

/* The last state port's player sent: its size (0 when none) and *seq. */
size_t np_get_state(int port, uint8_t *out, size_t cap, uint32_t *seq);

/* The host: its match state (an np_match blob), once a frame. A client
 * reads the latest with np_get_match: its size (0 when none) and *seq. */
void np_send_match(const uint8_t *blob, size_t n);
size_t np_get_match(uint8_t *out, size_t cap, uint32_t *seq);

/* This machine's player status block (loadout, gold), and the latest from
 * another port (0 when none); latest wins, as the state. */
void np_send_status(uint32_t seq, const uint8_t *blob, size_t n);
size_t np_get_status(int port, uint8_t *out, size_t cap, uint32_t *seq);

/* Item events (an np_item blob, NP_ITEM_BYTES): sent to every other
 * machine (the host relays a client's), and queued in order on each,
 * never merged. np_next_item takes the oldest: 1, or 0 when none. */
void np_send_item(const uint8_t *blob, size_t n);
int np_next_item(uint8_t *out, size_t cap);
uint32_t np_items_dropped(void);        /* events lost to a full queue */

/* A line for the player ("Sam joined as player 2"); 0 when none waits. */
int np_next_event(char *out, size_t cap);

/* Counters for the status card. */
struct np_stats {
    uint32_t sent, received, dropped;
};
void np_get_stats(struct np_stats *out);

#endif
