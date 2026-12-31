// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2021 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "core/hle/kernel/k_typed_address.h"
#include "common/result.h"

namespace Kernel {
class KernelCore;
class KResourceLimit;
} // namespace Kernel

namespace Kernel::Board::Nintendo::Nx {

class KSystemControl {
public:
    // This can be overridden as needed.
    // [Eden Harbor] Harbor parity: two 4 MiB slots where the console has one: on firmware 23 the
    // Shop and the Login it starts (through playerSelect) are both the web program 0x1042, each
    // with a 4 MiB system resource. The Shop's process is gone by then on a console; the second
    // slot covers the case where its teardown here has not finished when Login is created.
    static constexpr size_t SecureAppletMemorySlotSize = 4 * 1024 * 1024; // 4_MB
    static constexpr size_t SecureAppletMemorySize = 2 * SecureAppletMemorySlotSize;

public:
    class Init {
    public:
        // Initialization.
        static std::size_t GetRealMemorySize();
        static std::size_t GetIntendedMemorySize();
        static KPhysicalAddress GetKernelPhysicalBaseAddress(KPhysicalAddress base_address);
        static bool ShouldIncreaseThreadResourceLimit();
        static std::size_t GetApplicationPoolSize();
        static std::size_t GetAppletPoolSize();
        static std::size_t GetMinimumNonSecureSystemPoolSize();
    };

    // Randomness.
    static u64 GenerateRandomRange(u64 min, u64 max);

    // Secure Memory.
    static size_t CalculateRequiredSecureMemorySize(size_t size, u32 pool);
    static Result AllocateSecureMemory(KernelCore& kernel, KVirtualAddress* out, size_t size,
                                       u32 pool);
    static void FreeSecureMemory(KernelCore& kernel, KVirtualAddress address, size_t size,
                                 u32 pool);

    // Insecure Memory.
    static KResourceLimit* GetInsecureMemoryResourceLimit(KernelCore& kernel);
    static u32 GetInsecureMemoryPool();
};

} // namespace Kernel::Board::Nintendo::Nx
