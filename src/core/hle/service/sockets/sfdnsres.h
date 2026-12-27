// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>
#include <string>

#include "core/hle/service/service.h"
#include "core/internal_network/network.h"

namespace Core {
class System;
}

namespace Service::Sockets {

class SFDNSRES final : public ServiceFramework<SFDNSRES> {
public:
    explicit SFDNSRES(Core::System& system_);
    ~SFDNSRES() override;

private:
    void GetHostByNameRequest(HLERequestContext& ctx);
    void GetGaiStringErrorRequest(HLERequestContext& ctx);
    void GetHostByNameRequestWithOptions(HLERequestContext& ctx);
    void GetAddrInfoRequest(HLERequestContext& ctx);
    void GetAddrInfoRequestWithOptions(HLERequestContext& ctx);
    void GetNameInfoRequest(HLERequestContext& ctx);
    void GetNameInfoRequestWithOptions(HLERequestContext& ctx);
    void ResolverSetOptionRequest(HLERequestContext& ctx);
};

class DNS_PRIV final : public ServiceFramework<DNS_PRIV> {
public:
    explicit DNS_PRIV(Core::System& system_);
    ~DNS_PRIV() override;
};

// [OpenPak] The last hostname each redirected address stood in for, keyed by the OpenPak address
// the guest was answered. The SSL backend reads it to recover the original hostname when a game
// later connects to that raw IP (SNI injection + skip cert verification).
void SetLastHostForIp(const std::string& ip, const std::string& host);
std::string GetLastHostForIp(const std::string& ip);

// [OpenPak] Port-keyed zeroed-address recovery, ported from DEN's [Nextendo] hook. Some titles
// (Splatoon 3's gRPC/HTTP2 stack, not NEX) lose the resolved address in their own addrinfo
// handling and fall back to connect() with a zeroed IP, keeping only the port they resolved for.
// BSD::ConnectImpl uses GetLastIpForPort to recover the IP a redirected hostname resolved to for
// that exact port. Keyed by port, not "last resolution overall": a P2P socket targets another
// console's port, for which no redirect exists and none should be substituted.
void SetLastIpForPort(u16 port, Network::IPv4Address ip);
std::optional<Network::IPv4Address> GetLastIpForPort(u16 port);

} // namespace Service::Sockets
