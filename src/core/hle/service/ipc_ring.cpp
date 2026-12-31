// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// [Eden Harbor] See ipc_ring.h.

#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <mutex>
#include <string_view>

#include "common/logging.h"
#include "core/hle/service/ipc_ring.h"

namespace Service {
namespace {

constexpr size_t RingCapacity = 256;

struct Entry {
    u64 time_ms{};
    u64 pid{};
    u64 tid{};
    u32 command{};
    u32 result{};
    u32 command_type{};
    char service[24]{};
    char function[40]{};
};

struct Ring {
    std::mutex mutex;
    std::array<Entry, RingCapacity> entries{};
    size_t next{};
    size_t count{};
};

Ring g_ring;

u64 NowMs() {
    using namespace std::chrono;
    return static_cast<u64>(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

void CopyName(char* dst, size_t size, std::string_view src) {
    const size_t n{std::min(src.size(), size - 1)};
    std::memcpy(dst, src.data(), n);
    dst[n] = '\0';
}

} // Anonymous namespace

void RecordIpcCall(std::string_view service, std::string_view function, u32 command,
                   u32 command_type, u32 result, u64 pid, u64 tid) {
    std::scoped_lock lock{g_ring.mutex};
    Entry& e{g_ring.entries[g_ring.next]};
    e.time_ms = NowMs();
    e.pid = pid;
    e.tid = tid;
    e.command = command;
    e.result = result;
    e.command_type = command_type;
    CopyName(e.service, sizeof(e.service), service);
    CopyName(e.function, sizeof(e.function), function);
    g_ring.next = (g_ring.next + 1) % RingCapacity;
    g_ring.count = std::min(g_ring.count + 1, RingCapacity);
}

void DumpIpcRing(u64 breaking_tid) {
    std::scoped_lock lock{g_ring.mutex};
    const u64 now{NowMs()};
    LOG_CRITICAL(Debug_Emulated,
                 "IPC ring: last {} service request(s), oldest first (breaking thread tid={}):",
                 g_ring.count, breaking_tid);
    const size_t first{(g_ring.next + RingCapacity - g_ring.count) % RingCapacity};
    for (size_t i = 0; i < g_ring.count; ++i) {
        const Entry& e{g_ring.entries[(first + i) % RingCapacity]};
        const s64 ago{static_cast<s64>(now) - static_cast<s64>(e.time_ms)};
        const char* const note{
            e.result == ResultNotImplementedMarker
                ? "  <== UNIMPLEMENTED, no reply was sent"
                : (breaking_tid != 0 && e.tid == breaking_tid ? "  <== breaking thread" : "")};
        LOG_CRITICAL(Debug_Emulated,
                     "  IPC[{:>3}] -{:>6} ms  {}.{} cmd={} type={} pid={} tid={} -> reply={:#010x}{}",
                     i, ago, e.service, e.function, e.command, e.command_type, e.pid, e.tid,
                     e.result, note);
    }
}

} // namespace Service
