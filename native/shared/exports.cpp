// Standing in front of a system DLL's function: see exports.h.

#include "exports.h"

#include <windows.h>
#include <stdint.h>
#include <string.h>

namespace shared {

namespace {

const size_t kJumpSize = 16;  // jmp [rip+0]; dq target; padding

struct JumpPage {
    uintptr_t module;
    uint8_t* page;
    size_t used;
};

JumpPage g_pages[8];
int g_page_count = 0;

// A page for jumps, above the module and within the 4 GB its export offsets reach.
uint8_t* page_near(uintptr_t module, size_t image_size) {
    for (int i = 0; i < g_page_count; i++)
        if (g_pages[i].module == module && g_pages[i].used + kJumpSize <= 4096) return g_pages[i].page;
    if (g_page_count == 8) return nullptr;
    SYSTEM_INFO system;
    GetSystemInfo(&system);
    uintptr_t step = system.dwAllocationGranularity;
    uintptr_t from = (module + image_size + step - 1) / step * step;
    for (uintptr_t at = from; at < module + 0x7FFF0000; at += step) {
        void* page = VirtualAlloc((void*)at, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
        if (!page) continue;
        if ((uintptr_t)page < module || (uintptr_t)page - module > 0x7FFF0000) {
            VirtualFree(page, 0, MEM_RELEASE);
            continue;
        }
        g_pages[g_page_count] = {module, (uint8_t*)page, 0};
        return g_pages[g_page_count++].page;
    }
    return nullptr;
}

uint8_t* place_jump(uintptr_t module, size_t image_size, void* target) {
    uint8_t* page = page_near(module, image_size);
    if (!page) return nullptr;
    JumpPage* owner = nullptr;
    for (int i = 0; i < g_page_count; i++)
        if (g_pages[i].page == page) owner = &g_pages[i];
    uint8_t* jump = page + owner->used;
    static const uint8_t kJump[6] = {0xFF, 0x25, 0x00, 0x00, 0x00, 0x00};  // jmp [rip+0]
    memcpy(jump, kJump, sizeof kJump);
    memcpy(jump + sizeof kJump, &target, 8);
    owner->used += kJumpSize;
    FlushInstructionCache(GetCurrentProcess(), jump, kJumpSize);
    return jump;
}

}  // namespace

void* redirect_export(void* module_handle, const char* name, void* replacement) {
    uintptr_t module = (uintptr_t)module_handle;
    if (!module) return nullptr;
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)module;
    const IMAGE_NT_HEADERS64* nt = (const IMAGE_NT_HEADERS64*)(module + dos->e_lfanew);
    const IMAGE_DATA_DIRECTORY& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
    if (!directory.VirtualAddress) return nullptr;
    const IMAGE_EXPORT_DIRECTORY* exports = (const IMAGE_EXPORT_DIRECTORY*)(module + directory.VirtualAddress);
    DWORD* functions = (DWORD*)(module + exports->AddressOfFunctions);
    const DWORD* names = (const DWORD*)(module + exports->AddressOfNames);
    const WORD* ordinals = (const WORD*)(module + exports->AddressOfNameOrdinals);
    for (DWORD i = 0; i < exports->NumberOfNames; i++) {
        if (strcmp((const char*)(module + names[i]), name) != 0) continue;
        DWORD* slot = &functions[ordinals[i]];
        void* original = (void*)(module + *slot);
        uint8_t* jump = place_jump(module, nt->OptionalHeader.SizeOfImage, replacement);
        if (!jump) return nullptr;
        DWORD old;
        if (!VirtualProtect(slot, sizeof *slot, PAGE_READWRITE, &old)) return nullptr;
        *slot = (DWORD)((uintptr_t)jump - module);
        VirtualProtect(slot, sizeof *slot, old, &old);
        return original;
    }
    return nullptr;
}

}  // namespace shared
