/*
 * netplay_pad.c - see netplay_pad.h.
 */
#include "netplay_pad.h"

#include <string.h>
#include "netplay_net.h"

static uint8_t s_local[NP_PAD_BYTES];
static volatile int s_match, s_relay;

int netplay_pad_active(void)
{
    return np_role() != NP_OFF && np_my_port() >= 0;
}

int netplay_pad(uint32_t port, uint8_t raw[18], int connected)
{
    int my;

    if (port >= NP_PORTS || np_role() == NP_OFF)
        return connected;
    my = np_my_port();
    if (my < 0)
        return connected;
    /* The title reads port 0 every frame: the host is always there. */
    if (port == 0) {
        memcpy(s_local, raw, NP_PAD_BYTES);
        np_send_pad(s_local);
    }
    if ((int)port == my) {
        memcpy(raw, s_local, NP_PAD_BYTES);
        return 1;
    }
    if (np_ports() >> port & 1) {
        if (s_match && !s_relay)
            memset(raw, 0, NP_PAD_BYTES);
        else
            np_get_pad((int)port, raw);
        return 1;
    }
    memset(raw, 0, NP_PAD_BYTES);
    return 0;
}

uint32_t netplay_pad_mask(uint32_t local_mask)
{
    if (!netplay_pad_active())
        return local_mask;
    return np_ports() & 0xFu;
}

void netplay_pad_set_match(int in_match, int relay)
{
    s_match = in_match;
    s_relay = relay;
}
