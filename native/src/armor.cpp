// Armor made for the body that wears it.

#include "armor.h"
#include "log.h"

namespace anchor {

// A guest's body wears armor made for its own body. An item picks, for each of its parts, the look made
// for the creature that wears it (0x14325743C: ItemPartAppearance.OverridesRuntime, 0x28 bytes each,
// key at +0x20 = party member id, gender 1 male / 2 female, class, race). For the Inquisitor (member id
// 0) the gender and race come from the client's character-creation holder (+0x14 gender 0 male /
// 1 female, +0x18 race 0 human / 1 elf / 2 dwarf / 3 qunari), that is from the host's save character:
// a guest's human man got an elven woman's armor, stretched over his body, with a gap under his head.
// The two item classes whose collectors call the picker (EquipItemInstance and UpgradeItemInstance,
// method +0x80: (item, creature, out)) are hooked: for a client creature made from an Inquisitor
// blueprint ("..._inquisitor_<male|female>_<race>"), the holder carries the blueprint's gender and race
// while the item picks its looks. The host's own character has the holder's values anyway.
typedef uintptr_t (*CollectLooksFn)(void* item, void* creature, void* out);
const uintptr_t kEquipItemLooksEntry = 0x141DFCCE0, kEquipItemLooks = 0x143255E35;
const uintptr_t kUpgradeItemLooksEntry = 0x141DFCC40, kUpgradeItemLooks = 0x143255F98;
const uintptr_t kClientCreatureMethods = 0x141E01F20;
const uintptr_t kBlueprintMethods = 0x141FF8580;    // the creature's blueprint (client creature +0x200), name at +0x10
static CollectLooksFn g_collect_equip_looks = nullptr, g_collect_upgrade_looks = nullptr;
static void* g_looks_logged[8];
static int g_looks_logged_count = 0;

// The gender and race an Inquisitor blueprint is made for, from its name.
static bool blueprint_look(const char* name, int* gender, int* race) {
    const char* at = name ? strstr(name, "_inquisitor_") : nullptr;
    if (!at) return false;
    at += strlen("_inquisitor_");
    if (strncmp(at, "female_", 7) == 0) *gender = 1, at += 7;
    else if (strncmp(at, "male_", 5) == 0) *gender = 0, at += 5;
    else return false;
    const char* races[] = {"human", "elf", "dwarf", "qunari"};
    for (int i = 0; i < 4; i++)
        if (strncmp(at, races[i], strlen(races[i])) == 0) return *race = i, true;
    return false;
}

static uintptr_t collect_looks(CollectLooksFn original, void* item, void* creature, void* out) {
    char* holder = nullptr;
    int gender, race;
    if (item && creature && field<int>(item, kItemRealm) == 0 && *(uintptr_t*)creature == kClientCreatureMethods) {
        char* blueprint = field<char*>(creature, kCreatureBlueprint);
        if (blueprint && *(uintptr_t*)blueprint == kBlueprintMethods &&
            blueprint_look(field<const char*>(blueprint, 0x10), &gender, &race)) {
            void* party = ((void* (*)(int))kRealmParty)(0);
            holder = party ? ((char* (*)(void*))(*(void***)party)[1])(party) : nullptr;
        }
    }
    if (!holder || (field<int>(holder, kHolderGender) == gender && field<int>(holder, kHolderRace) == race))
        return original(item, creature, out);
    int saved[2] = {field<int>(holder, kHolderGender), field<int>(holder, kHolderRace)};
    field<int>(holder, kHolderGender) = gender;
    field<int>(holder, kHolderRace) = race;
    uintptr_t result = original(item, creature, out);
    field<int>(holder, kHolderGender) = saved[0];
    field<int>(holder, kHolderRace) = saved[1];
    bool known = false;
    for (int i = 0; i < g_looks_logged_count && !known; i++) known = g_looks_logged[i] == creature;
    if (!known) {
        g_looks_logged[g_looks_logged_count < 8 ? g_looks_logged_count++ : 0] = creature;
        log_line("a character (%p) wears armor made for its own body (gender %d, race %d; the save's character: %d, %d)",
                 creature, gender, race, saved[0], saved[1]);
    }
    return result;
}

static uintptr_t collect_equip_looks_hook(void* item, void* creature, void* out) {
    return collect_looks(g_collect_equip_looks, item, creature, out);
}

static uintptr_t collect_upgrade_looks_hook(void* item, void* creature, void* out) {
    return collect_looks(g_collect_upgrade_looks, item, creature, out);
}

// Setup.
void install_armor_looks() {
    g_collect_equip_looks = (CollectLooksFn)kEquipItemLooks;
    g_collect_upgrade_looks = (CollectLooksFn)kUpgradeItemLooks;
    if (*(uintptr_t*)kEquipItemLooksEntry != kEquipItemLooks || *(uintptr_t*)kUpgradeItemLooksEntry != kUpgradeItemLooks ||
        !replace_method(kEquipItemLooksEntry, 0, (void*)collect_equip_looks_hook) ||
        !replace_method(kUpgradeItemLooksEntry, 0, (void*)collect_upgrade_looks_hook))
        log_line("cannot watch which armor looks items pick: a guest's character may wear armor made for the host's");
}

}  // namespace anchor
