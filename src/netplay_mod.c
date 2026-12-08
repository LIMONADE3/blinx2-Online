/*
 * netplay_mod.c - the online VS mode, milestone 1 (netplay_mod.h,
 * docs/netplay.md).
 *
 * The session (netplay_net.c) starts at init from mods."netplay.session"
 * (RECOMP_NETPLAY): "host" or "join:<address>". From then on:
 *
 *   - Pads: every machine's title sees the same players on the same ports
 *     (netplay_pad.c), so the menus follow every player.
 *   - In a VS match (stage_team_mode 0xB21CB4 == 3, with player updates
 *     running): once a frame this mod packs the fields of its own player's
 *     record (mods."netplay.fields") and sends them; after the game's
 *     update of each other player (ent_player_update, 0x176150, post hook)
 *     it writes that player's last received fields over the record. With
 *     mods."netplay.remote" = skip, the update of a remote player does not
 *     run at all while fresh state arrives.
 *   - Own view: from the first frame of a VS match, the camera set holds
 *     one view, this machine's player's, full screen (mods."netplay.view"
 *     = own, the default). The lobby and menus keep the 4-way split.
 *     The game keeps its cameras at cam_views 0x4B2718 (+0 the array of
 *     0x140-byte cam_state, +8 the count) and a view count at 0xAF0EE0
 *     (1 in single player, the player count in split screen, both set by
 *     the stage setup sub_000606F0). This mod copies the camera that
 *     follows its own player (cam_state +0x78 is the followed object) into
 *     entry 0 and sets both counts to 1, so the render builds and draws
 *     one view and lookups of any camera index past the count get entry 0
 *     (sub_0002E060). Entry 0 and the counts go back when the match ends,
 *     and before every stage setup (netplay_stage_setup).
 *   - mods."netplay.trace" = <file>: the own player's record words that
 *     changed, a line each per frame, to find which offsets hold the
 *     facing, the animation and the weapon (the next fields to send).
 *
 * What it does not do yet: shots, hits, health, items, crystals, time
 * controls and scores still run on each machine alone, so they disagree.
 * Those are the next milestones (docs/netplay.md).
 */
#include <stddef.h>
#include "netplay_mod.h"

#if defined(RECOMP_ENV_HAVE_ENHANCE_KEYS) && defined(__has_include)
#  if __has_include("mod.h")
#    include "mod.h"
#    if XBOX_MOD_API_VERSION >= 7
#      define NETPLAY_MOD 1
#    endif
#  endif
#endif

#ifdef NETPLAY_MOD

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "enhance_menu.h"
#include "netplay_net.h"
#include "netplay_pad.h"
#include "netplay_proto.h"

#define VA_PLAYERS       0x00CD2440u    /* player records, NP_RECORD each */
#define VA_PLAYER_UPDATE 0x00176150u    /* ent_player_update(player), every frame */
#define VA_TEAM_MODE     0x00B21CB4u    /* stage_team_mode: 3 in VS */
#define VA_N_PLAYERS     0x00B22E3Cu    /* players in the session */
#define VA_PAD_INDEX     0x00AE7A10u    /* pad_menu_index: a pad slot per player */
#define VA_CAM_VIEWS     0x004B2718u    /* +0 cam_state array, +4 current, +8 count */
#define VA_VIEW_COUNT    0x00AF0EE0u    /* views drawn: 1, or the players in split screen */
#define CAM_STATE        0x140u
#define CAM_TARGET       0x78u          /* cam_state: the followed object */
#define TEAM_MODE_VS     3u

#define DEFAULT_FIELDS "0x34+4,0xEC+24,0x130+4,0x138+4,0x140+4,0x154+4"
#define STALE_FRAMES   30               /* no new state for this long: let go */

enum { SET_ENABLE, SET_MATCH_INPUT, SET_REMOTE, SET_VIEW, SET_N };
enum { MI_NONE, MI_RELAY };
enum { RM_OVERWRITE, RM_SKIP };
enum { VIEW_OWN, VIEW_SPLIT };

static const char *const k_offon[] = { "off", "on", NULL };
static const char *const k_match_input[] = { "none", "relay", NULL };
static const char *const k_remote[] = { "overwrite", "skip", NULL };
static const char *const k_view[] = { "own", "split", NULL };

static const struct xbox_mod_setting k_set[SET_N] = {
    [SET_ENABLE] = { "enable", NULL, NULL, NULL, "Online VS",
      "Online VS lobbies. Set mods.\"netplay.session\" (or RECOMP_NETPLAY) to host or"
      " join:<address> and restart; see docs/netplay.md.",
      NULL, XBOX_SET_ENUM, ENHANCE_LIVE_RESTART, XBOX_SET_ENABLE, 1, 0, 0, 0, k_offon },
    [SET_MATCH_INPUT] = { "match_input", NULL, NULL, NULL, "Remote pads in a match",
      "none: in a match the other players' characters move only by the state their"
      " machines send. relay: their pads drive them too (animations), corrected by"
      " that state every frame.",
      NULL, XBOX_SET_ENUM, ENHANCE_LIVE, 0, MI_NONE, 0, 0, 0, k_match_input },
    [SET_REMOTE] = { "remote", NULL, NULL, NULL, "Remote players",
      "overwrite: the game updates every player, then the received state is written"
      " over the others. skip: the game does not update the others at all.",
      NULL, XBOX_SET_ENUM, ENHANCE_LIVE, 0, RM_OVERWRITE, 0, 0, 0, k_remote },
    [SET_VIEW] = { "view", NULL, NULL, NULL, "Match view",
      "own: in a match this machine draws only its own player's view, full screen;"
      " the other views are not drawn. split: the 4-way split, as on one console.",
      NULL, XBOX_SET_ENUM, ENHANCE_LIVE, 0, VIEW_OWN, 0, 0, 0, k_view },
};

static const struct xbox_mod_desc k_desc = {
    XBOX_MOD_DESC_VERSION, sizeof k_desc, "Online VS",
    "Online lobbies for the VS mode: each player's machine sends where its own"
    " character is. Milestone 1: movement only; shots, hits and items are not shared yet.",
    NULL, "0.1",
    k_set, SET_N, NULL, 0
};

static const struct xbox_mod s_mod;
static const struct xbox_mod_api *s_api;

/* Guest thread. */
static int s_on, s_started;
static struct np_field s_fields[NP_MAX_FIELDS];
static int s_n_fields;
static int s_owners[NP_PORTS];
static int s_have_owners;
static uint32_t s_frame;
static uint32_t s_updates_frame;        /* s_frame when a player update last ran */
static int s_in_match;
static uint32_t s_seen_seq[NP_PORTS], s_seen_at[NP_PORTS];
static uint32_t s_applied[NP_PORTS];
static FILE *s_trace;
static uint8_t s_trace_prev[NP_RECORD];
static int s_trace_have;
static char s_shown[256];
static uint32_t s_last_team_mode = 0xFFFFFFFFu, s_last_n = 0xFFFFFFFFu;

/* The own view: what the collapse changed, to put back. */
static int s_view_on;
static uint32_t s_view_array;           /* cam_views +0 when collapsed */
static uint32_t s_view_count0, s_view_n0;
static uint8_t s_view_entry0[CAM_STATE];
static int s_view_rewritten;
static int s_view_tried;                /* this match: one collapse attempt */

static inline uint32_t rd32(uint32_t va) { return XBOX_MOD_MEM32(s_api, va); }
static inline uint8_t *at(uint32_t va) { return (uint8_t *)(s_api->mem + va); }

/* The port of player record k: by hand (mods."netplay.owners"), else as
 * the game's walk finds its pad. */
static int record_port(int k)
{
    uint32_t index[4];

    if (s_have_owners)
        return s_owners[k];
    for (int i = 0; i < 4; i++)
        index[i] = rd32(VA_PAD_INDEX + 4u * (uint32_t)i);
    return np_player_port((int8_t)*at(VA_PLAYERS + (uint32_t)k * NP_RECORD), index);
}

static int n_players(void)
{
    uint32_t n = rd32(VA_N_PLAYERS);

    return n >= 1 && n <= NP_PORTS ? (int)n : NP_PORTS;
}

/* Fresh state from port's machine: new within STALE_FRAMES. */
static int fresh(int port, uint8_t *blob, size_t cap, size_t *n)
{
    uint32_t seq = 0;

    *n = np_get_state(port, blob, cap, &seq);
    if (!*n)
        return 0;
    if (seq != s_seen_seq[port]) {
        s_seen_seq[port] = seq;
        s_seen_at[port] = s_frame;
    }
    return s_frame - s_seen_at[port] <= STALE_FRAMES;
}

/* The record a hooked ent_player_update is about, from whichever register
 * or argument carries it. */
static int hooked_record(const struct xbox_mod_call *c)
{
    uint32_t cand[4];
    int n = 0;

    cand[n++] = c->ecx;
    cand[n++] = XBOX_MOD_ARG32(s_api, c, 0);
    if (s_api->version >= 12)
        cand[n++] = c->in_eax;
    return np_record_index(VA_PLAYERS, cand, n);
}

static int remote_port_of(int k)
{
    int port, my = np_my_port();

    if (k < 0 || my < 0)
        return -1;
    port = record_port(k);
    if (port < 0 || port == my || !(np_ports() >> port & 1))
        return -1;
    return port;
}

static void update_pre(struct xbox_mod_call *c, void *user)
{
    uint8_t blob[NP_MAX_MSG];
    size_t n;
    int k, port;

    (void)user;
    s_updates_frame = s_frame;
    if (!s_in_match || s_api->setting(&k_desc, SET_REMOTE) != RM_SKIP)
        return;
    k = hooked_record(c);
    port = remote_port_of(k);
    if (port < 0 || !fresh(port, blob, sizeof blob, &n))
        return;
    if (np_state_apply(blob, n, at(VA_PLAYERS + (uint32_t)k * NP_RECORD), NP_RECORD) >= 0)
        s_applied[port]++;
    c->eax = 0;
    c->skip = 1;
}

static void update_post(struct xbox_mod_call *c, void *user)
{
    uint8_t blob[NP_MAX_MSG];
    size_t n;
    int k, port;

    (void)user;
    if (!s_in_match || c->skip)
        return;
    k = hooked_record(c);
    port = remote_port_of(k);
    if (port < 0 || !fresh(port, blob, sizeof blob, &n))
        return;
    if (np_state_apply(blob, n, at(VA_PLAYERS + (uint32_t)k * NP_RECORD), NP_RECORD) >= 0)
        s_applied[port]++;
}

static void log_players(void)
{
    char line[160];
    int len = 0;

    for (int k = 0; k < n_players(); k++)
        len += snprintf(line + len, sizeof line - (size_t)len, "%s%d:id=%d,port=%d",
                        k ? " " : "", k, (int8_t)*at(VA_PLAYERS + (uint32_t)k * NP_RECORD),
                        record_port(k));
    s_api->log(&s_mod, "players %s (me: port %d)", line, np_my_port());
}

static void trace_own(int k)
{
    const uint8_t *rec = at(VA_PLAYERS + (uint32_t)k * NP_RECORD);

    if (!s_trace)
        return;
    if (s_trace_have) {
        for (uint32_t off = 0; off < NP_RECORD; off += 4) {
            uint32_t was, now;
            float f;

            memcpy(&was, s_trace_prev + off, 4);
            memcpy(&now, rec + off, 4);
            if (was == now)
                continue;
            memcpy(&f, &now, 4);
            fprintf(s_trace, "%u\t%d\t0x%03X\t%08X\t%08X\t%g\n", s_frame, k, off, was, now,
                    (double)f);
        }
    }
    memcpy(s_trace_prev, rec, NP_RECORD);
    s_trace_have = 1;
}

/* ── the own view ─────────────────────────────────────────────────────── */

/* Puts back entry 0 and both counts, if this mod changed them and the set
 * is still the one it changed. */
static void view_restore(const char *why)
{
    if (!s_view_on)
        return;
    s_view_on = 0;
    if (rd32(VA_CAM_VIEWS) != s_view_array || !s_view_array) {
        s_api->log(&s_mod, "own view: the camera set moved (%s); left as the game made it", why);
        return;
    }
    memcpy(at(s_view_array), s_view_entry0, CAM_STATE);
    XBOX_MOD_MEM32(s_api, VA_CAM_VIEWS + 8u) = s_view_count0;
    XBOX_MOD_MEM32(s_api, VA_VIEW_COUNT) = s_view_n0;
    s_api->log(&s_mod, "own view off (%s): %u views again", why, s_view_n0);
}

static void trace_views(uint32_t arr, uint32_t count)
{
    if (!s_trace)
        return;
    for (uint32_t i = 0; i < count && i < NP_PORTS; i++) {
        const uint8_t *e = at(arr + i * CAM_STATE);
        fprintf(s_trace, "# view %u at 0x%08X:", i, arr + i * CAM_STATE);
        for (uint32_t off = 0; off < CAM_STATE; off += 4) {
            uint32_t w;
            memcpy(&w, e + off, 4);
            fprintf(s_trace, "%s%08X", off % 32 ? " " : (off ? "\n#   " : " "), w);
        }
        fprintf(s_trace, "\n");
    }
}

/* Collapses the set to the view that follows record k: copies it into
 * entry 0 and sets both counts to 1. */
static void view_collapse(int k)
{
    uint32_t arr = rd32(VA_CAM_VIEWS), count = rd32(VA_CAM_VIEWS + 8u);
    uint32_t n = rd32(VA_VIEW_COUNT), rec = VA_PLAYERS + (uint32_t)k * NP_RECORD;
    int m = -1;

    if (!arr || count < 2 || count > NP_PORTS) {
        s_api->log(&s_mod, "own view: %u cameras at 0x%08X, nothing to collapse", count, arr);
        return;
    }
    trace_views(arr, count);
    for (uint32_t i = 0; i < count; i++)
        if (rd32(arr + i * CAM_STATE + CAM_TARGET) == rec) {
            m = (int)i;
            break;
        }
    if (m < 0) {
        m = k < (int)count ? k : 0;
        s_api->log(&s_mod, "own view: no camera follows record %d (0x%08X); using view %d", k, rec, m);
    }
    memcpy(s_view_entry0, at(arr), CAM_STATE);
    s_view_array = arr;
    s_view_count0 = count;
    s_view_n0 = n;
    if (m != 0)
        memcpy(at(arr), at(arr + (uint32_t)m * CAM_STATE), CAM_STATE);
    XBOX_MOD_MEM32(s_api, VA_CAM_VIEWS + 8u) = 1;
    XBOX_MOD_MEM32(s_api, VA_VIEW_COUNT) = 1;
    s_view_on = 1;
    s_view_rewritten = 0;
    s_api->log(&s_mod, "own view on: view %d of %u (view count was %u) for record %d", m, count, n, k);
}

/* Every frame of a match: the counts stay 1 (the game may write them). */
static void view_hold(void)
{
    if (!s_view_on)
        return;
    if (rd32(VA_CAM_VIEWS) != s_view_array) {
        s_view_on = 0;
        s_view_tried = 0;
        s_api->log(&s_mod, "own view: the game rebuilt its cameras; collapsing again");
        return;
    }
    if (rd32(VA_CAM_VIEWS + 8u) != 1 || rd32(VA_VIEW_COUNT) != 1) {
        if (!s_view_rewritten++)
            s_api->log(&s_mod, "own view: the game set the counts back (%u, %u); holding 1",
                       rd32(VA_CAM_VIEWS + 8u), rd32(VA_VIEW_COUNT));
        XBOX_MOD_MEM32(s_api, VA_CAM_VIEWS + 8u) = 1;
        XBOX_MOD_MEM32(s_api, VA_VIEW_COUNT) = 1;
    }
}

void netplay_stage_setup(void)
{
    if (s_api && s_started) {
        view_restore("stage setup");
        s_view_tried = 0;
    }
}

static void card(void)
{
    char text[sizeof s_shown], nm[NP_NAME];
    struct np_stats st;
    uint32_t ports = np_ports();
    int my = np_my_port(), len;

    np_get_stats(&st);
    len = snprintf(text, sizeof text, "Online VS\n%s",
                   np_role() == NP_HOST ? "hosting" : my >= 0 ? "joined" : "connecting...");
    if (my >= 0)
        len += snprintf(text + len, sizeof text - (size_t)len, ", you are P%d", my + 1);
    for (int p = 0; p < NP_PORTS; p++) {
        if (!(ports >> p & 1) || p == my)
            continue;
        np_name(p, nm);
        len += snprintf(text + len, sizeof text - (size_t)len, "\nP%d %s%s", p + 1, nm,
                        s_in_match ? (s_frame - s_seen_at[p] <= STALE_FRAMES ? "  synced" : "  no state")
                                   : "");
    }
    if (s_in_match)
        snprintf(text + len, sizeof text - (size_t)len, "\nmatch: sending %u B/frame",
                 (unsigned)np_fields_bytes(s_fields, s_n_fields));
    if (strcmp(text, s_shown) == 0)
        return;
    memcpy(s_shown, text, sizeof s_shown);
    s_api->status(&s_mod, text);
}

static void on_frame(void *user)
{
    char ev[96];
    uint32_t team, np;
    int match, my;

    (void)user;
    if (!s_started || !s_api->mem)
        return;
    s_frame++;

    while (np_next_event(ev, sizeof ev))
        if (s_api->size >= offsetof(struct xbox_mod_api, toast) + sizeof s_api->toast
            && s_api->toast)
            s_api->toast(&s_mod, "Online VS: %s", ev);

    team = rd32(VA_TEAM_MODE);
    np = rd32(VA_N_PLAYERS);
    if (team != s_last_team_mode || np != s_last_n) {
        s_api->log(&s_mod, "team mode %u, players %u", team, np);
        s_last_team_mode = team;
        s_last_n = np;
    }
    my = np_my_port();
    /* The mode's low byte: the symbol notes compare it as a value, its width
     * is not known; the log line above shows the whole word. */
    match = my >= 0 && (team & 0xFFu) == TEAM_MODE_VS && s_frame - s_updates_frame <= 2;
    if (match != s_in_match) {
        s_in_match = match;
        s_trace_have = 0;
        s_view_tried = 0;
        s_api->log(&s_mod, "%s", match ? "VS match: syncing players" : "out of a match");
        if (match)
            log_players();
        else
            view_restore("out of the match");
    }
    if (s_in_match && s_api->setting(&k_desc, SET_VIEW) == VIEW_OWN) {
        if (!s_view_on && !s_view_tried) {
            for (int k = 0; k < n_players(); k++)
                if (record_port(k) == my) {
                    s_view_tried = 1;   /* the own record found: one try */
                    view_collapse(k);
                    break;
                }
        }
        view_hold();
    } else if (s_view_on) {
        view_restore("view set to split");
        s_view_tried = 0;
    }
    netplay_pad_set_match(s_in_match, s_api->setting(&k_desc, SET_MATCH_INPUT) == MI_RELAY);

    if (s_in_match) {
        for (int k = 0; k < n_players(); k++) {
            uint8_t blob[NP_MAX_MSG];
            size_t n;

            if (record_port(k) != my)
                continue;
            n = np_state_pack(at(VA_PLAYERS + (uint32_t)k * NP_RECORD), s_fields, s_n_fields,
                              blob, sizeof blob);
            if (n)
                np_send_state(s_frame, blob, n);
            trace_own(k);
            break;
        }
    }
    card();
}

static void on_enable(int on, void *user)
{
    (void)user;
    s_on = on;
}

static void shutdown_mod(void)
{
    if (s_started)
        np_stop();
    if (s_trace)
        fflush(s_trace);
}

static int init(const struct xbox_mod_api *api)
{
    struct np_config cfg;
    const char *session, *fields, *owners, *trace, *name;

    s_api = api;
    api->cfg_bind_env("mods.netplay.session", RENV_NETPLAY);
    api->cfg_bind_env("mods.netplay.name", RENV_NETPLAY_NAME);
    session = api->cfg_string("mods.netplay.session", "");
    name = api->cfg_string("mods.netplay.name", "");
    fields = api->cfg_string("mods.netplay.fields", DEFAULT_FIELDS);
    owners = api->cfg_string("mods.netplay.owners", "");
    trace = api->cfg_string("mods.netplay.trace", "");
    s_on = api->setting(&k_desc, SET_ENABLE) != 0;

    if (!np_config_parse(session, &cfg)) {
        api->log(&s_mod, "netplay.session \"%s\": not host, host:<port> or join:<address>[:port]",
                 session);
        return 1;
    }
    if (cfg.role == NP_OFF || !s_on) {
        /* No session: the mod stays, inert, and out of the golden's
         * [ENHANCE] mods= token (a stock run prints none). */
        if (api->size >= offsetof(struct xbox_mod_api, active) + sizeof api->active && api->active)
            api->active(&s_mod, 0);
        return 0;
    }

    s_n_fields = np_fields_parse(fields, s_fields, NP_MAX_FIELDS);
    if (s_n_fields <= 0) {
        api->log(&s_mod, "netplay.fields \"%s\" is not a list like %s: using that", fields,
                 DEFAULT_FIELDS);
        s_n_fields = np_fields_parse(DEFAULT_FIELDS, s_fields, NP_MAX_FIELDS);
    }
    {
        int n = np_owners_parse(owners, s_owners);
        if (n < 0)
            api->log(&s_mod, "netplay.owners \"%s\" is not a list like 0,1,2,3: ignored", owners);
        s_have_owners = n > 0;
    }
    if (api->size < offsetof(struct xbox_mod_api, status) + sizeof api->status || !api->status) {
        api->log(&s_mod, "this toolkit has no status card: no online play");
        return 1;
    }
    if (!api->on_frame(on_frame, NULL)) {
        api->log(&s_mod, "no frame slot: no online play");
        return 1;
    }
    if (!api->hook(VA_PLAYER_UPDATE, update_pre, update_post, XBOX_MOD_HOOK_MAY_SKIP, NULL)) {
        api->log(&s_mod, "no hook on ent_player_update (0x%08X): no online play", VA_PLAYER_UPDATE);
        return 1;
    }
    api->on_enable(on_enable, NULL);
    if (trace[0]) {
        s_trace = fopen(trace, "w");
        if (s_trace)
            fprintf(s_trace, "# frame\tplayer\toffset\twas\tnow\tas float\n");
        else
            api->log(&s_mod, "cannot write the trace %s", trace);
    }
    snprintf(cfg.name, sizeof cfg.name, "%s", name);
    if (!np_start(&cfg)) {
        char ev[96];
        while (np_next_event(ev, sizeof ev))
            api->log(&s_mod, "%s", ev);
        api->log(&s_mod, "the session did not start");
        return 1;
    }
    s_started = 1;
    api->log(&s_mod, "%s, %d fields (%u bytes) a frame", cfg.role == NP_HOST ? "hosting" : "joining",
             s_n_fields, (unsigned)np_fields_bytes(s_fields, s_n_fields));
    return 0;
}

static const struct xbox_mod s_mod = { "netplay", init, shutdown_mod, &k_desc, 0 };

const void *netplay_mod(void)
{
    return &s_mod;
}

#else /* no mod API v7: no online play */

const void *netplay_mod(void)
{
    return NULL;
}

void netplay_stage_setup(void)
{
}

#endif
