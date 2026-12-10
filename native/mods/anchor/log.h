// The log file next to the DLL, call stacks, and the fault logger.

#pragma once

#include "core.h"

namespace anchor {

void log_line(const char* format, ...);
void log_packet(const char* what, const sockaddr_in& who, const void* data, int size);
void log_stack();
void log_unwound(const CONTEXT* c);
void install_fault_logger();
void open_log(HMODULE self, bool host);

}  // namespace anchor
