/*
 * netplay_net.c - see netplay_net.h.
 *
 * One thread owns the ENet host (src/enet: one UDP socket). The game's
 * thread only touches the shared table and queues packets, under one lock;
 * the thread services the host under that lock and waits up to 2 ms for a
 * datagram between turns, so a send waits at most that.
 *
 * Channels: everything that must arrive, in its order (the handshake,
 * pads, item events, the start), goes reliable on one channel, so their
 * order is the order they were sent, as it was on TCP. The snapshots
 * (a team's state, the host's match block, a player's status) are
 * latest-wins and sent again every frame or so: each has its own
 * unreliable channel, where a lost one is not resent and holds nothing
 * up, and an older one arriving after a newer is dropped.
 */
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#endif
#include <enet/enet.h>
#ifdef _WIN32
#  include <windows.h>
#else
#  include <pthread.h>
#  include <time.h>
#endif

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "netplay_net.h"

/* ── platform ──────────────────────────────────────────────────────────── */

#ifdef _WIN32
static CRITICAL_SECTION s_cs;
static INIT_ONCE s_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK init_cs(PINIT_ONCE o, PVOID p, PVOID *c)
{
    (void)o, (void)p, (void)c;
    InitializeCriticalSection(&s_cs);
    return TRUE;
}
static void lock(void) { InitOnceExecuteOnce(&s_once, init_cs, NULL, NULL); EnterCriticalSection(&s_cs); }
static void unlock(void) { LeaveCriticalSection(&s_cs); }
static HANDLE s_thread;
static void sleep_ms(int ms) { Sleep((DWORD)ms); }
#else
static pthread_mutex_t s_mx = PTHREAD_MUTEX_INITIALIZER;
static void lock(void) { pthread_mutex_lock(&s_mx); }
static void unlock(void) { pthread_mutex_unlock(&s_mx); }
static pthread_t s_thread;
static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&ts, NULL);
}
#endif

/* ── state ─────────────────────────────────────────────────────────────── */

#define MAX_LINKS 3
#define EVENTS    8

enum { CH_RELIABLE, CH_STATE, CH_MATCH, CH_STATUS, CH_COUNT };

/* A peer silent this long is gone: ENet's own limits, in ms. A peer that
 * leaves says so at once (NP_BYE, then ENet's disconnect). */
#define PEER_TIMEOUT_MIN 5000u
#define PEER_TIMEOUT_MAX 10000u

struct link {
    ENetPeer *peer;             /* NULL: free */
    int up;                     /* connected (a client's link: once ENet says so) */
    int port;                   /* host: the client's port, 0 before HELLO */
};

static struct np_config s_cfg;
static volatile int s_running, s_stop;
static int s_my_port = -1;
static uint32_t s_mask;
static char s_names[NP_PORTS][NP_NAME];

static uint8_t s_pad[NP_PORTS][NP_PAD_BYTES];
static uint8_t s_state[NP_PORTS][NP_MAX_MSG];
static size_t s_state_n[NP_PORTS];
static uint32_t s_state_seq[NP_PORTS];

static uint8_t s_match[NP_MAX_MSG];
static size_t s_match_n;
static uint32_t s_match_seq;

static uint8_t s_status[NP_PORTS][NP_MAX_MSG];
static size_t s_status_n[NP_PORTS];
static uint32_t s_status_seq[NP_PORTS];

#define ITEMS_QUEUED 256
static uint8_t s_items[ITEMS_QUEUED][NP_ITEM_BYTES];
static int s_items_head, s_items_n;
static uint32_t s_items_dropped;

static uint8_t s_sent_pad[NP_PAD_BYTES];
static int s_pad_quiet;

static char s_events[EVENTS][96];
static int s_ev_head, s_ev_n;

static struct np_stats s_stats;

/* The thread's, and the game's under the lock. */
static ENetHost *s_enet;
static struct link s_links[MAX_LINKS];
static int s_refused;           /* client: the host said no; stop retrying */
static int s_go;                /* the host started: np_started */
static uint32_t s_seed;         /* the host's seed, with the start */
static int s_retry_after_loss;  /* client: the link dropped; wait before the next try */
static int s_said_dialing;      /* client: "connecting to" said for this round of tries */

static void event_locked(const char *fmt, ...)
{
    va_list ap;
    int at = (s_ev_head + s_ev_n) % EVENTS;

    va_start(ap, fmt);
    vsnprintf(s_events[at], sizeof s_events[at], fmt, ap);
    va_end(ap);
    if (s_ev_n < EVENTS)
        s_ev_n++;
    else
        s_ev_head = (s_ev_head + 1) % EVENTS;
    fprintf(stderr, "[NETPLAY] %s\n", s_events[at]);
    fflush(stderr);
}

static void port_name(int port, char *out, size_t n)
{
    if (s_names[port][0])
        snprintf(out, n, "%.*s", NP_NAME - 1, s_names[port]);
    else
        snprintf(out, n, "Player %d", port + 1);
}

/* ── sending (under the lock) ──────────────────────────────────────────── */

/* A packet is the type byte, then the payload. */
static int send_to(ENetPeer *peer, uint8_t type, const void *payload, size_t n)
{
    int ch = CH_RELIABLE;
    enet_uint32 flags = ENET_PACKET_FLAG_RELIABLE;
    ENetPacket *pk;

    if (type == NP_STATE || type == NP_MATCH || type == NP_STATUS) {
        ch = type == NP_STATE ? CH_STATE : type == NP_MATCH ? CH_MATCH : CH_STATUS;
        flags = ENET_PACKET_FLAG_UNRELIABLE_FRAGMENT;   /* past the MTU too: never resent */
    }
    pk = enet_packet_create(NULL, n + 1, flags);
    if (!pk)
        return 0;
    pk->data[0] = type;
    if (n)
        memcpy(pk->data + 1, payload, n);
    if (enet_peer_send(peer, (enet_uint8)ch, pk) < 0) {
        enet_packet_destroy(pk);
        return 0;
    }
    return 1;
}

static void queue_on(struct link *l, uint8_t type, const void *payload, size_t n)
{
    if (!l->peer || !l->up)
        return;
    if (send_to(l->peer, type, payload, n))
        s_stats.sent++;
    else
        s_stats.dropped++;
}

/* Every link that holds a player, but `except`'s. */
static void queue_all(uint8_t type, const void *payload, size_t n, const struct link *except)
{
    for (int i = 0; i < MAX_LINKS; i++) {
        struct link *l = &s_links[i];
        if (l == except || !l->peer)
            continue;
        if (s_cfg.role == NP_HOST && l->port <= 0)
            continue;
        queue_on(l, type, payload, n);
    }
}

static void roster_locked(void)
{
    uint8_t p[1 + NP_PORTS * NP_NAME];

    p[0] = (uint8_t)s_mask;
    memcpy(p + 1, s_names, sizeof s_names);
    queue_all(NP_ROSTER, p, sizeof p, NULL);
}

/* ── the game's side ───────────────────────────────────────────────────── */

int np_role(void) { return s_running ? s_cfg.role : NP_OFF; }

int np_my_port(void)
{
    int p;

    lock();
    p = s_running ? s_my_port : -1;
    unlock();
    return p;
}

uint32_t np_ports(void)
{
    uint32_t m;

    lock();
    m = s_running ? s_mask : 0;
    unlock();
    return m;
}

void np_name(int port, char out[NP_NAME])
{
    out[0] = '\0';
    if (port < 0 || port >= NP_PORTS)
        return;
    lock();
    port_name(port, out, NP_NAME);
    unlock();
}

void np_send_pad(const uint8_t pad[NP_PAD_BYTES])
{
    uint8_t p[1 + NP_PAD_BYTES];

    lock();
    if (s_running && s_my_port >= 0) {
        memcpy(s_pad[s_my_port], pad, NP_PAD_BYTES);
        if (memcmp(pad, s_sent_pad, NP_PAD_BYTES) || ++s_pad_quiet >= 15) {
            memcpy(s_sent_pad, pad, NP_PAD_BYTES);
            s_pad_quiet = 0;
            p[0] = (uint8_t)s_my_port;
            memcpy(p + 1, pad, NP_PAD_BYTES);
            queue_all(NP_PAD, p, sizeof p, NULL);
        }
    }
    unlock();
}

void np_go(uint32_t seed)
{
    uint8_t p[4];

    lock();
    if (s_running && s_cfg.role == NP_HOST && !s_go) {
        s_go = 1;
        s_seed = seed;
        np_put32(p, seed);
        queue_all(NP_GO, p, sizeof p, NULL);
        event_locked("the host started the game");
    }
    unlock();
}

uint32_t np_seed(void)
{
    uint32_t v;

    lock();
    v = s_go ? s_seed : 0;
    unlock();
    return v;
}

int np_started(void)
{
    int g;

    lock();
    g = s_running && s_go;
    unlock();
    return g;
}

int np_get_pad(int port, uint8_t out[NP_PAD_BYTES])
{
    int have;

    if (port < 0 || port >= NP_PORTS)
        return 0;
    lock();
    have = s_running && (s_mask >> port & 1);
    if (have)
        memcpy(out, s_pad[port], NP_PAD_BYTES);
    else
        memset(out, 0, NP_PAD_BYTES);
    unlock();
    return have;
}

void np_send_state(uint32_t seq, const uint8_t *blob, size_t n)
{
    uint8_t p[NP_MAX_MSG];

    if (n + 5 > sizeof p - 1)
        return;
    lock();
    if (s_running && s_my_port >= 0) {
        p[0] = (uint8_t)s_my_port;
        np_put32(p + 1, seq);
        memcpy(p + 5, blob, n);
        queue_all(NP_STATE, p, n + 5, NULL);
    }
    unlock();
}

void np_send_match(const uint8_t *blob, size_t n)
{
    if (n > sizeof s_match)
        return;
    lock();
    if (s_running && s_my_port == 0)
        queue_all(NP_MATCH, blob, n, NULL);
    unlock();
}

void np_send_status(uint32_t seq, const uint8_t *blob, size_t n)
{
    uint8_t p[NP_MAX_MSG];

    if (n + 5 > sizeof p - 1)
        return;
    lock();
    if (s_running && s_my_port >= 0) {
        p[0] = (uint8_t)s_my_port;
        np_put32(p + 1, seq);
        memcpy(p + 5, blob, n);
        queue_all(NP_STATUS, p, n + 5, NULL);
    }
    unlock();
}

size_t np_get_status(int port, uint8_t *out, size_t cap, uint32_t *seq)
{
    size_t n = 0;

    if (port < 0 || port >= NP_PORTS)
        return 0;
    lock();
    if (s_running && s_status_n[port] && s_status_n[port] <= cap) {
        n = s_status_n[port];
        memcpy(out, s_status[port], n);
        if (seq)
            *seq = s_status_seq[port];
    }
    unlock();
    return n;
}

static void item_queue_locked(const uint8_t *blob)
{
    if (s_items_n == ITEMS_QUEUED) {
        s_items_dropped++;
        return;
    }
    memcpy(s_items[(s_items_head + s_items_n) % ITEMS_QUEUED], blob, NP_ITEM_BYTES);
    s_items_n++;
}

void np_send_item(const uint8_t *blob, size_t n)
{
    if (n != NP_ITEM_BYTES)
        return;
    lock();
    if (s_running && s_my_port >= 0)
        queue_all(NP_ITEM, blob, n, NULL);
    unlock();
}

int np_next_item(uint8_t *out, size_t cap)
{
    int have = 0;

    if (cap < NP_ITEM_BYTES)
        return 0;
    lock();
    if (s_items_n) {
        memcpy(out, s_items[s_items_head], NP_ITEM_BYTES);
        s_items_head = (s_items_head + 1) % ITEMS_QUEUED;
        s_items_n--;
        have = 1;
    }
    unlock();
    return have;
}

uint32_t np_items_dropped(void)
{
    uint32_t n;

    lock();
    n = s_items_dropped;
    unlock();
    return n;
}

size_t np_get_match(uint8_t *out, size_t cap, uint32_t *seq)
{
    size_t n = 0;

    lock();
    if (s_running && s_my_port > 0 && s_match_n && s_match_n <= cap) {
        n = s_match_n;
        memcpy(out, s_match, n);
        if (seq)
            *seq = s_match_seq;
    }
    unlock();
    return n;
}

size_t np_get_state(int port, uint8_t *out, size_t cap, uint32_t *seq)
{
    size_t n = 0;

    if (port < 0 || port >= NP_PORTS)
        return 0;
    lock();
    if (s_running && s_state_n[port] && s_state_n[port] <= cap) {
        n = s_state_n[port];
        memcpy(out, s_state[port], n);
        if (seq)
            *seq = s_state_seq[port];
    }
    unlock();
    return n;
}

int np_next_event(char *out, size_t cap)
{
    int have = 0;

    lock();
    if (s_ev_n) {
        snprintf(out, cap, "%s", s_events[s_ev_head]);
        s_ev_head = (s_ev_head + 1) % EVENTS;
        s_ev_n--;
        have = 1;
    }
    unlock();
    return have;
}

void np_get_stats(struct np_stats *out)
{
    lock();
    *out = s_stats;
    unlock();
}

/* ── receiving (under the lock) ────────────────────────────────────────── */

static void forget_port_locked(int port)
{
    s_mask &= ~(1u << port);
    s_names[port][0] = '\0';
    memset(s_pad[port], 0, NP_PAD_BYTES);
    s_state_n[port] = 0;
    s_status_n[port] = 0;
}

/* Frees the link and lets its peer go (ENet's disconnect: nothing when
 * the peer is gone already). */
static void close_link_locked(struct link *l, const char *why)
{
    char nm[NP_NAME];
    int was_up = l->up;

    if (!l->peer)
        return;
    l->peer->data = NULL;
    enet_peer_disconnect(l->peer, 0);
    l->peer = NULL;
    l->up = 0;
    if (s_cfg.role == NP_HOST) {
        if (l->port <= 0)
            event_locked("a connection closed before it joined: %s", why);
        if (l->port > 0) {
            port_name(l->port, nm, sizeof nm);
            event_locked("%s (player %d) left: %s", nm, l->port + 1, why);
            forget_port_locked(l->port);
            roster_locked();
        }
    } else if (!was_up) {
        s_retry_after_loss = 1;     /* no answer yet: try again, quietly */
    } else {
        event_locked("lost the host: %s", why);
        s_retry_after_loss = 1;
        s_said_dialing = 0;
        s_go = 0;
        s_my_port = -1;
        s_mask = 0;
        for (int p = 0; p < NP_PORTS; p++)
            forget_port_locked(p);
    }
    l->port = 0;
}

/* The host's no: the reason, then ENet's disconnect once it is sent. */
static void refuse_link_locked(struct link *l, uint8_t reason)
{
    queue_on(l, NP_REFUSE, &reason, 1);
    l->peer->data = NULL;
    enet_peer_disconnect_later(l->peer, 0);
    l->peer = NULL;
    l->up = 0;
    l->port = 0;
}

static void host_message(struct link *l, uint8_t type, const uint8_t *p, size_t n)
{
    uint8_t reply[4];

    if (type == NP_HELLO) {
        int port = 0;

        if (n < 6 + NP_NAME || np_get32(p) != NP_MAGIC) {
            refuse_link_locked(l, NP_REFUSE_MAGIC);
            return;
        }
        if (np_get16(p + 4) != NP_VERSION) {
            event_locked("refused a player on protocol version %u (this build speaks %u)",
                         np_get16(p + 4), NP_VERSION);
            refuse_link_locked(l, NP_REFUSE_VERSION);
            return;
        }
        if (l->port > 0)
            return;
        if (s_go) {
            event_locked("refused a player: the game already started");
            refuse_link_locked(l, NP_REFUSE_STARTED);
            return;
        }
        for (int q = 1; q < NP_PORTS; q++)
            if (!(s_mask >> q & 1)) {
                port = q;
                break;
            }
        if (!port) {
            event_locked("refused a player: the lobby is full");
            refuse_link_locked(l, NP_REFUSE_FULL);
            return;
        }
        l->port = port;
        s_mask |= 1u << port;
        memcpy(s_names[port], p + 6, NP_NAME);
        s_names[port][NP_NAME - 1] = '\0';
        reply[0] = (uint8_t)port;
        np_put16(reply + 1, NP_VERSION);
        queue_on(l, NP_WELCOME, reply, 3);
        {
            char nm[NP_NAME];
            port_name(port, nm, sizeof nm);
            event_locked("%s joined as player %d", nm, port + 1);
        }
        roster_locked();
        return;
    }
    if (l->port <= 0)
        return;     /* nothing before HELLO */
    if (type == NP_PAD && n == 1 + NP_PAD_BYTES) {
        uint8_t fwd[1 + NP_PAD_BYTES];

        memcpy(s_pad[l->port], p + 1, NP_PAD_BYTES);
        fwd[0] = (uint8_t)l->port;      /* the link's port, whatever it claimed */
        memcpy(fwd + 1, p + 1, NP_PAD_BYTES);
        queue_all(NP_PAD, fwd, sizeof fwd, l);
    } else if (type == NP_STATE && n >= 5 && n - 5 <= sizeof s_state[0]) {
        uint8_t fwd[NP_MAX_MSG];

        memcpy(s_state[l->port], p + 5, n - 5);
        s_state_n[l->port] = n - 5;
        s_state_seq[l->port] = np_get32(p + 1);
        memcpy(fwd, p, n);
        fwd[0] = (uint8_t)l->port;
        queue_all(NP_STATE, fwd, n, l);
    } else if (type == NP_STATUS && n >= 5 && n - 5 <= sizeof s_status[0]) {
        uint8_t fwd[NP_MAX_MSG];

        memcpy(s_status[l->port], p + 5, n - 5);
        s_status_n[l->port] = n - 5;
        s_status_seq[l->port] = np_get32(p + 1);
        memcpy(fwd, p, n);
        fwd[0] = (uint8_t)l->port;
        queue_all(NP_STATUS, fwd, n, l);
    } else if (type == NP_ITEM && n == NP_ITEM_BYTES) {
        item_queue_locked(p);
        if (p[0] != NP_ITEM_TAKE)       /* a claim is the host's alone to settle */
            queue_all(NP_ITEM, p, n, l);
    } else if (type == NP_BYE) {
        close_link_locked(l, "said goodbye");
    }
}

static void client_message(struct link *l, uint8_t type, const uint8_t *p, size_t n)
{
    if (type == NP_WELCOME && n >= 3) {
        s_my_port = p[0] < NP_PORTS ? p[0] : -1;
        event_locked("joined as player %d", s_my_port + 1);
    } else if (type == NP_ROSTER && n >= 1 + NP_PORTS * NP_NAME) {
        uint32_t old = s_mask, now = p[0] & 0xFu;

        memcpy(s_names, p + 1, sizeof s_names);
        for (int q = 0; q < NP_PORTS; q++) {
            s_names[q][NP_NAME - 1] = '\0';
            if (q == s_my_port)
                continue;
            if ((now >> q & 1) && !(old >> q & 1))
                event_locked("%s is player %d", s_names[q][0] ? s_names[q] : "a player", q + 1);
            else if (!(now >> q & 1) && (old >> q & 1)) {
                event_locked("player %d left", q + 1);
                memset(s_pad[q], 0, NP_PAD_BYTES);
                s_state_n[q] = 0;
                s_status_n[q] = 0;
            }
        }
        s_mask = now;
    } else if (type == NP_PAD && n == 1 + NP_PAD_BYTES && p[0] < NP_PORTS && p[0] != s_my_port) {
        memcpy(s_pad[p[0]], p + 1, NP_PAD_BYTES);
    } else if (type == NP_STATE && n >= 5 && p[0] < NP_PORTS && p[0] != s_my_port
               && n - 5 <= sizeof s_state[0]) {
        memcpy(s_state[p[0]], p + 5, n - 5);
        s_state_n[p[0]] = n - 5;
        s_state_seq[p[0]] = np_get32(p + 1);
    } else if (type == NP_STATUS && n >= 5 && p[0] < NP_PORTS && p[0] != s_my_port
               && n - 5 <= sizeof s_status[0]) {
        memcpy(s_status[p[0]], p + 5, n - 5);
        s_status_n[p[0]] = n - 5;
        s_status_seq[p[0]] = np_get32(p + 1);
    } else if (type == NP_ITEM && n == NP_ITEM_BYTES) {
        item_queue_locked(p);
    } else if (type == NP_MATCH && n >= 1 && n <= sizeof s_match) {
        memcpy(s_match, p, n);
        s_match_n = n;
        s_match_seq++;
    } else if (type == NP_GO) {
        s_go = 1;
        s_seed = n >= 4 ? np_get32(p) : 0;
        event_locked("the host started the game");
    } else if (type == NP_REFUSE && n >= 1) {
        static const char *const why[] = { "", "the lobby is full",
                                           "the host runs another netplay version",
                                           "not a BLiNX 2 netplay host",
                                           "the game already started" };
        event_locked("the host refused: %s", p[0] < 5 ? why[p[0]] : "unknown reason");
        s_refused = 1;
        close_link_locked(l, "refused");
    } else if (type == NP_BYE) {
        close_link_locked(l, "the host closed the lobby");
    }
}

/* ── the thread ────────────────────────────────────────────────────────── */

static void say_hello(struct link *l)
{
    uint8_t p[6 + NP_NAME];

    np_put32(p, NP_MAGIC);
    np_put16(p + 4, NP_VERSION);
    memset(p + 6, 0, NP_NAME);
    memcpy(p + 6, s_cfg.name, strnlen(s_cfg.name, NP_NAME - 1));
    queue_on(l, NP_HELLO, p, sizeof p);
}

static void on_connect_locked(ENetPeer *peer)
{
    char from[64] = "?";

    enet_peer_timeout(peer, 0, PEER_TIMEOUT_MIN, PEER_TIMEOUT_MAX);
    if (s_cfg.role != NP_HOST) {
        struct link *l = peer->data;
        if (!l)
            return;
        l->up = 1;
        s_said_dialing = 0;
        event_locked("connected to %s:%u, waiting for the host", s_cfg.addr, s_cfg.port);
        say_hello(l);
        return;
    }
    enet_address_get_host_ip(&peer->address, from, sizeof from);
    event_locked("a player is connecting from %s", from);
    for (int i = 0; i < MAX_LINKS; i++)
        if (!s_links[i].peer) {
            memset(&s_links[i], 0, sizeof s_links[i]);
            s_links[i].peer = peer;
            s_links[i].up = 1;
            peer->data = &s_links[i];
            return;
        }
    {
        uint8_t r = NP_REFUSE_FULL;
        event_locked("refused a player: the lobby is full");
        peer->data = NULL;
        send_to(peer, NP_REFUSE, &r, 1);
        enet_peer_disconnect_later(peer, 0);
    }
}

static void on_receive_locked(ENetPeer *peer, const ENetPacket *pk)
{
    struct link *l = peer->data;

    if (!l || !l->peer || pk->dataLength < 1)
        return;
    s_stats.received++;
    if (s_cfg.role == NP_HOST)
        host_message(l, pk->data[0], pk->data + 1, pk->dataLength - 1);
    else
        client_message(l, pk->data[0], pk->data + 1, pk->dataLength - 1);
}

static void service_locked(void)
{
    ENetEvent ev;

    while (s_enet && enet_host_service(s_enet, &ev, 0) > 0) {
        if (ev.type == ENET_EVENT_TYPE_CONNECT) {
            on_connect_locked(ev.peer);
        } else if (ev.type == ENET_EVENT_TYPE_RECEIVE) {
            on_receive_locked(ev.peer, ev.packet);
            enet_packet_destroy(ev.packet);
        } else if (ev.type == ENET_EVENT_TYPE_DISCONNECT) {
            struct link *l = ev.peer->data;
            if (l)
                close_link_locked(l, l->up ? "the connection dropped" : "no answer");
        }
    }
    if (s_enet)
        enet_host_flush(s_enet);
}

/* Client: a try at the host. The name is looked up outside the lock. */
static void dial(void)
{
    ENetAddress a;
    ENetPeer *peer;

    if (!s_said_dialing) {
        lock();
        event_locked("connecting to %s:%u", s_cfg.addr, s_cfg.port);
        s_said_dialing = 1;
        unlock();
    }
    memset(&a, 0, sizeof a);
    if (enet_address_set_host(&a, s_cfg.addr) != 0) {
        lock();
        event_locked("cannot find %s (an IPv4 address or name)", s_cfg.addr);
        s_retry_after_loss = 1;
        unlock();
        return;
    }
    a.port = s_cfg.port;
    lock();
    peer = enet_host_connect(s_enet, &a, CH_COUNT, NP_MAGIC);
    if (peer) {
        memset(&s_links[0], 0, sizeof s_links[0]);
        s_links[0].peer = peer;
        peer->data = &s_links[0];
        /* An unanswered try gives up after about 5 seconds. */
        enet_peer_timeout(peer, 0, PEER_TIMEOUT_MIN, PEER_TIMEOUT_MIN);
    } else {
        s_retry_after_loss = 1;
    }
    unlock();
}

static int any_peer_left(void)
{
    for (size_t i = 0; i < s_enet->peerCount; i++)
        if (s_enet->peers[i].state != ENET_PEER_STATE_DISCONNECTED)
            return 1;
    return 0;
}

static void loop(void)
{
    int retry_ms = 0;

    while (!s_stop) {
        if (s_cfg.role == NP_JOIN && !s_links[0].peer) {
            int refused;

            lock();
            if (s_retry_after_loss) {
                s_retry_after_loss = 0;
                retry_ms = 2000;
            }
            refused = s_refused;
            unlock();
            if (refused || retry_ms > 0) {
                lock();
                service_locked();       /* a refusal's disconnect still goes out */
                unlock();
                sleep_ms(50);
                retry_ms -= 50;
                continue;
            }
            dial();
        }
        lock();
        service_locked();
        unlock();
        {
            enet_uint32 wait = ENET_SOCKET_WAIT_RECEIVE;
            enet_socket_wait(s_enet->socket, &wait, 2);
        }
    }

    /* Goodbye: NP_BYE, then ENet's disconnect, given up to 200 ms to go. */
    lock();
    for (int i = 0; i < MAX_LINKS; i++) {
        struct link *l = &s_links[i];
        if (!l->peer)
            continue;
        queue_on(l, NP_BYE, NULL, 0);
        l->peer->data = NULL;
        enet_peer_disconnect_later(l->peer, 0);
        l->peer = NULL;
        l->up = 0;
    }
    enet_host_flush(s_enet);
    unlock();
    for (int waited = 0; waited < 200; waited += 10) {
        int left;
        lock();
        service_locked();
        left = any_peer_left();
        unlock();
        if (!left)
            break;
        sleep_ms(10);
    }
    lock();
    enet_host_destroy(s_enet);
    s_enet = NULL;
    unlock();
}

#ifdef _WIN32
static DWORD WINAPI thread_main(LPVOID p) { (void)p; loop(); return 0; }
#else
static void *thread_main(void *p) { (void)p; loop(); return NULL; }
#endif

/* ── start and stop ────────────────────────────────────────────────────── */

int np_config_parse(const char *text, struct np_config *cfg)
{
    const char *rest;
    char buf[sizeof ((struct np_config *)0)->addr];
    char *colon;
    unsigned long port = NP_DEFAULT_PORT;

    memset(cfg, 0, sizeof *cfg);
    cfg->port = NP_DEFAULT_PORT;
    if (!text)
        return 1;
    while (*text == ' ')
        text++;
    if (!*text || !strcmp(text, "off") || !strcmp(text, "0"))
        return 1;
    if (!strncmp(text, "host", 4) && (text[4] == '\0' || text[4] == ':')) {
        cfg->role = NP_HOST;
        rest = text[4] == ':' ? text + 5 : NULL;
        if (rest) {
            char *end;
            port = strtoul(rest, &end, 10);
            if (*end || port == 0 || port > 65535)
                goto bad;
        }
        cfg->port = (uint16_t)port;
        return 1;
    }
    if (!strncmp(text, "join:", 5) && text[5]) {
        snprintf(buf, sizeof buf, "%s", text + 5);
        /* host:port, but an IPv6 literal goes in brackets: [::1]:47250 */
        if (buf[0] == '[') {
            char *close = strchr(buf, ']');
            if (!close)
                goto bad;
            *close = '\0';
            if (close[1] == ':') {
                char *end;
                port = strtoul(close + 2, &end, 10);
                if (*end || port == 0 || port > 65535)
                    goto bad;
            } else if (close[1]) {
                goto bad;
            }
            snprintf(cfg->addr, sizeof cfg->addr, "%s", buf + 1);
        } else {
            colon = strrchr(buf, ':');
            if (colon && strchr(buf, ':') == colon) {
                char *end;
                *colon = '\0';
                port = strtoul(colon + 1, &end, 10);
                if (*end || port == 0 || port > 65535)
                    goto bad;
            }
            snprintf(cfg->addr, sizeof cfg->addr, "%s", buf);
        }
        if (!cfg->addr[0])
            goto bad;
        cfg->role = NP_JOIN;
        cfg->port = (uint16_t)port;
        return 1;
    }
bad:
    memset(cfg, 0, sizeof *cfg);
    cfg->port = NP_DEFAULT_PORT;
    return 0;
}

int np_start(const struct np_config *cfg)
{
    ENetAddress a;

    if (s_running || cfg->role == NP_OFF)
        return 0;
    if (enet_initialize() != 0)
        return 0;
    lock();
    s_cfg = *cfg;
    if (!s_cfg.port)
        s_cfg.port = NP_DEFAULT_PORT;
    s_cfg.name[NP_NAME - 1] = '\0';
    s_stop = 0;
    s_refused = 0;
    s_retry_after_loss = 0;
    s_said_dialing = 0;
    s_go = 0;
    s_seed = 0;
    s_mask = 0;
    s_my_port = -1;
    memset(s_names, 0, sizeof s_names);
    memset(s_pad, 0, sizeof s_pad);
    memset(s_state_n, 0, sizeof s_state_n);
    s_match_n = 0;
    s_match_seq = 0;
    memset(s_status_n, 0, sizeof s_status_n);
    s_items_head = s_items_n = 0;
    s_items_dropped = 0;
    memset(&s_stats, 0, sizeof s_stats);
    memset(s_links, 0, sizeof s_links);
    /* The host's room is one past the lobby, so a fourth joiner hears it
     * is full instead of no answer. */
    memset(&a, 0, sizeof a);
    a.host = ENET_HOST_ANY;
    a.port = s_cfg.port;
    s_enet = cfg->role == NP_HOST ? enet_host_create(&a, MAX_LINKS + 1, CH_COUNT, 0, 0)
                                  : enet_host_create(NULL, 1, CH_COUNT, 0, 0);
    if (!s_enet) {
        if (cfg->role == NP_HOST)
            event_locked("cannot host on UDP port %u: another program uses it (or it is blocked);"
                         " set another with netplay.port", s_cfg.port);
        else
            event_locked("cannot open a UDP socket");
        unlock();
        enet_deinitialize();
        return 0;
    }
    enet_host_compress_with_range_coder(s_enet);
    if (cfg->role == NP_HOST) {
        s_my_port = 0;
        s_mask = 1;
        memcpy(s_names[0], s_cfg.name, NP_NAME);
        event_locked("hosting on UDP port %u", s_cfg.port);
    }
    unlock();
    s_running = 1;
#ifdef _WIN32
    s_thread = CreateThread(NULL, 0, thread_main, NULL, 0, NULL);
    if (!s_thread) {
        s_running = 0;
        enet_host_destroy(s_enet);
        s_enet = NULL;
        enet_deinitialize();
        return 0;
    }
#else
    if (pthread_create(&s_thread, NULL, thread_main, NULL) != 0) {
        s_running = 0;
        enet_host_destroy(s_enet);
        s_enet = NULL;
        enet_deinitialize();
        return 0;
    }
#endif
    return 1;
}

void np_stop(void)
{
    if (!s_running)
        return;
    s_stop = 1;
#ifdef _WIN32
    WaitForSingleObject(s_thread, 5000);
    CloseHandle(s_thread);
#else
    pthread_join(s_thread, NULL);
#endif
    lock();
    s_running = 0;
    s_my_port = -1;
    s_mask = 0;
    unlock();
    enet_deinitialize();
}
