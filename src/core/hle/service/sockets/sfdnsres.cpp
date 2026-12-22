// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <cstdio>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

#include "common/string_util.h"
#include "common/swap.h"
#include "core/core.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/sockets/sfdnsres.h"
#include "core/hle/service/sockets/sfdnsres_redirect.h"
#include "core/hle/service/sockets/sockets.h"
#include "core/hle/service/sockets/sockets_translate.h"
#include "core/internal_network/network.h"
#include "core/memory.h"

namespace Service::Sockets {

SFDNSRES::SFDNSRES(Core::System& system_) : ServiceFramework{system_, "sfdnsres"} {
    static const FunctionInfo functions[] = {
        {0, nullptr, "SetDnsAddressesPrivateRequest"},
        {1, nullptr, "GetDnsAddressPrivateRequest"},
        {2, &SFDNSRES::GetHostByNameRequest, "GetHostByNameRequest"},
        {3, nullptr, "GetHostByAddrRequest"},
        {4, nullptr, "GetHostStringErrorRequest"},
        {5, &SFDNSRES::GetGaiStringErrorRequest, "GetGaiStringErrorRequest"},
        {6, &SFDNSRES::GetAddrInfoRequest, "GetAddrInfoRequest"},
        {7, nullptr, "GetNameInfoRequest"},
        {8, nullptr, "RequestCancelHandleRequest"},
        {9, nullptr, "CancelRequest"},
        {10, &SFDNSRES::GetHostByNameRequestWithOptions, "GetHostByNameRequestWithOptions"},
        {11, nullptr, "GetHostByAddrRequestWithOptions"},
        {12, &SFDNSRES::GetAddrInfoRequestWithOptions, "GetAddrInfoRequestWithOptions"},
        {13, &SFDNSRES::GetNameInfoRequestWithOptions, "GetNameInfoRequestWithOptions"},
        {14, &SFDNSRES::ResolverSetOptionRequest, "ResolverSetOptionRequest"},
        {15, nullptr, "ResolverGetOptionRequest"},
    };
    RegisterHandlers(functions);
}

SFDNSRES::~SFDNSRES() = default;

// [OpenPak] See the declaration in sfdnsres.h.
static std::mutex g_last_host_mutex;
static std::unordered_map<std::string, std::string> g_last_host_for_ip;

void SetLastHostForIp(const std::string& ip, const std::string& host) {
    std::lock_guard lock(g_last_host_mutex);
    g_last_host_for_ip[ip] = host;
}

std::string GetLastHostForIp(const std::string& ip) {
    std::lock_guard lock(g_last_host_mutex);
    auto it = g_last_host_for_ip.find(ip);
    if (it != g_last_host_for_ip.end()) {
        return it->second;
    }
    return "";
}

// [OpenPak] Ported from DEN's [Nextendo] hook: record "port -> resolved IP" at resolution time so
// BSD::ConnectImpl can recover the address for that exact port when a title later connects with a
// zeroed IP (Splatoon 3's gRPC stack). Keyed by port, not "last resolution overall"; port 0 is
// never recorded or looked up.
static std::mutex g_last_ip_for_port_mutex;
static std::unordered_map<u16, Network::IPv4Address> g_last_ip_for_port;

void SetLastIpForPort(u16 port, Network::IPv4Address ip) {
    if (port == 0) {
        return;
    }
    std::lock_guard lock(g_last_ip_for_port_mutex);
    g_last_ip_for_port[port] = ip;
}

std::optional<Network::IPv4Address> GetLastIpForPort(u16 port) {
    if (port == 0) {
        return std::nullopt;
    }
    std::lock_guard lock(g_last_ip_for_port_mutex);
    auto it = g_last_ip_for_port.find(port);
    if (it != g_last_ip_for_port.end()) {
        return it->second;
    }
    return std::nullopt;
}

enum class NetDbError : s32 {
    Internal = -1,
    Success = 0,
    HostNotFound = 1,
    TryAgain = 2,
    NoRecovery = 3,
    NoData = 4,
};

static NetDbError GetAddrInfoErrorToNetDbError(GetAddrInfoError result) {
    // These combinations have been verified on console (but are not
    // exhaustive).
    switch (result) {
    case GetAddrInfoError::SUCCESS:
        return NetDbError::Success;
    case GetAddrInfoError::AGAIN:
        return NetDbError::TryAgain;
    case GetAddrInfoError::NODATA:
        return NetDbError::HostNotFound;
    case GetAddrInfoError::SERVICE:
        return NetDbError::Success;
    default:
        return NetDbError::HostNotFound;
    }
}

static Errno GetAddrInfoErrorToErrno(GetAddrInfoError result) {
    // These combinations have been verified on console (but are not
    // exhaustive).
    switch (result) {
    case GetAddrInfoError::SUCCESS:
        // Note: Sometimes a successful lookup sets errno to EADDRNOTAVAIL for
        // some reason, but that doesn't seem useful to implement.
        return Errno::SUCCESS;
    case GetAddrInfoError::AGAIN:
        return Errno::SUCCESS;
    case GetAddrInfoError::NODATA:
        return Errno::SUCCESS;
    case GetAddrInfoError::SERVICE:
        return Errno::INVAL;
    default:
        return Errno::SUCCESS;
    }
}

template <typename T>
static void Append(std::vector<u8>& vec, T t) {
    const size_t offset = vec.size();
    vec.resize(offset + sizeof(T));
    std::memcpy(vec.data() + offset, &t, sizeof(T));
}

static void AppendNulTerminated(std::vector<u8>& vec, std::string_view str) {
    const size_t offset = vec.size();
    vec.resize(offset + str.size() + 1);
    std::memmove(vec.data() + offset, str.data(), str.size());
}

using LookupResult = std::variant<std::vector<Network::AddrInfo>, GetAddrInfoError>;

// The answer for a redirected name: one IPv4 entry, OpenPak's address, the guest's port.
static LookupResult RedirectAnswer(const std::string& address, const std::string& host,
                                   const std::optional<std::string>& service) {
    u32 port = 0;
    if (service.has_value()) {
        for (const char c : *service) {
            if (c < '0' || c > '9') {
                return GetAddrInfoError::SERVICE;
            }
            port = port * 10 + static_cast<u32>(c - '0');
            if (port > 0xFFFF) {
                return GetAddrInfoError::SERVICE;
            }
        }
    }
    Network::IPv4Address ip{};
    unsigned parts[4]{};
    if (std::sscanf(address.c_str(), "%u.%u.%u.%u", &parts[0], &parts[1], &parts[2], &parts[3]) !=
        4) {
        return GetAddrInfoError::FAIL;
    }
    for (std::size_t i = 0; i < ip.size(); ++i) {
        ip[i] = static_cast<u8>(parts[i]);
    }
    Network::AddrInfo info{};
    info.family = Network::Domain::INET;
    info.socket_type = Network::Type::Unspecified;
    info.protocol = Network::Protocol::IP;
    info.addr = Network::SockAddrIn{.family = Network::Domain::INET, .ip = ip,
                                    .portno = static_cast<u16>(port)};
    // [OpenPak] Ported from DEN's [Nextendo] hook: keep the canonical name as the real host, not
    // the redirected address -- some titles build their HTTP/2 :authority header from it.
    info.canon_name = host;
    // [OpenPak] Remember the original hostname for this redirected address, so the SSL backend
    // can recover it when the game connects to the raw IP.
    SetLastHostForIp(Network::IPv4AddressToString(ip), host);
    // [OpenPak] Ported from DEN's [Nextendo] hook: record the resolved IP for the requested port
    // so BSD::ConnectImpl can recover a zeroed address later (Splatoon 3's gRPC stack).
    if (port != 0) {
        SetLastIpForPort(static_cast<u16>(port), ip);
    }
    return std::vector<Network::AddrInfo>{info};
}

// The decision for a name, without the host resolver: a redirect or a refusal is answered here,
// HostDns is left to the caller.
static std::optional<LookupResult> DecideLookup(const Dns::Decision& decision,
                                                const std::optional<std::string>& service) {
    switch (decision.verdict) {
    case Dns::Verdict::Redirect:
        LOG_INFO(Service, "sfdnsres: {} -> {} ({})", decision.host, decision.address,
                 decision.reason);
        return RedirectAnswer(decision.address, decision.host, service);
    case Dns::Verdict::FailClosed:
        LOG_INFO(Service, "sfdnsres: {} fails closed ({}); the host resolver is not asked",
                 decision.host, decision.reason);
        return GetAddrInfoError::NODATA;
    case Dns::Verdict::HostDns:
    default:
        return std::nullopt;
    }
}

static LookupResult HostLookup(const std::string& host, const std::optional<std::string>& service) {
    LOG_DEBUG(Service, "sfdnsres: {} goes to the host resolver", host);
    auto res_v = Network::GetAddressInfo(host, service);
    if (auto* res = std::get_if<std::vector<Network::AddrInfo>>(&res_v)) {
        return std::move(*res);
    }
    return Translate(std::get<Network::GetAddrInfoError>(res_v));
}

// nsd first when the guest asked for it, then the decision, then the host resolver.
static LookupResult ResolveName(std::string host, const std::optional<std::string>& service,
                                bool use_nsd_resolve) {
    if (use_nsd_resolve) {
        host = Dns::NsdResolve(host);
    }
    const Dns::Decision decision = Dns::Decide(host);
    if (auto answer = DecideLookup(decision, service)) {
        return std::move(*answer);
    }
    return HostLookup(decision.host, service);
}

// We implement gethostbyname using the host's getaddrinfo rather than the
// host's gethostbyname, because it simplifies portability: e.g., getaddrinfo
// behaves the same on Unix and Windows, unlike gethostbyname where Windows
// doesn't implement h_errno.
static std::vector<u8> SerializeAddrInfoAsHostEnt(const std::vector<Network::AddrInfo>& vec,
                                                  std::string_view host) {

    std::vector<u8> data;
    // h_name: use the input hostname (append nul-terminated)
    AppendNulTerminated(data, host);
    // h_aliases: leave empty

    Append<u32_be>(data, 0); // count of h_aliases
    // (If the count were nonzero, the aliases would be appended as nul-terminated here.)
    Append<u16_be>(data, static_cast<u16>(Domain::INET)); // h_addrtype
    Append<u16_be>(data, sizeof(Network::IPv4Address));   // h_length
    // h_addr_list:
    size_t count = vec.size();
    ASSERT(count <= UINT32_MAX);
    Append<u32_be>(data, static_cast<uint32_t>(count));
    for (const Network::AddrInfo& addrinfo : vec) {
        // On the Switch, this is passed through htonl despite already being
        // big-endian, so it ends up as little-endian.
        Append<u32_le>(data, Network::IPv4AddressToInteger(addrinfo.addr.ip));

        LOG_INFO(Service, "Resolved host '{}' to IPv4 address {}", host,
                 Network::IPv4AddressToString(addrinfo.addr.ip));
    }
    return data;
}

static std::pair<u32, GetAddrInfoError> GetHostByNameRequestImpl(HLERequestContext& ctx) {
    struct InputParameters {
        u8 use_nsd_resolve;
        u32 cancel_handle;
        u64 process_id;
    };
    static_assert(sizeof(InputParameters) == 0x10);

    IPC::RequestParser rp{ctx};
    const auto parameters = rp.PopRaw<InputParameters>();

    const auto host_buffer = ctx.ReadBuffer(0);
    const std::string host = Common::StringFromBuffer(host_buffer);
    // For now, ignore options, which are in input buffer 1 for GetHostByNameRequestWithOptions.

    auto res_v = ResolveName(host, /*service*/ std::nullopt, (parameters.use_nsd_resolve & 1) != 0);
    if (auto* res = std::get_if<std::vector<Network::AddrInfo>>(&res_v)) {
        const std::vector<u8> data = SerializeAddrInfoAsHostEnt(*res, host);
        const u32 data_size = u32(data.size());
        ctx.WriteBuffer(data, 0);
        return {data_size, GetAddrInfoError::SUCCESS};
    }
    return {0, std::get<GetAddrInfoError>(res_v)};
}

void SFDNSRES::GetHostByNameRequest(HLERequestContext& ctx) {
    auto [data_size, emu_gai_err] = GetHostByNameRequestImpl(ctx);

    struct OutputParameters {
        NetDbError netdb_error;
        Errno bsd_errno;
        u32 data_size;
    };
    static_assert(sizeof(OutputParameters) == 0xc);

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.PushRaw(OutputParameters{
        .netdb_error = GetAddrInfoErrorToNetDbError(emu_gai_err),
        .bsd_errno = GetAddrInfoErrorToErrno(emu_gai_err),
        .data_size = data_size,
    });
}

void SFDNSRES::GetHostByNameRequestWithOptions(HLERequestContext& ctx) {
    auto [data_size, emu_gai_err] = GetHostByNameRequestImpl(ctx);

    struct OutputParameters {
        u32 data_size;
        NetDbError netdb_error;
        Errno bsd_errno;
    };
    static_assert(sizeof(OutputParameters) == 0xc);

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.PushRaw(OutputParameters{
        .data_size = data_size,
        .netdb_error = GetAddrInfoErrorToNetDbError(emu_gai_err),
        .bsd_errno = GetAddrInfoErrorToErrno(emu_gai_err),
    });
}

static std::vector<u8> SerializeAddrInfo(const std::vector<Network::AddrInfo>& vec,
                                         std::string_view host) {
    // Adapted from
    // https://github.com/switchbrew/libnx/blob/c5a9a909a91657a9818a3b7e18c9b91ff0cbb6e3/nx/source/runtime/resolver.c#L190
    std::vector<u8> data;

    for (const Network::AddrInfo& addrinfo : vec) {
        // serialized addrinfo:
        Append<u32_be>(data, 0xBEEFCAFE);                                        // magic
        Append<u32_be>(data, 0);                                                 // ai_flags
        Append<u32_be>(data, static_cast<u32>(Translate(addrinfo.family)));      // ai_family
        Append<u32_be>(data, static_cast<u32>(Translate(addrinfo.socket_type))); // ai_socktype
        Append<u32_be>(data, static_cast<u32>(Translate(addrinfo.protocol)));    // ai_protocol
        Append<u32_be>(data, 16); // ai_addrlen
        // ^ *not* sizeof(SerializedSockAddrIn), not that it matters since they're the same size

        // ai_addr: BSD-style sockaddr_in -- sin_len (16) then sin_family. Writing sin_family as a
        // single u16_be left sin_len implicitly 0, so a guest resolver that trusts sin_len
        // (Splatoon 3's gRPC stack) read a zero-length address and fell back to 0.0.0.0. DEN's own
        // `sizeof(SockAddrIn)` is the 0x100 padded guest struct (so its u8 cast of it was 0); the
        // correct sin_len is the real sockaddr_in size, 16.
        Append<u8>(data, 16);                                                  // sin_len
        Append<u8>(data, static_cast<u8>(Translate(addrinfo.addr.family)));    // sin_family
        // On the Switch, the following fields are passed through htonl despite
        // already being big-endian, so they end up as little-endian.
        Append<u16_le>(data, addrinfo.addr.portno);                            // sin_port
        Append<u32_le>(data, Network::IPv4AddressToInteger(addrinfo.addr.ip)); // sin_addr
        data.resize(data.size() + 8, 0);                                       // sin_zero

        if (addrinfo.canon_name.has_value()) {
            AppendNulTerminated(data, *addrinfo.canon_name);
        } else {
            data.push_back(0);
        }

        LOG_INFO(Service, "Resolved host '{}' to IPv4 address {}", host,
                 Network::IPv4AddressToString(addrinfo.addr.ip));
    }

    data.resize(data.size() + 4, 0); // 4-byte sentinel value

    return data;
}

static std::pair<u32, GetAddrInfoError> GetAddrInfoRequestImpl(HLERequestContext& ctx) {
    struct InputParameters {
        u8 use_nsd_resolve;
        u32 cancel_handle;
        u64 process_id;
    };
    static_assert(sizeof(InputParameters) == 0x10);

    IPC::RequestParser rp{ctx};
    const auto parameters = rp.PopRaw<InputParameters>();

    const auto host_buffer = ctx.ReadBuffer(0);
    const std::string host = Common::StringFromBuffer(host_buffer);

    std::optional<std::string> service = std::nullopt;
    if (ctx.CanReadBuffer(1)) {
        const std::span<const u8> service_buffer = ctx.ReadBuffer(1);
        service = Common::StringFromBuffer(service_buffer);
        if (service->empty()) {
            service = std::nullopt;
        }
    }

    // Serialized hints are also passed in a buffer, but are ignored for now.

    auto res_v = ResolveName(host, service, (parameters.use_nsd_resolve & 1) != 0);
    if (auto* res = std::get_if<std::vector<Network::AddrInfo>>(&res_v)) {
        const std::vector<u8> data = SerializeAddrInfo(*res, host);
        const u32 data_size = u32(data.size());
        ctx.WriteBuffer(data, 0);
        return {data_size, GetAddrInfoError::SUCCESS};
    }
    return {0, std::get<GetAddrInfoError>(res_v)};
}

void SFDNSRES::GetAddrInfoRequest(HLERequestContext& ctx) {
    auto [data_size, emu_gai_err] = GetAddrInfoRequestImpl(ctx);

    struct OutputParameters {
        Errno bsd_errno;
        GetAddrInfoError gai_error;
        u32 data_size;
    };
    static_assert(sizeof(OutputParameters) == 0xc);

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.PushRaw(OutputParameters{
        .bsd_errno = GetAddrInfoErrorToErrno(emu_gai_err),
        .gai_error = emu_gai_err,
        .data_size = data_size,
    });
}

void SFDNSRES::GetGaiStringErrorRequest(HLERequestContext& ctx) {
    struct InputParameters {
        GetAddrInfoError gai_errno;
    };
    IPC::RequestParser rp{ctx};
    auto input = rp.PopRaw<InputParameters>();

    const std::string result = Translate(input.gai_errno);
    ctx.WriteBuffer(result);

    IPC::ResponseBuilder rb{ctx, 2};
    rb.Push(ResultSuccess);
}

void SFDNSRES::GetAddrInfoRequestWithOptions(HLERequestContext& ctx) {
    // Additional options are ignored
    auto [data_size, emu_gai_err] = GetAddrInfoRequestImpl(ctx);

    struct OutputParameters {
        u32 data_size;
        GetAddrInfoError gai_error;
        NetDbError netdb_error;
        Errno bsd_errno;
    };
    static_assert(sizeof(OutputParameters) == 0x10);

    IPC::ResponseBuilder rb{ctx, 6};
    rb.Push(ResultSuccess);
    rb.PushRaw(OutputParameters{
        .data_size = data_size,
        .gai_error = emu_gai_err,
        .netdb_error = GetAddrInfoErrorToNetDbError(emu_gai_err),
        .bsd_errno = GetAddrInfoErrorToErrno(emu_gai_err),
    });
}

void SFDNSRES::GetNameInfoRequestWithOptions(HLERequestContext& ctx) {
    // getnameinfo: reverse a sockaddr into host + service strings. Answered numerically
    // (NI_NUMERICHOST | NI_NUMERICSERV): host is the dotted-quad IPv4 and service the decimal port.
    // A reverse PTR lookup would block on the host resolver and has no answer for OpenPak's
    // console-server address, so the numeric form is deterministic and enough for a guest that only
    // renders or logs the peer (Minecraft Dungeons II does this, and used to hit the
    // unimplemented-function assert).
    struct InputParameters {
        u32 flags;
        u32 cancel_handle;
        u64 process_id;
    };
    static_assert(sizeof(InputParameters) == 0x10);

    IPC::RequestParser rp{ctx};
    rp.PopRaw<InputParameters>();

    GetAddrInfoError gai_error = GetAddrInfoError::FAIL;
    std::string host;
    std::string service;

    if (ctx.CanReadBuffer(0)) {
        const std::span<const u8> sa = ctx.ReadBuffer(0);
        // A BSD sockaddr_in: sin_len (1), sin_family (1, AF_INET=2), sin_port (2, network byte
        // order), sin_addr (4, network byte order), sin_zero (8). Only IPv4 is supported.
        if (sa.size() >= 8 && sa[1] == static_cast<u8>(Domain::INET)) {
            const Network::IPv4Address ip{sa[4], sa[5], sa[6], sa[7]};
            const u16 port = static_cast<u16>((sa[2] << 8) | sa[3]);
            host = Network::IPv4AddressToString(ip);
            service = std::to_string(port);
            gai_error = GetAddrInfoError::SUCCESS;
        } else {
            gai_error = GetAddrInfoError::FAMILY;
        }
    }

    if (gai_error == GetAddrInfoError::SUCCESS) {
        LOG_INFO(Service, "[OpenPak] sfdnsres getnameinfo: host '{}', service '{}'", host,
                 service);
        // getnameinfo returns nul-terminated strings; WriteBuffer(std::string) writes only the
        // string's own bytes, so include the terminator explicitly.
        host.push_back('\0');
        service.push_back('\0');
        ctx.WriteBuffer(host, 0);
        ctx.WriteBuffer(service, 1);
    } else {
        LOG_WARNING(Service,
                    "[OpenPak] sfdnsres getnameinfo: malformed or missing sockaddr; answered EAI "
                    "error {}",
                    static_cast<u32>(gai_error));
    }

    struct OutputParameters {
        u32 data_size;
        GetAddrInfoError gai_error;
        NetDbError netdb_error;
        Errno bsd_errno;
    };
    static_assert(sizeof(OutputParameters) == 0x10);

    IPC::ResponseBuilder rb{ctx, 6};
    rb.Push(ResultSuccess);
    rb.PushRaw(OutputParameters{
        .data_size = 0,
        .gai_error = gai_error,
        .netdb_error = GetAddrInfoErrorToNetDbError(gai_error),
        .bsd_errno = GetAddrInfoErrorToErrno(gai_error),
    });
}

void SFDNSRES::ResolverSetOptionRequest(HLERequestContext& ctx) {
    LOG_WARNING(Service, "(STUBBED) called");

    IPC::ResponseBuilder rb{ctx, 3};

    rb.Push(ResultSuccess);
    rb.Push<s32>(0); // bsd errno
}


DNS_PRIV::DNS_PRIV(Core::System& system_)
    : ServiceFramework{system_, "dns:priv"} {
    // clang-format off
    static const FunctionInfo functions[] = {
        {0, nullptr, "Cmd0"},
        {1, nullptr, "Cmd1"},
        {2, nullptr, "Cmd2"},
    };
    // clang-format on
    RegisterHandlers(functions);
}

DNS_PRIV::~DNS_PRIV() = default;


} // namespace Service::Sockets
