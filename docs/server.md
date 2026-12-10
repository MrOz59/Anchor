# How the campaign server works

What we know about the Frostbite server inside Dragon Age: Inquisition (patch 11), in order to change
it. Addresses are for the patch 11 executable. Updated 2026-12-07.

## Overview

The campaign runs a full Frostbite server inside the game's own process, next to the client. It is
the same architecture as the multiplayer, and as Kyber, which turns the Star Wars Battlefront II
client into a dedicated server. Client and server talk over a connection; in a single-player game it
uses "memory sockets", which our DLL replaces with real UDP sockets.

The world's state goes from the server to the clients almost entirely through **entity
replication** ("ghosts"). **Messages** are few and carry notices and requests (party, sub-levels,
screens). The game logic (AI, combat, party, quests) runs on the server; the client draws the ghosts,
reads input and predicts its own character's movement.

## Main parts

| Part | Where | What it holds |
| --- | --- | --- |
| `ServerGameContext` | pointer at `0x142A521E0`, made by `0x143B54F7B` | +0x08 message manager, +0x60 `ServerPlayerManager`, +0x68 `ServerPeer` |
| `ServerPlayerManager` | context +0x60 | player list at +0x260/+0x268 |
| `ServerPeer` | context +0x68 | connections at +0x3AA0/+0x3AA8 |
| Server | holder +0x48; server table `0x141FADF38` | made by `0x143B54ECB`, constructor `0x143B51E6A` |
| Server holder | table `0x141D5E420` | entry 0 (`0x142EDFC24` → `0x142EDFC73`) fills the `ServerSpawnInfo` and makes the server; `0x142ED6F58`/`0x142ED6FD9` stop it |
| Player (`ServerPlayer`) | the `ServerPlayerManager`'s list | +0x13A8 is AI, +0x1488 character |

In Kyber's SDK (SWBF2, a newer Frostbite) the context has the same fields at slightly different
offsets (+0x10, +0x58, +0x60). The class names and organization carry over.

### `ServerSpawnInfo`

The options the server is made with. It changes with each level loaded (the main menu has a server
too). It is filled by `0x1439A74E1`, a method of the client object (`this` below), and the layout is
Kyber's:

| Offset | Field | Source in DAI | Campaign |
| --- | --- | --- | --- |
| +0x18 | level setup | client +0x368 | |
| +0x20 | tick frequency | | 30 |
| +0x24 | `isSinglePlayer` | the client's game type (+0x3F4) is 0 or 2 | **1** |
| +0x25 | `isLocalHost` | client +0x3FD | **1** |
| +0x26 | `isDedicated` | | 0 |
| +0x27 | `isEncrypted` | | 0 |
| +0x28 | `isCoop` | client +0x3FE | 0 |
| +0x29 | `isMenu` | the level description's `IsMenu` | 0 (1 on the main menu) |

The server constructor keeps `isSinglePlayer` at `server+0x63` and `isDedicated` at `server+0x64`.
So the campaign's server is made "single player" and "local host", which are exactly the options
Kyber turns off for a server other machines join. `LevelDescription` (the level's data) also has an
`IsCoop` field: a level declares whether it is a co-op level.

Experiments: `ANCHOR_SPAWN_FLAGS="24=0,25=0,28=1"` changes those bytes before a (non-menu) server
is made; `ANCHOR_PAPERDOLL_NATIVE=1` leaves the paperdoll screens entirely to the game. Results on
2026-12-07:

- **`isSinglePlayer` = 0.** The host alone loads and plays the campaign (party, HUD, quests, Inventory,
  pause menu), but the pause menu shows "Power 0". A guest that joins crashes, twice out of two, in a
  hash map lookup on its client (`0x1434059A3`), right after the host's character data reaches it.
- **`isLocalHost` = 0** (what Kyber does). The host crashes while the level loads (a null pointer at
  `0x1433418BD`, as the sub-levels' entities are made). In DAI the host's own client runs in the
  server's process, so this option has to stay on.
- **`isCoop` = 1.** Everything loads and the guest joins, but the paperdoll stays single player: the
  guest's request takes over the host's screen (the host's camera goes to the preview stage), the
  guest is shown the host's character, and once the host opens its own screen both wait forever.

So the per-player paperdoll of DAI's multiplayer is not switched on by `isCoop`.

### Client game type, and a campaign server in multiplayer mode

The client object (table `0x141DF4D10`) holds the game type at +0x3F4 (`ClientGameType`:
`SinglePlayer` 0, `Hosted` 1, `MpTutorial` 2, `Joined` 3), plus `isLocalHost` (+0x3FD) and `isCoop`
(+0x3FE). `0x1439A176E` sets them when a level is started: single player (type 0, local host, with the
save's data), hosted multiplayer (type 1, no save data) or joining a server (type 3). In our co-op the
host's client is `SinglePlayer` and a guest's client is `Joined`, as in multiplayer.

`isSinglePlayer` also picks the packet encoding: the `ServerPeer` constructor (`0x143B605D9`, called
from `0x143B5CBD2` with the server's `isSinglePlayer` as its first option) sets the process-wide byte at
`0x1429067C0` from it (plain values for a single-player server, the compact encoding of the official
multiplayer otherwise). That is why a guest takes the host's encoding.

Running the campaign's server with `isSinglePlayer` off (`ANCHOR_SPAWN_FLAGS=24=0`), step by step on
2026-12-07:

1. The guest crashed on the first plot flag change (`PlotPlotFlagValueUpdateMessageBase`, category
   `Plot`): a single-player server keeps the plot flags to itself, a multiplayer one sends them to every
   client. On the guest a plot watcher object (live table `0x141E5E250`) had been destroyed but was
   still registered with the client's plot listener, and the change called into it. The DLL now
   disarms such registrations on a guest before each flag change (see `watch_plot_flags`).
2. Then the guest disconnected (reason 6): the server spoke the compact encoding and the guest forced
   the plain one, so it misread the ghost stream ("change ghost 8128 (not known here)"). With
   `ANCHOR_ENCODING=compact` on the guest, it joins and plays.
3. With both, the guest joins a multiplayer-mode campaign server (HUD, party, its own character). Its
   HUD still shows no quest and no map markers. The paperdoll does not become per player: with
   `ANCHOR_PAPERDOLL_NATIVE=1` the guest's screen shows the host's character. (The host's stalls in
   this mode had the event sync cause described below and are gone.)

## Messages

- **Layout:** +0x08 category, +0x0C type. In network messages, +0x28 is the sender's connection.
- **Names:** the type is the djb2-xor hash (h = h·33 ^ byte, starting at 5381) of the full class name.
  For example, `PaperdollSpawnPaperdollMessage` = `A459F355`. The category is the hash of the name's
  leading words (`Paperdoll` = `38E42778`). Entity events too (`Spawn` = `0DC320DE`, `OnSpawned` =
  `C2311CDE`). The game has 958 message classes.
- **Direction:** method +0x10 of each message's table says where it goes: `0x144EA9757` → 1, server to
  clients (132 types); `0x144E808D0` → 2, client to server (154 types); the rest are local (0). The
  send-to-all loop (`0x143B69BDE`) asks it for each connection, and a client also asks it for the
  messages it receives.
- **Dispatch:** each side has a manager (context +0x08). It keeps a tree by category (+0x88) and calls
  entry 0 of each listener's table (`0x14304B805`).

### What a campaign session sends

Measured on 2026-12-07: loading the save, the guest joining, and the host opening the Inventory once.

- **Server → clients:**
  - sub-levels: names (`SubLevelToClientSubLevelName`, most of it), load and unload requests;
  - party: `PartyManagerSpawnedPartyMember`, `PartyMakeup`, `AllPartyMembersSpawned`,
    `PartyMemberSelected`, `PartyMemberSwitchingChanged`, `RemovedPartyMember`;
  - network: `NetworkSettings`, `NetworkTimeSync`, `NetworkLoadLevel`, `NetworkScreenFade`,
    `NetworkOnPlayerSpawned`, `NetworkFirstPlayerEntered`;
  - UI: `UIExpPtsUpdate`, `UITrySendingAllNotifications`, `UINetworkPlayerConnect`;
  - others: achievements, save metrics, missions, paperdoll answers.
- **Client → server:**
  - sub-levels: `SubLevelFromClientSubLevelLoaded` (most of it) and `RequestBundleBaseline`;
  - creature: `ClientCreatureTargetChanged`, `ClientCreatureTeleportComplete`;
  - joining and loading: `NetworkCreatePlayer`, `NetworkLevelLoadedAck`,
    `LevelEventClientStreamingReady`, `LoadGameBeginLoad`, `SaveGameListUpdated`;
  - the paperdoll requests.

Character sheet changes (behaviors, abilities, equipping) are client-to-server messages too
(`BWTacticalBrainSetCharacterBehaviorMessage`, `BWAbilitiesPurchaseAbilityMessage`,
`ItemsEquipMessage`…).

## Ghosts (replication)

There are only 13 classes (table at `0x142A6E1C8`):

- entities: `EntityGhost`, `EntityOwner`, `BlueprintOwner`, `SubLevel`, `ReferenceObjectGhost`;
- players: `PlayerGhost`, `PlayerManagerGhost`, `PlayerViewGhost`;
- systems: `ConversationQueueGhost`, `CraftingManagerGhost`, `DebrisManagerGhost`;
- others: `ClientToServerInfoGhost` and `TestBandwidthGhost`.

Every replicated entity (creatures, triggers, the paperdoll scene…) goes through `EntityGhost`, with
the entity's own network state. Each connection has a set of "stream managers" (ghosts, messages and
so on) that share each packet. Kyber describes their interface (`IStreamManager`: process a received
packet, write a packet, packet delivery status) and adds a manager of its own to each connection
(`onInitManagers` → `StreamManagerEngine::addManager`). That is the alternative to our side
channel, with the engine's own reliable delivery.

What the DLL already changes in this layer: it fixes the guest's packet encoding and raises its frame
size, so that the campaign's large ghosts fit.

- **Packets and frames.** A packet is at most about 1,600 bytes (a memory socket holds 0x642), whatever
  the frame size: `MaxServerFrameSize` (4,096) is what one frame may carry, split into packets.
  `NetworkSettings` has no packet size to lower.
- **Out of order is lost.** Each packet's fate goes back to its ghost manager (delivered 1, lost 0,
  forgotten 2; `kGhostManagerFate`). A packet that comes after a later one counts as lost, and its
  content is sent again: under 80 ms +- 30 ms of jitter without any loss, 59% of the host's ghost
  packets to a guest counted as lost (2026-12-08, `ANCHOR_NETEM`). On a LAN without jitter, none.

## Sub-levels

Parts of a level (and scenes such as the paperdoll's) are sub-levels. The server asks every client to
load them (`SubLevelToClientLoadRequests`) and waits for each one's confirmation
(`SubLevelFromClientSubLevelLoaded`). Opening the Inventory, the host loads the other members'
preview characters this way, and unloads everything when it closes.

## Event syncs

An event sync (`EventSyncEntity`) is how a level's logic waits for its clients: the server sends the
event to the clients, and fires the entity's output when a client answers that the event reached it
(`EventSyncReachedClientMessage`, category `EventSync` = `F65C75AE`; +0x28 the sender's connection,
+0x40 data, +0x48 the entity's ghost reference, +0x58 bus). The server's listener (table `0x141FB3AD0`,
entry `0x143B7F639`) looks the sync up by entity, bus and data and fires it **once for each client
that answers**. The campaign's content expects one client: with a guest, outputs fired twice (a guest's
join alone answers some 30 of them). The host's DLL ignores its guests' answers, so each event fires
once, on the host's own answer, as in single player. Kyber filters event syncs from clients too (it
fetches a blacklist of event names from its backend).

## Paperdoll (Character Record and Inventory)

- The server has four record managers, one per screen type.
- The scene's entity (table `0x141E45F30`, entry 5 = `0x143367E7C`) starts a record manager on the
  event "Start" (`0x14336CE03`: it keeps the `ServerCharacterPaperdollEntity`, clears the shown place,
  rebuilds the entries from the party and shows the party leader, which sends
  `PaperdollPreCharacterChangedMessage`) and stops it on "Stop". "Start" comes from an event sync.
- The manager then asks the `ServerCharacterPaperdollEntity` for each character ("Spawn"); the
  character is made on a stage (y ≈ −50), driven by a temporary AI player (`ServerPlayerChangedCharacter`,
  `EnterEntry`, `SwitchTeam`, sometimes released right away), and "OnSpawned" comes back to the
  manager's entity (table `0x141E46370`, entry 5 = `0x143367F0D`), which puts it in the pool (state 3).
  The screen is ready once the shown character's ghost is acknowledged on the first human's connection.
- **The stall, solved.** With a guest, "Start" fired twice (one event sync answer from each client).
  When the second one came after the first character was made, it reset the manager: the character
  was dropped, a new one was asked for, and it never came, so the host's screen waited forever.
  Ignoring the guests' event sync answers fixed it: 9 of 9 sessions without a stall (it stalled in
  about 3 of 4 before), with the server in either mode and with or without the guest using its own
  screen first.
- **Which body a preview gets.** The manager's scene entity (`+0x148`) sends "Spawn" with the
  member id and the pool slot in its cells (`0x14336EE24`). Each of the scene's spawners (table
  `0x141E46370`) has a graph of its own with a `BWPartyMemberBlueprintQueryEntity` (table
  `0x141E0C170`, event `D27BC17E`). The query reads PartyMemberID, ClassID, GenderID and RaceID, and
  the realm's party finds the matching `CharacterBlueprintBundle`. The spawner then makes that
  character's `PaperdollCharacter` (for example `..._inquisitor_male_human_paperdoll`). The party
  spawners' graphs have the same kind of query. The host's DLL keeps the scene's spawners (their init
  and deinit methods). When a query in one of their graphs asks for the member of a slot that wears a
  guest's character, the DLL answers it as member 0 with the guest's class, gender and race, so the
  preview is the guest's body. The client puts the guest's face on it, as on the world character.
- **The stage.** The previews stand at about (0, −50, 0) in the Hinterlands, in a dark scene with
  fog. That scene is part of the level, so a guest's game has it too. The data's `PaperdollTransform`
  is relative, so the guest cannot read the stage's place from it.
- **What did not work for the guest's preview.** Moving the guest's own character to the stage in its
  own game only, through its physics character, also moves it on the server. The client sends its
  position, so the level's safety logic teleported the body back and the screen closed. The guest
  dims its world instead (the fade manager's screen channel, `+0x34`).
- Field details: the reverse-engineering notes.

## Saving and loading

The save system belongs to the server side: the save manager (table `0x141E79020`, listener
`0x14349E5A2`) is made with the server, and the server's save entity listener (`0x143C0559B`, table
`0x141FCE3E0`) runs saves and loads. A guest's game has neither.

- **"Can I save?"** Menus ask with `SaveGameClientRequestCanSaveMessage` (category `SaveGame` =
  `39AD472A`, type `3EE85564`, +0x28 request id). It is a local message: it never crosses the network.
  The save manager answers with `SaveGameServerReplyRequestCanSaveMessage` (`394396AA`, +0x28 the same
  id, +0x2C reason: 0 none, 1 unspecified, 2 save or load in progress, 3 player dead, 4 in combat,
  5 paused).
- **The PC pause menu** is the system menu (`UISystemMenuScreenAsset`, flow `GLO_SystemMenu`; elements
  `UISystemMenuListData` {DisplayString, Description, Id, Locks, SinglePlayerOnly}), run by the
  component `UIMenuOptionsComp` (table `0x141E89290`). On opening (UI event `7C623AC8`) it asks "can I
  save?" (id kept at +0x2F0) and **builds its list only when the answer comes**: its listener (+0xD0,
  table `0x141E89308`, `0x1434EE801`) keeps the reason at +0x2F4 and queues the builder (`0x1434F0544`
  → `0x1434F3D76`). The builder leaves out the SinglePlayerOnly elements when `0x1430CBA6A` says the
  game is multiplayer (it does not, on host or guest), and locks an element when one of its locks
  matches the reason (`0x1434E9F0E`; lock reasons 1 SaveLoadInProgress … 7 UnspecifiedReason; Save has
  six locks, Load one, "save or load in progress"). Without the answer a guest's menu stayed empty.
  The guest's DLL answers its own menu with reason 2, which locks both Save and Load, and changes that
  lock's text in its copy of the asset (Save: string `0x43B06`, "The game cannot save currently.";
  Load: none).
- **The radial hero menu** (`UIHeroMenuScreenAsset`, screen table `0x141EB0190`, builder `0x14359455B`,
  listener at +0x2D0 = `0x143597A38`) asks the same way. It is not the PC menu (no instance exists while
  the PC menu is open); the guest's DLL answers it too.
- **Death screen** (`GLO_Death`: Resume, Load, Quit). It builds its list at once; Resume and Load are
  enabled only after a `SaveGameServerReplyRequestCanLoadMessage`, which a guest never gets, so on a
  guest they should stay disabled (read from the code; not seen in a game yet).
- **The server side.** `SaveGameBeginSaveFromUIMessage`, `SaveGameBeginSaveMessage`,
  `SaveGameListUpdatedMessage` and `LoadGameBeginLoadMessage` go from client to server. A guest's quick
  save (F5) sent `SaveGameBeginSaveFromUIMessage` to the host's server, which would have saved the
  host's game. The host's DLL makes both save listeners leave out every `SaveGame` and `LoadGame`
  message whose sender (+0x28) is a guest's connection (the same check as for event syncs).

## Single-player state the client reads directly (map, journal, plot)

In single player, client and server share a process, and several screens read server state directly.
A guest's game has no such server, so these come up empty or wrong:

- **Map fog.** `BWMapFogDataRequestedMessage` (to the server) gets `BWMapFogDataSentMessage`: +0x40
  map id, +0x44 compressed flag, +0x48 a pointer to the fog's bytes. Its network write
  (`0x144B41858`) sends the pointer as a 64-bit number.
  - **Where the server keeps fog:** the map manager `[0x14295E288]`, listener at +0x98 (entry
    `0x141E44B70`). Its fog tree is at manager +0x538 (node key +0x18 map id; record +0x20: u8
    compressed, u32 size at +4, bytes at +0x10).
  - **Pins:** the same manager keeps discovered pins at +0x450 and explored ones at +0x480.
  - **What the DLLs do:** the host sends the fog's bytes (kinds 16/17, PackBits); the guest holds the
    answer (client listener entry `0x141E73D90`) until its copy is complete.
- **Journal.** Entry states live in a process-wide table: `[0x142A7CBC0]` entries of 0x18 bytes, +8
  the name hash, +0x14 the client state bits, +0x10..+0x13 the server's. The table is the same in
  every game.
  - **Hidden entries:** the client journal `[0x142A7CAC0]` keeps the entries their conditions hide in
    a tree at +0x3A0. The "shown on this client" method (`0x143F20096`) is used by six class tables.
  - **Closed entries:** an entry's second condition list (+0x50) closes it ("end" conditions: In
    Hushed Whispers once the player sided with the templars). `0x143F201C3(entry, realm)` evaluates
    the list on the server (realm 1) and, on a client, looks the entry up in a second tree of the
    client journal at +0x3D0 (root +0x3E0, size +0x3E8, allocator +0x3F0; key = the entry's address).
    A closed quest counts as finished (`0x143F1FD0C`, which otherwise checks every task's state bits),
    and the world map's quest list for a region (`0x14348ED1D`) leaves it out.
  - **Entry objects by id:** `[0x142A7CB80]` to `[0x142A7CB88]`, 0x18-byte rows {+0 the entry
    object, +8 its u32 id}, found by id through 101 buckets at `[0x142A7CB60]` (`0x143F21E83`). 1,988
    rows, the same ids in every game.
  - **Server journal:** `[0x142A7CA90]` exists only where the server runs.
  - **Network messages:** only set/request the active quest and mark-as-read.
  - **What the DLLs do:** the host sends states, the hidden list (entry keys) and the closed list
    (entry ids) (kinds 18/19, a generic `Mirror`). The guest writes the states, answers the hook from
    the hidden list, and keeps its closed tree the same as the host's with the game's EASTL insert
    (`0x142FDC766`) and erase (`0x142FDC341`, then free `0x1430040AB(allocator, node, 0x20)`), checking
    it every second because a level change brings a new client journal.
- **Plot flags.** The client keeps two plot objects:
  - `[0x142AC8D98]` (table `0x142099730`) exists only with a server. It registers on the server's
    message manager (Plot, ServerPlayer), answers clients' `PlotAddPlotFlagListener` /
    `PlotGetPlotFlagValue`, and answers flag queries from a tree of true flags (+0x60).
  - `[0x142AC8D70]` is the networked cache that server updates (`3B8C8CAD`) fill. A guest's cache had
    the same 864 entries as the host's.
  - The condition evaluator `0x14404B222` uses the cache only with a context argument, otherwise the
    first object, which is null on a guest. The map's pin conditions pass a context (`0x14348958F`).
- **Journal entry identity.** A journal entry object holds no hash: the state table's records point
  at separate text nodes (+4 the hash). Across games the DLL names an entry object by its title's
  string id (+0x28) and its first text hash (+0x30).
- **Map pins on the client.** Map managers by realm live at `[0x14295E280 + realm * 8]`. The client's
  keeps a map from pin id to a u32 of state bits at +0x300 (anchor +0x308, root +0x318, size +0x320,
  allocator +0x328; node key +0x18, value +0x1C; lookup `0x143483335`). Byte +0x330 means "ready".
  - The pin classes' methods (tables from `0x141EA6390`) answer for realm 0 from that map. A pin
    without a state counts as shown, so a guest's map showed every pin.
  - **What the DLLs do:** the host sends its client's states (kinds 20/21). The guest inserts them with
    the game's own allocator (`0x143003BE5`) and tree insert (`0x142FDC766`).
- **HUD quest tracker and mini map.** UI components register with the client journal and map manager
  when those post their "created" messages (`JournalSystemEntityCreatedMessage`, poster
  `0x143F25267`; `BWMapManagerCreatedMessage`, maker `0x144B2B474`). On a guest that happens before
  its HUD exists, so the guest's DLL posts them again once the HUD shows.
  - **Quest tracker:** `UIHUDQuestNotificationComp` (table `0x141E6AB20`) waits for the client
    journal's byte +0x410 ("loaded").
  - **Mini map:** `UIRadarComp` (table `0x141E93B30`) rebuilds its pins (`0x143533180`) only while its
    byte +0x111 is set ("mini map on"). The DLL copies +0x110 and +0x111 from the host and marks the
    mini map for a rebuild (+0x220, +0x221).
- **Dynamic pins (quest objectives, "!", off-screen arrows).** The client map manager keeps them per
  map in a tree at +0x38 (node key +0x18 the map's GUID, records from +0x28 to +0x30).
  - **Record (0x40 bytes):** +0 asset, +8 GUID, +0x20 position, +0x30 floor, +0x34 flags (bit 0
    shown, bit 4 gone, bit 5 floor to work out (`0x1434909D9`), bits 7-8 realm).
  - **Who reads them:** the map screen's builder (`0x1435DA795`) collects the shown ones with
    `0x1434895E9`. It numbers them from 1,000,000 in its own list (+0x518).
  - **What the DLLs do:** every game has the same records, but only the host's level switches them on.
    The host sends them (kinds 22/23); the guest copies them by GUID, keeping its realm bits.
- **The local map's sub-area name.** `UIMapCompData` +0x5DC holds the string id shown under the
  region's name. The UI's component data by type: `0x143A172E0()`, then its method at +0x1A8 (type
  `0x142D92CA0`, 1).
  - **Who writes it:** sub-area entities (`ClientBWMapProxyEntity`, table `0x141E5B4D0`, client only;
    data `BWMapProxyEntityData.RegionStringID` +0x20). Their event handler (slot 5) stores the id on
    event `D44B5578` and clears it on `D9AC3E63`. Events `4B93EDD9`/`BF8A59AC` count up/down at
    `UIMapCompData` +0x62D, `0CE61B2F`/`080DCE3A` set/clear bit 1 of +0x62E.
  - **Where the events come from:** the server, as player events: `NetworkLogicFirePlayerEventMessage`
    (`5E4A62AC`, category `6FB72295`, built by `0x144BE078F` from `0x143B7A5C9`; +0x40 event indexes,
    +0x48 the player's id, +0x50 the client entity), handled by the client listener `0x143A68857`
    (table `0x141F8A170`). Every client gets every player's events. The sub-area triggers fire for
    the host's player only (checked 2026-12-08: none for the guest's player id).
  - **What the DLLs do:** the host sends its id with the pins (kinds 20/21); the guest writes it.

## The party's backpack

- **Where it lives.** Each human server player has an inventory (`BWInventory`, server class table
  `0x141E3B3B0`) at `[player + [0x142655070] + 0x38]`. The first human's (the host's, `0x143BA4171`)
  holds the party's items; loot, stores and the storage chest use that one. A guest's player gets its
  own, empty one. Items sit in an EASTL tree keyed by item id (`item + 0x2C`); the client keeps the same
  ids.
- **How a client gets it.** Changes queue 8-byte operations `{type, id}` at `+0xB0` (1 added or
  changed, 2 removed, 3 clear). Method 0 (`0x14334748B`) writes them into a bit stream (3-bit type, then
  the item as the network writes it, `0x1432633D0`) and empties the queue. That stream goes through a
  per-player replication channel (`0x1430D2105`) that reaches only the host's own client, whose
  backpack (client class `0x141E3B360`, at `[local player + [0x1426577D0] + 0x30]`) reads it with
  method 1 (`0x143343AD5`). A guest got nothing: 0/60. Pointing a guest's player at the party's
  inventory does not help, because only the host's channel writes it.
- **What the DLL does.** On the server's thread, every second while a guest plays, the host's DLL
  writes each item with the game's operation writer (`0x14333922F`) into a bit stream of its own (object
  from `0x14303A16D`, writer at `+0x80`, buffer from `0x14303EC30`). The records make a snapshot,
  versioned and sent over the side channel (`kAskBackpack`/`kBackpack`, pulled by the guest piece by
  piece). On its game's thread, the guest's DLL reads only the differences into its own backpack:
  a removal for each id that is gone, and the record of each item that is new or changed. Operation 1
  replaces the item with that id. Items are reference counted, so an open screen keeps working.
- **Requests.** The server's item manager (listener table `0x141DFD4B0`, `0x14325CA0F`) finds items in
  the sending player's inventory (`0x14333D9D0`). While it handles a guest's message, the DLL points that
  guest's player at the party's backpack, then puts the guest's own back.
- **Plot conditions on a guest.** The client's plot manager (`[0x142AC8D98]`) is null on a guest. The
  Inventory screen evaluates `InventoryConfiguration.DisableEquip` (`+0x58`) for an equippable item, which
  crashed the guest. The guest's DLL sets that condition's kind to 0, which the evaluator (`0x14404B222`)
  takes as "flag unset". Other plot conditions on guest screens may need the same.

## Following Kyber's model

Kyber is the reference for how this DLL is organized and how it changes the server: an SDK of named
engine classes, a hook manager, server and client modules, engine flows (server construction,
player join through `NetworkCreatePlayerMessage`, level loading) and an in-connection stream manager
for custom data. One adaptation: Kyber installs inline hooks (safetyhook) on functions, but DAI's
protected code rewrites bytes inside its own code section, so this DLL hooks by replacing entries of
method tables, which are data.

## Tools

- `python tools/re/names.py HASH…` names a hash; `--log FILE` annotates a whole log.
- `ANCHOR_TRAFFIC=1` (in the game's environment) turns on the DLL's traffic log. Each message type is
  logged the first 30 times, then counted and logged every 30 s. The list of types comes from
  `tools/re/traffic_tables.py` (which writes `native/mods/anchor/traffic_tables.h`).
- With `ANCHOR_TRACE`, the DLL logs each server's `ServerSpawnInfo` and first bytes when it is made,
  the paperdoll entities' events (with the call chain of each "Start") and, after each step of the party
  update, any change of the busy record manager's pool.
- A crash on either side logs the exact call chain as far as the unwind data goes, and the message
  being dispatched if there is one. Hardware breakpoints (debug registers) hang the game: do not use them.

## Outside sources

- **Kyber** (SWBF2, open source, GPL-3): <https://github.com/ArmchairDevelopers/Kyber>. A read-only copy is
  in `build/research/kyber`. The most useful files:
  - `Module/Source/Core/Server.cpp`: server construction, player join, level load, message logging;
  - `Module/Public/SDK/SDK.h`: context, peer, connection, player and message layouts;
  - `Module/Public/Network/StreamManager.h`: streams;
  - `Module/Public/SDK/Fb/`: types generated from the engine's reflection.
- **Project CODA** (Anthem, BioWare on Frostbite): <https://projectcoda.gg/>. They rebuilt the server and
  the online services. Their code is not published yet; they ask for Frostbite networking help on
  their Discord.
- **PocketRelay / Pocket Ark** (Mass Effect 3 / Andromeda): they emulate only Blaze, EA's login and
  matchmaking backend, not the game server.

## Open questions

1. Where the code branches on `isSinglePlayer` (`server+0x63`). The "single player" rules may come
   from there: the paperdoll, the "first human", the pause.
2. What else the guest needs for quests and map markers once plot flags reach it.
3. Whether other event syncs should count a guest's answer (none known so far: the guests' answers are
   logged, with data and bus, when they are ignored).
4. Whether to replace the side channel with a stream manager inside the connection, as Kyber does.
