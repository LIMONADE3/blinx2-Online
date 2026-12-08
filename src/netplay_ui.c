/*
 * netplay_ui.c - see netplay_ui.h.
 */
#include "netplay_ui.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define HINT_CHOOSE "{ctl:ok} choose  {ctl:back} back"

static void copy(char *dst, size_t cap, const char *src, size_t n)
{
    if (n >= cap)
        n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static const char *trim(const char *s, const char *end, size_t *n)
{
    while (s < end && isspace((unsigned char)*s))
        s++;
    while (end > s && isspace((unsigned char)end[-1]))
        end--;
    *n = (size_t)(end - s);
    return s;
}

int npui_init(struct npui *u, const char *hosts)
{
    const char *s = hosts;

    memset(u, 0, sizeof *u);
    memset(u->digits, '0', sizeof u->digits);
    while (s && *s && u->n_hosts < NPUI_HOSTS) {
        const char *end = strchr(s, ','), *eq, *a;
        size_t n;

        if (!end)
            end = s + strlen(s);
        eq = memchr(s, '=', (size_t)(end - s));
        if (eq) {
            const char *lab = trim(s, eq, &n);
            copy(u->host_label[u->n_hosts], sizeof u->host_label[0], lab, n);
            a = trim(eq + 1, end, &n);
        } else {
            a = trim(s, end, &n);
            copy(u->host_label[u->n_hosts], sizeof u->host_label[0], a, n);
        }
        if (n) {
            copy(u->host_addr[u->n_hosts], sizeof u->host_addr[0], a, n);
            if (!u->host_label[u->n_hosts][0])
                copy(u->host_label[u->n_hosts], sizeof u->host_label[0], a, n);
            u->n_hosts++;
        }
        s = *end ? end + 1 : end;
    }
    return u->n_hosts;
}

void npui_open(struct npui *u, int screen)
{
    u->screen = screen;
    u->cur = 0;
}

/* JOIN's rows: the hosts, the last address when it is not one of them,
 * then "Enter an address". */
static int show_last(const struct npui *u)
{
    if (!u->last[0])
        return 0;
    for (int i = 0; i < u->n_hosts; i++)
        if (!strcmp(u->host_addr[i], u->last))
            return 0;
    return 1;
}

static int join_rows(const struct npui *u)
{
    return u->n_hosts + show_last(u) + 1;
}

static int rows(const struct npui *u)
{
    switch (u->screen) {
    case NPUI_MODE: case NPUI_ONLINE: case NPUI_SESSION: return 2;
    case NPUI_JOIN: return join_rows(u);
    default: return 0;
    }
}

static int players(const struct npui_view *v)
{
    int n = 0;

    for (int p = 0; p < 4; p++)
        n += (int)(v->ports >> p & 1);
    return n;
}

void npui_addr(const struct npui *u, char *out, size_t cap)
{
    snprintf(out, cap, "%d.%d.%d.%d",
             (u->digits[0] - '0') * 100 + (u->digits[1] - '0') * 10 + (u->digits[2] - '0'),
             (u->digits[3] - '0') * 100 + (u->digits[4] - '0') * 10 + (u->digits[5] - '0'),
             (u->digits[6] - '0') * 100 + (u->digits[7] - '0') * 10 + (u->digits[8] - '0'),
             (u->digits[9] - '0') * 100 + (u->digits[10] - '0') * 10 + (u->digits[11] - '0'));
}

static int addr_ok(const struct npui *u)
{
    for (int i = 0; i < 12; i += 3) {
        int v = (u->digits[i] - '0') * 100 + (u->digits[i + 1] - '0') * 10 + (u->digits[i + 2] - '0');
        if (v > 255)
            return 0;
    }
    return 1;
}

int npui_addr_set(struct npui *u, const char *ipv4)
{
    unsigned a[4];
    char tail;

    if (!ipv4 || sscanf(ipv4, "%u.%u.%u.%u%c", &a[0], &a[1], &a[2], &a[3], &tail) != 4)
        return 0;
    for (int i = 0; i < 4; i++) {
        if (a[i] > 255)
            return 0;
    }
    for (int i = 0; i < 4; i++) {
        u->digits[3 * i] = (char)('0' + a[i] / 100);
        u->digits[3 * i + 1] = (char)('0' + a[i] / 10 % 10);
        u->digits[3 * i + 2] = (char)('0' + a[i] % 10);
    }
    return 1;
}

static int join(struct npui *u, const char *addr)
{
    snprintf(u->target, sizeof u->target, "%s", addr);
    snprintf(u->last, sizeof u->last, "%s", addr);
    u->screen = NPUI_JOINING;
    u->cur = 0;
    return NPUI_C_JOIN;
}

int npui_key(struct npui *u, int key, const struct npui_view *v)
{
    int n = rows(u);

    if (u->screen == NPUI_CLOSED || key == NPUI_NONE)
        return NPUI_C_NONE;
    if (n && (key == NPUI_UP || key == NPUI_DOWN)) {
        u->cur = (u->cur + (key == NPUI_DOWN ? 1 : n - 1)) % n;
        return NPUI_C_NONE;
    }
    switch (u->screen) {
    case NPUI_MODE:
        if (key == NPUI_BACK || (key == NPUI_OK && u->cur == 0)) {
            u->screen = NPUI_CLOSED;
            return NPUI_C_LOCAL;
        }
        if (key == NPUI_OK)
            npui_open(u, NPUI_ONLINE);
        return NPUI_C_NONE;

    case NPUI_ONLINE:
        if (key == NPUI_BACK) {
            npui_open(u, NPUI_MODE);
            u->cur = 1;
        } else if (key == NPUI_OK && u->cur == 0) {
            npui_open(u, NPUI_HOST);
            return NPUI_C_HOST;
        } else if (key == NPUI_OK) {
            npui_open(u, NPUI_JOIN);
        }
        return NPUI_C_NONE;

    case NPUI_HOST:
        if (key == NPUI_BACK) {
            npui_open(u, NPUI_ONLINE);
            return NPUI_C_CANCEL;
        }
        if (key == NPUI_OK && v && players(v) >= 2)
            return NPUI_C_GO;
        return NPUI_C_NONE;

    case NPUI_JOIN:
        if (key == NPUI_BACK) {
            npui_open(u, NPUI_ONLINE);
            u->cur = 1;
        } else if (key == NPUI_OK) {
            if (u->cur < u->n_hosts)
                return join(u, u->host_addr[u->cur]);
            if (show_last(u) && u->cur == u->n_hosts) {
                char addr[NPUI_ADDR_LEN];
                snprintf(addr, sizeof addr, "%s", u->last);
                return join(u, addr);
            }
            npui_addr_set(u, u->last);
            u->screen = NPUI_ADDR;
            u->addr_cur = 0;
        }
        return NPUI_C_NONE;

    case NPUI_ADDR:
        switch (key) {
        case NPUI_UP:
        case NPUI_DOWN: {
            char *d = &u->digits[u->addr_cur];
            *d = (char)('0' + ((*d - '0') + (key == NPUI_UP ? 1 : 9)) % 10);
            break;
        }
        case NPUI_LEFT:
            u->addr_cur = (u->addr_cur + 11) % 12;
            break;
        case NPUI_RIGHT:
            u->addr_cur = (u->addr_cur + 1) % 12;
            break;
        case NPUI_BACK:
            u->screen = NPUI_JOIN;
            u->cur = join_rows(u) - 1;
            break;
        case NPUI_OK:
            if (addr_ok(u)) {
                char addr[NPUI_ADDR_LEN];
                npui_addr(u, addr, sizeof addr);
                return join(u, addr);
            }
            break;
        }
        return NPUI_C_NONE;

    case NPUI_JOINING:
        if (key == NPUI_BACK) {
            npui_open(u, NPUI_JOIN);
            return NPUI_C_CANCEL;
        }
        return NPUI_C_NONE;

    case NPUI_SESSION:
        if (key == NPUI_BACK || (key == NPUI_OK && u->cur == 0)) {
            u->screen = NPUI_CLOSED;
            return NPUI_C_RESUME;
        }
        if (key == NPUI_OK) {
            u->screen = NPUI_CLOSED;
            return NPUI_C_LEAVE;
        }
        return NPUI_C_NONE;
    }
    return NPUI_C_NONE;
}

int npui_started(struct npui *u)
{
    if (u->screen == NPUI_HOST || u->screen == NPUI_JOINING) {
        u->screen = NPUI_CLOSED;
        return 1;
    }
    return 0;
}

/* ── the text ─────────────────────────────────────────────────────────── */

struct out {
    char *p;
    size_t cap, len;
};

#if defined(__GNUC__)
__attribute__((format(printf, 2, 3)))
#endif
static void put(struct out *o, const char *fmt, ...)
{
    va_list ap;
    int k;

    if (o->len >= o->cap)
        return;
    if (o->len)
        o->p[o->len++] = '\n';
    if (o->len >= o->cap) {
        o->p[o->cap - 1] = '\0';
        return;
    }
    va_start(ap, fmt);
    k = vsnprintf(o->p + o->len, o->cap - o->len, fmt, ap);
    va_end(ap);
    if (k > 0)
        o->len += (size_t)k < o->cap - o->len ? (size_t)k : o->cap - o->len - 1;
}

static void row(struct out *o, const struct npui *u, int i, const char *label)
{
    put(o, "%s %s", u->cur == i ? ">" : " ", label);
}

static void roster(struct out *o, const struct npui_view *v)
{
    char line[2][64];

    for (int h = 0; h < 2; h++) {
        int len = 0;
        for (int p = 2 * h; p < 2 * h + 2; p++) {
            const char *nm = !(v->ports >> p & 1) ? "--"
                             : p == v->my_port      ? "You"
                             : v->names[p][0]       ? v->names[p]
                                                    : "Player";
            len += snprintf(line[h] + len, sizeof line[h] - (size_t)len, "%sP%d %.15s",
                            p % 2 ? "   " : "", p + 1, nm);
        }
    }
    put(o, "%s", line[0]);
    put(o, "%s", line[1]);
}

void npui_text(const struct npui *u, const struct npui_view *v, char *out, size_t cap)
{
    struct out o = { out, cap, 0 };
    static const struct npui_view none = { 0, -1, 0, { "" }, 0, NULL };

    if (!cap)
        return;
    out[0] = '\0';
    if (!v)
        v = &none;
    switch (u->screen) {
    case NPUI_CLOSED:
        return;
    case NPUI_MODE:
        put(&o, "VS");
        row(&o, u, 0, "Local game (this console)");
        row(&o, u, 1, "Online game");
        put(&o, "{ctl:ok} choose");
        return;
    case NPUI_ONLINE:
        put(&o, "Online VS");
        row(&o, u, 0, "Host a game");
        row(&o, u, 1, "Join a game");
        put(&o, HINT_CHOOSE);
        return;
    case NPUI_HOST:
        put(&o, "Online VS: hosting");
        if (v->note)
            put(&o, "%.110s", v->note);
        else
            put(&o, "TCP port %u: give the others your address", (unsigned)v->tcp_port);
        roster(&o, v);
        put(&o, players(v) >= 2 ? "{ctl:ok} start  {ctl:back} cancel"
                                : "Waiting for players...  {ctl:back} cancel");
        return;
    case NPUI_JOIN: {
        int n = join_rows(u), top = u->cur > 2 ? u->cur - 2 : 0;
        put(&o, "Join a game");
        for (int i = top; i < n && i < top + 3; i++) {
            char label[160];
            if (i < u->n_hosts)
                snprintf(label, sizeof label, "%s", u->host_label[i]);
            else if (show_last(u) && i == u->n_hosts)
                snprintf(label, sizeof label, "Last: %.100s", u->last);
            else
                snprintf(label, sizeof label, "Enter an address");
            row(&o, u, i, label);
        }
        put(&o, HINT_CHOOSE);
        return;
    }
    case NPUI_ADDR: {
        char shown[40];
        int len = 0;
        for (int i = 0; i < 12; i++) {
            if (i && i % 3 == 0)
                shown[len++] = '.';
            if (i == u->addr_cur) {
                shown[len++] = '[';
                shown[len++] = u->digits[i];
                shown[len++] = ']';
            } else {
                shown[len++] = u->digits[i];
            }
        }
        shown[len] = '\0';
        put(&o, "Join: the host's address");
        put(&o, "  %s%s", shown, addr_ok(u) ? "" : "  (a part is over 255)");
        put(&o, "{ctl:up}{ctl:down} digit  {ctl:left}{ctl:right} move");
        put(&o, "{ctl:ok} connect  {ctl:back} back");
        return;
    }
    case NPUI_JOINING:
        put(&o, "Online VS: joining");
        if (v->connected) {
            put(&o, "In %.100s's lobby as P%d", v->names[0][0] ? v->names[0] : "the host",
                v->my_port + 1);
            roster(&o, v);
            put(&o, "Waiting for the host to start  {ctl:back} leave");
        } else {
            put(&o, "Connecting to %.100s...", u->target);
            if (v->note)
                put(&o, "%.110s", v->note);
            put(&o, "{ctl:back} cancel");
        }
        return;
    case NPUI_SESSION:
        put(&o, "Online VS");
        row(&o, u, 0, "Resume");
        row(&o, u, 1, "Leave the online game");
        put(&o, HINT_CHOOSE);
        return;
    }
}
