/*
 * netplay_proto.c - see netplay_proto.h.
 */
#include "netplay_proto.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

static const char *skip_ws(const char *s)
{
    while (*s && isspace((unsigned char)*s))
        s++;
    return s;
}

static int read_num(const char **s, unsigned long *v)
{
    char *end;

    *s = skip_ws(*s);
    if (!isdigit((unsigned char)**s))
        return 0;
    *v = strtoul(*s, &end, 0);
    if (end == *s)
        return 0;
    *s = skip_ws(end);
    return 1;
}

int np_fields_parse(const char *text, struct np_field *out, int max)
{
    const char *s = text;
    int n = 0;

    if (!text)
        return -1;
    s = skip_ws(s);
    if (!*s)
        return 0;
    for (;;) {
        unsigned long a, b, len;

        if (!read_num(&s, &a))
            return -1;
        if (*s == '+') {
            s++;
            if (!read_num(&s, &len))
                return -1;
        } else if (*s == '-') {
            s++;
            if (!read_num(&s, &b) || b <= a)
                return -1;
            len = b - a;
        } else {
            return -1;
        }
        if (len == 0 || a >= NP_RECORD || len > NP_RECORD - a || n >= max)
            return -1;
        out[n].off = (uint16_t)a;
        out[n].len = (uint16_t)len;
        n++;
        if (!*s)
            return n;
        if (*s != ',')
            return -1;
        s++;
    }
}

size_t np_fields_bytes(const struct np_field *f, int n)
{
    size_t t = 0;

    for (int i = 0; i < n; i++)
        t += f[i].len;
    return t;
}

size_t np_state_pack(const uint8_t *record, const struct np_field *f, int n,
                     uint8_t *out, size_t cap)
{
    size_t at = 1;

    if (n < 0 || n > 255 || cap < 1)
        return 0;
    out[0] = (uint8_t)n;
    for (int i = 0; i < n; i++) {
        if (cap - at < 4u + f[i].len)
            return 0;
        np_put16(out + at, f[i].off);
        np_put16(out + at + 2, f[i].len);
        memcpy(out + at + 4, record + f[i].off, f[i].len);
        at += 4u + f[i].len;
    }
    return at;
}

/* Walks a blob; with record NULL only checks it. Writes only the fields
 * wholly inside [lo, hi). */
static int walk(const uint8_t *blob, size_t n, uint8_t *record, size_t rec_size,
                size_t lo, size_t hi)
{
    int wrote = 0;
    size_t at = 1;
    int count;

    if (n < 1)
        return -1;
    count = blob[0];
    for (int i = 0; i < count; i++) {
        uint16_t off, len;

        if (n - at < 4)
            return -1;
        off = np_get16(blob + at);
        len = np_get16(blob + at + 2);
        if (len == 0 || off >= rec_size || len > rec_size - off || n - at - 4 < len)
            return -1;
        if (record && off >= lo && (size_t)off + len <= hi) {
            memcpy(record + off, blob + at + 4, len);
            wrote++;
        }
        at += 4u + len;
    }
    if (at != n)
        return -1;
    return record ? wrote : count;
}

int np_state_apply(const uint8_t *blob, size_t n, uint8_t *record, size_t rec_size)
{
    return np_state_apply_range(blob, n, record, rec_size, 0, rec_size);
}

int np_state_apply_range(const uint8_t *blob, size_t n, uint8_t *record, size_t rec_size,
                         size_t lo, size_t hi)
{
    if (walk(blob, n, NULL, rec_size, 0, rec_size) < 0)
        return -1;
    return walk(blob, n, record, rec_size, lo, hi);
}

int np_fields_team(const struct np_field *member, int n, struct np_field *out, int max)
{
    int k = 0;

    for (int m = 0; m < NP_MEMBERS; m++)
        for (int i = 0; i < n && k < max; i++) {
            if ((uint32_t)member[i].off + member[i].len > NP_ENTITY)
                continue;
            out[k].off = (uint16_t)(member[i].off + m * NP_ENTITY);
            out[k].len = member[i].len;
            k++;
        }
    return k;
}

/* The host's items: a fixed layout, see netplay_proto.h. */
size_t np_item_pack(const struct np_item *it, uint8_t *out, size_t cap)
{
    if (cap < NP_ITEM_BYTES)
        return 0;
    memset(out, 0, NP_ITEM_BYTES);
    out[0] = it->op;
    out[1] = it->host_slot;
    np_put16(out + 2, it->serial);
    out[4] = it->type;
    out[5] = it->variant;
    out[6] = it->has_vel;
    out[7] = it->entity;
    for (int i = 0; i < 3; i++) {
        np_put32(out + 12 + 4 * i, it->pos[i]);
        np_put32(out + 24 + 4 * i, it->vel[i]);
    }
    memcpy(out + 36, it->slot, NP_ITEM_SLOT);
    return NP_ITEM_BYTES;
}

int np_item_parse(const uint8_t *blob, size_t n, struct np_item *it)
{
    if (n < NP_ITEM_BYTES || blob[0] < NP_ITEM_SPAWN || blob[0] > NP_ITEM_TAKEN)
        return 0;
    it->op = blob[0];
    it->host_slot = blob[1];
    it->serial = np_get16(blob + 2);
    it->type = blob[4];
    it->variant = blob[5];
    it->has_vel = blob[6];
    it->entity = blob[7];
    for (int i = 0; i < 3; i++) {
        it->pos[i] = np_get32(blob + 12 + 4 * i);
        it->vel[i] = np_get32(blob + 24 + 4 * i);
    }
    memcpy(it->slot, blob + 36, NP_ITEM_SLOT);
    return 1;
}

size_t np_msg(uint8_t type, const void *payload, size_t n, uint8_t *out, size_t cap)
{
    if (n + 1 > NP_MAX_MSG || cap < n + 3)
        return 0;
    np_put16(out, (uint16_t)(n + 1));
    out[2] = type;
    if (n)
        memcpy(out + 3, payload, n);
    return n + 3;
}

static size_t need(const struct np_reader *r)
{
    if (r->have < 2)
        return 2 - r->have;
    return (size_t)np_get16(r->buf) + 2 - r->have;
}

size_t np_reader_feed(struct np_reader *r, const uint8_t *data, size_t n)
{
    size_t took = 0;

    while (took < n && !r->bad) {
        size_t want = need(r), k;

        if (want == 0)
            break;          /* a whole message waits: take it out first */
        k = n - took < want ? n - took : want;
        memcpy(r->buf + r->have, data + took, k);
        r->have += k;
        took += k;
        if (r->have >= 2) {
            uint16_t len = np_get16(r->buf);
            if (len == 0 || len > NP_MAX_MSG)
                r->bad = 1;
        }
    }
    return took;
}

int np_reader_next(struct np_reader *r, uint8_t *type, const uint8_t **payload, size_t *len)
{
    size_t total;

    if (r->bad || r->have < 2 || need(r) != 0)
        return 0;
    total = np_get16(r->buf);
    *type = r->buf[2];
    *payload = r->buf + 3;
    *len = total - 1;
    /* The caller reads the message before its next feed, which reuses buf. */
    r->have = 0;
    return 1;
}

int np_owners_parse(const char *text, int out[NP_PORTS])
{
    const char *s = text;
    int n = 0;

    for (int i = 0; i < NP_PORTS; i++)
        out[i] = -1;
    if (!text)
        return 0;
    s = skip_ws(s);
    if (!*s)
        return 0;
    for (;;) {
        unsigned long v;

        if (n >= NP_PORTS || !read_num(&s, &v) || v >= NP_PORTS)
            goto bad;
        out[n++] = (int)v;
        if (!*s)
            return n;
        if (*s != ',')
            goto bad;
        s++;
    }
bad:
    for (int i = 0; i < NP_PORTS; i++)
        out[i] = -1;
    return -1;
}

/* The host's match state: a fixed layout, see netplay_proto.h. */
size_t np_match_pack(const struct np_match *m, uint8_t *out, size_t cap)
{
    if (cap < NP_MATCH_BYTES)
        return 0;
    memset(out, 0, NP_MATCH_BYTES);
    np_put32(out + 0, m->phase);
    out[4] = m->round;
    out[5] = m->flag;
    out[6] = m->last;
    np_put32(out + 8, m->frames);
    np_put32(out + 12, m->count);
    np_put32(out + 16, m->held);
    np_put32(out + 20, m->mode);
    np_put32(out + 24, m->mark);
    np_put32(out + 28, m->fade);
    np_put32(out + 32, m->winner);
    np_put32(out + 36, m->started);
    np_put32(out + 40, m->elapsed);
    np_put32(out + 44, NP_MATCH_SCORES);
    for (int i = 0; i < NP_MATCH_SCORES; i++)
        np_put16(out + 48 + 2 * i, m->score[i]);
    return NP_MATCH_BYTES;
}

int np_match_parse(const uint8_t *blob, size_t n, struct np_match *m)
{
    if (n < NP_MATCH_BYTES || np_get32(blob + 44) != NP_MATCH_SCORES)
        return 0;
    m->phase = np_get32(blob + 0);
    m->round = blob[4];
    m->flag = blob[5];
    m->last = blob[6];
    m->frames = np_get32(blob + 8);
    m->count = np_get32(blob + 12);
    m->held = np_get32(blob + 16);
    m->mode = np_get32(blob + 20);
    m->mark = np_get32(blob + 24);
    m->fade = np_get32(blob + 28);
    m->winner = np_get32(blob + 32);
    m->started = np_get32(blob + 36);
    m->elapsed = np_get32(blob + 40);
    for (int i = 0; i < NP_MATCH_SCORES; i++)
        m->score[i] = np_get16(blob + 48 + 2 * i);
    return 1;
}
