// The log file next to the DLL, call stacks, and the fault logger.

#include "log.h"

namespace anchor {

static HANDLE g_log = INVALID_HANDLE_VALUE;

void log_line(const char* format, ...) {
    if (g_log == INVALID_HANDLE_VALUE) return;
    char line[1200];
    SYSTEMTIME now;
    GetLocalTime(&now);
    int used = snprintf(line, sizeof line, "%02d:%02d:%02d.%03d ", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    va_list args;
    va_start(args, format);
    int more = vsnprintf(line + used, sizeof line - used - 2, format, args);
    va_end(args);
    if (more < 0) return;
    used += more < (int)sizeof line - used - 2 ? more : (int)sizeof line - used - 3;
    line[used++] = '\r';
    line[used++] = '\n';
    DWORD written;
    WriteFile(g_log, line, used, &written, nullptr);
}

void log_packet(const char* what, const sockaddr_in& who, const void* data, int size) {
    char hex[3 * 96 + 1];
    int shown = size < 96 ? size : 96;
    for (int i = 0; i < shown; i++) snprintf(hex + 3 * i, 4, "%02x ", ((const uint8_t*)data)[i]);
    hex[3 * shown] = 0;
    const uint8_t* ip = (const uint8_t*)&who.sin_addr;
    log_line("%s %d.%d.%d.%d:%d %d bytes: %s%s", what, ip[0], ip[1], ip[2], ip[3], ntohs(who.sin_port), size, hex,
             shown < size ? "..." : "");
}

// True when the bytes before `address` are a call instruction, so `address` can be a return address.
static bool follows_call(uintptr_t address) {
    const uint8_t* code = (const uint8_t*)address;
    if (code[-5] == 0xE8) return true;                              // call rel32
    for (int length = 2; length <= 7; length++)                     // call through a register or memory
        if (code[-length] == 0xFF && (code[1 - length] & 0x38) == 0x10) return true;
    return false;
}

// The game's functions cannot be unwound reliably (the copy protection leaves some without unwind
// data), so this lists every value on the stack that can be a return address into the game's code.
// Some are leftovers of earlier calls.
void log_stack() {
    const uintptr_t* top = (const uintptr_t*)((NT_TIB*)NtCurrentTeb())->StackBase;
    const uintptr_t* slot = (const uintptr_t*)__builtin_frame_address(0);
    char line[1000];
    int used = 0, found = 0;
    for (; slot < top && found < 160; slot++) {
        if (*slot < g_code_start + 8 || *slot >= g_code_end || !follows_call(*slot)) continue;
        used += snprintf(line + used, sizeof line - used, "%llx ", (unsigned long long)*slot);
        if (++found % 8 == 0) {
            log_line("    %s", line);
            used = 0;
        }
    }
    if (used) log_line("    %s", line);
}

GAME uintptr_t kDispatchReturn = 0x14304B8FC;  // where a message listener returns to in the dispatcher

// The exact call chain from a context, as far as the unwind data goes (functions the protection
// rewrote have none). In a frame that returns to the message dispatcher (0x14304B8FC), r14 is the message.
void log_unwound(const CONTEXT* c) {
    CONTEXT frame = *c;
    char line[1000];
    int used = 0;
    for (int depth = 0; depth < 24; depth++) {
        DWORD64 image = 0;
        PRUNTIME_FUNCTION entry = RtlLookupFunctionEntry(frame.Rip, &image, nullptr);
        used += snprintf(line + used, sizeof line - used, "%llx%s ", (unsigned long long)frame.Rip, entry ? "" : "?");
        if (!entry) break;
        void* handler_data = nullptr;
        DWORD64 establisher = 0;
        RtlVirtualUnwind(UNW_FLAG_NHANDLER, image, frame.Rip, entry, &frame, &handler_data, &establisher, nullptr);
        if (!frame.Rip || frame.Rip < kImageBase || frame.Rip >= g_image_end) break;
        uint32_t ids[2] = {};
        SIZE_T got = 0;
        if (frame.Rip == kDispatchReturn && ReadProcessMemory(GetCurrentProcess(), (char*)frame.R14 + 8, ids, sizeof ids, &got) && got == sizeof ids)
            used += snprintf(line + used, sizeof line - used, "[message %08x/%08x] ", ids[0], ids[1]);
    }
    log_line("  unwound: %s", line);
}

// Logs where the game faults, so that a crash leaves a trace: the faulting instruction, the address
// it touched, and the values on the stack that can be return addresses into the game.
static int g_faults_logged = 0;

static LONG CALLBACK fault_logger(EXCEPTION_POINTERS* info) {
    const EXCEPTION_RECORD* record = info->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION || g_faults_logged >= 3) return EXCEPTION_CONTINUE_SEARCH;
    uintptr_t at = (uintptr_t)record->ExceptionAddress;
    if (at < kImageBase || at >= g_image_end) return EXCEPTION_CONTINUE_SEARCH;
    g_faults_logged++;
    const CONTEXT* c = info->ContextRecord;
    log_line("access violation at %p (%s %p); rcx %p rdx %p rbx %p rsi %p rdi %p", record->ExceptionAddress,
             record->ExceptionInformation[0] ? "writing" : "reading", (void*)record->ExceptionInformation[1], (void*)c->Rcx,
             (void*)c->Rdx, (void*)c->Rbx, (void*)c->Rsi, (void*)c->Rdi);
    const uintptr_t* slot = (const uintptr_t*)c->Rsp;
    const uintptr_t* top = (const uintptr_t*)((NT_TIB*)NtCurrentTeb())->StackBase;
    char line[1000];
    int used = 0, found = 0;
    for (; slot < top && found < 40; slot++) {
        if (*slot < g_code_start + 8 || *slot >= g_code_end || !follows_call(*slot)) continue;
        used += snprintf(line + used, sizeof line - used, "%llx ", (unsigned long long)*slot);
        if (++found % 8 == 0) {
            log_line("    %s", line);
            used = 0;
        }
    }
    if (used) log_line("    %s", line);
    log_unwound(c);
    const struct {
        const char* name;
        DWORD64 value;
    } registers[] = {{"rcx", c->Rcx}, {"rdx", c->Rdx}, {"rbx", c->Rbx}, {"rsi", c->Rsi}, {"rdi", c->Rdi}, {"rbp", c->Rbp}};
    used = 0;
    for (const auto& r : registers) {
        uintptr_t table = 0;
        SIZE_T got = 0;
        if (r.value > 0x10000 && ReadProcessMemory(GetCurrentProcess(), (void*)r.value, &table, sizeof table, &got) && got == sizeof table &&
            table >= kImageBase && table < g_image_end)
            used += snprintf(line + used, sizeof line - used, "%s->%llx ", r.name, (unsigned long long)table);
    }
    if (used) log_line("  tables: %s", line);
    return EXCEPTION_CONTINUE_SEARCH;
}

void install_fault_logger() {
    AddVectoredExceptionHandler(1, fault_logger);
}

void open_log(HMODULE self, bool host) {
    wchar_t path[MAX_PATH];
    DWORD length = GetModuleFileNameW(self, path, MAX_PATH);
    while (length && path[length - 1] != L'\\' && path[length - 1] != L'/') length--;
    if (length + 24 > MAX_PATH) return;
    wcscpy(path + length, host ? L"anchor-host.log" : L"anchor-join.log");
    g_log = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, CREATE_ALWAYS,
                        FILE_ATTRIBUTE_NORMAL, nullptr);
}

}  // namespace anchor
