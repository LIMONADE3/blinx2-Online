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
#include <time.h>
#include "enhance_menu.h"
#include "netplay_net.h"
#include "netplay_pad.h"
#include "netplay_proto.h"
#include "netplay_ui.h"
#if defined(__has_include)
#  if __has_include("text_input.h") && __has_include("keyboard.h")
#    include "text_input.h"     /* typed characters, as the menu's text fields */
#    include "keyboard.h"       /* held keys; keyboard-as-pad off while typing */
#    define NETPLAY_TYPING 1
#  endif
#  if !defined(_WIN32) && __has_include(<SDL3/SDL_clipboard.h>)
#    include <SDL3/SDL_clipboard.h>
#    include <SDL3/SDL_stdinc.h>
#    define NETPLAY_SDL_CLIPBOARD 1
#  endif
#endif
#ifdef _WIN32
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

#define VA_PLAYERS       0x00CD2440u    /* player records, NP_RECORD each */
#define VA_PLAYER_UPDATE 0x00176150u    /* ent_player_update(player), every frame */
#define VA_TEAM_MODE     0x00B21CB4u    /* stage_team_mode: 3 in VS */
#define VA_N_PLAYERS     0x00B22E3Cu    /* players in the session */
#define VA_PAD_INDEX     0x00AE7A10u    /* pad_menu_index: a pad slot per player */
#define VA_CAM_VIEWS     0x004B2718u    /* +0 cam_state array, +4 current, +8 count */
#define VA_VIEW_COUNT    0x00AF0EE0u    /* views drawn: 1, or the players in split screen */
#define VA_VIEWS_WANTED  0x00AE7408u    /* what stage_render (0x67F0F) copies into the view
                                           count each frame, unless 0xB8BBAC or 0xEC4B6C is
                                           set; only stage_render reads it */
#define VA_RAND          0x002D4FF2u    /* the CRT rand (holdrand at ptd+0x14) */
/* The VS match controller (sub_0020BE00, run by the stage update in VS): a
 * phase machine with a frame counter per phase, a round counter and a clock
 * (the game's time 0xAF0F08 minus the round's start 0xDE01B4). The scores
 * are a u16 at +0x4C of each member's 0x98 bytes; the members of player p
 * sit from 0xE9DA80 + p * 0x2A4. In an online match the host owns all of
 * it. */
#define VA_VS_PHASE      0x00EB3BF4u
#define VA_VS_ROUND      0x00EAE7C0u    /* u8 */
#define VA_VS_FLAG       0x00EAE7C3u    /* u8 */
#define VA_VS_FRAMES     0x00E981F8u
#define VA_VS_COUNT      0x00E9E510u
#define VA_VS_HELD       0x00E98C34u
#define VA_VS_MODE       0x00EA9480u
#define VA_VS_MARK       0x00EBA278u
#define VA_VS_LAST       0x00E9E53Cu    /* phase 3: the intro shots are over */
#define VA_VS_FADE       0x00EAE80Cu    /* float */
#define VA_VS_WINNER     0x00EAE7D8u
#define VA_VS_STARTED    0x00EAE7E0u
#define VA_VS_CLOCK      0x00AF0F08u    /* float: the game's time */
#define VA_VS_START      0x00DE01B4u    /* float: the clock when the round began */
#define VA_VS_SCORES     0x00E9DA80u
#define VA_VS_PLAYER     0x2A4u
#define VA_VS_MEMBER     0x98u
#define VA_VS_SCORE_AT   0x4Cu
#define VA_ITEMS         0x00B22E68u    /* items and projectiles: 256 slots x 0x6C */
#define ITEM_SLOTS       256u
#define ITEM_SIZE        0x6Cu
#define MATCH_SYNC_AFTER 20             /* messages in another phase before it is forced */
/* The phase machine's live round is phase 6, and the only way in is phase 4:
 * after 30 frames (0xE9E510 reaching 0x1E) it points every player's camera
 * back at its player (sub_000297A0), sets the views and saves the round's
 * start. A client forced straight into phase 6 skips that and keeps the
 * intro's camera, so it is put in phase 4 one frame before instead. */
#define VS_PHASE_HANDOVER 4u
#define VS_PHASE_LIVE     6u
#define VS_HANDOVER_AT    0x1Du
#define CAM_STATE        0x140u
#define CAM_TARGET       0x78u          /* cam_state: the followed object */
#define TEAM_MODE_VS     3u

/* One character's fields (an entity of NP_ENTITY bytes); every member of
 * the team sends them: movement, then the weapon in hand (+0x3E), hit-stun
 * (+0x60), hp (+0x6C) and ammo and capacity (+0x209). */
/* +2 is the character's state (+3 the one before it: the game's state
 * change writes both, and the state's entry runs on that change); it is
 * applied only when the owner's state changes (apply_entity), so a hit
 * puts the remote character in its hurt state here too, with its scream
 * and blink, once.
 * Every character byte ent_player_update writes (position, facing, motion,
 * animation, health, timers), but for its pointers (+0x1C8..+0x208, +0x2AC,
 * +0x2C0, +0x2E4, +0x2F0) and its vacuum (+0x208..+0x274: the held items'
 * pointers and count, which the item claims settle). */
#define DEFAULT_FIELDS "0x2+1,0xA+56,0x4B+11,0x5B+98,0xC6+82,0x12C+28,0x14C+52,0x184+40,0x274+56,0x2B0+14,0x2D8+10,0x2E8+8,0x2F8+18"
#define STALE_FRAMES   30               /* no new state for this long: let go */

enum { SET_ENABLE, SET_PROMPT, SET_MATCH_INPUT, SET_REMOTE, SET_VIEW, SET_ROUND, SET_ITEMS, SET_N };
enum { MI_NONE, MI_RELAY };
enum { RM_OVERWRITE, RM_SKIP };
enum { VIEW_OWN, VIEW_SPLIT };

static const char *const k_offon[] = { "off", "on", NULL };
static const char *const k_match_input[] = { "none", "relay", NULL };
static const char *const k_remote[] = { "overwrite", "skip", NULL };
static const char *const k_view[] = { "own", "split", NULL };

static const struct xbox_mod_setting k_set[SET_N] = {
    [SET_ENABLE] = { "enable", NULL, NULL, NULL, "Online VS",
      "Online VS lobbies: choose VS, then Online game, then Host or Join"
      " ({ctl:menu} opens the menu anywhere). See docs/netplay.md.",
      NULL, XBOX_SET_ENUM, ENHANCE_LIVE_RESTART, XBOX_SET_ENABLE, 1, 0, 0, 0, k_offon },
    [SET_PROMPT] = { "prompt", NULL, NULL, NULL, "Ask at VS",
      "on: choosing VS in the title asks Local game or Online game, then Host or Join."
      " off: VS is always local; {ctl:menu} still opens the menu.",
      NULL, XBOX_SET_ENUM, ENHANCE_LIVE, 0, 1, 0, 0, 0, k_offon },
    [SET_MATCH_INPUT] = { "match_input", NULL, NULL, NULL, "Remote pads in a match",
      "none: in a match the other players' characters move only by the state their"
      " machines send. relay: their pads drive them too (animations), corrected by"
      " that state every frame.",
      NULL, XBOX_SET_ENUM, ENHANCE_LIVE, 0, MI_RELAY, 0, 0, 0, k_match_input },
    [SET_REMOTE] = { "remote", NULL, NULL, NULL, "Remote players",
      "overwrite: the game updates every player, then the received state is written"
      " over the others. skip: the game does not update the others at all.",
      NULL, XBOX_SET_ENUM, ENHANCE_LIVE, 0, RM_OVERWRITE, 0, 0, 0, k_remote },
    [SET_VIEW] = { "view", NULL, NULL, NULL, "Match view",
      "own: in a match this machine draws only its own player's view, full screen;"
      " the other views are not drawn. split: the 4-way split, as on one console.",
      NULL, XBOX_SET_ENUM, ENHANCE_LIVE, 0, VIEW_OWN, 0, 0, 0, k_view },
    [SET_ROUND] = { "host_round", NULL, NULL, NULL, "Host runs the round",
      "on: the host's timer, round and scores are the match's: the other machines"
      " follow them. off: every machine keeps its own.",
      NULL, XBOX_SET_ENUM, ENHANCE_LIVE, 0, 1, 0, 0, 0, k_offon },
    [SET_ITEMS] = { "items", NULL, NULL, NULL, "Host drops the items",
      "on: only the host drops the match's items and the others spawn the same ones;"
      " an item picked up on one machine is gone on all. off: every machine drops its own.",
      NULL, XBOX_SET_ENUM, ENHANCE_LIVE, 0, 1, 0, 0, 0, k_offon },
};

enum { CTL_MENU, CTL_UP, CTL_DOWN, CTL_LEFT, CTL_RIGHT, CTL_OK, CTL_BACK, CTL_NAV, CTL_N };

static const char *const k_menu_def[] = { "F8", "guide+start", NULL };
static const char *const k_up_def[] = { "dpad_up", NULL };
static const char *const k_down_def[] = { "dpad_down", NULL };
static const char *const k_left_def[] = { "dpad_left", NULL };
static const char *const k_right_def[] = { "dpad_right", NULL };
static const char *const k_ok_def[] = { "a", "start", NULL };
static const char *const k_back_def[] = { "b", "back", NULL };
static const char *const k_nav_def[] = { "left_stick", NULL };
#define IN_MENU "in the Online VS menu"

static const struct xbox_mod_control k_ctl[CTL_N] = {
    /* id, label, help, when, kind, defaults, aliases, env */
    [CTL_MENU] = { "menu", "Online VS menu",
      "Opens the menu: Local or Online, Host or Join; in a session, Leave.", NULL,
      XBOX_CTL_ACTION, k_menu_def, NULL, NULL },
    [CTL_UP] = { "up", "Up", NULL, IN_MENU, XBOX_CTL_BUTTON, k_up_def, NULL, NULL },
    [CTL_DOWN] = { "down", "Down", NULL, IN_MENU, XBOX_CTL_BUTTON, k_down_def, NULL, NULL },
    [CTL_LEFT] = { "left", "Left", NULL, IN_MENU, XBOX_CTL_BUTTON, k_left_def, NULL, NULL },
    [CTL_RIGHT] = { "right", "Right", NULL, IN_MENU, XBOX_CTL_BUTTON, k_right_def, NULL, NULL },
    [CTL_OK] = { "ok", "Choose", NULL, IN_MENU, XBOX_CTL_BUTTON, k_ok_def, NULL, NULL },
    [CTL_BACK] = { "back", "Back", NULL, IN_MENU, XBOX_CTL_BUTTON, k_back_def, NULL, NULL },
    [CTL_NAV] = { "nav", "Move", NULL, IN_MENU, XBOX_CTL_STICK, k_nav_def, NULL, NULL },
};

static const struct xbox_mod_desc k_desc = {
    XBOX_MOD_DESC_VERSION, sizeof k_desc, "Online VS",
    "Online lobbies for the VS mode: choose VS, then Online game, then Host or Join."
    " Each player's machine sends where its own character is. Movement only so far:"
    " shots, hits and items are not shared yet.",
    NULL, "0.1",
    k_set, SET_N, k_ctl, CTL_N
};

static const struct xbox_mod s_mod;
static const struct xbox_mod_api *s_api;

/* Guest thread. */
static int s_on, s_ready;               /* s_ready: the frame and hook are in */
static struct npui s_ui;
static int s_act_menu = -1;
static uint16_t s_tcp_port = NP_DEFAULT_PORT;
static char s_name[NP_NAME];
static char s_note[96];
static uint32_t s_note_at;
static int s_vs_frames, s_vs_asked;
static int s_stage_seen;                /* a stage setup ran since the last load gap */
#define VA_STAGE         0x00B87168u    /* the stage being set up */
static struct np_field s_fields[NP_MAX_FIELDS];
static int s_n_fields;
static struct np_field s_team_fields[NP_MAX_FIELDS];   /* s_fields for every member */
static int s_n_team_fields;
#define NP_ENTITIES (NP_PORTS * NP_MEMBERS)
static uint32_t s_ent_hooked_at[NP_ENTITIES];          /* s_frame + 1 of its last hooked update */
static uint32_t s_ent_hooked_n[NP_ENTITIES];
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
static uint32_t s_view_count0, s_view_n0, s_view_wanted0;
static uint8_t s_view_entry0[CAM_STATE];
static int s_view_rewritten;
static int s_view_tried;                /* this match: one collapse attempt */
static int s_remap_to;                  /* the own view's player (see k_view_readers), or 0 */
static uint32_t s_view_target;          /* the own view's camera target: this player's record */
static int s_retargets;

static inline uint32_t rd32(uint32_t va) { return XBOX_MOD_MEM32(s_api, va); }
static inline uint8_t *at(uint32_t va) { return (uint8_t *)(s_api->mem + va); }

/* The port of player record k: by hand (mods."netplay.owners"), else as
 * the game's walk finds its pad. */
static int n_players(void);

static int record_port(int k)
{
    uint32_t index[4];

    if (s_have_owners)
        return s_owners[k];
    for (int i = 0; i < 4; i++)
        index[i] = rd32(VA_PAD_INDEX + 4u * (uint32_t)i);
    return np_record_port(k, n_players(), index);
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

/* The entity a hooked ent_player_update is about, from whichever register
 * or argument carries it: its team is e / NP_MEMBERS, the member e %
 * NP_MEMBERS (0: the player's own character). */
static int hooked_entity(const struct xbox_mod_call *c)
{
    uint32_t cand[4];
    int n = 0;

    cand[n++] = c->ecx;
    cand[n++] = XBOX_MOD_ARG32(s_api, c, 0);
    if (s_api->version >= 12)
        cand[n++] = c->in_eax;
    return np_entity_index(VA_PLAYERS, cand, n);
}

/* The record (team) of a player's own character, as before teammates:
 * k for entity 4k, else -1. */
static int hooked_record(const struct xbox_mod_call *c)
{
    int e = hooked_entity(c);

    return e >= 0 && e % NP_MEMBERS == 0 ? e / NP_MEMBERS : -1;
}

/* Writes entity e's part of its team's latest state; 1 when written. */
#define ENT_STATE 2u
static uint8_t s_state_got[NP_ENTITIES];
static uint8_t s_state_have[NP_ENTITIES];

static int apply_entity(int e, const uint8_t *blob, size_t n)
{
    int k = e / NP_MEMBERS, m = e % NP_MEMBERS, ok;
    uint8_t *st = at(VA_PLAYERS + (uint32_t)k * NP_RECORD + (uint32_t)m * NP_ENTITY + ENT_STATE);
    uint8_t mine = *st;

    ok = np_state_apply_range(blob, n, at(VA_PLAYERS + (uint32_t)k * NP_RECORD), NP_RECORD,
                              (size_t)m * NP_ENTITY, (size_t)(m + 1) * NP_ENTITY) >= 0;
    if (ok && e >= 0 && e < NP_ENTITIES) {
        /* The owner's state: taken when it changes there, else this
         * machine's own goes on (no entry run twice). */
        if (s_state_have[e] && *st == s_state_got[e])
            *st = mine;
        else
            s_state_got[e] = *st, s_state_have[e] = 1;
    }
    return ok;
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

/* ── the menus' shared rand ──────────────────────────────────────────────
 *
 * Each machine runs its own menus, so a Shuffle (a guest team's random
 * looks) drew from each machine's own rand. In a started session, out of a
 * match, rand (VA_RAND) returns this sequence instead, restarted from the
 * host's seed and the number of presses read so far whenever that number
 * changes: a press is read at the same count on every machine, so what the
 * game draws for it matches. In a match the game's own rand runs (the stage
 * setup seeds it with 0 anyway). */
static volatile int s_rng_on;
static uint32_t s_rng, s_rng_presses, s_rng_seed;
static int s_env_session;               /* RECOMP_NETPLAY: no host start, a fixed seed */

static uint32_t rng_mix(uint32_t seed, uint32_t n)
{
    uint32_t x = seed ^ (n * 0x9E3779B9u);

    x ^= x >> 16;
    x *= 0x7FEB352Du;
    x ^= x >> 15;
    x *= 0x846CA68Bu;
    x ^= x >> 16;
    return x;
}

static void rand_pre(struct xbox_mod_call *c, void *user)
{
    (void)user;
    if (!s_rng_on)
        return;
    s_rng = s_rng * 214013u + 2531011u;     /* the CRT's own step */
    c->eax = (s_rng >> 16) & 0x7FFFu;
    c->skip = 1;
}

static void rng_frame(int my)
{
    int on = np_role() != NP_OFF && my >= 0 && (np_started() || s_env_session) && !s_in_match;
    uint32_t seed = s_env_session ? 0x5EED0B2u : np_seed(), p = netplay_pad_presses();

    if (on && (!s_rng_on || p != s_rng_presses || seed != s_rng_seed)) {
        s_rng = rng_mix(seed, p);
        s_rng_presses = p;
        s_rng_seed = seed;
    }
    if (on != s_rng_on)
        s_api->log(&s_mod, "menus' rand %s (seed %08X, presses %u)", on ? "shared" : "the game's own",
                   seed, p);
    s_rng_on = on;
}

/* The own view and the other players' updates: ent_player_update fetches
 * its player's camera by player index through the camera lookup
 * (sub_0002E060, ECX = the set, EAX = the index), which returns entry 0 for
 * an index past the count. With the count at 1, player 1's update on player
 * 2's machine got entry 0, player 2's own camera, and steered it every
 * frame. While another player's update runs, the lookup answers as the
 * game's own count would (that player's own, undrawn, entry); nothing in
 * memory changes. (Lending the count itself brought the split back: a
 * dozen functions under the update read the count.) */
#define VA_CAM_LOOKUP 0x0002E060u

static int s_lookup_k = -1;             /* another player's update runs: its record */
static uint32_t s_n_lookups, s_n_remaps, s_n_updates[NP_PORTS], s_n_renders;

static void cam_lookup_pre(struct xbox_mod_call *c, void *user)
{
    uint32_t base;
    int32_t i;

    (void)user;
    if (s_lookup_k < 0 || !s_view_on)
        return;
    if (c->ecx != VA_CAM_VIEWS || s_api->version < 12) {
        static int said;
        if (!said++)
            s_api->log(&s_mod, "camera lookup in another player's update: ecx %08X, api %u: not answered",
                       c->ecx, s_api->version);
        return;
    }
    base = rd32(VA_CAM_VIEWS);
    if (base != s_view_array)
        return;
    i = (int32_t)c->in_eax;
    if (!((int32_t)s_view_count0 >= i + 1) || i < 0)
        i = 0;
    c->eax = base + (uint32_t)i * CAM_STATE;
    c->edx_ret = base;
    c->skip = 1;
    s_n_lookups++;
}

static void update_pre(struct xbox_mod_call *c, void *user)
{
    uint8_t blob[NP_MAX_MSG];
    size_t n;
    int k, e, port;

    (void)user;
    s_updates_frame = s_frame;
    e = hooked_entity(c);
    k = hooked_record(c);
    if (k >= 0 && k < NP_PORTS)
        s_n_updates[k]++;
    if (e >= 0) {
        s_ent_hooked_at[e] = s_frame + 1;
        s_ent_hooked_n[e]++;
    }
    s_lookup_k = s_view_on && k >= 0 && k != s_remap_to ? k : -1;
    if (!s_in_match || e < 0 || s_api->setting(&k_desc, SET_REMOTE) != RM_SKIP)
        return;
    port = remote_port_of(e / NP_MEMBERS);
    if (port < 0 || !fresh(port, blob, sizeof blob, &n))
        return;
    if (apply_entity(e, blob, n))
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
    s_lookup_k = -1;
    if (!s_in_match || c->skip)
        return;
    k = hooked_entity(c);
    if (k < 0)
        return;
    port = remote_port_of(k / NP_MEMBERS);
    if (port < 0 || !fresh(port, blob, sizeof blob, &n))
        return;
    if (apply_entity(k, blob, n))
        s_applied[port]++;
}

/* Teammates whose update this hook never sees (another update function, or
 * none while they wait): once a frame, every remote entity not updated
 * through the hook in the last STALE_FRAMES frames gets its state here. */
static void apply_unhooked(void)
{
    uint8_t blob[NP_MAX_MSG];
    size_t n;

    for (int e = 0; e < NP_ENTITIES && e / NP_MEMBERS < n_players(); e++) {
        int port = remote_port_of(e / NP_MEMBERS);

        if (port < 0 || (s_ent_hooked_at[e] && s_frame + 1 - s_ent_hooked_at[e] <= STALE_FRAMES))
            continue;
        if (fresh(port, blob, sizeof blob, &n) && apply_entity(e, blob, n))
            s_applied[port]++;
    }
}

static void log_players(void)
{
    char line[160];
    int len = 0;

    for (int k = 0; k < n_players(); k++)
        len += snprintf(line + len, sizeof line - (size_t)len, "%s%d:id=%d,port=%d",
                        k ? " " : "", k, (int8_t)*at(VA_PLAYERS + (uint32_t)k * NP_RECORD),
                        record_port(k));
    s_api->log(&s_mod, "players %s (me: port %d; pad_menu_index %u %u %u %u)", line, np_my_port(),
               rd32(VA_PAD_INDEX), rd32(VA_PAD_INDEX + 4u), rd32(VA_PAD_INDEX + 8u),
               rd32(VA_PAD_INDEX + 12u));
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
    s_remap_to = 0;
    s_view_target = 0;
    if (rd32(VA_CAM_VIEWS) != s_view_array || !s_view_array) {
        s_api->log(&s_mod, "own view: the camera set moved (%s); left as the game made it", why);
        return;
    }
    memcpy(at(s_view_array), s_view_entry0, CAM_STATE);
    XBOX_MOD_MEM32(s_api, VA_CAM_VIEWS + 8u) = s_view_count0;
    XBOX_MOD_MEM32(s_api, VA_VIEW_COUNT) = s_view_n0;
    XBOX_MOD_MEM32(s_api, VA_VIEWS_WANTED) = s_view_wanted0;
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
    s_view_wanted0 = rd32(VA_VIEWS_WANTED);
    if (m != 0)
        memcpy(at(arr), at(arr + (uint32_t)m * CAM_STATE), CAM_STATE);
    /* The view count alone is not enough: stage_render sets it again from
     * VA_VIEWS_WANTED every frame (the first Windows run kept 2 views). */
    XBOX_MOD_MEM32(s_api, VA_CAM_VIEWS + 8u) = 1;
    XBOX_MOD_MEM32(s_api, VA_VIEW_COUNT) = 1;
    XBOX_MOD_MEM32(s_api, VA_VIEWS_WANTED) = 1;
    s_view_on = 1;
    s_view_rewritten = 0;
    s_remap_to = k;                     /* view k is player k's (the setup's camera loop) */
    s_view_target = rec;
    s_retargets = 0;
    s_api->log(&s_mod, "own view on: view %d of %u (view count was %u) for record %d", m, count, n, k);
}

/* The drawn camera keeps following this machine's player. The game aims
 * its cameras again when play starts after the intro (camera i at player
 * i, sub_0002E080, with the view counts), and with one camera that put
 * player 1 in front of every machine: the client's log showed entry 0's
 * target turn from 0xCD3070 to 0xCD2440 on that frame. The camera eases
 * toward its target, so a retarget glides back. */
static void view_aim(void)
{
    uint32_t arr = rd32(VA_CAM_VIEWS);

    if (!s_view_on || !s_view_target || arr != s_view_array)
        return;
    if (rd32(arr + CAM_TARGET) != s_view_target) {
        if (!s_retargets++)
            s_api->log(&s_mod, "own view: the game aimed the camera at %08X; back to %08X",
                       rd32(arr + CAM_TARGET), s_view_target);
        XBOX_MOD_MEM32(s_api, arr + CAM_TARGET) = s_view_target;
    }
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
    view_aim();
    if (rd32(VA_CAM_VIEWS + 8u) != 1 || rd32(VA_VIEW_COUNT) != 1 || rd32(VA_VIEWS_WANTED) != 1) {
        if (!s_view_rewritten++)
            s_api->log(&s_mod, "own view: the game set the counts back (%u, %u, %u); holding 1",
                       rd32(VA_CAM_VIEWS + 8u), rd32(VA_VIEW_COUNT), rd32(VA_VIEWS_WANTED));
        XBOX_MOD_MEM32(s_api, VA_CAM_VIEWS + 8u) = 1;
        XBOX_MOD_MEM32(s_api, VA_VIEW_COUNT) = 1;
        XBOX_MOD_MEM32(s_api, VA_VIEWS_WANTED) = 1;
    }
}

/* ── the own view: whose view is drawn ────────────────────────────────────
 *
 * With the camera set collapsed to one view, the render draws view 0, and
 * the game reads the view index 0xAE73B8 as "which player" all through it:
 * the camera update behind cam_follow_b's pointer call follows player
 * [0xAE73B8], the HUD shows that player's status, gold and time controls,
 * and so on. So view 0 was always player 1's (on player 2's machine the
 * camera followed player 1). While stage_render runs in the own-view mode,
 * each function under it that reads the index (VA_VIEW_READERS, found by
 * walking the generated code's calls from 0x67E60; not cam_follow_b, which
 * writes the index itself before each camera's update, and restores it)
 * runs with it set to
 * this machine's player, and 0 again when it returns. A camera looked up
 * by that index (sub_0002E060) lands on entry 0, past the count of one,
 * which holds this player's camera; after the render, entry 0 is copied to
 * the player's own slot too, for code that reads the array directly. */

#define VA_VIEW_INDEX  0x00AE73B8u
#define VA_STAGE_RENDER 0x00067E60u

static const uint32_t k_view_readers[] = {
    0x00068E70u, 0x0006A2C0u, 0x0006B1F0u, 0x00072010u, 0x00040440u,
    0x00040F30u, 0x00055AE0u, 0x00069D90u, 0x0006AB30u, 0x00074B70u, 0x00075120u,
    0x00092370u, 0x000F50C0u, 0x0012BC80u, 0x00139B70u, 0x001A6640u, 0x001A6910u,
    0x001A6B60u, 0x00210FC0u, 0x00213BC0u, 0x0028F250u, 0x00086A30u, 0x001A63B0u,
    0x0002E7C0u, 0x00046BC0u, 0x00046CE0u, 0x0018CBD0u, 0x00219940u, 0x00286D60u,
    0x00292C30u, 0x00294420u, 0x0002E6F0u, 0x0002E780u, 0x00292510u, 0x00029B40u,
    0x0002E480u
};

static int s_in_render, s_remap_depth;

static void remap_enter(void)
{
    if (s_remap_depth) {
        s_remap_depth++;
        return;
    }
    if (!s_in_render || !s_view_on || s_remap_to <= 0 || rd32(VA_VIEW_INDEX) != 0)
        return;
    XBOX_MOD_MEM32(s_api, VA_VIEW_INDEX) = (uint32_t)s_remap_to;
    s_remap_depth = 1;
    s_n_remaps++;
}

static void remap_leave(void)
{
    if (!s_remap_depth)
        return;
    if (--s_remap_depth == 0)
        XBOX_MOD_MEM32(s_api, VA_VIEW_INDEX) = 0;
}

/* Two HUD draws take the view as their player (stage_render passes its
 * view loop's index): the status bar (sub_00072010) and the vacuum and
 * its items (sub_0006B1F0). With the index remapped, their argument says
 * this machine's player too, and 0 again on return. */
#define VA_HUD_STATUS 0x00072010u
#define VA_HUD_VACUUM 0x0006B1F0u

static uint32_t s_hud_arg_at;           /* the stack argument rewritten, or 0 */

static int s_shopdraw_depth;

static void reader_pre(struct xbox_mod_call *c, void *user)
{
    uint32_t va = (uint32_t)(uintptr_t)user;
    int before = s_remap_depth;

    if (va == 0x00210FC0u)              /* menu_shop's draw: see sprite_pre */
        s_shopdraw_depth++;
    remap_enter();
    if (before == 0 && s_remap_depth == 1 && !s_hud_arg_at && (va == VA_HUD_STATUS || va == VA_HUD_VACUUM) &&
        XBOX_MOD_ARG32(s_api, c, 0) == 0) {
        s_hud_arg_at = c->esp + 4u;
        XBOX_MOD_MEM32(s_api, s_hud_arg_at) = (uint32_t)s_remap_to;
    }
}

static void hud_arg_restore(void)
{
    if (s_hud_arg_at)
        XBOX_MOD_MEM32(s_api, s_hud_arg_at) = 0;
    s_hud_arg_at = 0;
}

static void reader_post(struct xbox_mod_call *c, void *user)
{
    (void)c;
    if ((uint32_t)(uintptr_t)user == 0x00210FC0u && s_shopdraw_depth)
        s_shopdraw_depth--;
    remap_leave();
    if (s_remap_depth == 0)
        hud_arg_restore();
}

static void render_pre(struct xbox_mod_call *c, void *user)
{
    (void)c, (void)user;
    s_in_render = 1;
    s_remap_depth = 0;
    s_n_renders++;
    /* The counts again, right before stage_render reads them: the frame's
     * update ran since on_frame held them. */
    if (s_view_on && rd32(VA_CAM_VIEWS) == s_view_array) {
        XBOX_MOD_MEM32(s_api, VA_CAM_VIEWS + 8u) = 1;
        XBOX_MOD_MEM32(s_api, VA_VIEW_COUNT) = 1;
        XBOX_MOD_MEM32(s_api, VA_VIEWS_WANTED) = 1;
        view_aim();
    }
}

static void render_post(struct xbox_mod_call *c, void *user)
{
    (void)c, (void)user;
    s_in_render = 0;
    hud_arg_restore();
    if (s_remap_depth) {                /* a reader that never returned (longjmp) */
        s_remap_depth = 0;
        XBOX_MOD_MEM32(s_api, VA_VIEW_INDEX) = 0;
    }
    if (s_view_on && s_remap_to > 0 && rd32(VA_CAM_VIEWS) == s_view_array && s_view_array)
        memcpy(at(s_view_array + (uint32_t)s_remap_to * CAM_STATE), at(s_view_array), CAM_STATE);
}

void netplay_view_remap_begin(void)
{
    if (s_api && s_ready)
        remap_enter();
}

void netplay_view_remap_end(void)
{
    if (s_api && s_ready)
        remap_leave();
}

static void item_sync_reset(void);

void netplay_stage_setup(void)
{
    if (s_api && s_ready)
        item_sync_reset();      /* the setup clears the item pool */
    if (s_api && s_ready && np_role() != NP_OFF) {
        s_stage_seen = 1;
        s_api->log(&s_mod, "stage setup: stage %u, team mode %u, players %u, view count %u",
                   rd32(VA_STAGE), rd32(VA_TEAM_MODE), rd32(VA_N_PLAYERS), rd32(VA_VIEW_COUNT));
    }
    if (s_api && s_ready) {
        view_restore("stage setup");
        s_view_tried = 0;
    }
}

/* ── the menu (netplay_ui.c) ──────────────────────────────────────────── */

/* The keys, each with its own edge and repeat: a held direction repeats
 * after 18 frames, every 5. */
static const int k_key_ctl[] = { CTL_UP, CTL_DOWN, CTL_LEFT, CTL_RIGHT, CTL_OK, CTL_BACK };
static const int k_key_of[] = { NPUI_UP, NPUI_DOWN, NPUI_LEFT, NPUI_RIGHT, NPUI_OK, NPUI_BACK };
#define N_KEYS 6

static int s_key_held[N_KEYS];

static int button(int ctl)
{
    struct xbox_ctl_value v;

    return s_api->control_value(&k_desc, (uint32_t)ctl, &v) && v.raw[0] > 64;
}

/* What is down now, the stick counting as the D-pad. */
static void keys_now(int down[N_KEYS])
{
    struct xbox_ctl_value v;
    int sx = 0, sy = 0;

    if (s_api->control_value(&k_desc, CTL_NAV, &v)) {
        sx = v.raw[0];
        sy = v.raw[1];
    }
    for (int i = 0; i < N_KEYS; i++)
        down[i] = button(k_key_ctl[i]);
    down[0] |= sy > 16000;
    down[1] |= sy < -16000;
    down[2] |= sx < -16000;
    down[3] |= sx > 16000;
}

/* At an open, what is already down (the A that chose VS) waits for its
 * release. */
static void keys_arm(void)
{
    int down[N_KEYS];

    keys_now(down);
    for (int i = 0; i < N_KEYS; i++)
        s_key_held[i] = down[i] ? -1 : 0;
}

/* ── typing an address ───────────────────────────────────────────────────
 *
 * While the address field is open the keyboard types: the toolkit's text
 * queue (as the menu's text fields) gives the characters, the keys stop
 * driving pad 1, and Backspace, Enter, Esc, the arrows and Ctrl+V are read
 * as held keys in the game's window. The pad keeps its controls. */

#define VK_BACKSPACE_ 0x08
#define VK_ENTER_     0x0D
#define VK_CTRL_      0x11
#define VK_ESC_       0x1B
#define VK_LEFT_      0x25
#define VK_UP_        0x26
#define VK_RIGHT_     0x27
#define VK_DOWN_      0x28
#define VK_V_         0x56

static int s_typing, s_kb_was;
static int s_vk_held[256];

/* The clipboard's text as UTF-8, or 0. */
static int clipboard_text(char *out, size_t cap)
{
    (void)cap;
    out[0] = '\0';
#ifdef _WIN32
    if (!OpenClipboard(NULL))
        return 0;
    {
        HANDLE h = GetClipboardData(CF_UNICODETEXT);
        const wchar_t *w = h ? (const wchar_t *)GlobalLock(h) : NULL;
        if (w) {
            int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, out, (int)cap, NULL, NULL);
            if (n <= 0)
                out[0] = '\0';
            GlobalUnlock(h);
        }
    }
    CloseClipboard();
#elif defined(NETPLAY_SDL_CLIPBOARD)
    {
        char *t = SDL_GetClipboardText();
        if (t) {
            snprintf(out, cap, "%s", t);
            SDL_free(t);
        }
    }
#endif
    return out[0] != '\0';
}

static void typing(int on)
{
#ifdef NETPLAY_TYPING
    if (on == s_typing)
        return;
    s_typing = on;
    if (on) {
        s_kb_was = xbox_InputKeyboardOn();
        xbox_InputKeyboardEnable(0);
        xbox_InputTextBegin(0, 0, 1, 1);
        for (int i = 0; i < 256; i++)
            s_vk_held[i] = xbox_FramebufferKeyDown(i);  /* a held key waits */
    } else {
        xbox_InputTextEnd();
        xbox_InputKeyboardEnable(s_kb_was);
    }
#else
    (void)on;
#endif
}

#ifdef NETPLAY_TYPING
static int vk_edge(int vk)
{
    int down = xbox_FramebufferKeyDown(vk) != 0, edge = down && !s_vk_held[vk];

    s_vk_held[vk] = down;
    return edge;
}
#endif

/* This frame's typing into the address field; returns a key the field
 * should also see (Enter, Esc, the arrows), or NPUI_NONE. */
static int typing_frame(void)
{
    int key = NPUI_NONE;
#ifdef NETPLAY_TYPING
    char ch[8], clip[NPUI_ADDR_LEN * 2];
    int ctrl = xbox_FramebufferKeyDown(VK_CTRL_) != 0;

    while (xbox_InputTextPop(ch, sizeof ch) > 0)
        npui_type(&s_ui, ch);
    if (vk_edge(VK_BACKSPACE_))
        npui_erase(&s_ui);
    if (vk_edge(VK_V_) && ctrl) {
        if (!clipboard_text(clip, sizeof clip))
            s_api->log(&s_mod, "paste: the clipboard has no text");
        else if (!npui_paste(&s_ui, clip))
            s_api->log(&s_mod, "paste: the clipboard's text is not an address");
    }
    if (vk_edge(VK_ENTER_))
        key = NPUI_OK;
    if (vk_edge(VK_ESC_))
        key = NPUI_BACK;
    if (vk_edge(VK_LEFT_))
        key = NPUI_LEFT;
    if (vk_edge(VK_RIGHT_))
        key = NPUI_RIGHT;
    if (vk_edge(VK_UP_))
        key = NPUI_UP;
    if (vk_edge(VK_DOWN_))
        key = NPUI_DOWN;
#endif
    return key;
}

static int key_next(void)
{
    int down[N_KEYS], key = NPUI_NONE;

    keys_now(down);
    for (int i = 0; i < N_KEYS; i++) {
        if (!down[i]) {
            s_key_held[i] = 0;
            continue;
        }
        if (s_key_held[i] < 0)
            continue;                   /* held since the open */
        s_key_held[i]++;
        if (key != NPUI_NONE)
            continue;
        if (s_key_held[i] == 1
            || (i < 4 && s_key_held[i] > 18 && (s_key_held[i] - 18) % 5 == 0))
            key = k_key_of[i];
    }
    return key;
}

static void toast(const char *fmt, const char *arg)
{
    if (s_api->size >= offsetof(struct xbox_mod_api, toast) + sizeof s_api->toast && s_api->toast)
        s_api->toast(&s_mod, fmt, arg);
}

static void set_active(int on)
{
    if (s_api->size >= offsetof(struct xbox_mod_api, active) + sizeof s_api->active
        && s_api->active)
        s_api->active(&s_mod, on);
}

static int capture(int on)
{
    if (!on) {
        s_api->input_capture(0);
        return 0;
    }
#if XBOX_MOD_API_VERSION >= 9
    if (s_api->size >= offsetof(struct xbox_mod_api, input_capture_try)
                           + sizeof s_api->input_capture_try
        && s_api->input_capture_try)
        return s_api->input_capture_try(1);
#endif
    s_api->input_capture(1);
    return 0;
}

/* Opens the card on screen: takes port 0, so the game waits behind it. */
static void menu_open(int screen)
{
    if (s_ui.screen != NPUI_CLOSED) {
        npui_open(&s_ui, screen);
        return;
    }
    if (capture(1) < 0) {
        s_api->log(&s_mod, "menu: port 0 is a pad recording's; not opened");
        return;
    }
    npui_open(&s_ui, screen);
    keys_arm();
    s_api->log(&s_mod, "menu opened");
}

static void menu_closed(void)
{
    typing(0);
    capture(0);
    s_api->log(&s_mod, "menu closed");
}

static int session_start(int role, const char *addr)
{
    struct np_config cfg;
    char spec[NPUI_ADDR_LEN + 8];

    if (role == NP_HOST)
        snprintf(spec, sizeof spec, "host:%u", s_tcp_port);
    else
        snprintf(spec, sizeof spec, "join:%s", addr);
    if (!np_config_parse(spec, &cfg)) {
        snprintf(s_note, sizeof s_note, "\"%.60s\" is not an address", addr ? addr : "");
        s_note_at = s_frame;
        return 0;
    }
    if (role == NP_JOIN && !strchr(addr, ']') && !strchr(addr, ':'))
        cfg.port = s_tcp_port;
    snprintf(cfg.name, sizeof cfg.name, "%s", s_name);
    if (!np_start(&cfg))
        return 0;
    set_active(1);
    s_api->log(&s_mod, "%s from the menu", role == NP_HOST ? "hosting" : "joining");
    return 1;
}

static void session_end(const char *why)
{
    if (np_role() == NP_OFF)
        return;
    view_restore(why);
    np_stop();
    netplay_pad_set_match(0, 0);
    s_in_match = 0;
    s_rng_on = 0;
    s_env_session = 0;
    set_active(0);
    s_api->log(&s_mod, "the session ended (%s)", why);
}

static void run(int cmd)
{
    switch (cmd) {
    case NPUI_C_LOCAL:
        s_api->log(&s_mod, "menu: a local game");
        menu_closed();
        break;
    case NPUI_C_HOST:
        session_start(NP_HOST, NULL);
        break;
    case NPUI_C_JOIN:
        session_start(NP_JOIN, s_ui.target);
        break;
    case NPUI_C_CANCEL:
        session_end("cancelled in the menu");
        break;
    case NPUI_C_GO:
        np_go((uint32_t)time(NULL) ^ (s_frame * 2654435761u) ^ 0xB11E2u);
        npui_started(&s_ui);
        menu_closed();
        break;
    case NPUI_C_RESUME:
        menu_closed();
        break;
    case NPUI_C_LEAVE:
        session_end("left from the menu");
        menu_closed();
        break;
    }
}

static void view_of_session(struct npui_view *v)
{
    char nm[NP_NAME];

    memset(v, 0, sizeof *v);
    v->my_port = np_my_port();
    v->connected = v->my_port >= 0;
    v->ports = np_ports();
    v->tcp_port = s_tcp_port;
    for (int p = 0; p < NP_PORTS; p++) {
        np_name(p, nm);
        if (v->ports >> p & 1)
            snprintf(v->names[p], sizeof v->names[p], "%s", nm);
    }
    v->note = s_note[0] && s_frame - s_note_at < 300 ? s_note : NULL;
}

/* VS chosen in the title: stage_team_mode's low byte turns 3 while no
 * stage runs (no player update for 30 frames) and no session is on. Once
 * per visit: it asks again only after the mode leaves VS. */
static void watch_vs(uint32_t team)
{
    int vs = (team & 0xFFu) == TEAM_MODE_VS;

    if (!vs) {
        s_vs_frames = 0;
        s_vs_asked = 0;
        return;
    }
    if (s_vs_asked || np_role() != NP_OFF || s_ui.screen != NPUI_CLOSED
        || s_frame - s_updates_frame < 30
        || s_api->setting(&k_desc, SET_PROMPT) == 0)
        return;
    if (++s_vs_frames < 10)
        return;
    s_vs_asked = 1;
    s_api->log(&s_mod, "VS chosen (team mode %u): asking local or online", team);
    menu_open(NPUI_MODE);
}

/* ── mods."netplay.hud_trace": the HUD a match draws ─────────────────────
 *
 * Every HUD piece goes through the sprite add (sub_00042190: cdecl, the
 * vertex count first, the vertices {x, y, u, v} at ECX). With a file set,
 * frames of those calls are written there: the return address, the code
 * addresses found on the stack above it (the callers), the first
 * arguments, the view index, and the vertices' box (x, y from-to, in the
 * 640x480 HUD space). One frame two seconds into the live round, and one
 * a second after each of the first two times a player's character is
 * down (hp 0), for the death timer. */

#define VA_SPRITE_ADD 0x00042190u

static FILE *s_hud_trace;
static uint32_t s_hud_trace_at;          /* the s_frame to trace, 0: not set */
static int s_hud_tracing, s_hud_traced, s_hud_n;
static uint32_t s_hud_down[NP_PORTS];   /* frames each player's character is down */
static const char *s_hud_why = "";

static int code_va(uint32_t v)
{
    return v >= 0x00011000u && v < 0x00360000u;
}

static void sprite_trace(struct xbox_mod_call *c)
{
    uint32_t sp = c->esp, ret = rd32(sp), nv = XBOX_MOD_ARG32(s_api, c, 0), vtx = c->ecx;
    int n = 0;

    if (!s_hud_tracing || !s_hud_trace)
        return;
    s_hud_n++;
    fprintf(s_hud_trace, "%u ret %08X callers", s_frame, ret);
    for (uint32_t off = 4; off < 0x400 && n < 6; off += 4) {
        uint32_t v = rd32(sp + off);
        if (code_va(v) && v != ret) {
            fprintf(s_hud_trace, " %08X", v);
            n++;
        }
    }
    fprintf(s_hud_trace, " args");
    for (int i = 1; i <= 6; i++)
        fprintf(s_hud_trace, " %08X", rd32(sp + 4u * (uint32_t)i));
    fprintf(s_hud_trace, " view %u", rd32(VA_VIEW_INDEX));
    if (nv && nv <= 1024 && vtx >= 0x00010000u && vtx < 0x04000000u) {
        float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;

        for (uint32_t i = 0; i < nv; i++) {
            float v[2];

            memcpy(v, at(vtx + 16u * i), 8);
            x0 = v[0] < x0 ? v[0] : x0;
            x1 = v[0] > x1 ? v[0] : x1;
            y0 = v[1] < y0 ? v[1] : y0;
            y1 = v[1] > y1 ? v[1] : y1;
        }
        fprintf(s_hud_trace, " box x %.1f-%.1f y %.1f-%.1f", (double)x0, (double)x1, (double)y0, (double)y1);
    }
    fprintf(s_hud_trace, "\n");
}

/* ── the online VS HUD ──
 *
 * The VS bar is drawn for the split: the score row (sub_0020FBD0) and the
 * timer (sub_0020F820) sit on the line between the views (y 240 of the
 * 640x480 HUD space), and sub_0020F820 also draws that line: a 640x8 bar
 * (and, for three or four players, 8-wide upright ones). With the own view
 * the screen is one view: their sprites move up by VS_BAR_SHIFT, and the
 * divider bars are left out. The toolkit's hooks are few (64, every mod's
 * together), so the sprite add's pre finds those two by the return
 * addresses of their calls on the stack, in the live round (phases 6 and
 * 7, when the VS bar's draw calls only them), and the shop by its phases. 
 *
 * The shop (phases 8-11): menu_shop's draw (sub_00210FC0) draws every
 * player's shop, setting the view index to each in turn; only this
 * machine's player's is drawn. Its update points each player's camera at
 * the player (sub_0002E240, EAX = the view), which writes only a view under
 * the count: with the count held at 1, the joining player's never got
 * written and the drawn view showed player 1's. During menu_shop, view 0's
 * call is skipped on a joining machine and its own player's call runs with
 * the count lent, then lands in the drawn view 0. */
#define VA_CAM_MODE    0x0002E240u
#define VS_BAR_SHIFT   (-213.0f)
#define SHIFT_MAX      256
#define VS_PHASE_SHOP0 8
#define VS_PHASE_SHOP1 11
#define VS_PHASE_END   7

/* sub_0020F820's and sub_0020FBD0's calls that draw, by return address;
 * the first five are the divider bars. */
static const uint32_t k_bar_rets[] = {
    0x0020FAFEu, 0x0020FB2Cu, 0x0020FB61u, 0x0020FB8Fu, 0x0020FBC4u,
    0x0020F942u, 0x0020F986u, 0x0020FA25u, 0x0020FA87u, 0x0020FAB5u, 0x0020FCBEu,
    0x0020FCE8u, 0x0020FD32u, 0x0020FDFBu, 0x0020FE20u, 0x0020FE46u
};
#define BAR_DIVIDERS 5
/* The text routine (sub_00047A00) adds its sprites from 0x480A3, its
 * caller's return address 0x204C above that (a 0x2024-byte frame, four
 * saved registers, five arguments): too far for the scan, and its frame
 * holds stale words, so it is read there exactly. */
#define TEXT_SPRITE_RET  0x000480A3u
#define TEXT_CALLER_OFF  0x204Cu
/* sub_0020F5E0's text: a downed player's countdown, in their view. */
#define DOWN_COUNT_RET   0x0020F7E3u

static int s_cam_lent;
static uint32_t s_shift_vtx, s_shift_n, s_cam_count_was;
static float s_shift_y[SHIFT_MAX];
static uint32_t s_bar_moved, s_dividers_cut, s_shop_others_cut, s_shop_cams, s_counts_cut;

static int own_player(void)
{
    int my = np_my_port();

    for (int k = 0; k < n_players(); k++)
        if (record_port(k) == my)
            return k;
    return -1;
}

/* An online match on the own view: the HUD is this machine's player's. */
static int hud_online(void)
{
    return s_in_match && np_role() != NP_OFF && s_view_on;
}

/* In the live round, a sprite of the VS bar: 1, or 2 for a divider bar;
 * 0 for any other. */
static int bar_ret(uint32_t v)
{
    if (v < 0x0020F820u || v >= 0x0020FE9Du)
        return 0;
    for (size_t i = 0; i < sizeof k_bar_rets / sizeof k_bar_rets[0]; i++)
        if (v == k_bar_rets[i])
            return i < BAR_DIVIDERS ? 2 : 1;
    return 0;
}

static int vs_bar_sprite(uint32_t esp)
{
    uint32_t ph = rd32(VA_VS_PHASE);

    if (ph != VS_PHASE_LIVE && ph != VS_PHASE_END)
        return 0;
    if (rd32(esp) == TEXT_SPRITE_RET)
        return bar_ret(rd32(esp + TEXT_CALLER_OFF));
    for (uint32_t off = 4; off < 0x400; off += 4) {
        int b = bar_ret(rd32(esp + off));

        if (b)
            return b;
    }
    return 0;
}

static int in_shop(void)
{
    uint32_t ph = rd32(VA_VS_PHASE);

    return ph >= VS_PHASE_SHOP0 && ph <= VS_PHASE_SHOP1;
}

static void cam_mode_pre(struct xbox_mod_call *c, void *user)
{
    int32_t i;

    (void)user;
    s_cam_lent = 0;
    if (!in_shop() || !hud_online() || s_remap_to <= 0 || s_api->version < 12 ||
        rd32(VA_CAM_VIEWS) != s_view_array || !s_view_array)
        return;
    i = (int32_t)c->in_eax;
    if (i == 0) {
        c->skip = 1;                    /* view 0 is this machine's player's */
        return;
    }
    if (i != s_remap_to)
        return;
    s_cam_count_was = rd32(VA_CAM_VIEWS + 8u);
    XBOX_MOD_MEM32(s_api, VA_CAM_VIEWS + 8u) = (uint32_t)s_remap_to + 1u;
    s_cam_lent = 1;
}

static void cam_mode_post(struct xbox_mod_call *c, void *user)
{
    (void)c, (void)user;
    if (!s_cam_lent)
        return;
    s_cam_lent = 0;
    XBOX_MOD_MEM32(s_api, VA_CAM_VIEWS + 8u) = s_cam_count_was;
    memcpy(at(s_view_array), at(s_view_array + (uint32_t)s_remap_to * CAM_STATE), CAM_STATE);
    s_shop_cams++;
}

/* A divider bar: a quad 600+ wide and at most 12 high, or the reverse. */
static int vs_divider(uint32_t vtx, uint32_t n)
{
    float x0 = 1e9f, x1 = -1e9f, y0 = 1e9f, y1 = -1e9f;

    if (n != 4)
        return 0;
    for (uint32_t i = 0; i < n; i++) {
        float v[2];

        memcpy(v, at(vtx + 16u * i), 8);
        x0 = v[0] < x0 ? v[0] : x0;
        x1 = v[0] > x1 ? v[0] : x1;
        y0 = v[1] < y0 ? v[1] : y0;
        y1 = v[1] > y1 ? v[1] : y1;
    }
    return (x1 - x0 >= 600.0f && y1 - y0 <= 12.0f) || (y1 - y0 >= 200.0f && x1 - x0 <= 12.0f);
}

static void sprite_pre(struct xbox_mod_call *c, void *user)
{
    uint32_t n = XBOX_MOD_ARG32(s_api, c, 0), vtx = c->ecx;
    int bar;

    (void)user;
    s_shift_n = 0;
    sprite_trace(c);
    if (!hud_online() || !n || n > 4096 || vtx < 0x00010000u || vtx >= 0x04000000u)
        return;
    if (s_shopdraw_depth && (int)rd32(VA_VIEW_INDEX) != own_player()) {
        c->skip = 1;
        s_shop_others_cut++;
        return;
    }
    if (rd32(c->esp) == TEXT_SPRITE_RET && rd32(c->esp + TEXT_CALLER_OFF) == DOWN_COUNT_RET
        && (int)rd32(VA_VIEW_INDEX) != own_player()) {
        c->skip = 1;
        s_counts_cut++;
        return;
    }
    bar = vs_bar_sprite(c->esp);
    if (!bar)
        return;
    if (bar == 2 || vs_divider(vtx, n)) {
        c->skip = 1;
        s_dividers_cut++;
        return;
    }
    if (n > SHIFT_MAX)
        return;
    for (uint32_t i = 0; i < n; i++) {
        float y;

        memcpy(&y, at(vtx + 16u * i + 4u), 4);
        s_shift_y[i] = y;
        y += VS_BAR_SHIFT;
        memcpy(at(vtx + 16u * i + 4u), &y, 4);
    }
    s_shift_vtx = vtx;
    s_shift_n = n;
    s_bar_moved++;
}

static void sprite_post(struct xbox_mod_call *c, void *user)
{
    (void)c, (void)user;
    for (uint32_t i = 0; i < s_shift_n; i++)
        memcpy(at(s_shift_vtx + 16u * i + 4u), &s_shift_y[i], 4);
    s_shift_n = 0;
}

/* From on_frame: arms the traced frame and ends it. */
static void hud_trace_start(const char *why)
{
    s_hud_tracing = 1;
    s_hud_n = 0;
    s_hud_why = why;
    fprintf(s_hud_trace, "# frame %u (%s): ret callers... args... view <index> box x <from-to> y <from-to>\n",
            s_frame, why);
}

static void hud_trace_frame(void)
{
    if (!s_hud_trace || s_hud_traced >= 3)
        return;
    if (s_hud_tracing) {
        s_hud_tracing = 0;
        s_hud_traced++;
        fprintf(s_hud_trace, "# %d sprite adds (%s; view count %u, views wanted %u, players %u, "
                "my view %d, phase %u)\n", s_hud_n, s_hud_why, rd32(VA_VIEW_COUNT), rd32(VA_VIEWS_WANTED),
                rd32(VA_N_PLAYERS), s_remap_to, rd32(VA_VS_PHASE));
        fflush(s_hud_trace);
        s_api->log(&s_mod, "hud trace (%s): %d sprite adds written", s_hud_why, s_hud_n);
        return;
    }
    if (!s_in_match) {
        s_hud_trace_at = 0;
        memset(s_hud_down, 0, sizeof s_hud_down);
        return;
    }
    /* Two seconds into the live round (phase 6), when the timer and the
     * scores are up: the intro before it draws neither. */
    if (!s_hud_trace_at && rd32(VA_VS_PHASE) == VS_PHASE_LIVE)
        s_hud_trace_at = s_frame + 120;
    if (s_frame == s_hud_trace_at && s_hud_traced == 0) {
        hud_trace_start("live round");
        return;
    }
    /* A second after a player's character went down: the death timer. */
    for (int k = 0; k < n_players() && k < NP_PORTS; k++) {
        int16_t hp;

        memcpy(&hp, at(VA_PLAYERS + (uint32_t)k * NP_RECORD + 0x6Cu), 2);
        s_hud_down[k] = hp <= 0 && rd32(VA_VS_PHASE) == VS_PHASE_LIVE ? s_hud_down[k] + 1 : 0;
        if (s_hud_down[k] == 60 && s_hud_traced >= 1) {
            hud_trace_start(k == own_player() ? "this machine's player down" : "another player down");
            return;
        }
    }
}

/* The own view's state, once a second for the first twenty of a match:
 * what the drawn camera follows and where it looks from, where the players
 * are, and how often the hooks acted. */
static uint32_t s_camdbg_n, s_camdbg_next;

static void cam_debug(void)
{
    uint32_t arr = rd32(VA_CAM_VIEWS);
    float e[3], p0[3], p1[3];

    if (!s_in_match) {
        s_camdbg_n = 0;
        s_camdbg_next = 0;
        return;
    }
    if (s_camdbg_n >= 20)
        return;
    if (!s_camdbg_next)
        s_camdbg_next = s_frame + 30;
    if (s_frame < s_camdbg_next)
        return;
    s_camdbg_next = s_frame + 30;
    s_camdbg_n++;
    memcpy(e, at(arr + 0x2C), 12);
    memcpy(p0, at(VA_PLAYERS + 0xEC), 12);
    memcpy(p1, at(VA_PLAYERS + NP_RECORD + 0xEC), 12);
    s_api->log(&s_mod, "cam: on %d remap_to %d count %u view %u wanted %u | e0 target %08X eye %.0f %.0f %.0f"
               " | p1 %.0f %.0f %.0f p2 %.0f %.0f %.0f | renders %u remaps %u lookups %u updates %u/%u",
               s_view_on, s_remap_to, rd32(VA_CAM_VIEWS + 8u), rd32(VA_VIEW_COUNT), rd32(VA_VIEWS_WANTED),
               rd32(arr + CAM_TARGET), (double)e[0], (double)e[1], (double)e[2], (double)p0[0],
               (double)p0[1], (double)p0[2], (double)p1[0], (double)p1[1], (double)p1[2], s_n_renders,
               s_n_remaps, s_n_lookups, s_n_updates[0], s_n_updates[1]);
    s_n_renders = s_n_remaps = s_n_lookups = 0;
    memset(s_n_updates, 0, sizeof s_n_updates);
}

static void card(void)
{
    char text[sizeof s_shown], nm[NP_NAME];
    uint32_t ports = np_ports();
    int my = np_my_port(), len;

    if (s_ui.screen != NPUI_CLOSED) {
        struct npui_view v;
        view_of_session(&v);
        npui_text(&s_ui, &v, text, sizeof text);
    } else if (np_role() == NP_OFF) {
        text[0] = '\0';
    } else {
        len = snprintf(text, sizeof text, "Online VS\n%s",
                       np_role() == NP_HOST ? "hosting" : my >= 0 ? "joined" : "connecting...");
        if (my >= 0)
            len += snprintf(text + len, sizeof text - (size_t)len, ", you are P%d", my + 1);
        for (int p = 0; p < NP_PORTS; p++) {
            if (!(ports >> p & 1) || p == my)
                continue;
            np_name(p, nm);
            len += snprintf(text + len, sizeof text - (size_t)len, "\nP%d %s%s", p + 1, nm,
                            s_in_match ? (s_frame - s_seen_at[p] <= STALE_FRAMES ? "  synced"
                                                                                 : "  no state")
                                       : "");
        }
        if (s_in_match)
            snprintf(text + len, sizeof text - (size_t)len, "\nmatch: sending %u B/frame",
                     (unsigned)np_fields_bytes(s_fields, s_n_fields));
    }
    if (strcmp(text, s_shown) == 0)
        return;
    memcpy(s_shown, text, sizeof s_shown);
    s_api->status(&s_mod, text);
}

/* ── the host's round ── */

static uint32_t s_match_seen;           /* the last match message taken (client) */
static int s_match_off;                 /* messages in a row with another phase or round */
static int s_match_forced, s_match_applied;
static uint32_t s_match_sent;

static float f_of(uint32_t bits) { float f; memcpy(&f, &bits, 4); return f; }
static uint32_t bits_of(float f) { uint32_t b; memcpy(&b, &f, 4); return b; }

static uint32_t score_va(int i)
{
    return VA_VS_SCORES + (uint32_t)(i / 4) * VA_VS_PLAYER + (uint32_t)(i % 4) * VA_VS_MEMBER
           + VA_VS_SCORE_AT;
}

/* The host: read the round's state and send it. */
static void match_send(void)
{
    struct np_match m;
    uint8_t blob[NP_MATCH_BYTES];

    memset(&m, 0, sizeof m);
    m.phase = rd32(VA_VS_PHASE);
    m.round = at(VA_VS_ROUND)[0];
    m.flag = at(VA_VS_FLAG)[0];
    m.frames = rd32(VA_VS_FRAMES);
    m.count = rd32(VA_VS_COUNT);
    m.held = rd32(VA_VS_HELD);
    m.mode = rd32(VA_VS_MODE);
    m.mark = rd32(VA_VS_MARK);
    m.last = rd32(VA_VS_LAST) != 0;
    m.fade = rd32(VA_VS_FADE);
    m.winner = rd32(VA_VS_WINNER);
    m.started = rd32(VA_VS_STARTED);
    m.elapsed = bits_of(f_of(rd32(VA_VS_CLOCK)) - f_of(rd32(VA_VS_START)));
    for (int i = 0; i < NP_MATCH_SCORES; i++)
        memcpy(&m.score[i], at(score_va(i)), 2);
    if (np_match_pack(&m, blob, sizeof blob)) {
        np_send_match(blob, sizeof blob);
        s_match_sent++;
    }
}

/* A client: bring this machine's controller to the host's. The counters,
 * the clock and the scores are the host's every message; the phase and round
 * stay this machine's own until they have differed for MATCH_SYNC_AFTER
 * messages, so its controller runs the changes itself (freezes the players,
 * starts the next round) when its own counters reach them. */
static void match_follow(void)
{
    uint8_t blob[NP_MAX_MSG];
    struct np_match m;
    uint32_t seq = 0;
    size_t n = np_get_match(blob, sizeof blob, &seq);
    int same;

    if (!n || seq == s_match_seen)
        return;
    s_match_seen = seq;
    if (!np_match_parse(blob, n, &m))
        return;
    same = rd32(VA_VS_PHASE) == m.phase && at(VA_VS_ROUND)[0] == m.round;
    if (same) {
        s_match_off = 0;
    } else if (++s_match_off >= MATCH_SYNC_AFTER) {
        s_api->log(&s_mod, "round: phase %u round %u here, the host is in phase %u round %u: following",
                   rd32(VA_VS_PHASE), at(VA_VS_ROUND)[0], m.phase, m.round);
        at(VA_VS_ROUND)[0] = m.round;
        s_match_off = 0;
        s_match_forced++;
        if (m.phase == VS_PHASE_LIVE && rd32(VA_VS_PHASE) != VS_PHASE_HANDOVER) {
            /* Through the handover: this machine's own phase 4 runs it on
             * the controller's next frame, then the phases are the same. */
            XBOX_MOD_MEM32(s_api, VA_VS_PHASE) = VS_PHASE_HANDOVER;
            XBOX_MOD_MEM32(s_api, VA_VS_COUNT) = VS_HANDOVER_AT;
            s_api->log(&s_mod, "round: through phase %u first, for the cameras", VS_PHASE_HANDOVER);
        } else {
            XBOX_MOD_MEM32(s_api, VA_VS_PHASE) = m.phase;
            same = 1;
        }
    }
    if (same) {
        XBOX_MOD_MEM32(s_api, VA_VS_FRAMES) = m.frames;
        XBOX_MOD_MEM32(s_api, VA_VS_COUNT) = m.count;
        XBOX_MOD_MEM32(s_api, VA_VS_HELD) = m.held;
        XBOX_MOD_MEM32(s_api, VA_VS_MODE) = m.mode;
        XBOX_MOD_MEM32(s_api, VA_VS_MARK) = m.mark;
        XBOX_MOD_MEM32(s_api, VA_VS_LAST) = m.last;
        XBOX_MOD_MEM32(s_api, VA_VS_FADE) = m.fade;
        XBOX_MOD_MEM32(s_api, VA_VS_WINNER) = m.winner;
        XBOX_MOD_MEM32(s_api, VA_VS_STARTED) = m.started;
        at(VA_VS_FLAG)[0] = m.flag;
        XBOX_MOD_MEM32(s_api, VA_VS_START) =
            bits_of(f_of(rd32(VA_VS_CLOCK)) - f_of(m.elapsed));
        s_match_applied++;
    }
    for (int i = 0; i < NP_MATCH_SCORES; i++)
        memcpy(at(score_va(i)), &m.score[i], 2);
}

/* Diagnostic for the item sync that follows: every item or projectile that
 * appears in the pool, with its slot bytes, for the first stretch of a
 * match. "item: ..." lines. */
static uint8_t s_item_used[ITEM_SLOTS];
static int s_item_logged;

static void item_watch(void)
{
    if (s_item_logged >= 150)
        return;
    for (uint32_t i = 0; i < ITEM_SLOTS; i++) {
        const uint8_t *e = at(VA_ITEMS + i * ITEM_SIZE);

        if (e[0] && !s_item_used[i] && s_item_logged < 150) {
            char hex[ITEM_SIZE * 2 + 1];

            for (uint32_t b = 0; b < ITEM_SIZE; b++)
                snprintf(hex + b * 2, 3, "%02X", e[b]);
            s_api->log(&s_mod, "item: frame %u slot %u type %u %s", s_frame, i, e[2], hex);
            s_item_logged++;
        }
        s_item_used[i] = e[0];
    }
}

/* Diagnostic for the item sync: who spawns and who frees pool slots in a VS
 * stage. ent_item_spawn (0x794D0) is cdecl(source, vel*, type, variant)
 * and returns the slot; ent_item_free (0x79D30) takes the slot in ESI. The
 * first call from each (caller, type) is logged in full ("spawn:" and
 * "free:" lines); later ones are counted, and the counts are logged every
 * ten seconds ("item calls:"). */
#define VA_ITEM_SPAWN 0x000794D0u
#define VA_ITEM_FREE  0x00079D30u
#define ITEM_KEYS     96

struct item_key { uint32_t ret; uint8_t type, kind; uint32_t n; };
static struct item_key s_item_keys[ITEM_KEYS];
static int s_n_item_keys;

static int item_diag_on(void)
{
    return np_role() != NP_OFF && rd32(VA_TEAM_MODE) == TEAM_MODE_VS;
}

/* Counts one call; 1 when (ret, type, kind) is new. */
static int item_count(uint32_t ret, uint8_t type, uint8_t kind)
{
    for (int i = 0; i < s_n_item_keys; i++) {
        struct item_key *k = &s_item_keys[i];

        if (k->ret == ret && k->type == type && k->kind == kind) {
            k->n++;
            return 0;
        }
    }
    if (s_n_item_keys < ITEM_KEYS)
        s_item_keys[s_n_item_keys++] = (struct item_key){ ret, type, kind, 1 };
    return 1;
}

/* ── the host's items (docs/netplay.md) ──
 *
 * The VS drops (sub_000929A0) pick a type and a place with rand, which is
 * each machine's own in a match, so each machine dropped different items.
 * Now only the host runs them: a client's call is skipped, and each item
 * the host drops reaches the clients, which spawn it through
 * ent_item_spawn and copy the host's slot over theirs. Every machine
 * watches the synced items: one gone there (picked up, vacuumed, expired)
 * is announced, and the others free theirs. */
#define VA_ITEM_DROPS     0x000929A0u   /* sub_000929A0: the VS item drops */
#define RET_ITEM_DROP     0x00093036u   /* its ent_item_spawn call returns here */
#define VA_ITEM_FREE_A    0x00091F10u   /* ent_item_free's steps: cdecl(slot) */
#define VA_ITEM_FREE_B    0x00163080u   /*  ... edx = slot */
#define VA_ITEM_COUNT     0x00B5C918u   /*  ... the count it lowers */
#define VA_ITEM_LINKS     0x00E21674u   /*  ... 0x34-byte entries naming an item */
#define VA_ITEM_LINKS_END 0x00E22374u
#define GUEST_TOP         0x04000000u   /* a pointer argument below this is guest memory */
#define ITEM_STATE_LOGS   60

struct item_sync {
    uint8_t live;
    uint16_t host_serial;               /* the item's serial on the host */
    uint32_t slot;                      /* its slot here */
    uint16_t serial;                    /* and the serial here */
    uint8_t state[8];                   /* bytes 1-8 last seen, for the item state: lines */
    int8_t holder;                      /* the entity whose vacuum holds it here, or -1 */
    int8_t winner;                      /* the host's ruling: who took it, or -1 */
    uint8_t shot;                       /* fired: a projectile, which each machine ends itself */
};
static struct item_sync s_isync[ITEM_SLOTS];    /* by the host's slot */
static uint32_t s_guest_block;
static uint32_t s_items_sent, s_items_spawned, s_items_freed, s_items_gone, s_drops_skipped;
static uint32_t s_items_claimed, s_items_ruled, s_items_taken;
static uint32_t s_shots_sent, s_shots_here, s_fires_skipped;
static int s_item_states_logged, s_item_spawn_failed;

static int items_on(void)
{
    return s_in_match && np_role() != NP_OFF && s_api->setting(&k_desc, SET_ITEMS);
}

static int pool_slot(uint32_t va)
{
    return va >= VA_ITEMS && va < VA_ITEMS + ITEM_SLOTS * ITEM_SIZE && (va - VA_ITEMS) % ITEM_SIZE == 0;
}

static uint16_t slot_serial(uint32_t slot)
{
    return (uint16_t)(at(slot)[0xE] | at(slot)[0xF] << 8);
}

static void item_sync_reset(void)
{
    memset(s_isync, 0, sizeof s_isync);
}

static void item_remember(int host_slot, uint16_t host_serial, uint32_t slot)
{
    struct item_sync *t = &s_isync[host_slot];

    t->live = 1;
    t->host_serial = host_serial;
    t->slot = slot;
    t->serial = slot_serial(slot);
    memcpy(t->state, at(slot) + 1, sizeof t->state);
    t->holder = -1;
    t->winner = -1;
    t->shot = 0;
}

/* ── who holds an item ──
 *
 * A character's vacuum: +0x209 the count, +0x210 the items' slots (up to
 * 25 pointers, to +0x274), +0x46 + its character a copy of the count. A
 * pickup (ent_item_update_all_b, 0x7B495) appends the slot there and sets
 * the item's state to 7; firing frees it. */
#define ENT_HELD_N      0x209u
#define ENT_HELD        0x210u
#define ENT_HELD_MAX    25
#define ENT_HELD_COPY   0x46u
#define ENT_CHAR        0x41u

static uint32_t ent_va(int e)
{
    return VA_PLAYERS + (uint32_t)e * NP_ENTITY;
}

static int ent_held_n(int e)
{
    int n = (int8_t)*at(ent_va(e) + ENT_HELD_N);

    return n < 0 ? 0 : n > ENT_HELD_MAX ? ENT_HELD_MAX : n;
}

static int own_entity(int e)
{
    return e >= 0 && record_port(e / NP_MEMBERS) == np_my_port();
}

static int item_holder(uint32_t slot)
{
    for (int e = 0; e < n_players() * NP_MEMBERS && e < NP_ENTITIES; e++)
        for (int i = 0, n = ent_held_n(e); i < n; i++)
            if (rd32(ent_va(e) + ENT_HELD + 4u * (uint32_t)i) == slot)
                return e;
    return -1;
}

/* Takes slot out of entity e's vacuum, as firing it would. */
static void item_unhold(int e, uint32_t slot)
{
    uint32_t va = ent_va(e);
    int n = ent_held_n(e), i = 0;

    while (i < n && rd32(va + ENT_HELD + 4u * (uint32_t)i) != slot)
        i++;
    if (i == n)
        return;
    for (; i + 1 < n; i++)
        XBOX_MOD_MEM32(s_api, va + ENT_HELD + 4u * (uint32_t)i) = rd32(va + ENT_HELD + 4u * (uint32_t)(i + 1));
    XBOX_MOD_MEM32(s_api, va + ENT_HELD + 4u * (uint32_t)(n - 1)) = 0;
    *at(va + ENT_HELD_N) = (uint8_t)(n - 1);
    {
        int ch = (int8_t)*at(va + ENT_CHAR);

        if (ch >= 0 && ch < 4)
            *at(va + ENT_HELD_COPY + (uint32_t)ch) = (uint8_t)(n - 1);
    }
}

/* ent_item_free (0x79D30) takes the slot in ESI, which guest_call cannot
 * set: its four steps, in its order. */
static void item_free_slot(uint32_t slot)
{
    uint8_t *e = at(slot);
    uint32_t args[1] = { slot };
    struct xbox_guest_args a = { 0, 0, 0, args, 1 };
    struct xbox_guest_args b = { 0, 0, slot, NULL, 0 };

    if (!e[0])
        return;
    if (e[5] & 8)
        for (uint32_t va = VA_ITEM_LINKS; va < VA_ITEM_LINKS_END; va += 0x34)
            if (rd32(va) == slot) {
                XBOX_MOD_MEM32(s_api, va) = 0;
                break;
            }
    s_api->guest_call(VA_ITEM_FREE_A, &a, NULL);
    e[0] = 0;
    s_api->guest_call(VA_ITEM_FREE_B, &b, NULL);
    XBOX_MOD_MEM32(s_api, VA_ITEM_COUNT) = rd32(VA_ITEM_COUNT) - 1;
}

/* The host: one of its drops spawned (ent_item_spawn's post). */
static void item_host_dropped(const struct xbox_mod_call *c)
{
    struct np_item it;
    uint8_t blob[NP_ITEM_BYTES];
    uint32_t slot = c->eax, src, vel;

    if (rd32(c->esp) != RET_ITEM_DROP || !items_on() || np_my_port() != 0 || !pool_slot(slot))
        return;
    memset(&it, 0, sizeof it);
    it.op = NP_ITEM_SPAWN;
    it.host_slot = (uint8_t)((slot - VA_ITEMS) / ITEM_SIZE);
    it.serial = slot_serial(slot);
    it.type = (uint8_t)XBOX_MOD_ARG32(s_api, c, 2);
    it.variant = (uint8_t)XBOX_MOD_ARG32(s_api, c, 3);
    src = XBOX_MOD_ARG32(s_api, c, 0);
    vel = XBOX_MOD_ARG32(s_api, c, 1);
    if (src && src < GUEST_TOP - 12)
        memcpy(it.pos, at(src), 12);
    else
        memcpy(it.pos, at(slot + 0x14), 12);
    if (vel && vel < GUEST_TOP - 12) {
        memcpy(it.vel, at(vel), 12);
        it.has_vel = 1;
    }
    memcpy(it.slot, at(slot), NP_ITEM_SLOT);
    if (np_item_pack(&it, blob, sizeof blob)) {
        np_send_item(blob, sizeof blob);
        s_items_sent++;
    }
    item_remember(it.host_slot, it.serial, slot);
}

/* Another machine's item, spawned here through ent_item_spawn and given
 * that machine's slot bytes; the slot, or 0. */
static uint32_t item_spawn_copy(const struct np_item *it)
{
    uint32_t args[4], slot = 0;
    struct xbox_guest_args a = { 0, 0, 0, args, 4 };
    uint8_t *e;

    if (!s_guest_block)
        s_guest_block = s_api->guest_alloc(&s_mod, 0x1000, 0x1000);
    if (!s_guest_block)
        return 0;
    memcpy(at(s_guest_block), it->pos, 12);
    memcpy(at(s_guest_block + 0x10), it->vel, 12);
    args[0] = s_guest_block;
    args[1] = it->has_vel ? s_guest_block + 0x10 : 0;
    args[2] = it->type;
    args[3] = it->variant;
    s_api->guest_call(VA_ITEM_SPAWN, &a, &slot);
    if (!pool_slot(slot)) {
        if (s_item_spawn_failed++ < 5)
            s_api->log(&s_mod, "item: the host's type %02X (its slot %u) did not spawn here (%08X)",
                       it->type, it->host_slot, slot);
        return 0;
    }
    /* The host's slot over this one: what the spawn drew from rand (the
     * spin, the drop's variant) is the host's. The used byte and this
     * machine's serial stay. */
    e = at(slot);
    memcpy(e + 1, it->slot + 1, 0xE - 1);
    memcpy(e + 0x10, it->slot + 0x10, NP_ITEM_SLOT - 0x10);
    return slot;
}

/* A client: the host's drop, spawned here. */
static void item_spawn_here(const struct np_item *it)
{
    uint32_t slot = item_spawn_copy(it);

    if (!slot)
        return;
    item_remember(it->host_slot, it->serial, slot);
    s_items_spawned++;
}

/* The item, still here: out of whichever vacuum holds it, then freed. */
static void item_drop_here(struct item_sync *t)
{
    int e;

    t->live = 0;                        /* before the free: not announced back */
    if (!at(t->slot)[0] || slot_serial(t->slot) != t->serial)
        return;
    e = item_holder(t->slot);
    if (e >= 0)
        item_unhold(e, t->slot);
    item_free_slot(t->slot);
    s_items_freed++;
}

static void item_send(uint8_t op, int h, uint16_t host_serial, int entity)
{
    struct np_item it;
    uint8_t blob[NP_ITEM_BYTES];

    memset(&it, 0, sizeof it);
    it.op = op;
    it.host_slot = (uint8_t)h;
    it.serial = host_serial;
    it.entity = (uint8_t)(entity < 0 ? 0xFF : entity);
    if (np_item_pack(&it, blob, sizeof blob))
        np_send_item(blob, sizeof blob);
}

/* Another machine's item is gone: free it here too, unless this machine's
 * own character holds it (then this machine says when it goes). */
static void item_gone_here(const struct np_item *it)
{
    struct item_sync *t = &s_isync[it->host_slot];

    if (!t->live || t->host_serial != it->serial || t->shot)
        return;
    if (at(t->slot)[0] && slot_serial(t->slot) == t->serial && own_entity(item_holder(t->slot)))
        return;
    item_drop_here(t);
}

/* ── shots ──
 *
 * ent_player_gun_fire (0x1A0260, player*) fires the vacuum's item itself
 * (out of the list, launched) or new items through ent_item_spawn: a gun's
 * bullets (type 0x25, returning to 0x1A0346), a random item (0x1A07D1) and
 * two more (0x1A0BA6, 0x1A1BC9). All of them go to the others. Only a character's own machine fires it: there
 * the fire's projectiles go to the others (SHOT for a synced item, FIRE for
 * a new one), which fly them too, so a hit lands where the victim's own
 * machine sees it (its hp, hit-stun and knockback are then that machine's
 * state). Another machine's character never fires here. */
#define VA_FIRE         0x001A0260u
#define FIRE_NEW_MAX    24

static const uint32_t k_fire_spawn_rets[] = { 0x001A0346u, 0x001A07D1u, 0x001A0BA6u, 0x001A1BC9u };

static int s_fire_e = -1;               /* an own character's fire runs */
static uint32_t s_fire_held[ENT_HELD_MAX], s_fire_new[FIRE_NEW_MAX];
static int s_fire_n, s_fire_new_n;

static void shot_send(uint8_t op, int h, uint16_t host_serial, int entity, uint32_t slot)
{
    struct np_item it;
    uint8_t blob[NP_ITEM_BYTES];
    const uint8_t *e = at(slot);

    memset(&it, 0, sizeof it);
    it.op = op;
    it.host_slot = (uint8_t)h;
    it.serial = host_serial;
    it.entity = (uint8_t)entity;
    it.type = e[2];
    it.variant = e[7];
    memcpy(it.pos, e + 0x14, 12);
    memcpy(it.slot, e, NP_ITEM_SLOT);
    if (np_item_pack(&it, blob, sizeof blob)) {
        np_send_item(blob, sizeof blob);
        s_shots_sent++;
    }
}

static void fire_pre(struct xbox_mod_call *c, void *user)
{
    uint32_t arg = XBOX_MOD_ARG32(s_api, c, 0);
    int e = np_entity_index(VA_PLAYERS, &arg, 1);

    (void)user;
    s_fire_e = -1;
    if (!items_on() || e < 0)
        return;
    if (!own_entity(e)) {
        if (remote_port_of(e / NP_MEMBERS) >= 0) {
            c->eax = 0;
            c->skip = 1;
            s_fires_skipped++;
        }
        return;
    }
    s_fire_e = e;
    s_fire_n = ent_held_n(e);
    for (int i = 0; i < s_fire_n; i++)
        s_fire_held[i] = rd32(ent_va(e) + ENT_HELD + 4u * (uint32_t)i);
    s_fire_new_n = 0;
}

static void fire_post(struct xbox_mod_call *c, void *user)
{
    int e = s_fire_e, n;

    (void)c, (void)user;
    s_fire_e = -1;
    if (e < 0 || !items_on())
        return;
    n = ent_held_n(e);
    for (int i = 0; i < s_fire_n; i++) {
        uint32_t slot = s_fire_held[i];
        int still = 0, h;

        for (int j = 0; j < n && !still; j++)
            still = rd32(ent_va(e) + ENT_HELD + 4u * (uint32_t)j) == slot;
        if (still || !pool_slot(slot) || !at(slot)[0])
            continue;
        for (h = 0; h < (int)ITEM_SLOTS; h++)
            if (s_isync[h].live && s_isync[h].slot == slot && slot_serial(slot) == s_isync[h].serial)
                break;
        if (h < (int)ITEM_SLOTS) {
            struct item_sync *t = &s_isync[h];

            t->holder = -1;
            t->shot = 1;
            t->winner = (int8_t)e;
            shot_send(NP_ITEM_SHOT, h, t->host_serial, e, slot);
        } else {
            shot_send(NP_ITEM_FIRE, 0, 0, e, slot);
        }
    }
    for (int i = 0; i < s_fire_new_n; i++)
        if (at(s_fire_new[i])[0])
            shot_send(NP_ITEM_FIRE, 0, 0, e, s_fire_new[i]);
}

/* ent_item_spawn's post, during an own fire: its new projectile. */
static void fire_spawned(const struct xbox_mod_call *c)
{
    uint32_t ret = rd32(c->esp);

    if (s_fire_e < 0 || !pool_slot(c->eax) || s_fire_new_n >= FIRE_NEW_MAX)
        return;
    for (size_t i = 0; i < sizeof k_fire_spawn_rets / sizeof k_fire_spawn_rets[0]; i++)
        if (ret == k_fire_spawn_rets[i]) {
            s_fire_new[s_fire_new_n++] = c->eax;
            return;
        }
}

/* Another machine's shot: the synced item becomes that projectile here
 * (out of whichever vacuum holds it here), or a copy spawns. */
static void item_shot_here(const struct np_item *it)
{
    struct item_sync *t = &s_isync[it->host_slot];

    if (it->op == NP_ITEM_SHOT && t->live && t->host_serial == it->serial && at(t->slot)[0] &&
        slot_serial(t->slot) == t->serial) {
        uint8_t *e = at(t->slot);
        int h = item_holder(t->slot);

        if (h >= 0)
            item_unhold(h, t->slot);
        memcpy(e + 1, it->slot + 1, 0xE - 1);
        memcpy(e + 0x10, it->slot + 0x10, NP_ITEM_SLOT - 0x10);
        memcpy(t->state, e + 1, sizeof t->state);
        t->holder = -1;
        t->shot = 1;
        t->winner = (int8_t)it->entity;
        s_shots_here++;
        return;
    }
    if (item_spawn_copy(it))
        s_shots_here++;
}

/* The host's ruling: entity took the item. Anyone else here holding it, or
 * it lying here, loses it. */
static void item_taken_here(int h, uint16_t host_serial, int entity)
{
    struct item_sync *t = &s_isync[h];

    if (!t->live || t->host_serial != host_serial)
        return;
    t->winner = (int8_t)entity;
    if (at(t->slot)[0] && slot_serial(t->slot) == t->serial && item_holder(t->slot) == entity)
        return;
    item_drop_here(t);
    s_items_taken++;
}

/* The host settles a pickup: the first claim on an item wins. */
static void item_rule(int h, uint16_t host_serial, int entity)
{
    struct item_sync *t = &s_isync[h];

    if (entity < 0 || entity >= n_players() * NP_MEMBERS || !t->live || t->host_serial != host_serial ||
        t->winner >= 0)
        return;
    s_items_ruled++;
    item_send(NP_ITEM_TAKEN, h, host_serial, entity);
    item_taken_here(h, host_serial, entity);
}

static void item_sync_frame(void)
{
    uint8_t blob[NP_ITEM_BYTES];
    struct np_item it;
    int on = items_on(), my = np_my_port();

    while (np_next_item(blob, sizeof blob))
        if (on && np_item_parse(blob, sizeof blob, &it)) {
            if (it.op == NP_ITEM_SPAWN && my > 0)
                item_spawn_here(&it);
            else if (it.op == NP_ITEM_GONE)
                item_gone_here(&it);
            else if (it.op == NP_ITEM_TAKE && my == 0)
                item_rule(it.host_slot, it.serial, it.entity);
            else if (it.op == NP_ITEM_TAKEN && my > 0)
                item_taken_here(it.host_slot, it.serial, it.entity);
            else if ((it.op == NP_ITEM_SHOT || it.op == NP_ITEM_FIRE) && !own_entity(it.entity))
                item_shot_here(&it);
        }
    if (!on)
        return;
    for (int h = 0; h < (int)ITEM_SLOTS; h++) {
        struct item_sync *t = &s_isync[h];
        const uint8_t *e;

        if (!t->live)
            continue;
        e = at(t->slot);
        if (!e[0] || slot_serial(t->slot) != t->serial) {
            /* Gone here. Said by the machine whose character held it (it
             * fired it), or by the host for one on the ground (it ran out).
             * Another machine's character firing its copy here says nothing:
             * that machine says it. */
            t->live = 0;
            if (!t->shot && (t->holder >= 0 ? own_entity(t->holder) : my == 0)) {
                item_send(NP_ITEM_GONE, h, t->host_serial, -1);
                s_items_gone++;
            }
            continue;
        }
        /* Picked up here: by this machine's own character, a claim for the
         * host to settle (the host settles its own at once). */
        {
            int holder = item_holder(t->slot);

            if (holder != t->holder) {
                t->holder = (int8_t)holder;
                if (holder >= 0 && own_entity(holder) && t->winner < 0) {
                    s_items_claimed++;
                    if (my == 0)
                        item_rule(h, t->host_serial, holder);
                    else
                        item_send(NP_ITEM_TAKE, h, t->host_serial, holder);
                    if (!t->live)
                        continue;
                }
            }
        }
        /* How a held or vacuumed item looks: bytes 1-8 when they change. */
        if (memcmp(t->state, e + 1, sizeof t->state)) {
            if (s_item_states_logged < ITEM_STATE_LOGS) {
                s_item_states_logged++;
                s_api->log(&s_mod, "item state: host slot %d type %02X bytes 1-8 %02X%02X%02X%02X%02X%02X%02X%02X"
                           " -> %02X%02X%02X%02X%02X%02X%02X%02X pos %.1f %.1f %.1f",
                           h, e[2], t->state[0], t->state[1], t->state[2], t->state[3], t->state[4],
                           t->state[5], t->state[6], t->state[7], e[1], e[2], e[3], e[4], e[5], e[6],
                           e[7], e[8], f_of(rd32(t->slot + 0x14)), f_of(rd32(t->slot + 0x18)),
                           f_of(rd32(t->slot + 0x1C)));
            }
            memcpy(t->state, e + 1, sizeof t->state);
        }
    }
    if (s_frame % 600 == 0)
        s_api->log(&s_mod, "items: %u sent, %u spawned, %u freed, %u gone sent, %u drops skipped, %u lost;"
                   " %u claimed, %u ruled (host), %u taken from here; shots %u sent, %u here,"
                   " %u remote fires skipped",
                   s_items_sent, s_items_spawned, s_items_freed, s_items_gone, s_drops_skipped,
                   np_items_dropped(), s_items_claimed, s_items_ruled, s_items_taken, s_shots_sent,
                   s_shots_here, s_fires_skipped);
    if (s_frame % 600 == 0)
        s_api->log(&s_mod, "hud: %u VS bar sprites moved up, %u divider bars cut, %u other players' shop"
                   " sprites cut, %u shop cameras into the drawn view, %u other players' countdowns cut",
                   s_bar_moved, s_dividers_cut, s_shop_others_cut, s_shop_cams, s_counts_cut);
}

/* A client in a match: the host drops the items. */
static void item_drops_pre(struct xbox_mod_call *c, void *user)
{
    (void)user;
    if (!items_on() || np_my_port() <= 0)
        return;
    s_drops_skipped++;
    c->eax = 0;
    c->skip = 1;
}

/* ── the players' status (loadout, gold) ──
 *
 * 0xE9DA40 + p * 0x2A4: gold at +0x14, then a character every 0x98 from
 * +0x40 (weapon +0x50, ammo +0x53, score +0x4C). Each machine sends its
 * own player's block when it changes (and every half second), and writes
 * the others' over its own every frame, but for the scores, which are the
 * host's (host_round). */
#define VA_STATUS       0x00E9DA40u
#define STATUS_SIZE     0x2A4u
#define STATUS_CHAR     0x40u
#define STATUS_CHARS    4

static uint8_t s_status_sent[STATUS_SIZE];
static uint32_t s_status_seq, s_status_at, s_status_applied;

static void status_frame(int my)
{
    uint8_t blob[NP_MAX_MSG];

    for (int k = 0; k < n_players(); k++) {
        uint32_t va = VA_STATUS + (uint32_t)k * STATUS_SIZE;
        int port = record_port(k);

        if (port == my) {
            if (memcmp(s_status_sent, at(va), STATUS_SIZE) || s_frame - s_status_at >= 30) {
                memcpy(s_status_sent, at(va), STATUS_SIZE);
                np_send_status(++s_status_seq, s_status_sent, STATUS_SIZE);
                s_status_at = s_frame;
            }
            continue;
        }
        if (remote_port_of(k) < 0 || np_get_status(port, blob, sizeof blob, NULL) != STATUS_SIZE)
            continue;
        /* Everything but the scores: [0, first score), then between them. */
        {
            uint32_t from = 0;

            for (int c = 0; c < STATUS_CHARS; c++) {
                uint32_t score = STATUS_CHAR + (uint32_t)c * VA_VS_MEMBER + VA_VS_SCORE_AT;

                memcpy(at(va + from), blob + from, score - from);
                from = score + 2;
            }
            memcpy(at(va + from), blob + from, STATUS_SIZE - from);
        }
        s_status_applied++;
    }
}

/* Once a match: which entities the update hook saw, so the log tells
 * whether the teammates go through ent_player_update. */
static int s_team_logged;
static uint32_t s_match_frames;

static void team_log(void)
{
    char line[400];
    int len = 0;

    if (s_team_logged)
        return;
    s_team_logged = 1;
    for (int e = 0; e < NP_ENTITIES && len < (int)sizeof line - 24; e++)
        len += snprintf(line + len, sizeof line - (size_t)len, " %d:%u", e, s_ent_hooked_n[e]);
    s_api->log(&s_mod, "team: updates seen per entity (id: count)%s; status %u applied", line,
               s_status_applied);
}

static void item_spawn_post(struct xbox_mod_call *c, void *user)
{
    uint32_t ret, slot, src, vel, type, variant;
    const uint8_t *e;

    (void)user;
    item_host_dropped(c);
    fire_spawned(c);
    if (!item_diag_on())
        return;
    ret = rd32(c->esp);
    src = XBOX_MOD_ARG32(s_api, c, 0);
    vel = XBOX_MOD_ARG32(s_api, c, 1);
    type = XBOX_MOD_ARG32(s_api, c, 2) & 0xFFu;
    variant = XBOX_MOD_ARG32(s_api, c, 3) & 0xFFu;
    slot = c->eax;
    if (!item_count(ret, (uint8_t)type, 0))
        return;
    if (slot < VA_ITEMS || slot >= VA_ITEMS + ITEM_SLOTS * ITEM_SIZE) {
        s_api->log(&s_mod, "spawn: frame %u ret %08X type %02X variant %02X src %08X: no slot (%08X)",
                   s_frame, ret, type, variant, src, slot);
        return;
    }
    e = at(slot);
    s_api->log(&s_mod, "spawn: frame %u ret %08X type %02X variant %02X src %08X vel %08X"
               " -> slot %u type %02X serial %u pos %.1f %.1f %.1f in_match %d",
               s_frame, ret, type, variant, src, vel, (slot - VA_ITEMS) / ITEM_SIZE, e[2],
               (unsigned)(e[0xE] | e[0xF] << 8), f_of(rd32(slot + 0x14)), f_of(rd32(slot + 0x18)),
               f_of(rd32(slot + 0x1C)), s_in_match);
}

static void item_free_pre(struct xbox_mod_call *c, void *user)
{
    uint32_t ret, slot;
    const uint8_t *e;

    (void)user;
    if (!item_diag_on() || s_api->version < 12)
        return;
    ret = rd32(c->esp);
    slot = c->in_esi;
    if (slot < VA_ITEMS || slot >= VA_ITEMS + ITEM_SLOTS * ITEM_SIZE) {
        if (item_count(ret, 0xFF, 1))
            s_api->log(&s_mod, "free: frame %u ret %08X slot %08X: not in the pool", s_frame, ret, slot);
        return;
    }
    e = at(slot);
    if (item_count(ret, e[2], 1))
        s_api->log(&s_mod, "free: frame %u ret %08X slot %u type %02X serial %u pos %.1f %.1f %.1f in_match %d",
                   s_frame, ret, (slot - VA_ITEMS) / ITEM_SIZE, e[2], (unsigned)(e[0xE] | e[0xF] << 8),
                   f_of(rd32(slot + 0x14)), f_of(rd32(slot + 0x18)), f_of(rd32(slot + 0x1C)), s_in_match);
}

/* The counts so far, every ten seconds of a VS stage. */
static void item_calls_log(void)
{
    char line[1024];
    size_t n = 0;

    if (!s_n_item_keys || s_frame % 600 != 0)
        return;
    for (int i = 0; i < s_n_item_keys && n + 32 < sizeof line; i++) {
        const struct item_key *k = &s_item_keys[i];

        n += (size_t)snprintf(line + n, sizeof line - n, " %s:%08X/%02X=%u",
                              k->kind ? "free" : "spawn", k->ret, k->type, k->n);
    }
    s_api->log(&s_mod, "item calls:%s", line);
}

/* The menu scan (a diagnostic): online, in the VS menu (title state 20),
 * the game's .data is compared every MS_PERIOD frames; a dword that
 * changes only between small values (below MS_SMALL) and only a few times
 * is a screen or cursor variable. When the menu ends, each such dword's
 * changes (frame=value) are logged as menu: lines, with the frames of the
 * button presses, to find the VS mode screen (made the host's alone). */
#include <stdlib.h>

/* The VS mode screen (after character select): the VS menu's step,
 * 0xEB9E88 (the menu block's most used word), is 2 while it is up (title
 * state 20); its cursor is 0xEB9E94 (two choices). Found with the menu
 * scan: 1 then 2 as the screen opens, 1 then 0 when it is confirmed, and
 * never 2 in character or stage select. Only the host drives it. */
#define VA_VS_MENU_STEP  0x00EB9E88u
#define VS_STEP_MODE     2u

static int vs_mode_screen(void)
{
    return s_api && s_api->mem && np_role() != NP_OFF && !s_in_match
        && rd32(0x005EB620u) == 20u && rd32(VA_VS_MENU_STEP) == VS_STEP_MODE;
}
#define MS_LO        0x003E14C0u    /* .data */
#define MS_HI        0x0103DB3Cu
#define MS_WORDS     ((MS_HI - MS_LO) / 4)
#define MS_PERIOD    4
#define MS_SMALL     0x40u
#define MS_CHANGES   8
#define MS_EVENTS    40000
#define MS_PRESSES   96
#define MS_LINES     2000
/* Render and model data, which fills the log with noise. */
#define MS_SKIP_LO   0x00880000u
#define MS_SKIP_HI   0x009A0000u
#define TITLE_STATE  0x005EB620u
#define TITLE_VS     20u

struct ms_event { uint32_t word, frame, value; };
static uint8_t *s_ms_snap, *s_ms_n;     /* snapshot; changes per dword (255: a big one) */
static struct ms_event *s_ms_ev;
static int s_ms_nev, s_ms_npress, s_ms_done;
static uint32_t s_ms_press[MS_PRESSES], s_ms_presses_was;

static void menu_scan_report(void)
{
    char line[400];
    int lines = 0;

    s_api->log(&s_mod, "menu: scan of the VS menu over; %d small changes, %d presses", s_ms_nev,
               s_ms_npress);
    {
        int o = snprintf(line, sizeof line, "menu: presses at frames");

        for (int i = 0; i < s_ms_npress && o < (int)sizeof line - 12; i++)
            o += snprintf(line + o, sizeof line - (size_t)o, " %u", s_ms_press[i]);
        s_api->log(&s_mod, "%s", line);
    }
    for (int e = 0; e < s_ms_nev && lines < MS_LINES; e++) {
        uint32_t w = s_ms_ev[e].word;
        int o, first = 1;

        if (s_ms_n[w] == 0 || s_ms_n[w] > MS_CHANGES
            || (MS_LO + 4 * w >= MS_SKIP_LO && MS_LO + 4 * w < MS_SKIP_HI))
            continue;
        o = snprintf(line, sizeof line, "menu: %08X:", MS_LO + 4 * w);
        for (int k = e; k < s_ms_nev && o < (int)sizeof line - 24; k++)
            if (s_ms_ev[k].word == w) {
                o += snprintf(line + o, sizeof line - (size_t)o, "%s f%u=%u", first ? "" : ",",
                              s_ms_ev[k].frame, s_ms_ev[k].value);
                first = 0;
            }
        s_ms_n[w] = 0;          /* logged once */
        s_api->log(&s_mod, "%s", line);
        lines++;
    }
}

static void menu_scan_free(void)
{
    free(s_ms_snap), free(s_ms_n), free(s_ms_ev);
    s_ms_snap = s_ms_n = NULL;
    s_ms_ev = NULL;
}

static void menu_scan(void)
{
    const uint8_t *mem;
    uint32_t presses;

    if (s_ms_done)
        return;
    if (np_role() == NP_OFF || s_in_match || rd32(TITLE_STATE) != TITLE_VS) {
        if (s_ms_snap) {
            menu_scan_report();
            menu_scan_free();
            s_ms_done = 1;      /* once a session start */
        }
        return;
    }
    mem = at(MS_LO);
    presses = netplay_pad_presses();
    if (!s_ms_snap) {
        s_ms_snap = malloc(MS_WORDS * 4);
        s_ms_n = calloc(MS_WORDS, 1);
        s_ms_ev = malloc(sizeof *s_ms_ev * MS_EVENTS);
        if (!s_ms_snap || !s_ms_n || !s_ms_ev) {
            menu_scan_free();
            s_ms_done = 1;
            return;
        }
        memcpy(s_ms_snap, mem, MS_WORDS * 4);
        s_ms_nev = s_ms_npress = 0;
        s_ms_presses_was = presses;
        s_api->log(&s_mod, "menu: scanning the VS menu from frame %u", s_frame);
        return;
    }
    if (presses != s_ms_presses_was && s_ms_npress < MS_PRESSES)
        s_ms_press[s_ms_npress++] = s_frame;
    s_ms_presses_was = presses;
    if (s_frame % MS_PERIOD)
        return;
    for (uint32_t c = 0; c < MS_WORDS * 4; c += 4096) {
        uint32_t len = MS_WORDS * 4 - c < 4096 ? MS_WORDS * 4 - c : 4096;

        if (!memcmp(s_ms_snap + c, mem + c, len))
            continue;
        for (uint32_t b = c; b < c + len; b += 4) {
            uint32_t was, now, w = b / 4;

            memcpy(&was, s_ms_snap + b, 4);
            memcpy(&now, mem + b, 4);
            if (was == now)
                continue;
            if (was >= MS_SMALL || now >= MS_SMALL)
                s_ms_n[w] = 255;
            else if (s_ms_n[w] < 255 && ++s_ms_n[w] <= MS_CHANGES && s_ms_nev < MS_EVENTS)
                s_ms_ev[s_ms_nev++] = (struct ms_event){ w, s_frame, now };
        }
        memcpy(s_ms_snap + c, mem + c, len);
    }
}

/* The spawn diagnostic: at each change of the VS round or phase, and 15,
 * 60 and 180 frames after it, every character's position (char+0xEC) is
 * logged as a spawn: line, own (*) or another machine's, to see where the
 * second round's starts part between the machines. */
static uint32_t s_sp_phase = 0xFFFFFFFFu, s_sp_round = 0xFFFFFFFFu, s_sp_at;
static int s_sp_lines;

static void spawn_log(const char *when)
{
    char line[1024];
    int o, np = n_players();

    if (s_sp_lines >= 400)
        return;
    o = snprintf(line, sizeof line, "spawn: round %u phase %u %s |", at(VA_VS_ROUND)[0], rd32(VA_VS_PHASE),
                 when);
    for (int e = 0; e < np * NP_MEMBERS && e < 16 && o < (int)sizeof line - 48; e++) {
        float p[3];
        uint32_t va = ent_va(e);

        if (!va)
            continue;
        memcpy(p, at(va + 0xEC), 12);
        o += snprintf(line + o, sizeof line - (size_t)o, " %d%s %.0f,%.0f,%.0f", e, own_entity(e) ? "*" : "",
                      (double)p[0], (double)p[1], (double)p[2]);
    }
    s_api->log(&s_mod, "%s", line);
    s_sp_lines++;
}

static void spawn_watch(void)
{
    uint32_t ph, rd, d;

    if (!s_in_match || np_role() == NP_OFF)
        return;
    ph = rd32(VA_VS_PHASE);
    rd = at(VA_VS_ROUND)[0];
    if (ph != s_sp_phase || rd != s_sp_round) {
        s_sp_phase = ph;
        s_sp_round = rd;
        s_sp_at = s_frame;
        spawn_log("+0");
        return;
    }
    d = s_frame - s_sp_at;
    if (d == 15 || d == 60 || d == 180)
        spawn_log(d == 15 ? "+15" : d == 60 ? "+60" : "+180");
}

/* The hit diagnostic: once a frame (after the received state is written),
 * when a player character's hp (+0x6C, int16) drops, the bytes of that
 * character that changed since the last frame are logged as a hit: line,
 * own (the hit as the game makes it: hit-stun, blink, voice) or another
 * machine's (what arrived), to find what the sync leaves out. */
static uint8_t s_hit_snap[NP_PORTS][NP_ENTITY];
static int s_hit_have[NP_PORTS], s_hit_lines;

static void hit_watch(void)
{
    if (!s_in_match || np_role() == NP_OFF) {
        memset(s_hit_have, 0, sizeof s_hit_have);
        return;
    }
    for (int k = 0; k < n_players() && k < NP_PORTS; k++) {
        int e = k * NP_MEMBERS;
        const uint8_t *now = at(ent_va(e));
        int16_t hp_was, hp_now;

        memcpy(&hp_was, s_hit_snap[k] + 0x6C, 2);
        memcpy(&hp_now, now + 0x6C, 2);
        if (s_hit_have[k] && hp_now < hp_was && s_hit_lines < 40) {
            char line[1400];
            int o = snprintf(line, sizeof line, "hit: frame %u entity %d %s hp %d -> %d; changed (off:was>now):",
                             s_frame, e, own_entity(e) ? "own" : "another machine's", hp_was, hp_now);

            for (uint32_t i = 0; i < NP_ENTITY && o < (int)sizeof line - 16; i++)
                if (now[i] != s_hit_snap[k][i])
                    o += snprintf(line + o, sizeof line - (size_t)o, " %X:%02X>%02X", i, s_hit_snap[k][i],
                                  now[i]);
            s_api->log(&s_mod, "%s", line);
            s_hit_lines++;
        }
        memcpy(s_hit_snap[k], now, NP_ENTITY);
        s_hit_have[k] = 1;
    }
}

static void on_frame(void *user)
{
    char ev[96];
    uint32_t team, np;
    int match, my;

    (void)user;
    if (!s_ready || !s_api->mem)
        return;
    s_frame++;

    while (np_next_event(ev, sizeof ev)) {
        snprintf(s_note, sizeof s_note, "%s", ev);
        s_note_at = s_frame;
        if (s_ui.screen == NPUI_CLOSED)
            toast("Online VS: %s", ev);
    }

    team = rd32(VA_TEAM_MODE);
    np = rd32(VA_N_PLAYERS);
    if (team != s_last_team_mode || np != s_last_n) {
        s_api->log(&s_mod, "team mode %u, players %u", team, np);
        s_last_team_mode = team;
        s_last_n = np;
    }

    /* The menu: the hotkey, VS chosen, the keys, the host's start. */
    if (s_on && s_act_menu >= 0 && s_api->action_pressed(s_act_menu)) {
        if (s_ui.screen != NPUI_CLOSED && s_ui.screen != NPUI_HOST && s_ui.screen != NPUI_JOINING) {
            npui_open(&s_ui, NPUI_CLOSED);
            menu_closed();
        } else if (s_ui.screen == NPUI_CLOSED) {
            menu_open(np_role() != NP_OFF ? NPUI_SESSION : NPUI_MODE);
        }
    }
    if (s_on)
        watch_vs(team);
    menu_scan();
    spawn_watch();
    hit_watch();
    /* No pause online: START reads released in the round (VS phases up to
     * 7: the intro, the live round, its end); from the shop (8) on it
     * works. */
    netplay_pad_set_no_start(s_in_match && np_role() != NP_OFF && rd32(VA_VS_PHASE) < 8u);
    if (s_ui.screen != NPUI_CLOSED) {
        struct npui_view v;
        int key;

        view_of_session(&v);
        typing(s_ui.screen == NPUI_ADDR);
        key = s_ui.screen == NPUI_ADDR ? typing_frame() : NPUI_NONE;
#ifdef NETPLAY_TYPING
        /* Elsewhere the keys drive pad 1, where Esc is START like Enter:
         * read Esc itself as Back, and drop the START it also made. */
        if (s_ui.screen != NPUI_ADDR && vk_edge(VK_ESC_)) {
            key = NPUI_BACK;
            s_key_held[4] = -1;
        }
#endif
        if (key == NPUI_NONE)
            key = key_next();
        else
            (void)key_next();   /* the pad's edges move on all the same */
        run(npui_key(&s_ui, key, &v));
        typing(s_ui.screen == NPUI_ADDR);
        if (s_ui.screen == NPUI_JOINING && np_started() && npui_started(&s_ui)) {
            toast("Online VS: %s", "the host started");
            menu_closed();
        }
    }

    my = np_my_port();
    /* The mode's low byte: the symbol notes compare it as a value, its width
     * is not known; the log line above shows the whole word. */
    /* A match: a stage was set up (sub_000606F0) and its players update.
     * Team select runs the player update too, but no stage setup; a load
     * (half a second without player updates) ends what the setup began. */
    if (s_frame - s_updates_frame > 30)
        s_stage_seen = 0;
    match = my >= 0 && (team & 0xFFu) == TEAM_MODE_VS && s_stage_seen
            && s_frame - s_updates_frame <= 2;
    if (match != s_in_match) {
        s_in_match = match;
        s_trace_have = 0;
        s_view_tried = 0;
        s_api->log(&s_mod, "%s", match ? "VS match: syncing players" : "out of a match");
        s_team_logged = 0;
        s_match_frames = 0;
        memset(s_ent_hooked_n, 0, sizeof s_ent_hooked_n);
        memset(s_state_have, 0, sizeof s_state_have);
        item_sync_reset();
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
    rng_frame(my);

    if (s_in_match) {
        for (int k = 0; k < n_players(); k++) {
            uint8_t blob[NP_MAX_MSG];
            size_t n;

            if (record_port(k) != my)
                continue;
            n = np_state_pack(at(VA_PLAYERS + (uint32_t)k * NP_RECORD), s_team_fields,
                              s_n_team_fields, blob, sizeof blob);
            if (n)
                np_send_state(s_frame, blob, n);
            trace_own(k);
            break;
        }
        if (s_api->setting(&k_desc, SET_ROUND)) {
            if (my == 0)
                match_send();
            else
                match_follow();
        }
        apply_unhooked();
        status_frame(my);
        if (++s_match_frames == 180)
            team_log();
        item_watch();
        item_calls_log();
        if (s_frame % 300 == 0)
            s_api->log(&s_mod, "round: phase %u round %u frames %u clock %.1f (%s: %u sent, %u applied, %u forced)",
                       rd32(VA_VS_PHASE), at(VA_VS_ROUND)[0], rd32(VA_VS_FRAMES),
                       f_of(rd32(VA_VS_CLOCK)) - f_of(rd32(VA_VS_START)),
                       my == 0 ? "host" : "client", s_match_sent, s_match_applied, s_match_forced);
    } else {
        s_match_seen = 0;
        s_match_off = 0;
        s_item_logged = 0;
        memset(s_item_used, 0, sizeof s_item_used);
        if (!item_diag_on())
            s_n_item_keys = 0;      /* a new VS stage starts a new table */
    }
    item_sync_frame();
    hud_trace_frame();
    cam_debug();
    card();
}

static void on_enable(int on, void *user)
{
    (void)user;
    s_on = on;
    if (!on) {
        if (s_ui.screen != NPUI_CLOSED) {
            npui_open(&s_ui, NPUI_CLOSED);
            menu_closed();
        }
        session_end("the mod was turned off");
    }
}

static void shutdown_mod(void)
{
    np_stop();
    if (s_trace)
        fflush(s_trace);
}

static int init(const struct xbox_mod_api *api)
{
    struct np_config cfg;
    const char *session, *fields, *owners, *trace, *name, *hosts, *hud_trace;

    s_api = api;
    api->cfg_bind_env("mods.netplay.session", RENV_NETPLAY);
    api->cfg_bind_env("mods.netplay.name", RENV_NETPLAY_NAME);
    session = api->cfg_string("mods.netplay.session", "");
    name = api->cfg_string("mods.netplay.name", "");
    fields = api->cfg_string("mods.netplay.fields", DEFAULT_FIELDS);
    owners = api->cfg_string("mods.netplay.owners", "");
    trace = api->cfg_string("mods.netplay.trace", "");
    hosts = api->cfg_string("mods.netplay.hosts", "");
    hud_trace = api->cfg_string("mods.netplay.hud_trace", "");
    s_tcp_port = (uint16_t)api->cfg_int("mods.netplay.port", NP_DEFAULT_PORT);
    if (!s_tcp_port)
        s_tcp_port = NP_DEFAULT_PORT;
    s_on = api->setting(&k_desc, SET_ENABLE) != 0;
    snprintf(s_name, sizeof s_name, "%s", name);
    npui_init(&s_ui, hosts);
    set_active(0);      /* out of the golden's [ENHANCE] mods= until a session */

    if (!np_config_parse(session, &cfg)) {
        api->log(&s_mod, "netplay.session \"%s\": not host, host:<port> or join:<address>[:port]",
                 session);
        cfg.role = NP_OFF;
    }
    s_n_fields = np_fields_parse(fields, s_fields, NP_MAX_FIELDS);
    if (s_n_fields <= 0) {
        api->log(&s_mod, "netplay.fields \"%s\" is not a list like %s: using that", fields,
                 DEFAULT_FIELDS);
        s_n_fields = np_fields_parse(DEFAULT_FIELDS, s_fields, NP_MAX_FIELDS);
    }
    s_n_team_fields = np_fields_team(s_fields, s_n_fields, s_team_fields, NP_MAX_FIELDS);
    if (s_n_team_fields < s_n_fields * NP_MEMBERS)
        api->log(&s_mod, "netplay.fields: %d of %d team fields kept (a field past 0x%X, or over %d)",
                 s_n_team_fields, s_n_fields * NP_MEMBERS, NP_ENTITY, NP_MAX_FIELDS);
    {
        int n = np_owners_parse(owners, s_owners);
        if (n < 0)
            api->log(&s_mod, "netplay.owners \"%s\" is not a list like 0,1,2,3: ignored", owners);
        s_have_owners = n > 0;
    }
    if (!s_on)
        return 0;       /* off: inert until the next start */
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
    /* The match's own hooks first: the toolkit holds 64 hooks for every
     * mod together, and the view and HUD ones below are cosmetic. */
    if (!api->hook(VA_ITEM_SPAWN, NULL, item_spawn_post, 0, NULL))
        api->log(&s_mod, "no hook on the item spawn: the host's drops and new shots stay local");
    if (!api->hook(VA_FIRE, fire_pre, fire_post, XBOX_MOD_HOOK_MAY_SKIP, NULL))
        api->log(&s_mod, "the hook slot 0x001A0260 is missing (game.toml [mods] hook_functions): shots stay local");
    if (!api->hook(VA_ITEM_DROPS, item_drops_pre, NULL, XBOX_MOD_HOOK_MAY_SKIP, NULL))
        api->log(&s_mod, "no hook on the item drops (0x%08X): every machine drops its own items",
                 VA_ITEM_DROPS);
    if (!api->hook(VA_RAND, rand_pre, NULL, XBOX_MOD_HOOK_MAY_SKIP, NULL))
        api->log(&s_mod, "no hook on rand (0x%08X): the menus' random picks are each machine's own",
                 VA_RAND);
    {
        int missing = 0;
        if (!api->hook(VA_STAGE_RENDER, render_pre, render_post, 0, NULL))
            missing++;
        if (!api->hook(VA_CAM_LOOKUP, cam_lookup_pre, NULL, XBOX_MOD_HOOK_MAY_SKIP, NULL))
            missing++;
        for (size_t i = 0; i < sizeof k_view_readers / sizeof k_view_readers[0]; i++)
            if (!api->hook(k_view_readers[i], reader_pre, reader_post, 0, (void *)(uintptr_t)k_view_readers[i]))
                missing++;
        if (missing)
            api->log(&s_mod, "%d view hooks missing: the own view may show player 1's camera and HUD",
                     missing);
    }
    if (hud_trace[0]) {
        s_hud_trace = fopen(hud_trace, "w");
        if (!s_hud_trace)
            api->log(&s_mod, "cannot write the HUD trace %s", hud_trace);
    }
    if (!api->hook(VA_SPRITE_ADD, sprite_pre, sprite_post, XBOX_MOD_HOOK_MAY_SKIP, NULL))
        api->log(&s_mod, "no hook on the sprite add: the VS bar stays in the middle, no HUD trace");
    if (!api->hook(VA_CAM_MODE, cam_mode_pre, cam_mode_post, XBOX_MOD_HOOK_MAY_SKIP, NULL))
        api->log(&s_mod, "the hook slot 0x0002E240 is missing: the shop shows player 1's camera");
    /* The free's diagnostic (free: and item calls: lines) is the first to
     * go when the hooks run short: it changes nothing. */
    if (!api->hook(VA_ITEM_FREE, item_free_pre, NULL, 0, NULL))
        api->log(&s_mod, "no hook on the item free: no free: lines");
    api->on_enable(on_enable, NULL);
    netplay_pad_set_host_only(vs_mode_screen);
    s_act_menu = api->control_action(&k_desc, CTL_MENU);
    if (trace[0]) {
        s_trace = fopen(trace, "w");
        if (s_trace)
            fprintf(s_trace, "# frame\tplayer\toffset\twas\tnow\tas float\n");
        else
            api->log(&s_mod, "cannot write the trace %s", trace);
    }
    s_ready = 1;

    /* RECOMP_NETPLAY: a session from the start, without the menu or the
     * host's start (the lobby stays open). */
    if (cfg.role != NP_OFF) {
        snprintf(cfg.name, sizeof cfg.name, "%s", name);
        if (!np_start(&cfg)) {
            char ev[96];
            while (np_next_event(ev, sizeof ev))
                api->log(&s_mod, "%s", ev);
            api->log(&s_mod, "the session did not start");
            return 0;
        }
        set_active(1);
        s_env_session = 1;
        api->log(&s_mod, "%s from the settings, %d fields (%u bytes) a frame",
                 cfg.role == NP_HOST ? "hosting" : "joining", s_n_fields,
                 (unsigned)np_fields_bytes(s_fields, s_n_fields));
    }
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

void netplay_view_remap_begin(void)
{
}

void netplay_view_remap_end(void)
{
}

#endif
