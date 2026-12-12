// The Character Record and Inventory header, and "Equipped by", for a guest's character.

#include "record_header.h"
#include "armor.h"
#include "bodies.h"
#include "characters.h"
#include "faces.h"
#include "guest_screens.h"
#include "hud.h"
#include "log.h"
#include "paperdoll.h"

namespace anchor {

// The header (name, "Level n Class" and the class icon) of the creature these screens show is made by
// 0x1435DF248(name component, creature, mode), called from the name component's listener (entry
// 0x141EB5718, this = component + 0xD0): for PaperdollCharacterChangedMessage (DD09A8E8) with the shown
// creature at +0x38 and mode 1 when the selection (+0x28) is 0; for 4D0DAA5D with the local player's
// character and mode 2. Mode 1 names the creature after the character-creation holder (+0x20, the host's
// save character); otherwise the name is the creature's own name string. The class label comes from
// the UIPartyMemberData row of the creature's party member id (component data +0x48 → asset +0x18: rows
// of 0x50, member id +0, LevelClass string +8), or for member 0 from the creature's class (data +0x148,
// ClassName +0x18 / ClassNameFemale +0x1C by the holder's gender); the level comes from the member's
// world creature (client party 0x14341EFB4). On a slot a guest's character wears, the screens show the
// companion's paperdoll ("Varric, Level 1 Rogue"). For a creature that stands for a guest's character,
// the DLL makes the header itself with mode 1 while the holder carries the guest's name and gender, the
// member's row the guest's class name, and the shown creature's data the guest's class (for the icon).

typedef uintptr_t (*ListenerFn)(void* self, void* message);
GAME uintptr_t kNameListenerEntry = 0x141EB5718, kNameListener = 0x1435BF58C;
GAME uintptr_t kRecordHeader = 0x1435DF248;      // (name component, creature, mode)
GAME uintptr_t kClientPartyMember = 0x14341EFB4; // (client party, member id): the member's creature
GAME uintptr_t kLocalPlayerSource = 0x1439B99D8, kLocalPlayerCharacter = 0x1439B6E1C;  // as the listener finds it
GAME uintptr_t kClientGame = 0x1429C2A50;
const uint32_t kPaperdollCharacterChanged = 0xDD09A8E8, kLocalCharacterChanged = 0x4D0DAA5D;
static ListenerFn g_name_listener = nullptr;
static char g_header_name[64];
static bool g_header_logged = false;

static char* client_holder() {
    void* party = ((void* (*)(int))kRealmParty)(0);
    return party ? ((char* (*)(void*))(*(void***)party)[1])(party) : nullptr;
}

// The guest's character that a party member's world creature wears on this client, if this game knows it.
static bool guest_character_of(char* world, CustomCharacter* out) {
    for (int i = 0; world && i < kBodies; i++) {
        if (g_dressed[i] != world) continue;
        if (g_host) {
            if (!g_bodies[i].worn) return false;
            *out = g_bodies[i].character;
            return true;
        }
        EnterCriticalSection(&g_lock);
        Wears wears = g_worn;
        LeaveCriticalSection(&g_lock);
        for (uint32_t k = 0; k < wears.count; k++)
            if (wears.faces[k].index == i && g_have_mine &&
                memcmp(wears.faces[k].character, g_mine.more + 1, sizeof wears.faces[k].character) == 0) {
                *out = g_mine;
                return true;
            }
        return false;
    }
    return false;
}

GAME uintptr_t kCreatureClassIds = 0x142D164D8;  // the first and last creature class ids (u16 each)

// A creature entity, by its type's class id (the range the game itself checks, 0x142D164D8..DA).
bool is_creature(char* entity) {
    if (!entity) return false;
    char* type = ((char* (*)(void*))(*(void***)entity)[0])(entity);
    uint16_t id = type ? field<uint16_t>(type, 0x28) : 0, low = *(uint16_t*)kCreatureClassIds, high = *(uint16_t*)(kCreatureClassIds + 2);
    return type && (uint16_t)(id - low) <= (uint16_t)(high - low);
}

char* client_party_member(void* party, int member) {
    return party ? ((char* (*)(void*, int))kClientPartyMember)(party, member) : nullptr;
}

// The world creature a shown creature (a paperdoll, or the world creature itself) stands for.
static char* world_creature_of(char* shown) {
    char* data = shown ? field<char*>(shown, 0x30) : nullptr;
    if (!data) return nullptr;
    int body = paperdoll_body(shown);  // a guest's character's paperdoll, from an Inquisitor blueprint
    if (body >= 0 && g_dressed[body]) return (char*)g_dressed[body];
    int member = field<int>(data, 0x140);
    if (member == 0) return shown;
    void* party = ((void* (*)())kPartyHudOwner)();
    return client_party_member(party, member);
}

static void show_guest_header(char* component, char* shown, char* world, const CustomCharacter& guest) {
    char* holder = client_holder();
    char* shown_data = field<char*>(shown, 0x30);
    char* world_data = field<char*>(world, 0x30);
    char* guest_class = world_data ? field<char*>(world_data, 0x148) : nullptr;  // CreatureClass
    if (!holder || !shown_data) {
        ((void (*)(void*, void*, int))kRecordHeader)(component, shown, 1);
        return;
    }
    int gender = (int)guest.values[3];
    int member = field<int>(shown_data, 0x140);
    int saved_member = member;
    // On the guest's own screen the shown creature is its world creature, whose data names member 0:
    // the level would be the host's Inquisitor's. It is named after the guest's party member meanwhile.
    int mine = -1;
    if (!g_host && member == 0 && my_world_creature(&mine) == world && mine > 0) member = mine;
    // The host's paperdoll of a guest's character is made from an Inquisitor blueprint too.
    int body = paperdoll_body(shown);
    if (body >= 0 && g_body_members[body] > 0) member = g_body_members[body];
    int* row_label = nullptr;
    char* data = field<char*>(component, 0x10);
    char* asset = data ? field<char*>(data, 0x48) : nullptr;
    char* rows = asset ? field<char*>(asset, 0x18) : nullptr;
    uint32_t count = rows ? *(uint32_t*)(rows - 4) : 0;
    for (uint32_t i = 0; member && guest_class && i < count && !row_label; i++)
        if (field<int>(rows + 0x50 * i, 0) == member) row_label = (int*)(rows + 0x50 * i + 8);
    snprintf(g_header_name, sizeof g_header_name, "%s", guest.name);
    const char* saved_name = field<const char*>(holder, kHolderName);
    int saved_gender = field<int>(holder, kHolderGender);
    char* saved_class = field<char*>(shown_data, 0x148);
    int saved_label = row_label ? *row_label : 0;
    field<const char*>(holder, kHolderName) = g_header_name;
    field<int>(holder, kHolderGender) = gender;
    if (row_label) *row_label = field<int>(guest_class, gender == 1 ? 0x1C : 0x18);
    if (guest_class && shown_data != world_data) field<char*>(shown_data, 0x148) = guest_class;
    field<int>(shown_data, 0x140) = member;
    ((void (*)(void*, void*, int))kRecordHeader)(component, shown, 1);
    field<int>(shown_data, 0x140) = saved_member;
    field<char*>(shown_data, 0x148) = saved_class;
    if (row_label) *row_label = saved_label;
    field<int>(holder, kHolderGender) = saved_gender;
    field<const char*>(holder, kHolderName) = saved_name;
    if (!g_header_logged) {
        g_header_logged = true;
        log_line("the Character Record/Inventory header shows a guest's character: %s (shown %p, world %p, member %d%s)", guest.name,
                 shown, world, member, row_label ? ", class label of the guest's class" : "");
    }
}

static uintptr_t name_listener_hook(void* self, void* message) {
    uint32_t type = field<uint32_t>(message, 0xC);
    char* shown = nullptr;
    int mode = 1;
    if (type == kPaperdollCharacterChanged) {
        shown = field<char*>(message, 0x38);
    } else if (type == kLocalCharacterChanged) {
        char* game = *(char**)kClientGame;
        void* source = game && field<void*>(game, 0x60) ? ((void* (*)(void*))kLocalPlayerSource)(field<void*>(game, 0x60)) : nullptr;
        shown = source ? ((char* (*)(void*))kLocalPlayerCharacter)(source) : nullptr;
        mode = 2;
    }
    CustomCharacter guest;
    char* world = is_creature(shown) ? world_creature_of(shown) : nullptr;
    if (!world || !guest_character_of(world, &guest)) return g_name_listener(self, message);
    (void)mode;
    show_guest_header((char*)self - 0xD0, shown, world, guest);
    return 0;
}
// Item lists, item cards and stores name the character an item is on with 0x1435B2D81(creature,
// string out). For a creature whose data names party member 0, it copies the character-creation
// holder's name (+0x20, the host's save character); for any other creature, it uses the creature's
// own name text (virtual +0x3E0). A guest's body is made from an Inquisitor blueprint (member 0), so
// on every client its items read "Equipped by <the host's character>". The routine gets the holder
// from the client party's method 1 (table 0x141E63B60; it returns +0x328), and that method is hooked
// through holder_of_thunk, which also passes the caller's rbx and return address. When the caller is
// the name routine (its rbx is then the creature) and the creature stands for a guest's character,
// the hook returns a stand-in holder that carries the guest's name; the routine reads nothing else
// from it.

GAME uintptr_t kClientPartyObjectMethods = 0x141E63B60, kClientHolderOf = 0x14341E838;
GAME uintptr_t kCharacterNameBack = 0x1435B2E00;  // in 0x1435B2D81, right after it asks for the holder
typedef char* (*HolderOfFn)(void* party);
static HolderOfFn g_holder_of = nullptr;
static char g_named_holder[0x30];
static char g_named_name[64];
static int g_named_logged = 0;

extern "C" char* holder_of_hook(void* party, char* creature, void* back) {
    char* holder = g_holder_of(party);
    if (back != (void*)kCharacterNameBack || !holder || !is_creature(creature)) return holder;
    CustomCharacter guest;
    char* world = world_creature_of(creature);
    bool found = world && guest_character_of(world, &guest);
    if (g_trace && g_named_logged < 12) {
        g_named_logged++;
        log_line("item owner's name: creature %p (world %p): %s", creature, world, found ? guest.name : "the save's character");
    }
    if (!found) return holder;
    snprintf(g_named_name, sizeof g_named_name, "%s", guest.name);
    field<const char*>(g_named_holder, kHolderName) = g_named_name;
    return g_named_holder;
}
asm(".globl holder_of_thunk\n"
    "holder_of_thunk:\n"
    "    mov %rbx, %rdx\n"
    "    mov (%rsp), %r8\n"
    "    jmp holder_of_hook\n");
extern "C" void holder_of_thunk();

// Setup: the Character Record's header and the items' owners.
void install_record_header() {
    g_name_listener = (ListenerFn)kNameListener;
    if (*(uintptr_t*)kNameListenerEntry != kNameListener || !replace_method(kNameListenerEntry, 0, (void*)name_listener_hook))
        log_line("cannot watch the Character Record's header: a guest's character shows the companion's name there");
    g_holder_of = (HolderOfFn)kClientHolderOf;
    if (((uintptr_t*)kClientPartyObjectMethods)[1] != kClientHolderOf ||
        !replace_method(kClientPartyObjectMethods, 1, (void*)holder_of_thunk))
        log_line("cannot watch the item owners' names: a guest's character's items name the host's character");
}

}  // namespace anchor
