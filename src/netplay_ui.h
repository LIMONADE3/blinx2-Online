/*
 * netplay_ui.h - the Online VS menu: what the card shows and what each
 * key does, apart from the session, the guest and the overlay so
 * scripts/test_netplay.py can drive it alone. netplay_mod.c feeds it keys
 * and the session's state, shows its text on the status card and carries
 * out the command a key returns.
 *
 *   MODE     "VS" chosen in the title: Local game / Online game.
 *   ONLINE   Host a game / Join a game.
 *   HOST     the host's lobby: who is in; OK starts with 2 or more.
 *   JOIN     the saved hosts (mods."netplay.hosts"), the last address,
 *            and "Enter an address".
 *   ADDR     the address field: typed on the keyboard (or pasted), or
 *            built on the pad a character at a time.
 *   JOINING  connecting, then waiting for the host to start.
 *   SESSION  the hotkey in a session: Resume / Leave the online game.
 */
#ifndef CAT_NETPLAY_UI_H
#define CAT_NETPLAY_UI_H

#include <stddef.h>
#include <stdint.h>

enum npui_screen {
    NPUI_CLOSED = 0,
    NPUI_MODE,
    NPUI_ONLINE,
    NPUI_HOST,
    NPUI_JOIN,
    NPUI_ADDR,
    NPUI_JOINING,
    NPUI_SESSION
};

enum npui_key { NPUI_NONE = 0, NPUI_UP, NPUI_DOWN, NPUI_LEFT, NPUI_RIGHT, NPUI_OK, NPUI_BACK };

/* What the mod does after a key. */
enum npui_cmd {
    NPUI_C_NONE = 0,
    NPUI_C_LOCAL,       /* the card closed: a local game, no session */
    NPUI_C_HOST,        /* start hosting */
    NPUI_C_JOIN,        /* start joining npui.target */
    NPUI_C_CANCEL,      /* end the session that HOST or JOINING started */
    NPUI_C_GO,          /* the host starts the game */
    NPUI_C_RESUME,      /* the session menu closed, the session goes on */
    NPUI_C_LEAVE        /* end the session from the session menu */
};

#define NPUI_HOSTS     8
#define NPUI_ADDR_LEN  128
#define NPUI_NAME      16
#define NPUI_PICK      "0123456789.:abcdefghijklmnopqrstuvwxyz-"

/* The session as the card shows it (netplay_mod.c fills it each frame). */
struct npui_view {
    int connected;              /* JOINING: welcomed by the host */
    int my_port;                /* -1 before */
    uint32_t ports;             /* players in the lobby */
    char names[4][NPUI_NAME];
    uint16_t tcp_port;          /* HOST: the port it listens on */
    const char *note;           /* the last session event, or NULL */
};

struct npui {
    int screen;                 /* enum npui_screen */
    int cur;                    /* the highlighted row */
    /* JOIN's rows: the saved hosts, then the last address, then "Enter". */
    char host_label[NPUI_HOSTS][32];
    char host_addr[NPUI_HOSTS][NPUI_ADDR_LEN];
    int n_hosts;
    char last[NPUI_ADDR_LEN];
    /* ADDR: the text typed so far, and the pad's next character (an index
     * into NPUI_PICK). */
    char text[NPUI_ADDR_LEN];
    int pick;
    /* The address a JOIN command connects to. */
    char target[NPUI_ADDR_LEN];
};

/* Empty and closed; hosts from "Name=address, address, ..." (an address
 * may carry :port). Returns the hosts read. */
int npui_init(struct npui *u, const char *hosts);

/* Opens a screen at its first row (MODE when VS is chosen, SESSION from
 * the hotkey in a session). */
void npui_open(struct npui *u, int screen);

/* One key; returns the command to carry out. */
int npui_key(struct npui *u, int key, const struct npui_view *v);

/* The host started: HOST and JOINING close (1 returned); any other
 * screen stays. */
int npui_started(struct npui *u);

/* The card's text: a title line and up to five more, each under 120
 * bytes, with {ctl:ok} and {ctl:back} tokens for the keys. */
void npui_text(const struct npui *u, const struct npui_view *v, char *out, size_t cap);

/* ADDR: typed text (UTF-8 from the keyboard). Keeps the characters an
 * address can hold (letters, digits, . : - [ ]), up to the field's size;
 * returns how many it kept. */
int npui_type(struct npui *u, const char *utf8);

/* ADDR: Backspace, one character. */
void npui_erase(struct npui *u);

/* ADDR: the clipboard's text: its first line, trimmed, in place of what
 * was typed. Returns the characters kept (0: nothing address-like). */
int npui_paste(struct npui *u, const char *text);

#endif
