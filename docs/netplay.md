# Online VS (netplay)

Online lobbies for the VS mode, over UDP (ENet). **Milestone 3: teams, health,
loadout and items.** Each player's machine runs the game and owns its own
team: its character and the three AI teammates (entities `4k` to `4k+3`).
It sends where they are, their hp, the weapon in hand and its ammo, and
its player's status (gold, each character's weapon and ammo), and every
other machine shows them so. The host owns the round (its timer, round and
scores are the match's) and the items: only the host drops them, and an
item taken on one machine is gone on all. Shots and time controls are not
shared yet: a remote player's shots are their pad's, replayed here, so a
hit can land on one screen and miss on another; the victim's machine
decides its own hp.

## Play

One player hosts, the others join. Everyone needs the same build.

1. Choose **VS** in the title. A card at the top left asks **Local game**
   or **Online game**. Local plays as before, on one console. The card
   takes the controller while it is open: D-pad or left stick to move,
   A (or Start) to choose, B to go back.
2. **Online game**, then **Host a game** or **Join a game**.
   - **Host**: the card shows the lobby: who is in, as P1 to P4. When at
     least one other player is in, press A to start. Everyone's card
     closes at once and the VS screens go on together.
   - **Join**: pick a saved host (below), the last address you joined, or
     **Enter an address**. The field starts with the last address (or
     the first saved host). Type the address on the keyboard (a name, an
     IP, or `address:port`), or paste it with Ctrl+V;
     Backspace erases, Enter joins, Esc goes back. The keyboard types
     there instead of driving player 1. On a pad: up and down pick the
     next character, right adds it, left erases, A joins. Then wait for
     the host to start; B leaves.
3. Each machine uses one controller (or the keyboard), as if it were
   player 1's; the game puts it on that machine's player. Every machine
   sees every player's presses in the menus, so pick characters and the
   stage together, as on one console.
4. When the match starts, each screen switches from the 4-way split to
   its own player's view, full screen. The other players' views are not
   drawn at all. Each machine sends its own character's position and
   motion every frame, and draws the others where their machines say.
   After the match, the menus are split again.

**F8** (or Guide+Start) opens the card anywhere: the Local or Online
choice outside a session, **Resume** or **Leave the online game** in one.
It also opens it when choosing VS did not (see below).

The host listens on **UDP port 47250** (`"netplay.port"` changes it for
hosting and for addresses typed without a port). Over the internet the
host forwards that UDP port on their router to their PC, and the others
join the host's public address. Addresses are IPv4 (or a name that has
one): ENet does not speak IPv6.

The transport is ENet 1.3.18 (src/enet, MIT): one UDP socket, its packets
range-coded. What must arrive (the join, the roster, the start, pads,
item events) goes reliable, in the order it was sent, on one channel; the
snapshots (a team's state, the host's match block, a player's status) go
unreliable, each kind on its own channel, so a lost one is not resent and
holds nothing up: the next frame's replaces it. A peer that goes silent
for 5 to 10 seconds is dropped; one that leaves says so at once. Without port forwarding, a virtual LAN
(Tailscale, ZeroTier) works: join the host's address on it.

**Two copies on one PC** (to try it alone): host in one, join
`127.0.0.1` in the other. Give the second copy its own data folder so the
two do not share saves and logs: start it from a `.cmd` file with
`set BLINX2_DATA_DIR=%LOCALAPPDATA%\BLiNX2-second` before
`start "" "%LOCALAPPDATA%\Programs\BLiNX2\BLiNX2.exe"` (copy your
`BLiNX2` folder to `BLiNX2-second` first). The controller and the
keyboard drive only the window in front (`RECOMP_PAD_FOCUS`), so click a
window to play in it.

Saved hosts go in your settings file, under `[mods]`:

```toml
"netplay.hosts" = "Sam=203.0.113.5, LAN box=192.168.1.20:27016"
"netplay.name" = "Alex"
```

Starting without the menu still works, from `config/launch.env`:
`RECOMP_NETPLAY=host` or `RECOMP_NETPLAY=join:<address>`. Such a session
starts at boot and has no lobby screen: the host's lobby stays open.

## What to send back after a test

How the card behaved: did it appear when you chose VS, or did you need
F8? If it appeared at the wrong moment (on the stage, not the VS
screen), the log's `team mode` lines tell me when the game sets VS.

The game's log from the `logs` folder (on Windows `%LOCALAPPDATA%\BLiNX2\logs`; [playing.md](playing.md) lists the other systems). The useful lines:

- `[NETPLAY] ...`: joins, leaves, refusals.
- `[MOD netplay] team mode N, players N`: what the game reports when the
  mode changes. VS should read team mode 3.
- `[MOD netplay] own view on: view N of M ...`: the match switched to
  this machine's view. `no camera follows record ...` or `the game set
  the counts back` mean the switch needs work; `"netplay.view" = "split"`
  turns it off meanwhile.
- `[MOD netplay] VS match: syncing players` then
  `players 0:id=..,port=.. 1:...`: which player record each machine
  thinks belongs to which port. Each machine's own port must own its own
  character. If the mapping is wrong, `mods."netplay.owners"` sets it by
  hand (below), and the log tells us the right rule.

And how it looked: does the other player move where they really are? Do
they slide without walking (expected with `match_input = none`), jitter,
or snap back?

## Settings

In your settings file, under `[mods]` (quote the keys):

```toml
[mods]
"netplay.prompt" = "on"               # ask Local or Online when VS is chosen
"netplay.hosts" = ""                  # "Name=address, address:port, ..."
"netplay.port" = 47250
"netplay.name" = "Sam"
"netplay.session" = ""                # "host" or "join:<address>": no menu; RECOMP_NETPLAY wins
"netplay.fields" = "0x2+1,0xA+56,0x4B+11,0x5B+98,0xC6+82,0x12C+28,0x14C+52,0x184+40,0x274+56,0x2B0+14,0x2D8+10,0x2E8+8,0x2F8+18"
"netplay.match_input" = "relay"       # or "none"
"netplay.remote" = "overwrite"        # or "skip"
"netplay.view" = "own"                # or "split"
"netplay.host_round" = "on"           # or "off"
"netplay.items" = "on"                # or "off"
"netplay.owners" = ""                 # e.g. "0,1,2,3"
"netplay.trace" = ""                  # e.g. "netplay-trace.tsv"
"netplay.hud_trace" = ""              # e.g. 'E:\b2\hud-trace.txt': HUD draws, live round and a player down
```

- **prompt**: `off` leaves VS local without asking; F8 still opens the
  card.
- **fields**: the byte ranges of one character (an entity,
  `0xCD2440 + e * 0x30C`) each machine sends for every character of its
  team: `off+len` or `lo-hi`, inside `0x30C`. A player's team is the four
  entities from `4k` (its own character, then its AI teammates; the
  entity's id byte over 4 is the player). The default is every byte
  `ent_player_update` (`0x176150`) writes: the movement state (`+0x34`),
  position (`+0xEC`), facing (`+0x108`, `+0x150`), velocity, speed, the
  weapon in hand, hit-stun, hp, the animation and action timers (about 470
  bytes a character). Left out: the pointers it follows (`+0x1C8`-`+0x208`,
  `+0x2AC`, `+0x2C0`, `+0x2E4`, `+0x2F0`) and the vacuum (`+0x209` the
  count, `+0x210` the held items), which the item claims settle instead.
  Every machine applies what it receives, so the sender's list is
  the one that counts. A remote character's part is written after its own
  update (`ent_player_update`); one whose update the hook never sees gets
  it once a frame instead (the `team:` line says which ones it saw).
- **items**: `on` (the default): only the host runs the VS item drops
  (`sub_000929A0`, which picks the type and the place with `rand`); each
  drop goes to the clients, which spawn it through `ent_item_spawn` and
  copy the host's slot over theirs. The host settles pickups: when a
  machine's own character vacuums an item (its slot lands in the
  character's `+0x210` list), that machine claims it (`TAKE`); the host
  rules for the first claim (`TAKEN`), and every machine where anyone else
  holds the item, or where it still lies on the ground, takes it out of
  that vacuum and frees it. An item that goes is announced (`GONE`) by the
  machine whose own character held it (it fired it) or, for one on the
  ground, by the host (it ran out); a `GONE` for an item this machine's own
  character holds is ignored. Shots: only a character's own machine runs
  its fire (`ent_player_gun_fire`, `0x1A0260`; another machine's character
  never fires there). The fire launches the vacuum's item itself, which
  goes out as `SHOT` (the synced item and its slot bytes as it left), or
  spawns a new item, which goes out as `FIRE`; every other machine turns
  its copy into that projectile, or spawns one, and flies it. A hit then
  lands where the victim's own machine sees it, so its hp, hit-stun and
  knockback are that machine's and reach the others as its state. A
  projectile ends on each machine by itself (no `GONE`). `items:` lines
  every ten seconds count what was sent, spawned, freed, claimed, ruled
  and taken away, the shots sent and flown here, and the other machines'
  fires skipped here; `item state:` lines show a synced item's flags
  changing. `off`: every machine drops its own, and fires its own.
- **The status block** (always on in a match): `0xE9DA40 + p * 0x2A4`, a
  player's gold (`+0x14`) and its characters' weapons and ammo (`+0x40 +
  c * 0x98`, weapon `+0x50`, ammo `+0x53`). Its owner sends it when it
  changes (and every half second); the others write it over theirs each
  frame, but for the scores, which stay the host's.
- **match_input**: `relay` (the default) feeds the other players' pads
  to their characters in a match too, which brings their run and jump
  animations, corrected by the state every frame. `none` makes their
  pads read released in a match, so their characters move only by the
  state received. Menus (team select included) always get every pad.
- **remote**: `overwrite` lets the game update the other players, then
  writes the received state over them. `skip` does not run the other
  players' update at all while state arrives (no local physics fighting
  the network, but maybe no animation either).
- **view**: `own` draws only this machine's player in a match, full
  screen (the default); `split` keeps the console's split screen. Live:
  it can change mid-match from the in-game menu's Mods page.
  With `own`, online: the VS bar (the score row `sub_0020FBD0` and the
  timer `sub_0020F820`, drawn on the split's middle line, y 240) moves to
  the top of the screen, and the split's divider bars (`sub_0020F820`'s
  640x8 and 8-wide quads) are not drawn. The HUD's status bar and vacuum
  (`sub_00072010`, `sub_0006B1F0`) take this machine's player. In the shop
  (phases 8-11) only this machine's player's shop is drawn (menu_shop's
  draw `sub_00210FC0` draws each player's with the view index set to it),
  and its camera (`sub_0002E240` during `menu_shop`) lands in the drawn
  view. A `hud:` line every ten seconds counts what moved and what was cut.
  The toolkit holds 64 hooks for all mods together: netplay takes the
  match's own (update, item spawn, fire, drops, rand) first, then the view
  and HUD ones, and the item free's diagnostic last. A `refused, the hooks
  are full` line at start names what did not fit.
- The VS bar's text (sub_00047A00, a 0x2024-byte frame) is matched by its
  caller's return address read exactly at 0x204C above the sprite add's
  return; a downed player's countdown (sub_0020F5E0, return 0x20F7E3) is
  cut in every view but the own one.
- A character's state (+2) is sent with its fields but taken only when it
  changes on the owner's machine: a hit there puts the character in its
  hurt state on every machine, so the scream and the blink play for the
  one who hit too (the game runs a state's entry on the change, +3 holding
  the state before). hit: lines log what a player character's hit changed.
- A remote character's hp that falls here first (a punch both machines
  run) is kept while the owner's hp is unchanged, up to 30 frames, so the
  owner's older state does not put it back up and the owner's hit then
  run the hurt (and its scream) a second time.
- Between rounds (any phase but 6 and 7) the game's rand answers the same
  on every machine: from the host's seed, the round, the phase, the
  caller's return address and its count of calls in that phase. The next
  round's spawn points are picked then; each machine's own rand, drifted
  apart in the round, could put both teams on one spot. `rand:` lines log
  each caller once per phase.
- No pause online: in a match's round (VS phases up to 7) START reads
  released on every port (netplay_pad_set_no_start); the title's pause
  would stop one machine's world alone. From the shop (phase 8) on it
  works.
- The VS mode screen (after character select) is the host's alone: while
  the title is in its VS menu (state 20) and the menu's step 0xEB9E88 is 2,
  every port but the host's reads released (netplay_pad_set_host_only,
  asked at each pad read). Its cursor is 0xEB9E94.
- The gun fire's new projectiles are all sent: a gun's bullets (type 0x25,
  spawned at 0x1A0346), the random item (0x1A07D1) and two more (0x1A0BA6,
  0x1A1BC9).
- **host_round**: `on` (the default) makes the host's round the match's.
  The VS controller (`sub_0020BE00`, run by the stage update) is a phase
  machine: a phase (`0xEB3BF4`), a round (`0xEAE7C0`), a frame counter per
  phase (`0xE981F8`, `0xE9E510` and friends) and a clock (the game's time
  `0xAF0F08` minus the round's start `0xDE01B4`). Once a frame the host
  sends them, with every member's score (a u16 at `+0x4C` of the 0x98
  bytes from `0xE9DA80 + player * 0x2A4`). A client writes the counters,
  the clock (it moves `0xDE01B4` so the elapsed time matches) and the
  scores over its own each frame, and leaves its own phase and round
  alone, so its controller runs the changes itself (freezes the players,
  starts the next round) when the counters reach them. The message also
  carries `0xE9E53C`, phase 3's "the intro shots are over": without it a
  client's fade led to another shot instead of phase 4, and it replayed the
  intro. When its phase or round has differed from the host's for 20
  messages in a row it takes the host's (`round: ... following` in the
  log), except into phase 6, the live round: the only way in is phase 4,
  which after 30 frames points every camera back at its player, so a
  client is put in phase 4 one frame before that instead (`round: through
  phase 4 first`). A score the client's own game
  adds for a moment is written back by the next message. `off` keeps every
  machine's own. The log shows a `round:` line every five seconds.
- **owners**: the port of player records 0-3, when the game's own pad
  mapping is not the one VS uses.
- **trace**: a file that gets, every frame of a match, each word of your
  own player record that changed (`frame player offset was now float`).
  Run once and turn on the spot, walk, jump and shoot; the offsets that
  change with each tell us what to add to `fields` next.

## How it works

- `src/netplay_net.c`: the session. A star: the host accepts up to three
  clients, gives them ports 1-3 and relays each one's messages to the
  others. Its own thread; latest-wins tables for pads and states.
- `src/netplay_proto.c`: the wire format (length, type, payload),
  field lists and the state blob.
- `src/netplay_ui.c`: the card's screens and keys (Local or Online,
  Host or Join, the lobby, the address editor). The mod opens it when
  `stage_team_mode` (`0xB21CB4`) turns to VS while no stage runs, takes
  port 0 while it is open (`input_capture`), and carries out what each
  key returns. The host's start is a message of its own (`NP_GO`): every
  card closes on it, and the lobby then refuses newcomers.
- Menus' random picks: each machine runs its own menus, so a guest
  team's Shuffle drew from each machine's own `rand`. In a started
  session, out of a match, `rand` (`0x2D4FF2`, a mod hook slot) returns a
  shared sequence instead, restarted from the host's seed (sent with the
  start) and the number of button presses read so far, which every
  machine reaches at the same press.
- `src/netplay_pad.c`: from `cat_pad_get_state`, last. This machine's pad
  goes to its own port and to the others; every other port reads its
  owner's pad, so every title sees the same players on the same ports.
- `src/netplay_mod.c`: in a VS match, packs its own player's fields once a
  frame and writes the others' after `ent_player_update` (`0x176150`).
  For the own view it copies the camera that follows its own player
  (`cam_state +0x78`) into the first slot of the camera set `0x4B2718`
  and sets the set's count (`+8`), the view count `0xAF0EE0` and the
  count the stage render copies into it every frame (`0xAE7408`) to 1,
  as a single-player stage has them; both go back after the match and
  before each stage setup (`sub_000606F0`).

## Next milestones

1. Check the wider character fields in play; trim any that fight the
   local update.
2. Check the shots in play (a projectile flies a frame or two behind on the
   other machines; the shooter's machine shows its own hit a round trip
   late).
3. A remote character's vacuum here: items it holds on its own machine
   are freed here, not held (the HUD only draws the own player's).
4. Time controls (PAUSE, SLOW, REW, REC) as host events applied on every
   machine.
5. UDP for match traffic, so one lost packet does not stall the rest.
