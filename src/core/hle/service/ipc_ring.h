// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// [Eden Harbor] Diagnostic ring of the most recent service requests and the reply result word written
// for each. It is printed when the emulated program breaks (svcBreak), so a guest abort with a
// result like 2010-0212 (0x1A80A: module 10 = SF/CMIF) names the service call whose reply the game
// rejected. The idea follows blackbearreloaded/ProsperoEden PR #241 ("Service calls: the last 64
// recorded with their replies, printed when a game stops itself").

#pragma once

#include <string_view>

#include "common/common_types.h"

namespace Service {

/// Record one completed service request. `result` is the reply result word read back from the
/// response the service wrote; RecordIpcCall is also used with ResultNotImplementedMarker when a
/// request fell through to the unimplemented handler and got no reply at all.
void RecordIpcCall(std::string_view service, std::string_view function, u32 command,
                   u32 command_type, u32 result, u64 pid, u64 tid);

/// Marker recorded in place of the reply result when a request had no handler.
constexpr u32 ResultNotImplementedMarker = 0xFFFFFFFFu;

/// Log the recorded requests, oldest first. Calls made by `breaking_tid` are marked.
void DumpIpcRing(u64 breaking_tid);

} // namespace Service
