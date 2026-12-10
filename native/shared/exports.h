// Standing in front of a system DLL's function: its entry in the DLL's export table is pointed at a
// mod's function, so that whoever looks the function up afterwards (GetProcAddress, or a copy
// protection that walks the export table itself) gets the mod's. Callers that already hold the
// address keep the original. Nothing's code is changed: like a method table, the export table is a
// table of addresses (32-bit offsets from the DLL's base, so the mod's function is reached through
// a small jump placed within reach of the DLL).

#pragma once

namespace shared {

// Points `module`'s export `name` at `replacement`. Returns the original function, or nullptr (and
// changes nothing) if the export is missing or a jump cannot be placed within reach.
void* redirect_export(void* module, const char* name, void* replacement);

}  // namespace shared
