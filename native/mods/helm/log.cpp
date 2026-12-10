// Helm's log: see log.h.

#include "log.h"

#include <stdarg.h>
#include <stdio.h>
#include <wchar.h>

namespace helm {

static HANDLE g_log = INVALID_HANDLE_VALUE;
static CRITICAL_SECTION g_log_lock;

void open_log(HMODULE self) {
    InitializeCriticalSection(&g_log_lock);
    wchar_t path[MAX_PATH];
    DWORD length = GetModuleFileNameW(self, path, MAX_PATH);
    if (!length || length >= MAX_PATH) return;
    wchar_t* slash = wcsrchr(path, L'\\');
    if (!slash || slash - path + 10 >= MAX_PATH) return;
    wcscpy(slash + 1, L"helm.log");
    g_log = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (g_log == INVALID_HANDLE_VALUE) {  // another copy of the game, from the same folder, holds it
        _snwprintf(slash + 1, MAX_PATH - (slash + 1 - path), L"helm-%lu.log", GetCurrentProcessId());
        g_log = CreateFileW(path, GENERIC_WRITE, FILE_SHARE_READ, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    }
}

void log_line(const char* format, ...) {
    if (g_log == INVALID_HANDLE_VALUE) return;
    char line[1024];
    SYSTEMTIME now;
    GetLocalTime(&now);
    int used = snprintf(line, sizeof line, "%02d:%02d:%02d.%03d ", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds);
    va_list args;
    va_start(args, format);
    int more = vsnprintf(line + used, sizeof line - used - 2, format, args);
    va_end(args);
    used = more < 0 ? used : used + more < (int)sizeof line - 2 ? used + more : (int)sizeof line - 2;
    line[used++] = '\r';
    line[used++] = '\n';
    EnterCriticalSection(&g_log_lock);
    DWORD written;
    WriteFile(g_log, line, used, &written, nullptr);
    LeaveCriticalSection(&g_log_lock);
}

}  // namespace helm
