// The game as every mod sees it: see game.h.

#include "game.h"

#include <windows.h>
#include <stdlib.h>
#include <string.h>

namespace shared {

static const IMAGE_NT_HEADERS64* headers_of(uintptr_t module) {
    const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)module;
    return (const IMAGE_NT_HEADERS64*)(module + dos->e_lfanew);
}

static bool readable(DWORD protect) {
    if (protect & (PAGE_GUARD | PAGE_NOACCESS)) return false;
    return protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE |
                      PAGE_EXECUTE_WRITECOPY);
}

static bool executable(DWORD protect) {
    return protect & (PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY);
}

// Walks the pages of the game's image: its end and the span of its executable pages into `image`,
// and the readable pages (neighbours merged) into `regions`. Returns how many regions it listed.
static int walk_image(GameImage* image, Region* regions, int capacity) {
    uintptr_t end = kImageBase + headers_of(kImageBase)->OptionalHeader.SizeOfImage;
    uintptr_t code_start = 0, code_end = 0;
    int n = 0;
    for (uintptr_t at = kImageBase; at < end;) {
        MEMORY_BASIC_INFORMATION info;
        if (!VirtualQuery((void*)at, &info, sizeof info)) break;
        uintptr_t next = (uintptr_t)info.BaseAddress + info.RegionSize;
        if (next > end) next = end;
        if (info.State == MEM_COMMIT && readable(info.Protect)) {
            if (executable(info.Protect)) {
                if (!code_start) code_start = at;
                code_end = next;
            }
            if (n && regions[n - 1].start + regions[n - 1].size == at)
                regions[n - 1].size += next - at;
            else if (n < capacity)
                regions[n++] = {at, (const uint8_t*)at, next - at};
        }
        at = next;
    }
    image->end = end;
    image->code_start = code_start ? code_start : kImageBase;
    image->code_end = code_start ? code_end : kImageBase;
    return n;
}

bool measure_game(GameImage* image) {
    if ((uintptr_t)GetModuleHandleW(nullptr) != kImageBase) return false;
    const IMAGE_NT_HEADERS64* nt = headers_of(kImageBase);
    image->reference =
        nt->FileHeader.TimeDateStamp == kReferenceTimestamp && nt->OptionalHeader.SizeOfImage == kReferenceSize;
    walk_image(image, nullptr, 0);
    return true;
}

static const char* status_text(ResolveStatus status) {
    switch (status) {
        case kResolved: return "found";
        case kNoMatch: return "no signature found it";
        case kDisagree: return "its signatures disagree";
        default: return "bad signature";
    }
}

// The module's .gaddr section, as 64-bit words.
static uint64_t* address_section(uintptr_t module, size_t* count) {
    const IMAGE_NT_HEADERS64* nt = headers_of(module);
    const IMAGE_SECTION_HEADER* section = IMAGE_FIRST_SECTION(nt);
    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, section++) {
        if (memcmp(section->Name, ".gaddr\0", 7) != 0) continue;
        *count = section->Misc.VirtualSize / 8;
        return (uint64_t*)(module + section->VirtualAddress);
    }
    return nullptr;
}

static bool reference_address(uint64_t word) {
    return word >= kImageBase && word < kImageBase + kReferenceSize;
}

bool resolve_game_addresses(void* module, const Signature* signatures, size_t count, bool reference, LogFn log) {
    static Region regions[1024];
    GameImage image;
    int region_count = walk_image(&image, regions, 1024);
    Resolution* out = (Resolution*)calloc(count ? count : 1, sizeof(Resolution));
    if (!out) return false;
    ULONGLONG begin = GetTickCount64();
    int n = resolve_signatures(signatures, count, regions, region_count, out);
    if (n < 0) {
        log("addresses: out of memory");
        free(out);
        return false;
    }
    int failed = 0, moved = 0;
    for (int i = 0; i < n; i++) {
        if (out[i].status != kResolved) {
            if (failed++ < 40)
                log("address %llx: %s", (unsigned long long)out[i].reference, status_text(out[i].status));
        } else if (out[i].address != out[i].reference) {
            if (reference && moved < 40)
                log("address %llx: found at %llx on the build it comes from", (unsigned long long)out[i].reference,
                    (unsigned long long)out[i].address);
            moved++;
        }
    }
    log("addresses: %d of %d found by signature in %llu ms (%d readable regions, code %llx-%llx), %d moved", n - failed,
        n, GetTickCount64() - begin, region_count, (unsigned long long)image.code_start,
        (unsigned long long)image.code_end, moved);
    if (reference) {
        log(failed || moved ? "addresses: the signatures do NOT all hold on the reference build (kept its addresses)"
                            : "addresses: every signature holds on the reference build");
        free(out);
        return true;
    }
    size_t words = 0;
    uint64_t* section = address_section((uintptr_t)module, &words);
    bool complete = failed == 0 && section;
    for (size_t i = 0; complete && i < words; i++) {
        if (!reference_address(section[i])) continue;
        const Resolution* r = find_resolution(out, n, section[i]);
        if (!r || r->status != kResolved) {
            log("address %llx has no signature", (unsigned long long)section[i]);
            complete = false;
        }
    }
    if (!complete) {
        log("addresses: this build differs too much from the one the mod was made for: doing nothing");
        free(out);
        return false;
    }
    for (size_t i = 0; i < words; i++)
        if (reference_address(section[i])) section[i] = find_resolution(out, n, section[i])->address;
    free(out);
    return true;
}

}  // namespace shared
