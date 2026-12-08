// Saving and loading stay with the host.

#include "saves.h"
#include "log.h"
#include "party.h"

namespace anchor {

// Saving and loading stay with the host: the campaign server saves the whole world, and a guest's game
// has no server of its own.
// - Pause menu. On PC it is the system menu (UISystemMenuScreenAsset, flow GLO_SystemMenu: Character
//   Record, Inventory, Quest Map, Journal, Codex, Save, Load, Options, Exit to Menu; each element has
//   SinglePlayerOnly and a list of locks {reason, text, plot flag}), run by the component UIMenuOptionsComp
//   (table 0x141E89290). When it opens (UI event 7C623AC8), the component asks "can I save?" with
//   SaveGameClientRequestCanSaveMessage (category "SaveGame" 39AD472A, type 3EE85564, +0x28 request id,
//   kept at component+0x2F0): a local message that the save manager (table 0x141E79020, listener
//   0x14349E5A2, made with the server) answers with SaveGameServerReplyRequestCanSaveMessage (394396AA,
//   +0x28 request id, +0x2C reason). Only that answer builds the list: the component's listener (at +0xD0,
//   table 0x141E89308, 0x1434EE801) keeps the reason at +0x2F4 and queues the builder (0x1434F0544 ->
//   0x1434F3D76; elements marked SinglePlayerOnly are left out when 0x1430CBA6A says the game is
//   multiplayer, which it does not on a guest). So a guest, which has no save manager, saw an empty menu.
//   The reason picks the locked elements (0x1434E9F0E): 0 none, 1 unspecified, 2 save or load in progress,
//   3 player dead, 4 in combat, 5 paused. The guest's game answers its own menu with reason 2, the one
//   that locks both Save and Load. That lock's text says "A save/load operation is already in progress.",
//   so the guest's DLL changes it in its own copy of the menu's asset: Save shows the text of the
//   unspecified reason ("The game cannot save currently.", string 0x43B06), Load only the padlock. The
//   asset is found by its flow name (0x1434D918F, "GLO_SystemMenu"). The radial hero menu (UIHeroMenuScreenAsset, screen 0x141EB0190,
//   listener at +0x2D0 = 0x143597A38, request id at +0x2DC, builder 0x14359455B) asks the same way; it is
//   not the PC menu, but it is answered too.
// - Server: a guest's game could still ask the host's server to save or load (SaveGameBeginSaveFromUIMessage,
//   SaveGameBeginSaveMessage, LoadGameBeginLoadMessage... go to the server). The save listeners (the save
//   manager's, and the server save entity's 0x143C0559B) leave out every SaveGame and LoadGame message
//   that a guest's connection sent (+0x28, as in the other network messages).
struct MenuListener {
    uintptr_t methods, original;
    int request_id;  // where the listener keeps the id of its "can I save?" request
};
const MenuListener kMenuListeners[2] = {
    {0x141E89308, 0x1434EE801, 0x220},  // UIMenuOptionsComp + 0xD0: the PC pause menu
    {0x141EB0290, 0x143597A38, 0xC},    // the radial hero menu's screen + 0x2D0
};
const uintptr_t kSaveListenerMethods[2] = {0x141E790E0, 0x141FCE3E0}, kSaveListeners[2] = {0x14349E5A2, 0x143C0559B};
const uint32_t kSaveGameCategory = 0x39AD472A, kLoadGameCategory = 0x832EE7AD;
const uint32_t kCanSaveRequest = 0x3EE85564, kCanSaveReply = 0x394396AA;
const uint8_t kGuestSaveReason = 2;  // "save or load in progress": both Save and Load lock on it
static PaperdollListenerFn g_menu_listeners[2] = {}, g_save_listeners[2] = {};
static int g_guest_saves_dropped = 0, g_menu_answers = 0;

// Menu assets: the elements' array (count at -4), each element's size, and in each element the id
// (char*) and the locks' array (HeroMenuItemLockEntry, 0x18 bytes: +0 reason, +4 text, +8 plot flag).
struct MenuAsset {
    int elements, element_size, id, locks;
};
const MenuAsset kMenuAssets[2] = {
    {0x78, 0x20, 8, 0x10},  // UISystemMenuScreenAsset (UISystemMenuListData)
    {0x88, 0x28, 8, 0x18},  // UIHeroMenuScreenAsset (UIHeroMenuListData)
};
const uintptr_t kFindSystemMenu = 0x1434D918F;
const uint32_t kLockSaveLoadInProgress = 1, kCannotSaveText = 0x43B06;
typedef void* (*FindSystemMenuFn)(const char* flow);
typedef void* (*ScreenAssetFn)(void* screen);

// The Save and Load elements' "save or load in progress" lock gets the texts the guest sees.
static void retext_save_locks(int menu, void* listener) {
    char* asset = nullptr;
    if (menu == 0) {
        asset = (char*)((FindSystemMenuFn)kFindSystemMenu)("GLO_SystemMenu");
    } else {
        void* screen = (char*)listener - 0x2D0;
        asset = (char*)((ScreenAssetFn)(*(void***)screen)[0x60 / 8])(screen);
    }
    char* elements = asset ? field<char*>(asset, kMenuAssets[menu].elements) : nullptr;
    uint32_t count = elements ? field<uint32_t>(elements, -4) : 0;
    for (uint32_t i = 0; i < count; i++) {
        char* element = elements + i * kMenuAssets[menu].element_size;
        const char* id = field<const char*>(element, kMenuAssets[menu].id);
        bool save = id && !strcmp(id, "ID_SAVE"), load = id && !strcmp(id, "ID_LOAD");
        if (!save && !load) continue;
        char* locks = field<char*>(element, kMenuAssets[menu].locks);
        uint32_t lock_count = locks ? field<uint32_t>(locks, -4) : 0;
        for (uint32_t j = 0; j < lock_count; j++)
            if (field<uint32_t>(locks + j * 0x18, 0) == kLockSaveLoadInProgress) field<uint32_t>(locks + j * 0x18, 4) = save ? kCannotSaveText : 0;
    }
}

template <int N>
uintptr_t menu_listener_hook(void* self, void* message) {
    if (field<uint32_t>(message, 8) == kSaveGameCategory && field<uint32_t>(message, 0xC) == kCanSaveRequest &&
        field<uint32_t>(message, 0x28) == field<uint32_t>(self, kMenuListeners[N].request_id)) {
        retext_save_locks(N, self);
        alignas(16) unsigned char reply[0x30];
        memcpy(reply, message, sizeof reply);
        field<uint32_t>(reply, 0xC) = kCanSaveReply;
        field<uint32_t>(reply, 0x2C) = kGuestSaveReason;
        if (g_menu_answers++ < 20) log_line("pause menu (%d): your game answers it, Save and Load locked (saving is the host's)", N);
        return g_menu_listeners[N](self, reply);
    }
    return g_menu_listeners[N](self, message);
}

template <int N>
uintptr_t save_listener_hook(void* self, void* message) {
    uint32_t category = field<uint32_t>(message, 8);
    if (category == kSaveGameCategory || category == kLoadGameCategory) {
        void* from = field<void*>(message, 0x28);
        if (from && live_connection(from) && find_guest(connection_player(from))) {
            if (g_guest_saves_dropped++ < 40)
                log_line("a guest asked the server to save or load (%08x/%08x): left out, saving is the host's", category,
                         field<uint32_t>(message, 0xC));
            return 0;
        }
    }
    return g_save_listeners[N](self, message);
}

void watch_saves(bool host) {
    if (!host) {
        void* menu_hooks[2] = {(void*)menu_listener_hook<0>, (void*)menu_listener_hook<1>};
        for (int i = 0; i < 2; i++) {
            const MenuListener& menu = kMenuListeners[i];
            g_menu_listeners[i] = (PaperdollListenerFn)menu.original;
            if (((uintptr_t*)menu.methods)[0] != menu.original || !replace_method(menu.methods, 0, menu_hooks[i]))
                log_line("cannot answer the pause menu (%d): it stays empty", i);
        }
        return;
    }
    void* hooks[2] = {(void*)save_listener_hook<0>, (void*)save_listener_hook<1>};
    for (int i = 0; i < 2; i++) {
        g_save_listeners[i] = (PaperdollListenerFn)kSaveListeners[i];
        if (((uintptr_t*)kSaveListenerMethods[i])[0] != kSaveListeners[i] || !replace_method(kSaveListenerMethods[i], 0, hooks[i]))
            log_line("cannot watch the save listener %d: a guest could make the host save or load", i);
    }
}

}  // namespace anchor
