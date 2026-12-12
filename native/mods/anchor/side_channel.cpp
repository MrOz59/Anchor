// The DLLs' own channel: datagrams marked with kSideMagic on the game's UDP socket, taken out
// before the game reads them. Transfers in pieces, versioned snapshots (Mirror), and the
// dispatch of each kind of datagram.

#include "side_channel.h"
#include "secure.h"
#include "join.h"
#include "backpack.h"
#include "characters.h"
#include "fog.h"
#include "journal.h"
#include "log.h"
#include "map.h"
#include "ui.h"

namespace anchor {

// Datagrams of the DLLs' own travel on the game's UDP sockets, marked so that the receiving DLL takes
// them out before the game sees them (a game packet starts with a packed header, never with this).

// Up to 8 pieces from the one the other side asks for.
static void send_pieces(SOCKET udp, const sockaddr_in& to, SideKind kind, const Blob& blob, uint32_t first) {
    char datagram[9 + 12 + kFaceChunk];
    memcpy(datagram, kSideMagic, 8);
    datagram[8] = kind;
    uint32_t pieces = (blob.size + kFaceChunk - 1) / kFaceChunk;
    for (uint32_t piece = first; piece < first + 8 && (piece < pieces || (pieces == 0 && piece == 0)); piece++) {
        uint32_t offset = piece * kFaceChunk;
        uint32_t length = blob.size - offset < kFaceChunk ? blob.size - offset : kFaceChunk;
        memcpy(datagram + 9, &blob.size, 4);
        memcpy(datagram + 13, &offset, 4);
        memcpy(datagram + 17, &length, 4);
        if (length) memcpy(datagram + 21, blob.data + offset, length);
        send_sealed(udp, datagram, 21 + length, to);
    }
}

// One piece of the other side's face. True when it completed the blob.
static bool receive_piece(Blob& blob, const char* data, int size) {
    if (blob.ready || size < 12) return false;
    uint32_t total, offset, length;
    memcpy(&total, data, 4);
    memcpy(&offset, data + 4, 4);
    memcpy(&length, data + 8, 4);
    if (!piece_fits(total, offset, length, size - 12, kFaceChunk, kFaceMax)) return false;
    if (!blob.data) {
        blob.data = (char*)malloc(total ? total : 1);
        if (!blob.data) return false;
        blob.size = total;
        memset(blob.pieces, 0, sizeof blob.pieces);
    }
    if (total != blob.size) return false;
    memcpy(blob.data + offset, data + 12, length);
    blob.pieces[offset / kFaceChunk] = 1;
    uint32_t pieces = (total + kFaceChunk - 1) / kFaceChunk;
    for (uint32_t i = 0; i < pieces; i++)
        if (!blob.pieces[i]) return false;
    blob.ready = true;
    return true;
}

uint32_t first_missing(const Blob& blob) {
    if (blob.ready) return kNothingMissing;
    if (!blob.data) return 0;
    uint32_t pieces = (blob.size + kFaceChunk - 1) / kFaceChunk, first = 0;
    while (first < pieces && blob.pieces[first]) first++;
    return first;
}

void send_ask(SOCKET udp, const sockaddr_in& to, SideKind kind, uint32_t first) {
    char ask[13];
    memcpy(ask, kSideMagic, 8);
    ask[8] = kind;
    memcpy(ask + 9, &first, 4);
    send_sealed(udp, ask, sizeof ask, to);
}

// Asks for the first piece still missing, at most every 30 ms.
void ask_pieces(SOCKET udp, const sockaddr_in& to, SideKind kind, Blob& blob) {
    ULONGLONG now = GetTickCount64();
    if (blob.ready || now < blob.asked + 30) return;
    blob.asked = now;
    send_ask(udp, to, kind, first_missing(blob));
}
PeerHud g_peer_huds[8];
int g_peer_hud_count = 0;

// Host: a new snapshot (the mirror takes `data`); the version changes only when the bytes do. Call
// with g_lock held. True when it changed.
bool mirror_offer(Mirror& mirror, char* data, uint32_t size) {
    Backpack& sending = mirror.sending;
    if (sending.ready && sending.size == size && memcmp(sending.data, data, size) == 0) {
        free(data);
        return false;
    }
    free(sending.data);
    sending.data = data;
    sending.size = size;
    sending.version++;
    sending.ready = true;
    return true;
}

// Host: up to 8 pieces from `first`. Call with g_lock held.
static void mirror_send(SOCKET udp, const sockaddr_in& to, Mirror& mirror, uint32_t first) {
    const Backpack& sending = mirror.sending;
    char datagram[9 + 16 + kBackpackChunk];
    memcpy(datagram, kSideMagic, 8);
    datagram[8] = mirror.answer;
    uint32_t pieces = (sending.size + kBackpackChunk - 1) / kBackpackChunk;
    for (uint32_t piece = first; piece < first + 8 && (piece < pieces || (!pieces && piece == 0)); piece++) {
        uint32_t offset = piece * kBackpackChunk;
        uint32_t length = sending.size - offset < kBackpackChunk ? sending.size - offset : kBackpackChunk;
        uint32_t head[4] = {sending.version, sending.size, offset, length};
        memcpy(datagram + 9, head, sizeof head);
        memcpy(datagram + 25, sending.data + offset, length);
        send_sealed(udp, datagram, 25 + length, to);
    }
}

// Host: a guest's ask (u32 version it has, u32 version it is receiving, u32 first piece it misses).
static void mirror_answer(SOCKET udp, const sockaddr_in& from, Mirror& mirror, const char* body, int size) {
    if (size < 12 || !mirror.sending.ready) return;
    uint32_t values[3];
    memcpy(values, body, sizeof values);
    if (mirror.sending.version != values[0]) mirror_send(udp, from, mirror, values[1] == mirror.sending.version ? values[2] : 0);
}

// Guest: one piece; a snapshot that completes waits for the game's thread. Call with g_lock held.
static void mirror_receive(Mirror& mirror, const char* body, int size) {
    uint32_t head[4];
    if (size < (int)sizeof head) return;
    memcpy(head, body, sizeof head);
    uint32_t version = head[0], total = head[1], offset = head[2], length = head[3];
    Backpack& receiving = mirror.receiving;
    if (version <= mirror.have || !piece_fits(total, offset, length, size - 16, kBackpackChunk, kBackpackMax)) return;
    if (receiving.version != version || !receiving.data) {
        free(receiving.data);
        receiving = {};
        receiving.data = (char*)malloc(total ? total : 1);
        if (!receiving.data) return;
        receiving.size = total;
        receiving.version = version;
    }
    if (total != receiving.size) return;
    memcpy(receiving.data + offset, body + 16, length);
    receiving.pieces[offset / kBackpackChunk] = 1;
    if (backpack_first_missing(receiving) * kBackpackChunk < total) return;
    free(mirror.pending.data);
    mirror.pending = receiving;
    mirror.pending.ready = true;
    mirror.have = version;
    receiving = {};
}

// Guest: asks for newer versions every second, and for missing pieces quickly. Call with g_lock held.
void mirror_ask(SOCKET udp, const sockaddr_in& host, Mirror& mirror) {
    ULONGLONG now = GetTickCount64();
    if (g_trace && mirror.receiving.data && now >= mirror.traced + 5000) {
        mirror.traced = now;
        uint32_t pieces = (mirror.receiving.size + kBackpackChunk - 1) / kBackpackChunk, have = 0;
        for (uint32_t i = 0; i < pieces; i++) have += mirror.receiving.pieces[i] != 0;
        log_line("side channel %d: receiving version %u, %u of %u pieces (version %u whole)", mirror.answer, mirror.receiving.version,
                 have, pieces, mirror.have);
    }
    if (now < mirror.asked + (mirror.receiving.data ? 30 : 1000)) return;
    mirror.asked = now;
    char ask[9 + 12];
    memcpy(ask, kSideMagic, 8);
    ask[8] = mirror.ask;
    uint32_t values[3] = {mirror.have, mirror.receiving.version, backpack_first_missing(mirror.receiving)};
    memcpy(ask + 9, values, sizeof values);
    send_sealed(udp, ask, sizeof ask, host);
}

// Call with g_lock held. True when the datagram was the DLLs' own.
bool side_datagram(SOCKET udp, const char* packet, int size, const sockaddr_in& from) {
    if (size < 9 || memcmp(packet, kSideMagic, sizeof kSideMagic) != 0) return false;
    if (!g_host && !from_host(from)) return true;  // a guest takes the DLLs' datagrams from its host only
    uint8_t kind = (uint8_t)packet[8];
    uint32_t first = 0;
    if (size >= 13) memcpy(&first, packet + 9, 4);
    if (kind == kAskCharacter && g_host && g_have_character) {
        char reply[9 + sizeof(CustomCharacter)];
        memcpy(reply, kSideMagic, 8);
        reply[8] = kCharacter;
        memcpy(reply + 9, &g_character, sizeof g_character);
        send_sealed(udp, reply, sizeof reply, from);
        bool listed = false;
        for (int i = 0; i < g_sent_character_count && !listed; i++)
            listed = g_sent_character[i].sin_addr.s_addr == from.sin_addr.s_addr && g_sent_character[i].sin_port == from.sin_port;
        if (!listed && g_sent_character_count < 16) {
            g_sent_character[g_sent_character_count++] = from;
            log_line("sent the save's character (%s) to a guest", g_character.name);
        }
    } else if (kind == kAskFace && g_host && g_have_character && size >= 13) {
        flatten_face();
        send_pieces(udp, from, kFace, g_face, first);
    } else if (kind == kFace && !g_host) {
        if (receive_piece(g_face, packet + 9, size - 9))
            log_line(g_face.size ? "got the host's character's face: %u bytes" : "the host's character has no face record (%u)", g_face.size);
    } else if (kind == kCharacter && !g_host && !g_have_character && size >= 9 + (int)sizeof(CustomCharacter)) {
        CustomCharacter character;
        memcpy(&character, packet + 9, sizeof character);
        character.name[sizeof character.name - 1] = 0;
        if (!plausible_character(character)) {
            log_line("the host's character has values the character creator does not make (class %d, gender %d, race %d): ignored",
                     character.values[0], character.values[3], character.values[4]);
            return true;
        }
        g_character = character;
        g_have_character = true;
        log_line("got the host's character: %s (%d %d %d %d %d %d)", g_character.name, g_character.values[0],
                 g_character.values[1], g_character.values[2], g_character.values[3], g_character.values[4],
                 g_character.values[5]);
    } else if (kind == kHello && g_host && size >= 9 + 16) {
        // A guest about to connect: it makes a character first if it has none in this campaign.
        Welcome welcome = {};
        // A host that changes regions shuts its server down and starts another one for the new level:
        // it plays again once that level's party updates.
        welcome.playing = g_have_character && GetTickCount64() < g_party_alive_at + 2000;
        if (g_have_character) {
            memcpy(welcome.campaign, g_character.more + 1, sizeof welcome.campaign);
            wchar_t path[MAX_PATH];
            CustomCharacter known;
            Blob face = {};
            if (guest_character_path((const uint8_t*)packet + 9, path) && read_character(path, known, face, nullptr)) {
                welcome.known = 1;
                memcpy(welcome.name, known.name, sizeof welcome.name);
            }
            free(face.data);
        }
        char reply[9 + sizeof(Welcome)];
        memcpy(reply, kSideMagic, 8);
        reply[8] = kWelcome;
        memcpy(reply + 9, &welcome, sizeof welcome);
        send_sealed(udp, reply, sizeof reply, from);
        log_line("a guest says hello: %s", !welcome.playing ? "no campaign loaded yet"
                                           : welcome.known ? welcome.name : "it has no character in this campaign yet");
    } else if (kind == kOfferCharacter && g_host && size >= 9 + 16 + (int)sizeof(CustomCharacter) + 4) {
        const uint8_t* guest_id = (const uint8_t*)packet + 9;
        uint32_t build_size = 0;  // an older guest sends none
        if (size >= 9 + 16 + (int)sizeof(CustomCharacter) + 8) memcpy(&build_size, packet + 9 + 16 + sizeof(CustomCharacter) + 4, 4);
        packet += 16;
        CustomCharacter offered;
        memcpy(&offered, packet + 9, sizeof offered);
        offered.name[sizeof offered.name - 1] = 0;
        if (!plausible_character(offered)) {
            log_line("a guest offers a character with values the character creator does not make (class %d, gender %d, race %d): ignored",
                     offered.values[0], offered.values[3], offered.values[4]);
            return true;
        }
        GuestCharacter* guest = guest_character(from);
        if (!guest && g_guest_character_count < (int)(sizeof g_guest_characters / sizeof g_guest_characters[0]) &&
            (guest = (GuestCharacter*)calloc(1, sizeof(GuestCharacter))))
            g_guest_characters[g_guest_character_count++] = guest;
        if (!guest) return true;
        if (!guest->from.sin_port || !same_character(guest->character, offered)) {
            free(guest->face.data);
            free(guest->build.data);
            memset(guest, 0, sizeof *guest);
            guest->from = from;
            memcpy(guest->guest_id, guest_id, 16);
            guest->character = offered;
            char id[33];
            character_id(offered, id);
            // A guest that comes back brings the character the host already keeps: no need to send it again.
            wchar_t path[MAX_PATH];
            CustomCharacter kept;
            Blob face = {}, build = {};
            bool known = guest_character_path(guest_id, path) && read_character(path, kept, face, &build) && same_character(kept, offered);
            if (known) {
                guest->face = face;
                // The build this host kept is the character's as it went on in this campaign: it wins
                // over the one the guest's game made with the character.
                if (build.size || !build_size) {
                    guest->build = build;
                } else {
                    free(build.data);
                    guest->build = {};
                }
            } else {
                free(face.data);
                free(build.data);
            }
            if (!guest->build.ready && !build_size) guest->build.ready = true;
            log_line("a guest brings its own character: %s (%s; class %d, subclass %d, gender %d, race %d), build of %u bytes%s", offered.name,
                     id, offered.values[0], offered.values[1], offered.values[3], offered.values[4], build_size,
                     known ? (guest->build.ready ? ", already kept here" : ", kept here without a build") : "");
        }
        ask_guest_next(udp, from, *guest);
    } else if ((kind == kGuestFace || kind == kGuestBuild) && g_host) {
        GuestCharacter* guest = guest_character(from);
        if (guest && receive_piece(kind == kGuestFace ? guest->face : guest->build, packet + 9, size - 9)) {
            if (guest->face.ready && guest->build.ready) store_guest_character(*guest);
            ask_guest_next(udp, from, *guest);
        }
    } else if (kind == kWears && !g_host && size >= 9 + 4) {
        Wears wears = {};
        memcpy(&wears, packet + 9, size - 9 < (int)sizeof wears ? size - 9 : sizeof wears);
        // Older hosts omit the member ids. Zero is the Inquisitor's id, so use -1 for unknown.
        if (size - 9 < (int)sizeof wears)
            for (int32_t& member : wears.members) member = -1;
        if (wears.count > 4) wears.count = 4;
        if (memcmp(&wears, &g_worn, sizeof wears) != 0)
            for (uint32_t i = 0; i < wears.count; i++)
                log_line("the host says: party slot %d wears a guest's character, head id %d", wears.faces[i].index, wears.faces[i].head_id);
        g_worn = wears;
    } else if (kind == kAskGuestFace && !g_host && g_have_mine && size >= 13) {
        if (first == kNothingMissing) {
            if (!g_mine_taken) log_line("the host has your character %s", g_mine.name);
            g_mine_taken = true;
        } else {
            send_pieces(udp, from, kGuestFace, g_my_face, first);
        }
    } else if (kind == kAskGuestBuild && !g_host && g_have_mine && size >= 13 && first != kNothingMissing) {
        send_pieces(udp, from, kGuestBuild, g_my_build, first);
    } else if (kind == kScreenState && g_host && size >= 10) {
        PeerHud* hud = nullptr;
        for (int i = 0; i < g_peer_hud_count && !hud; i++)
            if (g_peer_huds[i].peer.sin_addr.s_addr == from.sin_addr.s_addr && g_peer_huds[i].peer.sin_port == from.sin_port) hud = &g_peer_huds[i];
        if (!hud && g_peer_hud_count < 8) hud = &g_peer_huds[g_peer_hud_count++];
        if (hud) *hud = {from, packet[9] != 0, GetTickCount64()};
    } else if (kind == kAskBackpack && g_host && size >= 9 + 12) {
        uint32_t have, receiving, missing;
        memcpy(&have, packet + 9, 4);
        memcpy(&receiving, packet + 13, 4);
        memcpy(&missing, packet + 17, 4);
        if (g_backpack.ready && g_backpack.version != have) send_backpack(udp, from, receiving == g_backpack.version ? missing : 0);
    } else if (kind == kBackpack && !g_host && size >= 9 + 16) {
        receive_backpack(packet + 9, size - 9);
    } else if (kind == kAskFog && g_host && size >= 9 + 12) {
        uint32_t values[3];
        memcpy(values, packet + 9, sizeof values);
        send_fog(udp, from, values[0], values[1], values[2]);
    } else if (kind == kFog && !g_host && size >= 9 + 24) {
        receive_fog(packet + 9, size - 9);
    } else if (kind == kAskJournal && g_host) {
        mirror_answer(udp, from, g_journal_mirror, packet + 9, size - 9);
    } else if (kind == kJournal && !g_host) {
        mirror_receive(g_journal_mirror, packet + 9, size - 9);
    } else if (kind == kAskPins && g_host) {
        mirror_answer(udp, from, g_pins_mirror, packet + 9, size - 9);
    } else if (kind == kPins && !g_host) {
        mirror_receive(g_pins_mirror, packet + 9, size - 9);
    } else if (kind == kAskDynamicPins && g_host) {
        mirror_answer(udp, from, g_dynamic_pins_mirror, packet + 9, size - 9);
    } else if (kind == kDynamicPins && !g_host) {
        mirror_receive(g_dynamic_pins_mirror, packet + 9, size - 9);
    }
    return true;
}
static ULONGLONG g_hud_state_sent = 0;
void send_screen_state(SOCKET udp, const sockaddr_in& host) {
    ULONGLONG now = GetTickCount64();
    if (now < g_hud_state_sent + 1000) return;
    g_hud_state_sent = now;
    char datagram[10];
    memcpy(datagram, kSideMagic, 8);
    datagram[8] = kScreenState;
    datagram[9] = g_hud_visible ? 1 : 0;
    send_sealed(udp, datagram, sizeof datagram, host);
}

// Guest: asks the host for its character, once a second until it answers. Call with g_lock held.
void ask_character(SOCKET udp, const sockaddr_in& host) {
    if (g_host || g_have_character) return;
    ULONGLONG now = GetTickCount64();
    if (now < g_character_asked + 1000) return;
    g_character_asked = now;
    char ask[9];
    memcpy(ask, kSideMagic, 8);
    ask[8] = kAskCharacter;
    send_sealed(udp, ask, sizeof ask, host);
}

// Guest: asks for the first piece of the host's face it is missing. Call with g_lock held.
void ask_face(SOCKET udp, const sockaddr_in& host) {
    if (g_host || !g_have_character) return;
    ask_pieces(udp, host, kAskFace, g_face);
}

}  // namespace anchor
