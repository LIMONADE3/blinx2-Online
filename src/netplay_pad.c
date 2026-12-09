/*
 * netplay_pad.c - see netplay_pad.h.
 */
#include "netplay_pad.h"

#include <string.h>
#include "netplay_net.h"

static uint8_t s_local[NP_PAD_BYTES];
static uint8_t s_seen[NP_PORTS][NP_PAD_BYTES];  /* what each port last gave the title */
static volatile uint32_t s_presses;

/* The presses in a port's new state against its last one. */
static void count_presses(uint32_t port, const uint8_t raw[NP_PAD_BYTES])
{
    const uint8_t *was = s_seen[port];
    unsigned now_b = raw[0] | raw[1] << 8, was_b = was[0] | was[1] << 8;
    unsigned down = now_b & ~was_b;

    while (down) {
        s_presses++;
        down &= down - 1;
    }
    for (int i = 2; i < 10; i++)
        if (raw[i] > 32 && was[i] <= 32)
            s_presses++;
    memcpy(s_seen[port], raw, NP_PAD_BYTES);
}

uint32_t netplay_pad_presses(void)
{
    return s_presses;
}
static volatile int s_match, s_relay;
static int (*volatile s_host_only)(void);
static volatile int s_pause_own, s_pause_req, s_start_latched;
static int s_start_was;
static volatile uint32_t s_ghost;   /* ports kept plugged, released */

#define PAD_START 0x10u     /* the first byte of the button word */

/* A screen only the host drives: every other port reads released. Asked
 * at the read, so each machine judges a press by its own menu state at
 * the moment the title reads it (the same on every machine). */
static int host_only(uint32_t port)
{
    int (*fn)(void) = s_host_only;

    return port != 0 && fn && fn();
}

int netplay_pad_active(void)
{
    return (np_role() != NP_OFF && np_my_port() >= 0) || s_ghost;
}

int netplay_pad(uint32_t port, uint8_t raw[18], int connected)
{
    int my;

    if (port >= NP_PORTS)
        return connected;
    my = np_role() == NP_OFF ? -1 : np_my_port();
    if (my < 0) {
        /* The session over in a match: its other ports stay plugged and
         * released till the title has left the stage (an unplugged
         * port there stops it at "reconnect the controller"). */
        if (port != 0 && (s_ghost >> port & 1)) {
            memset(raw, 0, NP_PAD_BYTES);
            return 1;
        }
        return connected;
    }
    /* The title reads port 0 every frame: the host is always there. */
    if (port == 0) {
        /* The own pause: START never reaches the title (whose pause
         * stops the world); a press asks netplay_mod.c for its menu. */
        int start = raw[0] & PAD_START;

        if (!start)
            s_start_latched = 0;
        if (s_pause_own) {
            if (start && !s_start_was && !s_start_latched)
                s_pause_req = 1;
            raw[0] &= (uint8_t)~PAD_START;
        }
        s_start_was = start;
        memcpy(s_local, raw, NP_PAD_BYTES);
        np_send_pad(s_local);
    }
    if ((int)port == my) {
        if (host_only(port))
            memset(raw, 0, NP_PAD_BYTES);
        else
            memcpy(raw, s_local, NP_PAD_BYTES);
        count_presses(port, raw);
        return 1;
    }
    if ((np_ports() | s_ghost) >> port & 1) {
        if (!(np_ports() >> port & 1)) {    /* gone: a ghost */
            memset(raw, 0, NP_PAD_BYTES);
            count_presses(port, raw);
            return 1;
        }
        if ((s_match && !s_relay) || host_only(port))
            memset(raw, 0, NP_PAD_BYTES);
        else
            np_get_pad((int)port, raw);
        count_presses(port, raw);
        return 1;
    }
    memset(raw, 0, NP_PAD_BYTES);
    count_presses(port, raw);
    return 0;
}

uint32_t netplay_pad_mask(uint32_t local_mask)
{
    if (np_role() == NP_OFF || np_my_port() < 0)
        return s_ghost ? (local_mask | s_ghost) & 0xFu : local_mask;
    return (np_ports() | s_ghost) & 0xFu;
}

void netplay_pad_set_ghost(uint32_t ports)
{
    s_ghost = ports & 0xFu;
}

void netplay_pad_latch_start(void)
{
    s_start_latched = 1;
    s_pause_req = 0;
}

void netplay_pad_set_match(int in_match, int relay)
{
    s_match = in_match;
    s_relay = relay;
}

void netplay_pad_set_host_only(int (*fn)(void))
{
    s_host_only = fn;
}

void netplay_pad_set_own_pause(int on)
{
    s_pause_own = on;
    if (!on)
        s_pause_req = 0;
}

int netplay_pad_take_pause(void)
{
    int r = s_pause_req;

    s_pause_req = 0;
    return r;
}
