/*
 * netplay_proto.h - the online VS mode's wire format, apart from sockets and
 * the guest so scripts/test_netplay.py can compile it alone.
 *
 * Model (milestone 1, client-authoritative movement): every machine runs
 * the match. Each player owns their own character: their machine sends
 * that character's state (chosen byte ranges of its 0xC30-byte player
 * record at 0xCD2440 + i * 0xC30) once a frame, and every other machine
 * writes those bytes over its copy of that player after the game's own
 * update of it (netplay_mod.c). Pads travel too, but only to drive the
 * menus (character and stage select) and, optionally, a remote
 * character's animation.
 *
 * Topology: a star. The host is port 0 and listens; up to three clients
 * connect over UDP (ENet, src/enet) and get ports 1..3. The host relays
 * every client's PAD and STATE to the other clients.
 *
 * A message is one ENet packet: u8 type, payload (netplay_net.c: STATE,
 * MATCH and STATUS unreliable, each on its own channel; the rest reliable
 * and in order on one). np_msg/np_reader's framing, u16 length (of what
 * follows), u8 type, payload, is what the TCP transport used.
 * Little-endian throughout.
 */
#ifndef CAT_NETPLAY_PROTO_H
#define CAT_NETPLAY_PROTO_H

#include <stddef.h>
#include <stdint.h>

#define NP_MAGIC        0x4E325842u     /* "BX2N" */
#define NP_VERSION      9u
#define NP_PORTS        4
#define NP_PAD_BYTES    18              /* the title's XINPUT_GAMEPAD packing */
#define NP_NAME         16
/* A player record, and the stride between them: the stage setup steps its
 * camera targets by 0xC30 from 0xCD2440 (0x618F4). The symbols' "0x30C"
 * counts dwords; read as bytes it put "player 2" inside player 1. */
#define NP_RECORD       0xC30u          /* a VS player's team: NP_MEMBERS entities */
#define NP_ENTITY       0x30Cu          /* one character (ent_player, 0xCD2440 + i * 0x30C) */
#define NP_MEMBERS      4               /* entity 4k is player k's own character, 4k+1..4k+3
                                           its teammates (the entity's id byte / 4 is the player) */
#define NP_MAX_FIELDS   128             /* a team: 4 members x their fields */
#define NP_MAX_MSG      4096            /* a whole team's state fits, with room */
/* Not 27015: that is Steam's game-server port, and another program
 * listening there took the joins on Windows (where SO_REUSEADDR let both
 * bind). 47250 is outside the ports games and Windows commonly use. */
#define NP_DEFAULT_PORT 47250

enum np_type {
    NP_HELLO   = 1,     /* C->H: magic u32, version u16, name[16] */
    NP_WELCOME = 2,     /* H->C: your port u8, version u16 */
    NP_ROSTER  = 3,     /* H->C: mask u8, names[4][16] */
    NP_PAD     = 4,     /* any: port u8, pad[18] */
    NP_STATE   = 5,     /* any: port u8, seq u32, blob (np_state_pack) */
    NP_REFUSE  = 6,     /* H->C: reason u8 (NP_REFUSE_*), then the host closes */
    NP_BYE     = 7,     /* any: nothing */
    NP_GO      = 8,     /* H->C: the host started; seed u32 (the menus' shared rand) */
    NP_MATCH   = 9,     /* H->C: seq u32, then an np_match blob: the host's match state */
    NP_STATUS  = 10,    /* any: port u8, seq u32, the player's status block (loadout, gold) */
    NP_ITEM    = 11     /* any: an np_item blob; the host relays a client's to the others */
};

enum { NP_REFUSE_FULL = 1, NP_REFUSE_VERSION = 2, NP_REFUSE_MAGIC = 3, NP_REFUSE_STARTED = 4 };

/* One byte range of the player record. */
struct np_field {
    uint16_t off, len;
};

/* "0x34+4,0xEC+24,0x130-0x144": ranges as off+len or lo-hi (hi exclusive),
 * decimal or 0x hex. Each must lie inside the record and be non-empty.
 * Returns the count (at most max), or -1 on a bad list (nothing kept). */
int np_fields_parse(const char *text, struct np_field *out, int max);

/* The bytes a field list covers. */
size_t np_fields_bytes(const struct np_field *f, int n);

/* A state blob from a record: u8 count, then per field off u16, len u16 and
 * the bytes. Returns the blob's size, 0 when it does not fit in cap. */
size_t np_state_pack(const uint8_t *record, const struct np_field *f, int n,
                     uint8_t *out, size_t cap);

/* Writes a blob's fields into a record of rec_size bytes. Every field is
 * checked before any byte is written: returns the fields written, or -1
 * (nothing written) on a malformed blob or a field outside the record. */
int np_state_apply(const uint8_t *blob, size_t n, uint8_t *record, size_t rec_size);
/* The same for the fields that lie wholly in [lo, hi) only (one member of a
 * team blob): returns the fields written, or -1 on a malformed blob. */
int np_state_apply_range(const uint8_t *blob, size_t n, uint8_t *record, size_t rec_size,
                         size_t lo, size_t hi);

/* A member's field list repeated for every member of a team, each copy
 * NP_ENTITY further: n fields in, n * NP_MEMBERS out (at most max). Fields
 * past NP_ENTITY are dropped. Returns the count. */
int np_fields_team(const struct np_field *member, int n, struct np_field *out, int max);

/* A message into out (type, payload): returns the bytes, 0 when it does
 * not fit or the payload is over NP_MAX_MSG. */
size_t np_msg(uint8_t type, const void *payload, size_t n, uint8_t *out, size_t cap);

/* The stream's reassembly: feed bytes, take whole messages out. */
struct np_reader {
    uint8_t buf[NP_MAX_MSG + 3];
    size_t have;
    int bad;                    /* a length past NP_MAX_MSG: drop the link */
};

/* Takes up to n bytes from data; returns how many it took (it stops at a
 * whole message, so call np_reader_next, then feed the rest). */
size_t np_reader_feed(struct np_reader *r, const uint8_t *data, size_t n);

/* 1 with *type, *payload and *len set when a whole message is buffered
 * (valid until the next feed or next call); 0 when not yet. */
int np_reader_next(struct np_reader *r, uint8_t *type, const uint8_t **payload, size_t *len);

static inline void np_put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void np_put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static inline uint16_t np_get16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }
static inline uint32_t np_get32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

/* ── the host's match state ──
 *
 * In a match the host owns the round: the phase the VS controller is in, its
 * counters, the clock and the scores. Once a frame it packs them into a
 * fixed blob (NP_MATCH_BYTES); the clients read it and bring their own
 * controller to it (netplay_mod.c). Little-endian, 4-byte floats as bits. */
#define NP_MATCH_SCORES 16              /* 4 players x 4 members, a u16 each */
#define NP_MATCH_BYTES  80u

struct np_match {
    uint32_t phase;                     /* the controller's phase (0xEB3BF4) */
    uint8_t round, flag;                /* round counter (0xEAE7C0), round-over flag (0xEAE7C3) */
    uint8_t last;                       /* 0xE9E53C: phase 3's intro shots are over (the fade
                                           then leads to phase 4, not the next shot) */
    uint32_t frames;                    /* 0xE981F8: frames in this phase */
    uint32_t count, held, mode, mark;   /* 0xE9E510, 0xE98C34, 0xEA9480, 0xEBA278 */
    uint32_t fade;                      /* 0xEAE80C, a float's bits */
    uint32_t winner, started;           /* 0xEAE7D8, 0xEAE7E0 */
    uint32_t elapsed;                   /* the round clock so far, a float's bits */
    uint16_t score[NP_MATCH_SCORES];
};

/* Pack into out (NP_MATCH_BYTES); 0 when cap is smaller. */
size_t np_match_pack(const struct np_match *m, uint8_t *out, size_t cap);
/* Read a blob: 1 when it is a whole one, else 0 and *m untouched. */
int np_match_parse(const uint8_t *blob, size_t n, struct np_match *m);

/* ── the items the host spawns ──
 *
 * In a VS match only the host runs the item drops (sub_000929A0); each
 * spawn goes to the clients, which spawn the same item through
 * ent_item_spawn and copy the host's slot over theirs. When a synced item
 * is gone on any machine (picked up, vacuumed, expired) it says so, and
 * the others free theirs. An item is named by the host's slot and the
 * spawn serial there. */
#define NP_ITEM_SLOT    0x6Cu           /* an item pool slot */
#define NP_ITEM_BYTES   (12u + 12u + 12u + NP_ITEM_SLOT)
/* SPAWN and GONE as above. TAKE: a machine's own character picked the
 * item up (entity), a claim to the host. TAKEN: the host's ruling, the
 * first claim; every machine keeps the item only with that entity.
 * SHOT: entity fired the synced item (host_slot): slot is the projectile
 * as it left. FIRE: entity's shot was a new item (no host slot): spawn
 * that slot. */
enum { NP_ITEM_SPAWN = 1, NP_ITEM_GONE = 2, NP_ITEM_TAKE = 3, NP_ITEM_TAKEN = 4, NP_ITEM_SHOT = 5,
       NP_ITEM_FIRE = 6 };

struct np_item {
    uint8_t op;                         /* NP_ITEM_SPAWN or NP_ITEM_GONE */
    uint8_t host_slot;                  /* the slot on the host */
    uint16_t serial;                    /* the slot's serial (+0xE) on the host */
    uint8_t type, variant, has_vel;     /* ent_item_spawn's type and variant; a velocity given */
    uint8_t entity;                     /* TAKE, TAKEN: the character (0xCD2440 + entity * 0x30C) */
    uint32_t pos[3], vel[3];            /* the spawn's position and velocity, floats' bits */
    uint8_t slot[NP_ITEM_SLOT];         /* SPAWN: the host's slot right after the spawn */
};

size_t np_item_pack(const struct np_item *it, uint8_t *out, size_t cap);
int np_item_parse(const uint8_t *blob, size_t n, struct np_item *it);

/* ── which machine owns which character ── */

/* The port of player record k in a VS session of n players: the game's
 * pad_menu_index[k] (the pad each menu player pressed START on), when the
 * first n entries are ports and no two are the same; else k itself (P1's
 * record on port 0, P2's on port 1, as the host gives the ports). The
 * first build read index[(id / 4) % 4] with id the record's byte at +0,
 * as the speed mod's walk does; in VS the ids are 0, 1, ... and that sent
 * every record to index[0]. */
static inline int np_record_port(int k, int n, const uint32_t index[4])
{
    if (k < 0 || k >= NP_PORTS)
        return -1;
    if (n < 1 || n > NP_PORTS)
        n = NP_PORTS;
    for (int i = 0; i < n; i++) {
        if (index[i] >= NP_PORTS)
            return k;
        for (int j = 0; j < i; j++)
            if (index[j] == index[i])
                return k;
    }
    return k < n ? (int)index[k] : k;
}

/* "0,1,2,3": the port of player records 0..3 by hand, for when the
 * game's own mapping above is not the one VS uses. Returns the count read
 * (1..4; the rest are -1), 0 when empty, -1 on a bad list. */
int np_owners_parse(const char *text, int out[NP_PORTS]);

/* The player record a hooked call is about: the first of the candidates
 * that is a record's start (base + k * NP_RECORD, k < NP_PORTS). Returns k,
 * or -1. */
static inline int np_record_index(uint32_t base, const uint32_t *cand, int n)
{
    for (int i = 0; i < n; i++) {
        uint32_t v = cand[i];
        if (v >= base && v < base + NP_PORTS * NP_RECORD && (v - base) % NP_RECORD == 0)
            return (int)((v - base) / NP_RECORD);
    }
    return -1;
}

/* The entity a hooked call is about: the first candidate that is an
 * entity's start (base + e * NP_ENTITY, e < NP_PORTS * NP_MEMBERS).
 * Returns e (its team e / NP_MEMBERS, member e % NP_MEMBERS), or -1. */
static inline int np_entity_index(uint32_t base, const uint32_t *cand, int n)
{
    for (int i = 0; i < n; i++) {
        uint32_t v = cand[i];
        if (v >= base && v < base + NP_PORTS * NP_RECORD && (v - base) % NP_ENTITY == 0)
            return (int)((v - base) / NP_ENTITY);
    }
    return -1;
}

#endif
