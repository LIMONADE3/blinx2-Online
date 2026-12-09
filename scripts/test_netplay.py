#!/usr/bin/env python3
"""Tests for the Online VS mode's wire format, session and pad routing
(src/netplay_proto.c, src/netplay_net.c, src/netplay_pad.c; docs/netplay.md).

The wire format runs alone: field lists, the state blob's pack and apply
(and its refusals: a field outside the record writes nothing), the
stream's reassembly across any split, the owners list, the record index
and the player-to-port mapping. Then real sessions on loopback, each
machine its own process: a host and three clients get ports 1..3, every
port's pad and state reaches every other machine through the host's
relay, the routing gives each title the same players on the same ports,
a fifth machine is refused as the lobby is full, and a client that leaves
is seen leaving. Then the glue: the mod is registered last, the pad
routing sits last in cat_pad_get_state, and the keys are documented.

  python3 scripts/test_netplay.py
  uv run pytest scripts/test_netplay.py

The C tests skip when no C compiler is on PATH. The sessions use POSIX
sockets, so they skip on Windows.
"""

import os
import re
import shutil
import socket
import subprocess
import sys
import tempfile
import time

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.join(HERE, "..")
SRC = os.path.join(ROOT, "src")

CC = shutil.which("cc") or shutil.which("gcc") or shutil.which("clang")
need_cc = pytest.mark.skipif(CC is None, reason="no C compiler on PATH")

PROTO_DRIVER = r"""
#include <stdio.h>
#include <string.h>
#include "netplay_proto.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %d: %s\n", __LINE__, #c); fails++; } } while (0)

int main(void)
{
    struct np_field f[NP_MAX_FIELDS];
    uint8_t rec[NP_RECORD], dst[NP_RECORD], blob[NP_MAX_MSG];
    int owners[NP_PORTS], n;
    size_t b;

    /* field lists */
    CHECK(np_fields_parse("0x34+4,0xEC+24, 0x130-0x144", f, NP_MAX_FIELDS) == 3);
    CHECK(f[0].off == 0x34 && f[0].len == 4);
    CHECK(f[1].off == 0xEC && f[1].len == 24);
    CHECK(f[2].off == 0x130 && f[2].len == 0x14);
    CHECK(np_fields_bytes(f, 3) == 4 + 24 + 0x14);
    CHECK(np_fields_parse("", f, NP_MAX_FIELDS) == 0);
    CHECK(np_fields_parse("0xC20+16", f, NP_MAX_FIELDS) == 1);    /* ends at the record's end */
    CHECK(np_fields_parse("0xC20+17", f, NP_MAX_FIELDS) == -1);   /* past it */
    CHECK(np_fields_parse("0xC30+1", f, NP_MAX_FIELDS) == -1);
    CHECK(np_fields_parse("0x300+13", f, NP_MAX_FIELDS) == 1);    /* the old 0x30C bound is gone */
    CHECK(np_fields_parse("4+0", f, NP_MAX_FIELDS) == -1);
    CHECK(np_fields_parse("8-8", f, NP_MAX_FIELDS) == -1);
    CHECK(np_fields_parse("8-4", f, NP_MAX_FIELDS) == -1);
    CHECK(np_fields_parse("4+4,", f, NP_MAX_FIELDS) == -1);
    CHECK(np_fields_parse("4+4;8+4", f, NP_MAX_FIELDS) == -1);
    CHECK(np_fields_parse("x+4", f, NP_MAX_FIELDS) == -1);
    CHECK(np_fields_parse("0+4,4+4,8+4", f, 2) == -1);

    /* pack and apply */
    for (int i = 0; i < (int)NP_RECORD; i++)
        rec[i] = (uint8_t)(i * 7 + 3);
    n = np_fields_parse("0x34+4,0xEC+24,0x154+4", f, NP_MAX_FIELDS);
    b = np_state_pack(rec, f, n, blob, sizeof blob);
    CHECK(b == 1 + 3 * 4 + 32);
    memset(dst, 0xEE, sizeof dst);
    CHECK(np_state_apply(blob, b, dst, sizeof dst) == 3);
    CHECK(memcmp(dst + 0x34, rec + 0x34, 4) == 0);
    CHECK(memcmp(dst + 0xEC, rec + 0xEC, 24) == 0);
    CHECK(memcmp(dst + 0x154, rec + 0x154, 4) == 0);
    CHECK(dst[0x33] == 0xEE && dst[0x38] == 0xEE && dst[0x104] == 0xEE && dst[0x158] == 0xEE);
    CHECK(np_state_pack(rec, f, n, blob, 20) == 0);                 /* does not fit */

    /* a blob that is short, long, or reaches outside: nothing written */
    memset(dst, 0xEE, sizeof dst);
    CHECK(np_state_apply(blob, b - 1, dst, sizeof dst) == -1);
    CHECK(np_state_apply(blob, 0, dst, sizeof dst) == -1);
    {
        uint8_t big[NP_MAX_MSG];
        memcpy(big, blob, b);
        big[b] = 0;
        CHECK(np_state_apply(big, b + 1, dst, sizeof dst) == -1);
        /* the last field moved past the record: the first must not land */
        np_put16(big + 1 + 4 + 4 + 4 + 24, 0xC2E);
        CHECK(np_state_apply(big, b, dst, sizeof dst) == -1);
    }
    for (int i = 0; i < (int)NP_RECORD; i++)
        CHECK(dst[i] == 0xEE);

    /* the stream: messages split anywhere come out whole */
    {
        uint8_t stream[4096], m[NP_MAX_MSG + 3];
        size_t len = 0, k;
        struct np_reader r;
        int got = 0;

        len += np_msg(NP_PAD, "\x01" "abcdefghijklmnopqr", 19, stream + len, sizeof stream - len);
        len += np_msg(NP_STATE, blob, b, stream + len, sizeof stream - len);
        len += np_msg(NP_BYE, NULL, 0, stream + len, sizeof stream - len);
        CHECK(np_msg(NP_STATE, blob, NP_MAX_MSG, m, sizeof m) == 0);
        for (size_t step = 1; step <= len; step++) {
            memset(&r, 0, sizeof r);
            got = 0;
            for (size_t at = 0; at < len;) {
                size_t chunk = len - at < step ? len - at : step, used = 0;
                while (used < chunk) {
                    uint8_t type;
                    const uint8_t *p;
                    size_t pl;
                    k = np_reader_feed(&r, stream + at + used, chunk - used);
                    used += k;
                    while (np_reader_next(&r, &type, &p, &pl)) {
                        if (got == 0) CHECK(type == NP_PAD && pl == 19 && p[0] == 1 && p[18] == 'r');
                        if (got == 1) CHECK(type == NP_STATE && pl == b && !memcmp(p, blob, b));
                        if (got == 2) CHECK(type == NP_BYE && pl == 0);
                        got++;
                    }
                }
                at += chunk;
            }
            CHECK(got == 3);
        }
        /* a length past the limit marks the link bad */
        memset(&r, 0, sizeof r);
        np_put16(m, NP_MAX_MSG + 1);
        np_reader_feed(&r, m, 2);
        CHECK(r.bad);
        memset(&r, 0, sizeof r);
        np_put16(m, 0);
        np_reader_feed(&r, m, 2);
        CHECK(r.bad);
    }

    /* owners */
    CHECK(np_owners_parse("0,1,2,3", owners) == 4 && owners[3] == 3);
    CHECK(np_owners_parse("2, 0", owners) == 2 && owners[0] == 2 && owners[1] == 0 && owners[2] == -1);
    CHECK(np_owners_parse("", owners) == 0 && owners[0] == -1);
    CHECK(np_owners_parse("4", owners) == -1 && owners[0] == -1);
    CHECK(np_owners_parse("0,1,2,3,0", owners) == -1);
    CHECK(np_owners_parse("1,,2", owners) == -1);

    /* record k's port: pad_menu_index when it is a set of ports, else k */
    {
        const uint32_t two[4] = { 0, 1, 0, 0 };          /* 2 players: only 0, 1 count */
        const uint32_t swapped[4] = { 1, 0, 0, 0 };
        const uint32_t dup[4] = { 0, 0, 0, 0 };
        const uint32_t bad[4] = { 0, 9, 0, 0 };
        const uint32_t four[4] = { 2, 0, 3, 1 };
        CHECK(np_record_port(0, 2, two) == 0 && np_record_port(1, 2, two) == 1);
        CHECK(np_record_port(0, 2, swapped) == 1 && np_record_port(1, 2, swapped) == 0);
        CHECK(np_record_port(0, 2, dup) == 0 && np_record_port(1, 2, dup) == 1);   /* the log's case */
        CHECK(np_record_port(1, 2, bad) == 1);
        CHECK(np_record_port(3, 4, four) == 1 && np_record_port(0, 4, four) == 2);
        CHECK(np_record_port(3, 2, two) == 3);            /* past n: k */
        CHECK(np_record_port(4, 2, two) == -1 && np_record_port(-1, 2, two) == -1);
        CHECK(np_record_port(1, 0, four) == 0);           /* n unknown: all four count */
    }

    /* the record a call is about */
    {
        const uint32_t base = 0xCD2440;
        uint32_t c1[3] = { 0x1234, base + 2 * NP_RECORD, 0 };
        uint32_t c4[1] = { 0xCD3070 };               /* player 2, as the stage setup's camera has it */
        CHECK(np_record_index(base, c4, 1) == 1);
        uint32_t c2[3] = { base + 1, base + 4 * NP_RECORD, base - NP_RECORD };
        uint32_t c3[2] = { base + 3 * NP_RECORD, base };
        CHECK(np_record_index(base, c1, 3) == 2);
        CHECK(np_record_index(base, c2, 3) == -1);
        CHECK(np_record_index(base, c3, 2) == 3);
    }

    /* the entity a call is about: teammates are NP_ENTITY apart */
    {
        const uint32_t base = 0xCD2440;
        uint32_t e5[1] = { base + 5 * NP_ENTITY };       /* player 2's first teammate */
        uint32_t e0[2] = { 0x10, base };
        uint32_t off[1] = { base + 5 * NP_ENTITY + 4 };
        uint32_t past[1] = { base + NP_PORTS * NP_RECORD };
        CHECK(NP_RECORD == NP_MEMBERS * NP_ENTITY);
        CHECK(np_entity_index(base, e5, 1) == 5);
        CHECK(np_entity_index(base, e0, 2) == 0);
        CHECK(np_entity_index(base, off, 1) == -1);
        CHECK(np_entity_index(base, past, 1) == -1);
    }

    /* a team's fields, and one member's part of a team blob */
    {
        struct np_field mem[2] = { { 0x6C, 2 }, { 0x300, 0x10 } };     /* the second runs past */
        struct np_field team[NP_MAX_FIELDS];
        uint8_t rec[NP_RECORD], dst[NP_RECORD], tb[NP_MAX_MSG];
        size_t tn;
        int n = np_fields_team(mem, 2, team, NP_MAX_FIELDS);

        CHECK(n == NP_MEMBERS);
        CHECK(team[1].off == 0x6C + NP_ENTITY && team[3].off == 0x6C + 3 * NP_ENTITY);
        CHECK(np_fields_team(mem, 1, team, 2) == 2);
        n = np_fields_team(mem, 1, team, NP_MAX_FIELDS);
        for (int i = 0; i < (int)NP_RECORD; i++)
            rec[i] = (uint8_t)(i * 7 + 1);
        tn = np_state_pack(rec, team, n, tb, sizeof tb);
        CHECK(tn > 0);
        memset(dst, 0, sizeof dst);
        CHECK(np_state_apply_range(tb, tn, dst, NP_RECORD, 2 * NP_ENTITY, 3 * NP_ENTITY) == 1);
        CHECK(!memcmp(dst + 2 * NP_ENTITY + 0x6C, rec + 2 * NP_ENTITY + 0x6C, 2));
        CHECK(dst[0x6C] == 0 && dst[NP_ENTITY + 0x6C] == 0 && dst[3 * NP_ENTITY + 0x6C] == 0);
        CHECK(np_state_apply(tb, tn, dst, NP_RECORD) == NP_MEMBERS);
        CHECK(!memcmp(dst + 3 * NP_ENTITY + 0x6C, rec + 3 * NP_ENTITY + 0x6C, 2));
        CHECK(np_state_apply_range(tb, tn - 1, dst, NP_RECORD, 0, NP_RECORD) == -1);
    }

    /* an item event */
    {
        struct np_item a, b2;
        uint8_t ib[NP_ITEM_BYTES];

        memset(&a, 0, sizeof a);
        memset(&b2, 0, sizeof b2);
        a.op = NP_ITEM_SPAWN; a.host_slot = 200; a.serial = 0xBEEF; a.type = 0x2A; a.variant = 7;
        a.has_vel = 1; a.pos[0] = 0x43000000u; a.pos[2] = 0xC2C80000u; a.vel[1] = 0x3F800000u;
        for (int i = 0; i < (int)NP_ITEM_SLOT; i++)
            a.slot[i] = (uint8_t)(255 - i);
        CHECK(np_item_pack(&a, ib, NP_ITEM_BYTES - 1) == 0);
        CHECK(np_item_pack(&a, ib, sizeof ib) == NP_ITEM_BYTES);
        CHECK(np_item_parse(ib, NP_ITEM_BYTES - 1, &b2) == 0);
        CHECK(np_item_parse(ib, sizeof ib, &b2) == 1);
        CHECK(memcmp(&a, &b2, sizeof a) == 0);
        ib[0] = 9;                  /* an op this build does not know */
        CHECK(np_item_parse(ib, sizeof ib, &b2) == 0);
        /* a claim and the host's ruling carry the entity */
        memset(&a, 0, sizeof a);
        a.op = NP_ITEM_TAKE; a.host_slot = 17; a.serial = 0x1234; a.entity = 5;
        CHECK(np_item_pack(&a, ib, sizeof ib) == NP_ITEM_BYTES);
        CHECK(np_item_parse(ib, sizeof ib, &b2) == 1);
        CHECK(memcmp(&a, &b2, sizeof a) == 0);
        a.op = NP_ITEM_TAKEN;
        CHECK(np_item_pack(&a, ib, sizeof ib) == NP_ITEM_BYTES);
        CHECK(np_item_parse(ib, sizeof ib, &b2) == 1 && b2.op == NP_ITEM_TAKEN && b2.entity == 5);
        a.op = NP_ITEM_FIRE;        /* the last op this build knows */
        CHECK(np_item_pack(&a, ib, sizeof ib) == NP_ITEM_BYTES);
        CHECK(np_item_parse(ib, sizeof ib, &b2) == 1 && b2.op == NP_ITEM_FIRE);
        ib[0] = NP_ITEM_FIRE + 1;
        CHECK(np_item_parse(ib, sizeof ib, &b2) == 0);
    }

    {
        struct np_match a, b2;
        uint8_t mb[NP_MATCH_BYTES];

        memset(&a, 0, sizeof a);
        memset(&b2, 0, sizeof b2);
        a.phase = 9; a.round = 3; a.flag = 1; a.last = 1; a.frames = 1234; a.count = 55; a.held = 6;
        a.mode = 2; a.mark = 4; a.fade = 0x3F800000u; a.winner = 2; a.started = 1;
        a.elapsed = 0x42C80000u;
        for (int i = 0; i < NP_MATCH_SCORES; i++)
            a.score[i] = (uint16_t)(i * 257);
        CHECK(np_match_pack(&a, mb, NP_MATCH_BYTES - 1) == 0);
        CHECK(np_match_pack(&a, mb, sizeof mb) == NP_MATCH_BYTES);
        CHECK(np_match_parse(mb, NP_MATCH_BYTES - 1, &b2) == 0);
        CHECK(np_match_parse(mb, sizeof mb, &b2) == 1);
        CHECK(memcmp(&a, &b2, sizeof a) == 0);
        mb[44] ^= 1;            /* a count this build does not know */
        CHECK(np_match_parse(mb, sizeof mb, &b2) == 0);
    }

    printf(fails ? "FAILED %d\n" : "ALL OK\n", fails);
    return fails != 0;
}
"""

# One machine of a session: host or join on a port, one name. Each machine
# sends a pad of its port's bytes and a state whose record bytes are its
# port, then checks what came from the others and what the title would see
# on each port, prints a line per finding and leaves.
SESSION_DRIVER = r"""
#define _DEFAULT_SOURCE 1
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "netplay_net.h"
#include "netplay_pad.h"

static void nap(int ms) { struct timespec t = { ms / 1000, (ms % 1000) * 1000000L }; nanosleep(&t, NULL); }

int main(int argc, char **argv)
{
    struct np_config cfg;
    char spec[64], ev[96];
    int want = atoi(argv[3]), hold = atoi(argv[4]), my = -1;
    uint8_t rec[NP_RECORD], blob[NP_MAX_MSG];
    struct np_field f[2];
    int nf = np_fields_parse("0xEC+24,0x154+4", f, 2);

    if (argc < 5)
        return 2;
    snprintf(spec, sizeof spec, "%s", argv[1]);
    if (!np_config_parse(spec, &cfg)) { printf("BADCFG\n"); return 1; }
    snprintf(cfg.name, sizeof cfg.name, "%s", argv[2]);
    if (!np_start(&cfg)) { printf("NOSTART\n"); return 1; }

    /* wait for the lobby to hold `want` players */
    for (int t = 0; t < 1000; t++) {
        my = np_my_port();
        if (my >= 0 && __builtin_popcount(np_ports()) >= want)
            break;
        int refused = 0;
        while (np_next_event(ev, sizeof ev)) {
            printf("EVENT %s\n", ev);
            refused |= strstr(ev, "refused") != NULL;
        }
        if (refused)
            break;
        nap(10);
    }
    while (np_next_event(ev, sizeof ev))
        printf("EVENT %s\n", ev);
    if (argc > 5 && !strcmp(argv[5], "go"))
        np_go(0xC0FFEEu);
    printf("PORT %d MASK %x\n", my, np_ports());
    fflush(stdout);
    if (my < 0) { np_stop(); return 0; }

    memset(rec, my + 1, sizeof rec);
    for (int t = 0; t < 150; t++) {      /* 1.5 s of frames */
        uint8_t pad[NP_PAD_BYTES];
        size_t n;

        memset(pad, 0x10 + my, sizeof pad);
        /* the title reads port 0 first, as it does every frame */
        for (uint32_t port = 0; port < 4; port++) {
            uint8_t raw[18];
            memcpy(raw, pad, 18);
            netplay_pad(port, raw, port == 0);
        }
        n = np_state_pack(rec, f, nf, blob, sizeof blob);
        np_send_state((uint32_t)t, blob, n);
        if (my == 0) {
            struct np_match m;
            uint8_t mb[NP_MATCH_BYTES];

            memset(&m, 0, sizeof m);
            m.phase = 77; m.round = 2; m.frames = (uint32_t)t; m.score[3] = 9;
            if (np_match_pack(&m, mb, sizeof mb))
                np_send_match(mb, sizeof mb);
        }
        nap(10);
    }
    {
        uint8_t mb[NP_MAX_MSG];
        struct np_match m;
        uint32_t mseq = 0;
        size_t mn = np_get_match(mb, sizeof mb, &mseq);

        int ok;

        memset(&m, 0, sizeof m);
        ok = mn ? np_match_parse(mb, mn, &m) : 0;
        printf("MATCH n=%d parsed=%d phase=%u round=%u score3=%u seq_ok=%d\n", (int)mn, ok,
               m.phase, m.round, m.score[3], mseq > 50);
    }
    for (int p = 0; p < 4; p++) {
        uint8_t raw[18], st[NP_MAX_MSG], got[NP_RECORD];
        uint32_t seq = 0;
        size_t n;
        int con;
        char nm[NP_NAME];

        /* port 0 carries this machine's pad, as the title's read does;
         * any other port's input must be replaced */
        memset(raw, p == 0 ? 0x10 + my : 0x77, sizeof raw);
        con = netplay_pad((uint32_t)p, raw, p == 0);
        np_name(p, nm);
        n = np_get_state(p, st, sizeof st, &seq);
        memset(got, 0, sizeof got);
        if (n)
            np_state_apply(st, n, got, sizeof got);
        printf("SEE %d con=%d pad=%02x state=%02x/%02x seq_ok=%d name=%s\n", p, con, raw[0],
               got[0xEC], got[0x157], n && p != my ? seq > 100 : 0, nm);
    }
    printf("MASKVIEW %x\n", netplay_pad_mask(0x1));
    printf("STARTED %d SEED %08X\n", np_started(), np_seed());
    fflush(stdout);
    nap(hold);
    while (np_next_event(ev, sizeof ev))
        printf("EVENT %s\n", ev);
    np_stop();
    printf("DONE\n");
    return 0;
}
"""


def _compile(driver, sources, out):
    d = os.path.dirname(out)
    c = os.path.join(d, os.path.basename(out) + ".c")
    with open(c, "w") as f:
        f.write(driver)
    cmd = [CC, "-std=c11", "-Wall", "-Wextra", "-Werror", "-I", SRC, c]
    cmd += [os.path.join(SRC, s) for s in sources]
    cmd += ["-o", out, "-lpthread"]
    if "netplay_net.c" in sources:
        cmd += ["-L", _enet_lib(d)]
        cmd[cmd.index("-I") : cmd.index("-I")] = ["-I", os.path.join(SRC, "enet", "include")]
        cmd += ["-lenet"] + (["-lws2_32", "-lwinmm"] if os.name == "nt" else [])
    r = subprocess.run(cmd, capture_output=True, text=True)
    assert r.returncode == 0, r.stderr


ENET_SOURCES = ["callbacks", "compress", "host", "list", "packet", "peer", "protocol", "unix", "win32"]
ENET_DEFINES = [] if os.name == "nt" else [
    "-DHAS_FCNTL=1", "-DHAS_POLL=1", "-DHAS_GETADDRINFO=1", "-DHAS_GETNAMEINFO=1",
    "-DHAS_INET_PTON=1", "-DHAS_INET_NTOP=1", "-DHAS_MSGHDR_FLAGS=1", "-DHAS_SOCKLEN_T=1"]


def _enet_lib(d):
    """ENet (src/enet) as libenet.a in d, built as CMakeLists.txt builds it:
    its own flags, not the -Werror the netplay files are held to."""
    lib = os.path.join(d, "libenet.a")
    if os.path.exists(lib):
        return d
    objs = []
    for n in ENET_SOURCES:
        o = os.path.join(d, f"enet_{n}.o")
        r = subprocess.run([CC, "-c", "-O1", "-w", *ENET_DEFINES,
                            "-I", os.path.join(SRC, "enet", "include"),
                            os.path.join(SRC, "enet", f"{n}.c"), "-o", o],
                           capture_output=True, text=True)
        assert r.returncode == 0, r.stderr
        objs.append(o)
    ar = shutil.which("llvm-ar") or shutil.which("ar") or "ar"
    r = subprocess.run([ar, "rcs", lib, *objs], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    return d


@need_cc
def test_wire_format():
    with tempfile.TemporaryDirectory() as d:
        exe = os.path.join(d, "proto")
        _compile(PROTO_DRIVER, ["netplay_proto.c"], exe)
        r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
        assert r.returncode == 0 and "ALL OK" in r.stdout, r.stdout + r.stderr


def _free_port():
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)       # the session is UDP
    s.bind(("127.0.0.1", 0))
    p = s.getsockname()[1]
    s.close()
    return p


@need_cc
def test_session_four_players_relay_and_refusal():
    with tempfile.TemporaryDirectory() as d:
        exe = os.path.join(d, "session")
        _compile(SESSION_DRIVER, ["netplay_proto.c", "netplay_net.c", "netplay_pad.c"], exe)
        port = _free_port()
        run = lambda spec, name, want, hold: subprocess.Popen(  # noqa: E731
            [exe, spec, name, str(want), str(hold)], stdout=subprocess.PIPE, text=True)
        host = run(f"host:{port}", "Hosty", 4, 4000)
        time.sleep(0.3)
        clients = [run(f"join:127.0.0.1:{port}", f"C{i}", 4, 300 + 600 * i) for i in range(3)]
        time.sleep(0.8)
        extra = run(f"join:localhost:{port}", "Late", 4, 0)
        outs = [p.communicate(timeout=30)[0] for p in [host] + clients + [extra]]

    host_out, c_outs, extra_out = outs[0], outs[1:4], outs[4]
    assert "PORT 0 MASK f" in host_out, host_out
    ports = sorted(int(re.search(r"PORT (\d+)", o).group(1)) for o in c_outs)
    assert ports == [1, 2, 3], c_outs

    for o in outs[:4]:
        my = int(re.search(r"PORT (\d+)", o).group(1))
        for p in range(4):
            m = re.search(rf"SEE {p} con=(\d) pad=(\w\w) state=(\w\w)/(\w\w) seq_ok=(\d) name=(\S*)", o)
            assert m, o
            con, pad, s0, s1, seq_ok, name = m.groups()
            assert con == "1", o
            # every port reads its owner's pad: this machine's own on its port
            assert int(pad, 16) == 0x10 + p, (my, p, o)
            if p != my:
                # the state the owner sent, relayed by the host for clients
                assert int(s0, 16) == p + 1 and int(s1, 16) == p + 1, (my, p, o)
                assert seq_ok == "1", (my, p, o)
            assert name == ("Hosty" if p == 0 else name), o
        assert "MASKVIEW f" in o, o

    # the host's match state reaches every client, and the host reads none back
    assert "MATCH n=0 parsed=0" in host_out, host_out
    for o in c_outs:
        assert "MATCH n=80 parsed=1 phase=77 round=2 score3=9 seq_ok=1" in o, o

    # the late fifth machine: refused, the lobby is full
    assert "refused: the lobby is full" in extra_out, extra_out
    assert "PORT -1" in extra_out, extra_out
    assert "refused a player: the lobby is full" in host_out, host_out
    # the clients leave one by one while the host still runs
    assert host_out.count("left") >= 1, host_out
    assert "joined as player 2" in host_out, host_out


@need_cc
def test_off_passes_through():
    """Outside a session the routing changes nothing."""
    driver = r"""
#include <stdio.h>
#include <string.h>
#include "netplay_pad.h"
int main(void)
{
    uint8_t raw[18];
    memset(raw, 0x42, sizeof raw);
    int c = netplay_pad(1, raw, 1);
    printf("%d %02x %x %d\n", c, raw[5], netplay_pad_mask(0x5), netplay_pad_active());
    return 0;
}
"""
    with tempfile.TemporaryDirectory() as d:
        exe = os.path.join(d, "off")
        _compile(driver, ["netplay_proto.c", "netplay_net.c", "netplay_pad.c"], exe)
        r = subprocess.run([exe], capture_output=True, text=True, timeout=30)
    assert r.stdout.strip() == "1 42 5 0", r.stdout


@need_cc
def test_config_parse():
    driver = r"""
#include <stdio.h>
#include "netplay_net.h"
int main(int argc, char **argv)
{
    for (int i = 1; i < argc; i++) {
        struct np_config c;
        int ok = np_config_parse(argv[i], &c);
        printf("%d %d %s %u\n", ok, c.role, c.addr[0] ? c.addr : "-", c.port);
    }
    return 0;
}
"""
    cases = {
        "": "1 0 - 47250",
        "off": "1 0 - 47250",
        "host": "1 1 - 47250",
        "host:27100": "1 1 - 27100",
        "host:0": "0 0 - 47250",
        "host:99999": "0 0 - 47250",
        "hostile": "0 0 - 47250",
        "join:192.168.1.5": "1 2 192.168.1.5 47250",
        "join:my.box:27016": "1 2 my.box 27016",
        "join:[::1]:27017": "1 2 ::1 27017",
        "join:[fe80::1]": "1 2 fe80::1 47250",
        "join:": "0 0 - 47250",
        "join:a:b": "0 0 - 47250",
        "join:[::1": "0 0 - 47250",
    }
    with tempfile.TemporaryDirectory() as d:
        exe = os.path.join(d, "cfg")
        _compile(driver, ["netplay_proto.c", "netplay_net.c"], exe)
        r = subprocess.run([exe] + list(cases), capture_output=True, text=True, timeout=30)
    got = r.stdout.splitlines()
    for (k, want), line in zip(cases.items(), got):
        assert line == want, (k, line, want)


@need_cc
def test_session_start_closes_the_lobby():
    """The host's start reaches the client (np_started), and a machine that
    comes after it is refused: the game already started."""
    with tempfile.TemporaryDirectory() as d:
        exe = os.path.join(d, "session")
        _compile(SESSION_DRIVER, ["netplay_proto.c", "netplay_net.c", "netplay_pad.c"], exe)
        port = _free_port()
        run = lambda spec, name, want, hold, *extra: subprocess.Popen(  # noqa: E731
            [exe, spec, name, str(want), str(hold), *extra], stdout=subprocess.PIPE, text=True)
        host = run(f"host:{port}", "H", 2, 2500, "go")
        time.sleep(0.3)
        client = run(f"join:127.0.0.1:{port}", "C", 2, 1500)
        time.sleep(1.2)
        late = run(f"join:127.0.0.1:{port}", "L", 2, 0)
        outs = [p.communicate(timeout=30)[0] for p in (host, client, late)]
    host_out, client_out, late_out = outs
    assert "STARTED 1 SEED 00C0FFEE" in host_out, host_out
    assert "STARTED 1 SEED 00C0FFEE" in client_out, client_out   # the seed travels with the start
    assert "the host started the game" in client_out, client_out
    assert "refused: the game already started" in late_out, late_out
    assert "refused a player: the game already started" in host_out, host_out


def _lossy_proxy(listen_port, host_port, loss, stop):
    """Forwards UDP between one client and the host on loopback, dropping
    `loss` of the datagrams each way (seeded, so a run is repeatable)."""
    import random
    import threading

    rng = random.Random(1234)
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind(("127.0.0.1", listen_port))
    up = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    up.bind(("127.0.0.1", 0))
    sock.settimeout(0.05)
    up.settimeout(0.05)
    client = [None]
    counts = {"passed": 0, "dropped": 0}

    def pump(src, fwd):
        while not stop.is_set():
            try:
                data, addr = src.recvfrom(65536)
            except (socket.timeout, ConnectionResetError, OSError):
                continue
            if src is sock:
                client[0] = addr
            if rng.random() < loss:
                counts["dropped"] += 1
                continue
            counts["passed"] += 1
            if src is sock:
                up.sendto(data, ("127.0.0.1", host_port))
            elif client[0]:
                sock.sendto(data, client[0])

    threads = [threading.Thread(target=pump, args=(sock, None), daemon=True),
               threading.Thread(target=pump, args=(up, None), daemon=True)]
    for t in threads:
        t.start()
    return threads, counts


@need_cc
def test_session_over_a_lossy_link():
    """10% of the datagrams lost each way: what must arrive still does (the
    join, the roster, the start and its seed, the pads), and the snapshots
    keep coming, the latest one each time."""
    import threading

    with tempfile.TemporaryDirectory() as d:
        exe = os.path.join(d, "session")
        _compile(SESSION_DRIVER, ["netplay_proto.c", "netplay_net.c", "netplay_pad.c"], exe)
        port, relay = _free_port(), _free_port()
        stop = threading.Event()
        threads, counts = _lossy_proxy(relay, port, 0.10, stop)
        try:
            host = subprocess.Popen([exe, f"host:{port}", "H", "2", "1500", "go"],
                                    stdout=subprocess.PIPE, text=True)
            time.sleep(0.3)
            client = subprocess.Popen([exe, f"join:127.0.0.1:{relay}", "C", "2", "800"],
                                      stdout=subprocess.PIPE, text=True)
            host_out, client_out = (p.communicate(timeout=60)[0] for p in (host, client))
        finally:
            stop.set()
            for t in threads:
                t.join(timeout=2)

    assert counts["dropped"] > 10, counts
    assert "PORT 0 MASK 3" in host_out, host_out
    assert "PORT 1 MASK 3" in client_out, client_out
    assert "STARTED 1 SEED 00C0FFEE" in client_out, client_out
    for o, other in ((host_out, 1), (client_out, 0)):
        m = re.search(rf"SEE {other} con=1 pad=(\w\w) state=(\w\w)/(\w\w) seq_ok=(\d)", o)
        assert m, o
        pad, s0, s1, seq_ok = m.groups()
        assert int(pad, 16) == 0x10 + other, o
        assert int(s0, 16) == other + 1 and int(s1, 16) == other + 1, o
        assert seq_ok == "1", o
    assert re.search(r"MATCH n=80 parsed=1 phase=77 round=2 score3=9 seq_ok=1", client_out), client_out


@need_cc
def test_a_taken_port_fails_the_host():
    """A second host on a port another one holds does not start (and says
    why), rather than sharing the port and losing the joins to it."""
    with tempfile.TemporaryDirectory() as d:
        exe = os.path.join(d, "session")
        _compile(SESSION_DRIVER, ["netplay_proto.c", "netplay_net.c", "netplay_pad.c"], exe)
        port = _free_port()
        first = subprocess.Popen([exe, f"host:{port}", "A", "2", "0"], stdout=subprocess.PIPE, text=True)
        time.sleep(0.3)
        second = subprocess.run([exe, f"host:{port}", "B", "2", "0"], capture_output=True, text=True,
                                timeout=30)
        first.kill()
        first.communicate(timeout=30)
    assert "NOSTART" in second.stdout, second.stdout


UI_DRIVER = r"""
#include <stdio.h>
#include <string.h>
#include "netplay_ui.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %d: %s\n", __LINE__, #c); fails++; } } while (0)

static int lines(const char *t)
{
    int n = 1;
    for (; *t; t++) n += *t == '\n';
    return n;
}

static void text_ok(const struct npui *u, const struct npui_view *v)
{
    char t[1024];
    const char *l;
    npui_text(u, v, t, sizeof t);
    CHECK(lines(t) <= 6);
    for (l = t; *l;) {
        const char *e = strchr(l, '\n');
        size_t n = e ? (size_t)(e - l) : strlen(l);
        CHECK(n < 120);
        l += n + (e ? 1 : 0);
    }
}

int main(void)
{
    struct npui u;
    struct npui_view v;
    char t[1024];

    memset(&v, 0, sizeof v);
    v.my_port = -1;
    v.tcp_port = 47250;

    /* hosts from the setting */
    CHECK(npui_init(&u, " Sam = 203.0.113.5 , 192.168.1.20:27016,, Box=box.lan ") == 3);
    CHECK(!strcmp(u.host_label[0], "Sam") && !strcmp(u.host_addr[0], "203.0.113.5"));
    CHECK(!strcmp(u.host_label[1], "192.168.1.20:27016") && !strcmp(u.host_addr[1], "192.168.1.20:27016"));
    CHECK(!strcmp(u.host_label[2], "Box") && !strcmp(u.host_addr[2], "box.lan"));
    CHECK(u.screen == NPUI_CLOSED);
    CHECK(npui_key(&u, NPUI_OK, &v) == NPUI_C_NONE);   /* closed: keys do nothing */

    /* VS: Local closes */
    npui_open(&u, NPUI_MODE);
    npui_text(&u, &v, t, sizeof t);
    CHECK(strstr(t, "> Local game") && strstr(t, "  Online game"));
    text_ok(&u, &v);
    CHECK(npui_key(&u, NPUI_OK, &v) == NPUI_C_LOCAL && u.screen == NPUI_CLOSED);
    npui_open(&u, NPUI_MODE);
    CHECK(npui_key(&u, NPUI_BACK, &v) == NPUI_C_LOCAL);

    /* Online, Host, back cancels, then host again and start with 2 */
    npui_open(&u, NPUI_MODE);
    CHECK(npui_key(&u, NPUI_DOWN, &v) == NPUI_C_NONE && u.cur == 1);
    CHECK(npui_key(&u, NPUI_DOWN, &v) == NPUI_C_NONE && u.cur == 0);   /* wraps */
    npui_key(&u, NPUI_UP, &v);
    CHECK(npui_key(&u, NPUI_OK, &v) == NPUI_C_NONE && u.screen == NPUI_ONLINE);
    CHECK(npui_key(&u, NPUI_OK, &v) == NPUI_C_HOST && u.screen == NPUI_HOST);
    v.my_port = 0; v.ports = 1; v.connected = 1;
    strcpy(v.names[0], "Me");
    npui_text(&u, &v, t, sizeof t);
    CHECK(strstr(t, "UDP port 47250") && strstr(t, "P1 You") && strstr(t, "Waiting for players"));
    text_ok(&u, &v);
    CHECK(npui_key(&u, NPUI_OK, &v) == NPUI_C_NONE);     /* alone: no start */
    CHECK(npui_key(&u, NPUI_BACK, &v) == NPUI_C_CANCEL && u.screen == NPUI_ONLINE);
    CHECK(npui_key(&u, NPUI_OK, &v) == NPUI_C_HOST);
    v.ports = 0x5; strcpy(v.names[2], "Sam");
    npui_text(&u, &v, t, sizeof t);
    CHECK(strstr(t, "P3 Sam") && strstr(t, "P2 --") && strstr(t, "{ctl:ok} start"));
    text_ok(&u, &v);
    CHECK(npui_key(&u, NPUI_OK, &v) == NPUI_C_GO);
    CHECK(npui_started(&u) == 1 && u.screen == NPUI_CLOSED);
    CHECK(npui_started(&u) == 0);

    /* Join: a saved host */
    memset(&v, 0, sizeof v); v.my_port = -1;
    npui_open(&u, NPUI_ONLINE);
    npui_key(&u, NPUI_DOWN, &v);
    CHECK(npui_key(&u, NPUI_OK, &v) == NPUI_C_NONE && u.screen == NPUI_JOIN);
    npui_key(&u, NPUI_DOWN, &v);
    CHECK(npui_key(&u, NPUI_OK, &v) == NPUI_C_JOIN && !strcmp(u.target, "192.168.1.20:27016"));
    CHECK(u.screen == NPUI_JOINING);
    npui_text(&u, &v, t, sizeof t);
    CHECK(strstr(t, "Connecting to 192.168.1.20:27016"));
    v.note = "the host refused: the lobby is full";
    npui_text(&u, &v, t, sizeof t);
    CHECK(strstr(t, "the lobby is full"));
    v.note = NULL;
    v.connected = 1; v.my_port = 1; v.ports = 3; strcpy(v.names[0], "Host");
    npui_text(&u, &v, t, sizeof t);
    CHECK(strstr(t, "In Host's lobby as P2") && strstr(t, "P2 You") && strstr(t, "Waiting for the host"));
    text_ok(&u, &v);
    CHECK(npui_key(&u, NPUI_BACK, &v) == NPUI_C_CANCEL && u.screen == NPUI_JOIN);

    /* the last address joins the list, once */
    memset(&v, 0, sizeof v); v.my_port = -1;
    CHECK(!strcmp(u.last, "192.168.1.20:27016"));
    u.cur = 0;
    for (int i = 0; i < 3; i++) npui_key(&u, NPUI_DOWN, &v);
    npui_text(&u, &v, t, sizeof t);
    CHECK(strstr(t, "> Enter an address"));     /* the last is a saved host: not repeated */
    text_ok(&u, &v);

    /* the address field: starts from the last address */
    CHECK(npui_key(&u, NPUI_OK, &v) == NPUI_C_NONE && u.screen == NPUI_ADDR);
    CHECK(!strcmp(u.text, "192.168.1.20:27016"));
    npui_text(&u, &v, t, sizeof t);
    CHECK(strstr(t, "  192.168.1.20:27016_") && strstr(t, "Ctrl+V"));
    text_ok(&u, &v);
    /* typed: address characters only, Backspace one at a time */
    u.text[0] = '\0';
    CHECK(npui_type(&u, "127.0.0.1") == 9 && !strcmp(u.text, "127.0.0.1"));
    CHECK(npui_type(&u, " !\xc3\xa9") == 0 && !strcmp(u.text, "127.0.0.1"));
    npui_erase(&u);
    CHECK(!strcmp(u.text, "127.0.0."));
    CHECK(npui_type(&u, "2") == 1);
    /* the pad: pick, add, erase */
    CHECK(u.pick == 0);
    npui_key(&u, NPUI_DOWN, &v);                  /* wraps to the last pick */
    CHECK(NPUI_PICK[u.pick] == '-');
    npui_key(&u, NPUI_UP, &v);
    npui_key(&u, NPUI_UP, &v);                    /* '1' */
    npui_key(&u, NPUI_RIGHT, &v);
    CHECK(!strcmp(u.text, "127.0.0.21"));
    npui_key(&u, NPUI_LEFT, &v);
    CHECK(!strcmp(u.text, "127.0.0.2"));
    npui_text(&u, &v, t, sizeof t);
    CHECK(strstr(t, "pick [1]"));
    text_ok(&u, &v);
    /* paste: the first line, trimmed, replaces the field; junk leaves it */
    CHECK(npui_paste(&u, "  10.0.0.4 \r\nsecond line") == 8 && !strcmp(u.text, "10.0.0.4"));
    CHECK(npui_paste(&u, "not an address!") == 0 && !strcmp(u.text, "10.0.0.4"));
    CHECK(npui_paste(&u, "   ") == 0 && !strcmp(u.text, "10.0.0.4"));
    CHECK(npui_paste(&u, "[::1]:27015") == 11 && !strcmp(u.text, "[::1]:27015"));
    CHECK(npui_paste(&u, "my-box.lan") == 10);
    /* the field's size holds */
    for (int i = 0; i < 200; i++) npui_type(&u, "9");
    CHECK(strlen(u.text) == NPUI_ADDR_LEN - 1);
    u.text[0] = '\0';
    CHECK(npui_key(&u, NPUI_OK, &v) == NPUI_C_NONE && u.screen == NPUI_ADDR);   /* empty */
    npui_type(&u, "10.0.0.4");
    CHECK(npui_key(&u, NPUI_OK, &v) == NPUI_C_JOIN && !strcmp(u.target, "10.0.0.4"));
    CHECK(!strcmp(u.last, "10.0.0.4"));
    npui_key(&u, NPUI_BACK, &v);                  /* cancel: back to JOIN */
    u.cur = 0;
    for (int i = 0; i < 3; i++) npui_key(&u, NPUI_DOWN, &v);
    npui_text(&u, &v, t, sizeof t);
    CHECK(strstr(t, "> Last: 10.0.0.4"));
    CHECK(npui_key(&u, NPUI_OK, &v) == NPUI_C_JOIN && !strcmp(u.target, "10.0.0.4"));
    CHECK(npui_started(&u) == 1);                 /* the host started: JOINING closes */

    /* no last: the field starts from the first saved host */
    {
        struct npui w;
        npui_init(&w, "Me=127.0.0.1");
        npui_open(&w, NPUI_JOIN);
        npui_key(&w, NPUI_DOWN, &v);              /* "Enter an address" */
        CHECK(npui_key(&w, NPUI_OK, &v) == NPUI_C_NONE && w.screen == NPUI_ADDR);
        CHECK(!strcmp(w.text, "127.0.0.1"));
    }

    /* the session menu */
    npui_open(&u, NPUI_SESSION);
    CHECK(npui_key(&u, NPUI_OK, &v) == NPUI_C_RESUME && u.screen == NPUI_CLOSED);
    npui_open(&u, NPUI_SESSION);
    npui_key(&u, NPUI_DOWN, &v);
    CHECK(npui_key(&u, NPUI_OK, &v) == NPUI_C_LEAVE && u.screen == NPUI_CLOSED);
    npui_open(&u, NPUI_SESSION);
    CHECK(npui_key(&u, NPUI_BACK, &v) == NPUI_C_RESUME);
    CHECK(npui_started(&u) == 0);

    /* closed: no text */
    npui_text(&u, &v, t, sizeof t);
    CHECK(t[0] == '\0');
    /* no saved hosts: the join list is only Enter */
    CHECK(npui_init(&u, "") == 0);
    npui_open(&u, NPUI_JOIN);
    npui_text(&u, &v, t, sizeof t);
    CHECK(strstr(t, "> Enter an address"));
    npui_key(&u, NPUI_DOWN, &v);
    CHECK(u.cur == 0);

    printf(fails ? "FAILED %d\n" : "ALL OK\n", fails);
    return fails != 0;
}
"""


@need_cc
def test_menu():
    with tempfile.TemporaryDirectory() as d:
        exe = os.path.join(d, "ui")
        _compile(UI_DRIVER, ["netplay_ui.c"], exe)
        r = subprocess.run([exe], capture_output=True, text=True, timeout=60)
        assert r.returncode == 0 and "ALL OK" in r.stdout, r.stdout + r.stderr


def _read(*p):
    with open(os.path.join(ROOT, *p), encoding="utf-8") as f:
        return f.read()


def test_glue():
    main = _read("src", "main.c")
    # registered, and last: its post must run after every other mod's
    reg = re.findall(r"mods\[nm\+\+\] = (\w+)\(\);", main)
    assert reg and reg[-1] == "netplay_mod", reg
    m = re.search(r"mods\[(\d+)\];", main)
    assert int(m.group(1)) == len(reg) + 1, (m.group(1), len(reg))

    pad = _read("src", "pad_input.c")
    body = pad[pad.index("int cat_pad_get_state("):]
    body = body[: body.index("\n}\n")]
    # the routing is the last change to g: after the record, before the packet number
    assert body.index("usb_gamepad_game_record") < body.index("netplay_pad(port")
    assert body.index("netplay_pad(port") < body.index("g_packet[port]++")
    assert "netplay_pad_mask(connected_mask_now())" in pad

    # the own view goes back before the stage setup's own body
    manual = _read("src", "recomp_manual.c")
    setup = manual[manual.index("void sub_000606F0(void)"):]
    setup = setup[: setup.index("\n}\n")]
    assert setup.index("netplay_stage_setup();") < setup.index("sub_000606F0_gen")

    cmake = _read("CMakeLists.txt")
    for s in ("netplay_proto.c", "netplay_net.c", "netplay_pad.c", "netplay_ui.c", "netplay_mod.c"):
        assert f"src/{s}" in cmake, s
    assert "ws2_32" in cmake


def test_keys_documented():
    env = _read("src", "env", "recomp_env_game.h")
    doc = _read("docs", "env.md")
    for k in ("RECOMP_NETPLAY", "RECOMP_NETPLAY_NAME"):
        assert f'"{k}"' in env, k
        assert f"| `{k}` | `{k}`" in doc, k
    for k in ("netplay.enable", "netplay.session", "netplay.fields", "netplay.match_input",
              "netplay.owners", "netplay.view", "netplay.prompt", "netplay.hosts"):
        assert f'mods."{k}"' in doc, k
    assert '"mods.netplay.enable" = "on"' in _read("game.toml")
    assert os.path.exists(os.path.join(ROOT, "docs", "netplay.md"))


if __name__ == "__main__":
    sys.exit(pytest.main([__file__, "-q"]))
