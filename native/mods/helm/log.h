// Helm's log: helm.log next to Helm.dll.

#pragma once

#include <windows.h>

namespace helm {

void open_log(HMODULE self);
void log_line(const char* format, ...);

}  // namespace helm
