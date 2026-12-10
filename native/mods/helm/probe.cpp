// Diagnostics: how the game looks for its gamepads before it reads them. Helm stands in front of
// the device enumeration functions (SetupAPI, HID, Raw Input) and logs their first calls, with the
// device paths they return. Nothing is changed.

#include "probe.h"

#include <windows.h>
#include <setupapi.h>
#include <hidsdi.h>

#include "../../shared/exports.h"
#include "log.h"

namespace helm {

namespace {

const LONG kLogged = 40;  // calls logged per function

#define ORIGINAL(name) static decltype(&name) original_##name = nullptr
ORIGINAL(SetupDiGetClassDevsW);
ORIGINAL(SetupDiEnumDeviceInterfaces);
ORIGINAL(SetupDiGetDeviceInterfaceDetailW);
ORIGINAL(HidD_GetAttributes);
ORIGINAL(GetRawInputDeviceList);
ORIGINAL(GetRawInputDeviceInfoW);
ORIGINAL(RegisterRawInputDevices);
ORIGINAL(CreateFileW);

volatile LONG g_counts[8] = {};

bool first(int which) {
    return InterlockedIncrement(&g_counts[which]) <= kLogged;
}

HDEVINFO WINAPI probe_SetupDiGetClassDevsW(const GUID* guid, PCWSTR enumerator, HWND parent, DWORD flags) {
    HDEVINFO result = original_SetupDiGetClassDevsW(guid, enumerator, parent, flags);
    if (first(0))
        log_line("SetupDiGetClassDevsW(class %08lx-%04x, %ls, flags %lx) -> %p", guid ? guid->Data1 : 0, guid ? guid->Data2 : 0,
                 enumerator ? enumerator : L"-", flags, result);
    return result;
}

BOOL WINAPI probe_SetupDiEnumDeviceInterfaces(HDEVINFO set, PSP_DEVINFO_DATA info, const GUID* guid, DWORD index,
                                              PSP_DEVICE_INTERFACE_DATA data) {
    BOOL result = original_SetupDiEnumDeviceInterfaces(set, info, guid, index, data);
    if (first(1)) log_line("SetupDiEnumDeviceInterfaces(%p, index %lu) -> %d", set, index, result);
    return result;
}

BOOL WINAPI probe_SetupDiGetDeviceInterfaceDetailW(HDEVINFO set, PSP_DEVICE_INTERFACE_DATA data,
                                                   PSP_DEVICE_INTERFACE_DETAIL_DATA_W detail, DWORD size, PDWORD needed,
                                                   PSP_DEVINFO_DATA info) {
    BOOL result = original_SetupDiGetDeviceInterfaceDetailW(set, data, detail, size, needed, info);
    if (result && detail && first(2)) log_line("  device path %ls", detail->DevicePath);
    return result;
}

BOOLEAN WINAPI probe_HidD_GetAttributes(HANDLE device, PHIDD_ATTRIBUTES attributes) {
    BOOLEAN result = original_HidD_GetAttributes(device, attributes);
    if (first(3))
        log_line("HidD_GetAttributes -> %d, vendor %04x product %04x", result, result ? attributes->VendorID : 0,
                 result ? attributes->ProductID : 0);
    return result;
}

UINT WINAPI probe_GetRawInputDeviceList(PRAWINPUTDEVICELIST list, PUINT count, UINT size) {
    UINT result = original_GetRawInputDeviceList(list, count, size);
    if (first(4)) log_line("GetRawInputDeviceList(%p) -> %d, count %u", list, (int)result, count ? *count : 0);
    return result;
}

UINT WINAPI probe_GetRawInputDeviceInfoW(HANDLE device, UINT command, LPVOID data, PUINT size) {
    UINT result = original_GetRawInputDeviceInfoW(device, command, data, size);
    if (first(5)) {
        if (command == RIDI_DEVICENAME && data && (int)result > 0)
            log_line("GetRawInputDeviceInfoW(%p, name) -> %ls", device, (const wchar_t*)data);
        else
            log_line("GetRawInputDeviceInfoW(%p, command %x) -> %d", device, command, (int)result);
    }
    return result;
}

BOOL WINAPI probe_RegisterRawInputDevices(PCRAWINPUTDEVICE devices, UINT count, UINT size) {
    BOOL result = original_RegisterRawInputDevices(devices, count, size);
    if (first(6))
        for (UINT i = 0; i < count; i++)
            log_line("RegisterRawInputDevices: usage page %x usage %x flags %lx -> %d", devices[i].usUsagePage,
                     devices[i].usUsage, devices[i].dwFlags, result);
    return result;
}

HANDLE WINAPI probe_CreateFileW(LPCWSTR name, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES security, DWORD creation,
                                DWORD flags, HANDLE templ) {
    HANDLE result = original_CreateFileW(name, access, share, security, creation, flags, templ);
    // Only device paths: \\?\hid#... and the like.
    if (name && name[0] == L'\\' && name[1] == L'\\' && first(7)) log_line("CreateFileW(%ls) -> %p", name, result);
    return result;
}

template <typename T>
void stand(const wchar_t* dll, const char* name, T replacement, T* original) {
    HMODULE module = GetModuleHandleW(dll);
    if (!module) module = LoadLibraryW(dll);
    *original = (T)shared::redirect_export(module, name, (void*)replacement);
    if (!*original) log_line("probe: cannot stand in front of %ls!%s", dll, name);
}

}  // namespace

void install_probe() {
    stand(L"setupapi.dll", "SetupDiGetClassDevsW", probe_SetupDiGetClassDevsW, &original_SetupDiGetClassDevsW);
    stand(L"setupapi.dll", "SetupDiEnumDeviceInterfaces", probe_SetupDiEnumDeviceInterfaces,
          &original_SetupDiEnumDeviceInterfaces);
    stand(L"setupapi.dll", "SetupDiGetDeviceInterfaceDetailW", probe_SetupDiGetDeviceInterfaceDetailW,
          &original_SetupDiGetDeviceInterfaceDetailW);
    stand(L"hid.dll", "HidD_GetAttributes", probe_HidD_GetAttributes, &original_HidD_GetAttributes);
    stand(L"user32.dll", "GetRawInputDeviceList", probe_GetRawInputDeviceList, &original_GetRawInputDeviceList);
    stand(L"user32.dll", "GetRawInputDeviceInfoW", probe_GetRawInputDeviceInfoW, &original_GetRawInputDeviceInfoW);
    stand(L"user32.dll", "RegisterRawInputDevices", probe_RegisterRawInputDevices, &original_RegisterRawInputDevices);
    stand(L"kernel32.dll", "CreateFileW", probe_CreateFileW, &original_CreateFileW);
    log_line("probe: watching device enumeration");
}

}  // namespace helm
