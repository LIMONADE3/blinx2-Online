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

/* Walks a blob; with record NULL only checks it. */
static int walk(const uint8_t *blob, size_t n, uint8_t *record, size_t rec_size)
{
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
        if (record)
            memcpy(record + off, blob + at + 4, len);
        at += 4u + len;
    }
    return at == n ? count : -1;
}

int np_state_apply(const uint8_t *blob, size_t n, uint8_t *record, size_t rec_size)
{
    if (walk(blob, n, NULL, rec_size) < 0)
        return -1;
    return walk(blob, n, record, rec_size);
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
