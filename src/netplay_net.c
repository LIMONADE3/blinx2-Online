/*
 * netplay_net.c - see netplay_net.h.
 *
 * One thread owns the sockets. The game's thread only touches the shared
 * table and the links' send buffers, under one lock; the thread flushes
 * those buffers and reads, with a 5 ms select so a send waits at most that.
 * A link whose buffer fills (the peer stopped reading) drops messages
 * rather than stall the game; pads and states are latest-wins, so a drop
 * only costs a frame.
 */
#if !defined(_WIN32) && !defined(_DEFAULT_SOURCE)
#  define _DEFAULT_SOURCE 1     /* getaddrinfo, nanosleep, strnlen under -std=c11 */
#endif
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <winsock2.h>
#  include <ws2tcpip.h>
#  include <windows.h>
typedef SOCKET np_sock;
#  define NP_BAD_SOCK INVALID_SOCKET
#  define np_close closesocket
#  define np_errno() WSAGetLastError()
#  define np_blocked(e) ((e) == WSAEWOULDBLOCK || (e) == WSAEINPROGRESS)
#  define np_would_block() np_blocked(np_errno())
#else
#  include <arpa/inet.h>
#  include <errno.h>
#  include <fcntl.h>
#  include <netdb.h>
#  include <netinet/in.h>
#  include <netinet/tcp.h>
#  include <pthread.h>
#  include <sys/select.h>
#  include <sys/socket.h>
#  include <time.h>
#  include <unistd.h>
typedef int np_sock;
#  define NP_BAD_SOCK (-1)
#  define np_close close
#  define np_errno() errno
#  define np_blocked(e) ((e) == EAGAIN || (e) == EWOULDBLOCK || (e) == EINPROGRESS)
#  define np_would_block() np_blocked(np_errno())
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
static void set_nonblock(np_sock s) { u_long one = 1; ioctlsocket(s, FIONBIO, &one); }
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
static void set_nonblock(np_sock s) { fcntl(s, F_SETFL, fcntl(s, F_GETFL, 0) | O_NONBLOCK); }
#endif

static void set_nodelay(np_sock s)
{
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof one);
}

/* ── state ─────────────────────────────────────────────────────────────── */

#define OUT_CAP   131072
#define MAX_LINKS 3
#define EVENTS    8

struct link {
    np_sock s;
    struct np_reader rd;
    uint8_t out[OUT_CAP];
    size_t out_n;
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

/* Thread-owned, but the send buffers are filled under the lock too. */
static np_sock s_listen = NP_BAD_SOCK;
static struct link s_links[MAX_LINKS];
static int s_refused;           /* client: the host said no; stop retrying */
static int s_go;                /* the host started: np_started */
static uint32_t s_seed;         /* the host's seed, with the start */
static int s_retry_after_loss;  /* client: the link dropped; wait before the next try */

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

static void queue_on(struct link *l, uint8_t type, const void *payload, size_t n)
{
    uint8_t msg[NP_MAX_MSG + 3];
    size_t m;

    if (l->s == NP_BAD_SOCK)
        return;
    m = np_msg(type, payload, n, msg, sizeof msg);
    if (!m)
        return;
    if (OUT_CAP - l->out_n < m) {
        s_stats.dropped++;
        return;
    }
    memcpy(l->out + l->out_n, msg, m);
    l->out_n += m;
    s_stats.sent++;
}

/* Every link that holds a player, but `except`'s. */
static void queue_all(uint8_t type, const void *payload, size_t n, const struct link *except)
{
    for (int i = 0; i < MAX_LINKS; i++) {
        struct link *l = &s_links[i];
        if (l == except || l->s == NP_BAD_SOCK)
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

static void close_link_locked(struct link *l, const char *why)
{
    char nm[NP_NAME];

    if (l->s == NP_BAD_SOCK)
        return;
    np_close(l->s);
    l->s = NP_BAD_SOCK;
    l->out_n = 0;
    memset(&l->rd, 0, sizeof l->rd);
    if (s_cfg.role == NP_HOST) {
        if (l->port <= 0)
            event_locked("a connection closed before it joined: %s", why);
        if (l->port > 0) {
            port_name(l->port, nm, sizeof nm);
            event_locked("%s (player %d) left: %s", nm, l->port + 1, why);
            forget_port_locked(l->port);
            roster_locked();
        }
    } else {
        event_locked("lost the host: %s", why);
        s_retry_after_loss = 1;
        s_go = 0;
        s_my_port = -1;
        s_mask = 0;
        for (int p = 0; p < NP_PORTS; p++)
            forget_port_locked(p);
    }
    l->port = 0;
}

static void host_message(struct link *l, uint8_t type, const uint8_t *p, size_t n)
{
    uint8_t reply[4];

    if (type == NP_HELLO) {
        int port = 0;

        if (n < 6 + NP_NAME || np_get32(p) != NP_MAGIC) {
            reply[0] = NP_REFUSE_MAGIC;
            queue_on(l, NP_REFUSE, reply, 1);
            return;
        }
        if (np_get16(p + 4) != NP_VERSION) {
            reply[0] = NP_REFUSE_VERSION;
            queue_on(l, NP_REFUSE, reply, 1);
            event_locked("refused a player on protocol version %u (this build speaks %u)",
                         np_get16(p + 4), NP_VERSION);
            return;
        }
        if (l->port > 0)
            return;
        if (s_go) {
            reply[0] = NP_REFUSE_STARTED;
            queue_on(l, NP_REFUSE, reply, 1);
            event_locked("refused a player: the game already started");
            return;
        }
        for (int q = 1; q < NP_PORTS; q++)
            if (!(s_mask >> q & 1)) {
                port = q;
                break;
            }
        if (!port) {
            reply[0] = NP_REFUSE_FULL;
            queue_on(l, NP_REFUSE, reply, 1);
            event_locked("refused a player: the lobby is full");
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

static void read_link(struct link *l)
{
    uint8_t buf[4096];
    int got = (int)recv(l->s, (char *)buf, sizeof buf, 0);
    /* The error is read before anything else runs: taking the lock may
     * change the thread's last error on Windows. */
    int err = got < 0 ? np_errno() : 0;

    if (got < 0 && np_blocked(err))
        return;
    lock();
    if (got <= 0) {
        char why[48];
        if (got == 0)
            snprintf(why, sizeof why, "connection closed");
        else
            snprintf(why, sizeof why, "connection error %d", err);
        close_link_locked(l, why);
        unlock();
        return;
    }
    for (size_t at = 0; at < (size_t)got && l->s != NP_BAD_SOCK;) {
        uint8_t type;
        const uint8_t *payload;
        size_t len;

        at += np_reader_feed(&l->rd, buf + at, (size_t)got - at);
        if (l->rd.bad) {
            close_link_locked(l, "bad data");
            break;
        }
        while (l->s != NP_BAD_SOCK && np_reader_next(&l->rd, &type, &payload, &len)) {
            s_stats.received++;
            if (s_cfg.role == NP_HOST)
                host_message(l, type, payload, len);
            else
                client_message(l, type, payload, len);
        }
    }
    unlock();
}

static void flush_link(struct link *l)
{
    int put;

    lock();
    if (l->s == NP_BAD_SOCK || !l->out_n) {
        unlock();
        return;
    }
    put = (int)send(l->s, (const char *)l->out, (int)l->out_n, 0);
    if (put > 0) {
        memmove(l->out, l->out + put, l->out_n - (size_t)put);
        l->out_n -= (size_t)put;
    } else {
        int err = np_errno();
        if (!np_blocked(err)) {
            char why[48];
            snprintf(why, sizeof why, "send failed, error %d", err);
            close_link_locked(l, why);
        }
    }
    unlock();
}

static void accept_one(void)
{
    struct sockaddr_storage peer;
    socklen_t plen = sizeof peer;
    np_sock c = accept(s_listen, (struct sockaddr *)&peer, &plen);
    char from[64] = "?";

    if (c == NP_BAD_SOCK) {
        int err = np_errno();
        if (!np_blocked(err)) {
            lock();
            event_locked("accept failed, error %d", err);
            unlock();
        }
        return;
    }
    if (peer.ss_family == AF_INET)
        inet_ntop(AF_INET, &((struct sockaddr_in *)&peer)->sin_addr, from, sizeof from);
    else if (peer.ss_family == AF_INET6)
        inet_ntop(AF_INET6, &((struct sockaddr_in6 *)&peer)->sin6_addr, from, sizeof from);
    lock();
    event_locked("a player is connecting from %s", from);
    unlock();
    set_nonblock(c);
    set_nodelay(c);
    lock();
    for (int i = 0; i < MAX_LINKS; i++)
        if (s_links[i].s == NP_BAD_SOCK) {
            memset(&s_links[i], 0, sizeof s_links[i]);
            s_links[i].s = c;
            unlock();
            return;
        }
    event_locked("refused a player: the lobby is full");
    unlock();
    {
        uint8_t msg[8], r = NP_REFUSE_FULL;
        size_t m = np_msg(NP_REFUSE, &r, 1, msg, sizeof msg);
        send(c, (const char *)msg, (int)m, 0);
    }
    np_close(c);
}

static void set_port_alone(np_sock s)
{
    int one = 1;

#ifdef _WIN32
    setsockopt(s, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, (const char *)&one, sizeof one);
#else
    /* POSIX SO_REUSEADDR only lets a restarted host rebind past TIME_WAIT;
     * it never shares a port a listener holds. */
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof one);
#endif
}

static int open_listen(void)
{
    struct sockaddr_in6 a6;
    int zero = 0;
    np_sock s = socket(AF_INET6, SOCK_STREAM, 0);

    /* Dual-stack where there is IPv6, else IPv4 alone. The port is this
     * process's alone: on Windows SO_REUSEADDR would let the bind share a
     * port another program holds (which then takes the joins), so there it
     * is SO_EXCLUSIVEADDRUSE, and a taken port fails the host at once. */
    if (s != NP_BAD_SOCK) {
        setsockopt(s, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&zero, sizeof zero);
        set_port_alone(s);
        memset(&a6, 0, sizeof a6);
        a6.sin6_family = AF_INET6;
        a6.sin6_port = htons(s_cfg.port);
        if (bind(s, (struct sockaddr *)&a6, sizeof a6) == 0 && listen(s, 4) == 0) {
            s_listen = s;
            set_nonblock(s);
            return 1;
        }
        np_close(s);
    }
    s = socket(AF_INET, SOCK_STREAM, 0);
    if (s == NP_BAD_SOCK)
        return 0;
    {
        struct sockaddr_in a;
        set_port_alone(s);
        memset(&a, 0, sizeof a);
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        a.sin_port = htons(s_cfg.port);
        if (bind(s, (struct sockaddr *)&a, sizeof a) != 0 || listen(s, 4) != 0) {
            np_close(s);
            return 0;
        }
    }
    s_listen = s;
    set_nonblock(s);
    return 1;
}

/* Connects without blocking: each address gets up to 5 seconds, checked
 * every 250 ms so np_stop is never kept waiting. */
static np_sock dial(void)
{
    struct addrinfo hints, *res = NULL, *ai;
    char port[8];
    np_sock s = NP_BAD_SOCK;

    memset(&hints, 0, sizeof hints);
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    snprintf(port, sizeof port, "%u", s_cfg.port);
    if (getaddrinfo(s_cfg.addr, port, &hints, &res) != 0)
        return NP_BAD_SOCK;
    for (ai = res; ai && !s_stop; ai = ai->ai_next) {
        int done = 0;

        s = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
        if (s == NP_BAD_SOCK)
            continue;
        set_nonblock(s);
        if (connect(s, ai->ai_addr, (int)ai->ai_addrlen) == 0) {
            done = 1;
        } else if (np_would_block()
#ifdef _WIN32
                   || WSAGetLastError() == WSAEINPROGRESS
#endif
                   ) {
            for (int waited = 0; waited < 5000 && !s_stop && !done; waited += 250) {
                fd_set wr, ex;
                struct timeval tv = { 0, 250000 };
                int err = 0;
                socklen_t len = sizeof err;

                FD_ZERO(&wr);
                FD_ZERO(&ex);
                FD_SET(s, &wr);
                FD_SET(s, &ex);
                if (select((int)s + 1, NULL, &wr, &ex, &tv) <= 0)
                    continue;
                if (FD_ISSET(s, &ex))
                    break;
                if (getsockopt(s, SOL_SOCKET, SO_ERROR, (char *)&err, &len) == 0 && err == 0)
                    done = 1;
                else
                    break;
            }
        }
        if (done)
            break;
        np_close(s);
        s = NP_BAD_SOCK;
    }
    freeaddrinfo(res);
    if (s != NP_BAD_SOCK)
        set_nodelay(s);
    return s;
}

static void say_hello(struct link *l)
{
    uint8_t p[6 + NP_NAME];

    np_put32(p, NP_MAGIC);
    np_put16(p + 4, NP_VERSION);
    memset(p + 6, 0, NP_NAME);
    memcpy(p + 6, s_cfg.name, strnlen(s_cfg.name, NP_NAME - 1));
    queue_on(l, NP_HELLO, p, sizeof p);
}

static void loop(void)
{
    int retry_ms = 0, said_dialing = 0;

    while (!s_stop) {
        fd_set rd, wr;
        struct timeval tv = { 0, 5000 };
        np_sock top = 0;
        int any = 0;

        if (s_cfg.role == NP_JOIN && s_links[0].s == NP_BAD_SOCK) {
            np_sock c;

            if (s_retry_after_loss) {
                s_retry_after_loss = 0;
                retry_ms = 2000;
            }
            if (s_refused || retry_ms > 0) {
                sleep_ms(50);
                retry_ms -= 50;
                continue;
            }
            if (!said_dialing) {
                lock();
                event_locked("connecting to %s:%u", s_cfg.addr, s_cfg.port);
                unlock();
                said_dialing = 1;
            }
            c = dial();
            if (c == NP_BAD_SOCK) {
                retry_ms = 2000;
                continue;
            }
            lock();
            memset(&s_links[0], 0, sizeof s_links[0]);
            s_links[0].s = c;
            event_locked("connected to %s:%u, waiting for the host", s_cfg.addr, s_cfg.port);
            say_hello(&s_links[0]);
            unlock();
            said_dialing = 0;
        }

        FD_ZERO(&rd);
        FD_ZERO(&wr);
        if (s_listen != NP_BAD_SOCK) {
            FD_SET(s_listen, &rd);
            top = s_listen;
            any = 1;
        }
        lock();
        for (int i = 0; i < MAX_LINKS; i++) {
            struct link *l = &s_links[i];
            if (l->s == NP_BAD_SOCK)
                continue;
            FD_SET(l->s, &rd);
            if (l->out_n)
                FD_SET(l->s, &wr);
            if (l->s > top)
                top = l->s;
            any = 1;
        }
        unlock();
        if (!any) {
            sleep_ms(5);
            continue;
        }
        if (select((int)top + 1, &rd, &wr, NULL, &tv) < 0) {
            sleep_ms(5);
            continue;
        }
        if (s_listen != NP_BAD_SOCK && FD_ISSET(s_listen, &rd))
            accept_one();
        for (int i = 0; i < MAX_LINKS; i++) {
            struct link *l = &s_links[i];
            if (l->s != NP_BAD_SOCK && FD_ISSET(l->s, &rd))
                read_link(l);
            if (l->s != NP_BAD_SOCK)
                flush_link(l);  /* also what select did not flag: new data since */
        }
    }

    /* Goodbye, best effort. */
    lock();
    for (int i = 0; i < MAX_LINKS; i++) {
        struct link *l = &s_links[i];
        if (l->s == NP_BAD_SOCK)
            continue;
        queue_on(l, NP_BYE, NULL, 0);
        send(l->s, (const char *)l->out, (int)l->out_n, 0);
        np_close(l->s);
        l->s = NP_BAD_SOCK;
    }
    if (s_listen != NP_BAD_SOCK) {
        np_close(s_listen);
        s_listen = NP_BAD_SOCK;
    }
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
    if (s_running || cfg->role == NP_OFF)
        return 0;
#ifdef _WIN32
    {
        WSADATA w;
        if (WSAStartup(MAKEWORD(2, 2), &w) != 0)
            return 0;
    }
#endif
    lock();
    s_cfg = *cfg;
    if (!s_cfg.port)
        s_cfg.port = NP_DEFAULT_PORT;
    s_cfg.name[NP_NAME - 1] = '\0';
    s_stop = 0;
    s_refused = 0;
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
    for (int i = 0; i < MAX_LINKS; i++) {
        memset(&s_links[i], 0, sizeof s_links[i]);
        s_links[i].s = NP_BAD_SOCK;
    }
    unlock();
    if (cfg->role == NP_HOST) {
        if (!open_listen()) {
            lock();
            event_locked("cannot host on TCP port %u: another program uses it (or it is blocked);"
                         " set another with netplay.port", s_cfg.port);
            unlock();
            return 0;
        }
        lock();
        s_my_port = 0;
        s_mask = 1;
        memcpy(s_names[0], s_cfg.name, NP_NAME);
        event_locked("hosting on TCP port %u", s_cfg.port);
        unlock();
    }
    s_running = 1;
#ifdef _WIN32
    s_thread = CreateThread(NULL, 0, thread_main, NULL, 0, NULL);
    if (!s_thread) {
        s_running = 0;
        return 0;
    }
#else
    if (pthread_create(&s_thread, NULL, thread_main, NULL) != 0) {
        s_running = 0;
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
}
