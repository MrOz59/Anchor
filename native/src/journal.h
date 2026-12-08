// The journal on a guest's game: entry states, hidden entries and closed entries.

#pragma once

#include "core.h"
#include "side_channel.h"

namespace anchor {

extern Mirror g_journal_mirror;
const uintptr_t kClientJournal = 0x142A7CAC0;
extern bool g_journal_hidden_ready;
void build_journal();
void sync_closed_entries(bool now);
void apply_journal();
void check_journal_trace();
void watch_journal(bool host);

}  // namespace anchor
