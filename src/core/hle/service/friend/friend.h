// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <cstdint>
#include <functional>
#include <string>

#include "core/hle/service/service.h"

namespace Core {
class System;
}

namespace Service::Friend {

class Module final {
public:
    class Interface : public ServiceFramework<Interface> {
    public:
        explicit Interface(std::shared_ptr<Module> module_, Core::System& system_,
                           const char* name);
        ~Interface() override;

        void CreateFriendService(HLERequestContext& ctx);
        void CreateNotificationService(HLERequestContext& ctx);

    protected:
        std::shared_ptr<Module> module;
    };
};

void LoopProcess(Core::System& system);

/// [Eden Harbor] Android host notifier for a friend invitation that arrived through the OpenPak
/// push: (sender nickname, game title id hex or empty, invitation id). Registered by the Android
/// JNI layer; called on the OpenPak worker thread after the sender's picture prefetch.
using InvitationNotifier =
    std::function<void(const std::string& sender, const std::string& title_id,
                       std::uint64_t invitation_id)>;
void SetInvitationNotifier(InvitationNotifier notifier);

// [Eden Harbor] Harbor parity: am tells the friends module when a title starts and exits so the
// OpenPak presence knows which application (and NACP presence group) is running. Without it the
// published presence is always INACTIVE / appId 0 and friends cannot find a room by "search for
// a friend".
void OnApplicationStarted(Core::System& system, u64 program_id);
void OnApplicationExited();

} // namespace Service::Friend
