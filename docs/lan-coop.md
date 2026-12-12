# LAN co-op

The campaign already runs as a server and a client inside one process. The two talk through
"memory sockets", an internal stand-in for UDP. Anchor (`native/mods/anchor/`), a mod our loader
loads in place of `dinput8.dll` (see the [README](../README.md)), gives each memory socket a real UDP
socket on the same port. It does not change the game's code: it only replaces entries of method
tables. What we know about the server (its
parts, messages, replication, tools and outside sources) is in [server.md](server.md).

State on 2026-12-08, tested with two copies of the game on one machine, over the LAN address:

| Stage | State |
|-------|-------|
| 1. Campaign server reachable over the network | **Works.** It answers on UDP port 25200, on the title screen and in the campaign. |
| 2. Second copy connecting | **Works.** The guest receives the host's whole world and enters the game. The connection stays stable and no packet is lost either way. |
| 3. Guest controlling a companion | **Works, with limits.** The guest gets a companion (the first one the AI drives; in the test save, Varric). It sees the world with the camera behind the character, with a HUD, and walks with the keyboard; the host sees the movement. Both switch characters freely through the portraits, as in single player, but neither takes the character the other one controls. The guest can also control the Inquisitor: its game receives from the host the appearance she has in the save. When the guest leaves or stops answering for 20 seconds, the companion goes back to the AI, and the guest can reconnect. The guest's pause menu works, with Save and Load always locked. Its HUD, map, journal and Codex show the host's campaign, and its menu shows the Inquisition's Power (8 on both games with a save from later in the game). |
| 3b. Guest with its own character | **Works, with limits.** On joining a host in whose campaign it has no character yet, the guest goes through the campaign's character creator (race, class, face, name). Then it enters the host's game with that character: a companion's slot is remade with its body, face and sheet (level, attributes, abilities, clothes), and both players see it that way. The character is kept on both sides, and the sheet keeps the progression made in the campaign. When the same guest comes back, it enters with it directly. When it leaves, the companion comes back as it was. Limits: see below. |
| 4. Conversations, cutscenes, saves and map changes with two players | **In progress.** The guest follows the host between regions, including Haven and Skyhold. The host saves, loads and chooses dialogue. Both games play scenes, though a guest can miss a scene while loading. |

The host keeps the camera, the HUD and the party's leadership. It sees the guest's name above the
guest's companion. The other companions sometimes wander from the host's character while a guest is
in the game, for a reason not known yet. Do not save the host's game after a test: close it and load
the save again.

Building needs mingw-w64:

```sh
make -C native -j     # build/native: dinput8.dll (the loader) and mods/ (Anchor, Helm)
```

To try it outside the test rig, copy `build/native/dinput8.dll` and the `build/native/mods` folder to
the game folder (Helm comes along; rename `mods/Helm` to `mods/_Helm` to leave it out). Then set
these environment variables in the launcher. In Heroic they go in the game's settings, Advanced. The
EA app starts the game itself, so with it they go in the EA app's own environment: in Heronite, the
EA client's settings.

| Who | Variables | Game argument |
|-----|-----------|---------------|
| Host | `WINEDLLOVERRIDES=dinput8=n,b`, `ANCHOR=host` and `ANCHOR_KEY=<passphrase>` | none |
| Guest | `WINEDLLOVERRIDES=dinput8=n,b`, `ANCHOR=join:<host address>:25200` and `ANCHOR_KEY=<passphrase>` | none |

`ANCHOR_KEY` is a passphrase the players agree on (8 to 255 characters, the same on every game). Every
datagram between the games is encrypted and authenticated with a key made from it (see "Security"
below). Without it the DLL does nothing.

The host loads its save as usual. The guest opens the game and presses a key (or clicks) on the
title screen, as for playing alone. That press on the title screen is what ties the keyboard or
controller to the player and loads the profile. Without it, the guest has no control and no HUD.
Three seconds later, the guest's DLL asks the host which campaign it is playing. If the host is
still in the menu, the DLL waits.

- If the guest already has a character in that campaign, the DLL connects and it enters with that
  character.
- If not, the character creator opens by itself. The guest picks race, class and difficulty (the
  latter does not apply in the host's game) and confirms the world state. The game loads the start
  of the prologue; Esc skips the scene up to the appearance screen. When the name is accepted, the
  DLL keeps the character, goes back to the main menu and connects to the host, sending the
  character along. Because of this, the old mode, `ANCHOR=join` with
  `-Client.ServerIp <address>:25200` (which skips the title screen), still connects but leaves the
  guest without control.

- Both copies must be the same version (patch 11) and use the same data: the same `-dataPath` on
  both, or on neither.
- The DLL was mapped on one build (922724, the Heroic copy, network protocol 70). On any other build
  it finds its addresses by signature once the game runs, and does nothing if one is missing (see
  [native/README.md](../native/README.md), "Addresses on other builds"). On the EA app's build
  (923305, protocol 71) it found all of them on 2026-12-10, installed its hooks and the server
  answered over the sealed network. A full session on that build is not tested yet. Builds with
  different protocols cannot play together: every player needs the same build.
- Without `ANCHOR` (or without `ANCHOR_KEY`) Anchor does nothing; the loader still loads the other
  mods. Without `WINEDLLOVERRIDES` some Protons do not load the loader at all (Proton-CachyOS did
  load it): set it anyway.
- On the guest, the DLL also adjusts two things the game decides by itself. It uses the host's
  packet encoding; without it the guest misreads the world's first packet and disconnects. And it
  asks for 4096-byte frames, like the host's local client; with the 1066 bytes the game asks for over
  the internet, some campaign objects never fit in a frame and the guest waits for them forever.
- On the host, the DLL gives each guest a companion, through the game's own character switch. It
  avoids that switch's effects on the host (party leader and camera), tells the guest's game which
  character is its own, and asks it to fade the screen in and release the input. The guest's screen
  stayed black because the level had already faded in before it arrived.
- Custom characters: the game builds the Inquisitor's appearance on each client from the character
  creator's choices. That is in the save, which only the host has. The two DLLs have a channel of
  their own: datagrams marked on the game's UDP socket, which the DLL takes out of the queue before
  the game sees them. Through it, the guest asks the host for the character's data (name, race,
  gender, class) and the face, about 160 KB of head vertices, bones, colors and the creator's
  "DNA". When the guest's game asks for the player character's data, the DLL answers with the host's
  and builds the face, as the game would when reading the save. Without that, the guest saw the
  Inquisitor with only her weapons, and the camera turned upside down when it controlled her. So a
  guest whose game did not receive that data does not take the Inquisitor.
- In the party panel, the portrait of the character another player controls gets the spiked frame
  the game uses for the ally chosen as a spell's target. The frame of the character the player
  controls stays as in the base game. So each one sees in their own HUD who the other is playing. It
  is a single frame: with more than one guest, it marks the first. While the player is choosing an
  ally as a target, the game's frame takes precedence.
- Character switching: each player asks for a switch as in single player (by clicking the
  portrait), and the DLL attributes the request to its sender. Single player would hand the request
  to whoever drives the party leader, which is always the host. The switch refuses the character
  another player controls. It tells only the player who switched, so the other's camera does not
  jump. When the guest switches, the leadership stays with the host, so the companions keep
  following the host. The character the player leaves goes to the AI.
- On the guest, the DLL completes what loading the save would do. The level starts with the audio
  muted and the input blocked, and the DLL undoes that. It also starts the UI graphs the level turns
  on when loading the save: the HUD (which also enables the game's controls), the PC overlay (Esc and
  the menu keys), the tooltips and the UI sound.
- The DLL also avoids a host crash the game has on its own: after a character passes from a player
  to the AI (a guest leaving, or the host switching characters), the next client to connect brought
  the host down.
- Guest's own character. The guest's DLL keeps the character when the creator finishes: class, race,
  gender and name, the ID the creator makes and the face record. It keeps it in
  `Documents\BioWare\Dragon Age Inquisition\Co-op\characters\<campaign>.dat`. The campaign is the ID
  of the Inquisitor in the host's save. The guest also has an ID of its own, drawn once, in
  `Co-op\guest-id`. On connecting, it sends the character through the DLLs' channel. The host keeps
  a copy in `Co-op\guests\<campaign>\<guest id>.dat` and recognizes the guest when it comes back.
  - **Body.** On the host, the slot of the companion the guest gets is remade by the game's own
    party. The query that picks the character's blueprint is made as if it were the Inquisitor's,
    with the guest's class, gender and race. The new character does not take the companion's stored
    equipment and abilities, which stay stored for the companion. One second after entering, it is
    put next to the host's character; a guest's character that falls through the ground (150 m
    below the host) is also brought back there.
  - **Sheet.** Right after the name, still in the guest's game, the DLL takes the new Inquisitor's
    sheet the way the party keeps a member's: level, experience, attributes, abilities, tactics and
    what she wears. The sheet goes in the character file (version 2) and to the host along with the
    face. The host applies that sheet to the body when it spawns.
  - **Sheet per host save.** Every 5 seconds the host puts each guest character's current sheet in
    the party's sheet cache, under a key of the character; the game's save writes that whole cache,
    so each save carries each guest's sheet as it was at that moment (level, abilities, tactics,
    equipped items; loose items are already in the host's inventory, which goes in the same save).
    When the guest's body spawns, the sheet kept in the campaign wins; only without it (a character
    new to the campaign, an older save) the file's sheet applies. Tested on 2026-12-06: with the
    guest in, save, change the sheet, save another; loading each brings back that save's sheet. A
    save loaded without the DLL ignores those entries. The host also keeps the sheet in the guest's
    file (every minute and on leaving), for the first meeting in a campaign.
  - **Face.** Each client, host and guest, gives that character a head number of its own and puts
    the guest's face on that number. The host's Inquisitor keeps her face. The host now includes
    each slot's member ID in the face announcement. Both games look up the character by that ID
    because the portrait list skips empty slots. Older hosts still send just the slot index.
  - **Armor for the right body.** Each armor piece has a variant per race and gender (`hm_` for
    human, `ef_` for elf and so on), and for the Inquisitor the game picks by the race and gender of
    the save's character. The guest's human wore the host's elf variant: a stretched body and a gap
    between the neck and the collar, the "floating head". On each client, the DLL makes the choice
    use the race and gender of the creature's own blueprint (`..._inquisitor_male_human`). Fixed and
    checked on both clients on 2026-12-06 (pictures in `build/evidence/armor-look/`).
  - **Leaving.** When the guest leaves, the slot is remade as the companion, with its equipment and
    abilities.
  - Limits:
    - The character starts at level 1, without a weapon: in the prologue, the class weapon only
      comes later. The initial ability points are left to spend. The host spends the points and
      equips, in the Character Record, on the companion's slot (see "Guest's Character Record and
      Inventory").
    - **Header (fixed on 2026-12-07).** In the Character Record and the Inventory, the header of the
      guest's slot showed the companion ("Varric, Level 1 Rogue"). It now shows the guest's character
      ("Bram, Level 1 Warrior", with its class icon), in the host's game and the guest's.
    - **The host's 3D preview of the guest's character (fixed on 2026-12-08).** The host's preview of
      the guest's slot used to show the companion's body (Varric) in the guest's armor. The server
      picks the preview's body the same way it picks the world character's: it now gets the guest's
      Inquisitor body (class, gender, race), and the host's game puts the guest's face on it. The
      header keeps the guest's level. Checked on 2026-12-08 in the host's Inventory and Character
      Record: Bram's body and face, "Level 1 Warrior".
    - **Guest's Character Record and Inventory (on since 2026-12-07).** Each player sees only their
      own character: the host sees theirs and the AI companions; the guest, only theirs. On the
      guest, the I (Inventory) and P (Character Record) keys open its screens, without going through
      the server (`ANCHOR_GUEST_SCREENS=0` turns them off):
      - the guest's game does not ask the host for the screen; the DLL answers with the guest's
        character, and the header shows "Bram, Level 1 Warrior". Trees, behaviors and equipment work,
        and the changes reach the server;
      - the 3D preview's scene is made by the server, so the guest does not have it. Instead, the
        camera faces the guest's character where it stands in the world (other characters nearby
        show up too). When the screen closes, the camera goes back to normal. Behind the host's
        screens is the scene's dark stage; behind the guest's, the bright world made the skill
        tree's icons hard to see. Since 2026-12-08 the guest's game dims its world while a screen is
        open (the game's own screen fade; the menus are drawn over it): almost black behind the
        Character Record, like the host's, and half behind the Inventory, where the character still
        shows. Closing the screen puts the fade back;
      - the host's screen used to wait forever for its preview character (a spinner next to the
        name, and Esc did nothing) in about 3 of 4 sessions with a guest. The cause was event syncs:
        the server fires an event sync's output once for each client that confirms it, and with a
        guest the paperdoll scene's "Start" fired twice, resetting the screen right after its preview
        character was made. The host now ignores its guests' confirmations, so each event fires once,
        as in single player (see [server.md](server.md)). Checked on 2026-12-07: 9 of 9
        sessions without a stall, with and without the guest using its screen first;
      - **the party's backpack (since 2026-12-07).** There is one backpack for the whole party, as in
        single player: the guest sees the same items as the host and equips its own character from
        it, the way the host equips companions, and loot goes to it whoever picks it up. The host's
        server keeps it and sends changes only to the host's own client, so the guest's backpack used
        to be empty (0/60). Now the host's DLL sends a copy of the backpack to the guest in the game's
        own item format whenever it changes, and the guest's DLL puts in only what changed, so an
        open screen keeps working. Requests from the guest (equip, unequip, destroy, mark as
        valuable) use the party's backpack. Checked on 2026-12-07: the guest sees the host's 36
        items; it equipped and unequipped a ring on its character (the host saw the ring on it); the
        host equipped a ring while the guest's Inventory was open, and the guest's list changed on
        the spot. Items the guest's character wears used to say "Equipped by" with the host
        character's name, because the guest's body is an Inquisitor body; since 2026-12-08 they show
        the guest's character's name, in both games ("Equipped by Bram"), and the host's character's
        items keep hers. Known issue: stores, crafting and the storage chest were not tried with the
        guest yet (on the server they use the party's backpack, as loot does).
    - With two guests, one does not see the face of the other's character.
    - **Saving with the guest in.** Each slot's spawner records the blueprint it used last, and a
      loaded save makes the members with it, without asking the party. A save made with the guest's
      body in Varric's slot can then bring Varric back with the Inquisitor's blueprint (her body and
      head, warrior trees, the Inquisitor's portrait), with his sheet on top (seen on 2026-12-05).
      The host's DLL fixes this on load: a companion slot whose creature belongs to another member is
      remade, and the game asks for the right blueprint. Without the DLL, such a save shows the
      wrong companion until the party is remade (for example, leaving Haven).
- Level events fire once. Much of a level's logic goes through event syncs: the server sends an event
  to its clients and fires it when a client confirms it, once per client. The campaign expects one
  client, so with a guest some events fired twice (a guest's join alone confirms dozens of them). The
  host's server now counts only its own client's confirmations.
- Saving and loading belong to the host (since 2026-12-07). The campaign server saves the whole
  world, and only the host has it.
  - **Guest's pause menu.** It used to open empty: on opening, the menu asks the save manager whether
    it may save, and only the answer fills the list; the save manager is made with the server, so the
    guest's game never answered. The guest's DLL now answers its own menu: all nine items show, and
    Save and Load are locked (a padlock; Save says "The game cannot save currently."). Checked on
    2026-12-07: Character Record, Inventory, Quest Map, Journal, Codex and Options open from the menu
    and Esc goes back to it; Exit to Menu takes the guest to the main menu and the host goes on with
    the companion back on AI.
  - **Server.** A guest's game could still ask the host's server to save or load: its quick save (F5)
    did reach it. The host's server now leaves out every save and load message a guest sends.
    Checked: F5 on the guest makes no save on the host.
- The guest's map and journal (since 2026-12-08). In single player these screens read state that the
  campaign's server keeps in the same process, so on the guest they showed the wrong things.
  - **Fog of war.** The server answers the map's request for a map's fog with a pointer into its own
    memory, sent as a plain number, so the guest's map showed striped garbage. The host's DLL now
    sends the fog's bytes, and the guest's DLL gives its map its own copy. Checked: the guest's map
    shows the same explored area as the host's.
  - **Journal.** Each entry's state (active, done) is in a table that the server fills, and a client
    keeps a list of the entries that their conditions hide. The guest had neither, so its journal
    listed other quests (Deep Roads, Forbidden Oasis). The host's DLL now sends both whenever they
    change. Checked: the guest's journal matches the host's, groups and quests (the Hinterlands: Master
    of Horses, Rifts on the Outskirts, Holding the Hinterlands) and the quests' tasks ("Fade rifts
    closed 0/2").
  - **Quests closed by a choice (since 2026-12-08).** A quest can also end because its "end"
    conditions came true, for example In Hushed Whispers once the player sided with the templars.
    The client keeps those quests in a second list, which the guest lacked: its world map listed In
    Hushed Whispers among the Hinterlands' quests (15 instead of 14) as still open. The host's DLL
    now sends that list too, and the guest's DLL keeps its own the same, also after a region change.
    Checked with a save from later in the game: the world map lists the same quests on both games (the
    Hinterlands 14, the Emerald Graves 9), and In Hushed Whispers is under Completed Quests on both.
  - **Map pins (since 2026-12-08).** The client keeps a state for each pin (shown, found), and a pin
    without one counts as shown, so the guest's map showed every pin. The host's DLL now sends its
    client's 1,612 pin states, and the guest's DLL puts them in its own map. Checked: the guest's map
    shows the same pins as the host's.
  - **Quest tracker and mini map (since 2026-12-08).** The HUD's parts that show the active quest and
    the mini map's pins start when the journal and the map announce themselves, which happens on the
    guest before its HUD exists. The guest's DLL announces them again once its HUD shows. It also turns
    on two switches that the host's level turns on: the journal "loaded" and the mini map "on" (copied
    from the host). Checked: the guest's HUD shows the host's active quest ("The Threat Remains") and
    the mini map shows the rift, the camp and the objective markers.
  - **Quest objectives on the map (since 2026-12-08).** Markers that the level's logic turns on and off
    (quest objectives, the "!" of a quest to take, arrows to objectives off the screen) are records
    every game has, which the host's level switches on. On the guest none was on. The host's DLL now
    sends its client's 161 records (shown or not, position, floor) whenever they change, and the
    guest's DLL copies them onto its own. A marker that follows something that moves changes every
    second; only a change in what shows makes the guest's map and mini map rebuild. Checked: the
    guest's local map and world map match the host's ("!", arrow, rifts). When the host made "Rifts on
    the Outskirts" the active quest, the guest's tracker, mini map and map followed.
  - **The sub-area's name (since 2026-12-08).** The local map shows the area the player is in under
    the region's name ("The Emerald Graves", "Gracevine"). The server's triggers that set it fire only
    for the host's player, so the guest's map showed no name. The guest's map now shows the host's,
    the party's area, as the game counts the party where its leader is. When the two players are
    apart, the guest sees the host's area.
  - **Region change and Codex (checked 2026-12-08, with a save from later in the game, in the Emerald
    Graves).** The Codex matches (Characters 18/56, the same cards). After the host travelled to the
    Hinterlands the guest followed, and its fog, pins, objective markers, quest tracker, mini map,
    world map and sub-area's name matched the host's again.
- No pause in co-op. While a guest is in the game, the server ignores requests to stop time (any
  player's menus), and each player's game no longer stops its own clock when a menu opens. Without
  the second part, whoever opened the menu then saw the other player's character frozen in its old
  place. The tactical camera still pauses the game for everyone.
- No "leash" for the guest. The level's logic teleports whoever strays some 20 to 30 m back near the
  leader. That still holds for the AI companions, but not for the character a guest controls.
- Both games receive the conversation, including the requests to load its assets. Only the host
  chooses dialogue and skips lines. The server normally waits for every client to finish before
  sending the stop message. At the bridge collapse a guest can remain on the loading screen and
  never report completion, leaving the entire party stuck. When the host finishes, Anchor removes
  the guests from that conversation's wait list. The game can then end the scene for everyone.
  - Checked on 2026-12-12 with the bridge save on build 922724. The first scene played on both
    clients and Cassandra followed the host. The guest showed a loading screen during the collapse
    and received the stop message when the host finished. Both players moved and fought, and the
    next conversation appeared on both screens. The guest tried to choose a line first. The story
    advanced only after the host chose.
- The other player's movement. Each client shows a character it does not control from the position
  samples the server sends. But the character a human controls was, on every client, in the mode
  where the physics moves by itself (field +0x380 of the observer's physics), and the other player's
  client ignored the samples: the character stood still in its old place. Each client's DLL puts
  those characters back in observed mode. Measured on 2026-12-05: less than 0.7 m apart while
  walking, both ways and after character switches.
- Region change (world map travel, loading a save). The host client's level loader shuts the
  campaign server down and makes another for the new level, and the guest drops with "Server
  shutdown". The guest's game does not go back to the menu: its DLL stays where it is (black
  screen), asks the host until the new level is up and connects from there, which shows the game's
  loading screen. Then it gets its character again, next to the host. The host answers "no campaign"
  from the server's shutdown until the new level's party exists. If nothing comes in a minute and a
  half, the guest goes back to the menu and waits there. Tested on 2026-12-06: Hinterlands → Haven →
  Hinterlands, including the party selection screen when leaving Haven.
  - **Joining without an available companion.** The host automatically looks for an empty party slot
    with a working character spawner once the level has settled and the guest's character has arrived.
    On the opening bridge of *The Wrath of Heaven* (build 922724), a returning guest appeared next to
    the host in slot 2. Both players could move, the host saw the guest move, and the slot was cleared
    after the guest disconnected.
  - **The first gate.** A second player entering the level used to restart the game mode's
    opening party setup and remove Cassandra. Only the host now starts that sequence. When
    Cassandra is the only story companion, the guest leaves her under AI control and uses a
    temporary slot. Tested on build 922724 with a returning guest. All three characters appeared
    together and the party passed the first gate. A sudden move of the host's character of more
    than 50 metres in one server update brings the guest along.
  - **Hubs (Haven, Skyhold), since 2026-12-10.** A hub dissolves the party: slots 1 to 3 keep no
    member and no fixed index, and the level never tells its party spawners to make anyone. The
    party still asks (`PartyManagerSpawnPlayerMessage`), but the level entity that hears it fires an
    event the hub's graph does not lead to the spawners. The guest used to connect and keep a black
    screen. Now the host's DLL gives a guest that brought its own character an empty slot. It sets the
    slot up as asked to spawn and sends the spawner of that index the level's "query" and "spawn"
    events itself. Each slot has two spawners: the one whose query outputs are wired to the graph's
    blueprint query. The guest's character is made with its body, face and build. The slot is put in
    the party's makeup (`+0x1E0`, which the hub leaves with the Inquisitor alone), so every client
    lists it: the face goes on, the HUD shows its portrait, and it wears the hub's casual clothes like
    the Inquisitor. Its member id is the companion's the guest last replaced (Varric, 8, by default;
    `ANCHOR_HUB_MEMBER` for tests). When the guest leaves, the party takes the character away and
    asks for the companion again; the DLL stops that request and empties the slot as the hub keeps
    it. On a level change the hub's slot is forgotten. Making the character while the hub's own
    characters were still being made stopped the host's game, so the DLL waits for the level to be up
    for 8 seconds. Checked on 2026-12-10 with a save in Skyhold: joining, leaving, joining again,
    Skyhold → Hinterlands (party selection) → Skyhold with the guest in.
- A guest that hangs or is force-closed: the server kept its connection forever, and the host's next
  region change or load stayed on the loading screen. Now, 25 seconds after the guest stops
  answering, the host's DLL closes that connection.
- Security (since 2026-12-08). The games' datagrams, the game's own packets and the DLLs', are
  sealed with ChaCha20-Poly1305 (RFC 8439, [Monocypher](https://monocypher.org) 4.0.2 in
  `native/vendor/`). The key comes from `ANCHOR_KEY` through Argon2id (16 MiB, 3 passes, about 25 ms
  at start). Each game seals with a key of its own, made from the shared key and a random 64-bit
  sender id, and numbers its datagrams; a receiver refuses a number it saw (a window of 2048). A
  datagram that does not open is dropped before the game or the DLL reads any of it, so whoever
  reaches the port without the passphrase can neither talk to the games' packet readers nor read the
  traffic. The format is in `native/mods/anchor/seal.h`. `anchor/seal.py` does the same in Python, and both
  are checked against one vector (`make -C native test`, `tests/test_seal.py`).
  - Before that, a single forged datagram could overflow the heap of either game: the checks on the
    pieces of the DLLs' transfers (faces, builds, backpack, journal, pins, fog) were done in 32 bits,
    and a length near 2^32 wrapped them. They are now done in 64 bits in one place
    (`native/mods/anchor/bounds.h`, tested with forged values in `native/tests/bounds_test.cpp`), a piece
    must be exactly what a sender makes, a guest takes the DLLs' datagrams from its host only, and
    the characters the games exchange must have a class, gender and race the creator makes.
  - What it does not do: players who have the passphrase trust each other (a guest can still send
    the host whatever its game sends). There is no key exchange or forward secrecy: anyone who learns
    the passphrase and recorded the traffic can read it. Choose a passphrase that is hard to guess.
- Real networks (measured on 2026-12-08, on one machine through the test aid below).
  - Datagram sizes: the game's packets are at most 1,600 bytes (1,633 sealed), whatever the frame
    size: 4,096 bytes is a frame's budget, which the engine splits into packets. Only a few dozen
    packets go over 1,472 bytes (one Ethernet frame) and travel as two IP fragments, all while the
    guest gets the world when it joins; afterwards they stay under 300 bytes. Host to guest is about
    60 datagrams a second, guest to host 30. The engine has no setting for its packet size.
  - With 2% loss and 30 ms +- 10 ms each way, the guest joins as fast as without (14 s) and gets
    everything. With 5% loss, 80 ms +- 30 ms and 1% duplicates, it joins in 36 s, and the journal, map
    pins, quest markers, backpack and faces come whole.
  - Found that way and fixed: the journal and map snapshots were dropped without a word when they came
    before the level's journal and map existed (a slow network makes them come during the load); they
    now wait. The first replay window (64) refused a third of the game's packets under jitter.
  - Jitter costs a lot: the engine counts a packet that comes out of order as lost and sends its
    content again. Under 80 ms +- 30 ms without any loss, the host counted 59% of its ghost packets
    to the guest as lost. Things still arrive, later. A short reorder buffer in the DLL (the sealed
    datagrams are numbered) would hand them to the game in order: not done yet.
  - The test aid: `ANCHOR_NETEM="loss=5,delay=80,jitter=30,dup=1"` on a game makes its outgoing
    datagrams go through a simulated network (lost %, delay ms +- jitter ms, so also out of order,
    sent twice %). Set it on both games for both directions. Testing between two machines on a real
    network is still to do.
- Do not use `ANCHOR=join` with the official multiplayer: it replaces the online service's sockets.
- The log is in the game folder, under `mods/Anchor/`: `anchor-host.log` or `anchor-join.log`.
  `mods/loader.log` says which mods the loader loaded.
