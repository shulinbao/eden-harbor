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

#include <fmt/format.h>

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
        {7, &SFDNSRES::GetNameInfoRequest, "GetNameInfoRequest"},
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

// [OpenPak] Ported from Harbor (66d46bad2b, openpak/prds#757): POSIX getaddrinfo(NULL, service,
// &hints, &res). Unreal Engine 5's UIpNetDriver calls it with AI_PASSIVE to find its local bind
// address before creating UDP sockets. Answer it locally instead of failing closed in DNS:
// AI_PASSIVE yields 0.0.0.0 (INADDR_ANY), otherwise loopback 127.0.0.1. The Switch serialized
// hints layout is [magic:be32=0xBEEFCAFE][ai_flags:be32][ai_family:be32][ai_socktype:be32]
// [ai_protocol:be32]...
static std::optional<LookupResult> EmptyHostAddrInfo(const std::string& host,
                                                     const std::optional<std::string>& service,
                                                     std::span<const u8> hints_buffer) {
    if (!host.empty() || !service.has_value()) {
        return std::nullopt;
    }
    constexpr u32 AI_PASSIVE_FLAG = 0x1;
    bool passive = false;
    Network::Type sock_type = Network::Type::Unspecified;
    Network::Protocol protocol = Network::Protocol::IP;
    if (hints_buffer.size() >= 20) {
        const auto read_be32 = [&](std::size_t off) -> u32 {
            return (static_cast<u32>(hints_buffer[off]) << 24) |
                   (static_cast<u32>(hints_buffer[off + 1]) << 16) |
                   (static_cast<u32>(hints_buffer[off + 2]) << 8) |
                   static_cast<u32>(hints_buffer[off + 3]);
        };
        if (read_be32(0) == 0xBEEFCAFEu) {
            passive = (read_be32(4) & AI_PASSIVE_FLAG) != 0;
            const u32 st = read_be32(12);
            const u32 pr = read_be32(16);
            if (st == static_cast<u32>(Type::STREAM)) {
                sock_type = Network::Type::STREAM;
            } else if (st == static_cast<u32>(Type::DGRAM)) {
                sock_type = Network::Type::DGRAM;
            }
            if (pr == static_cast<u32>(Protocol::TCP)) {
                protocol = Network::Protocol::TCP;
            } else if (pr == static_cast<u32>(Protocol::UDP)) {
                protocol = Network::Protocol::UDP;
            }
        }
    }
    const char* addr = passive ? "0.0.0.0" : "127.0.0.1";
    LOG_INFO(Service, "sfdnsres: empty host with service '{}' (passive={}) -> {} (local)",
             *service, passive, addr);
    auto res = RedirectAnswer(addr, host, service);
    if (auto* vec = std::get_if<std::vector<Network::AddrInfo>>(&res); vec && !vec->empty()) {
        vec->front().socket_type = sock_type;
        vec->front().protocol = protocol;
    }
    return res;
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

    std::span<const u8> hints_buffer{};
    if (ctx.CanReadBuffer(2)) {
        hints_buffer = ctx.ReadBuffer(2);
    }

    // [OpenPak] Ported from Harbor (66d46bad2b, openpak/prds#757): Unreal Engine 5 calls
    // GetAddrInfo(nullptr, "0", AI_PASSIVE) to discover its local bind address before creating
    // UDP sockets. Answer empty-host + service queries locally instead of failing closed in DNS.
    auto res_v = [&]() -> LookupResult {
        if (auto local = EmptyHostAddrInfo(host, service, hints_buffer)) {
            return std::move(*local);
        }
        return ResolveName(host, service, (parameters.use_nsd_resolve & 1) != 0);
    }();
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

// [OpenPak] Ported from Harbor (63328cdd29, 66d46bad2b): implement getnameinfo for both IPC
// variants. Games using PlayFab Party / Unreal Engine call getnameinfo() when connecting to
// online sessions; the plain cmd 7 previously tripped the unimplemented-function assert, and the
// options variant only handled IPv4 in this tree. This answers numerically (NI_NUMERICHOST |
// NI_NUMERICSERV) for AF_INET and AF_INET6 (including IPv4-mapped addresses) and checks the
// caller's output buffer sizes.
static GetAddrInfoError GetNameInfoRequestImpl(HLERequestContext& ctx) {
    const auto addr_buf = ctx.ReadBuffer(0);
    if (addr_buf.size() < 2) {
        return GetAddrInfoError::FAMILY;
    }
    const u8 family = addr_buf[1];
    std::string host_str;
    std::string serv_str;

    if (family == static_cast<u8>(Domain::INET)) {
        if (addr_buf.size() < 8) {
            return GetAddrInfoError::FAMILY;
        }
        const u16 port = static_cast<u16>((static_cast<u16>(addr_buf[2]) << 8) | addr_buf[3]);
        host_str = fmt::format("{}.{}.{}.{}", addr_buf[4], addr_buf[5], addr_buf[6], addr_buf[7]);
        serv_str = fmt::format("{}", port);
    } else if (family == 10 /* AF_INET6; Eden's Domain enum only names INET */) {
        if (addr_buf.size() < 24) {
            return GetAddrInfoError::FAMILY;
        }
        const u16 port = static_cast<u16>((static_cast<u16>(addr_buf[2]) << 8) | addr_buf[3]);
        // Check for IPv4-mapped IPv6 address (::ffff:a.b.c.d)
        bool v4_mapped = true;
        for (std::size_t i = 0; i < 10; ++i) {
            if (addr_buf[8 + i] != 0) {
                v4_mapped = false;
                break;
            }
        }
        if (v4_mapped && addr_buf[18] == 0xff && addr_buf[19] == 0xff) {
            host_str = fmt::format("::ffff:{}.{}.{}.{}", addr_buf[20], addr_buf[21], addr_buf[22],
                                   addr_buf[23]);
        } else {
            host_str = fmt::format(
                "{:x}:{:x}:{:x}:{:x}:{:x}:{:x}:{:x}:{:x}",
                (static_cast<u16>(addr_buf[8]) << 8) | addr_buf[9],
                (static_cast<u16>(addr_buf[10]) << 8) | addr_buf[11],
                (static_cast<u16>(addr_buf[12]) << 8) | addr_buf[13],
                (static_cast<u16>(addr_buf[14]) << 8) | addr_buf[15],
                (static_cast<u16>(addr_buf[16]) << 8) | addr_buf[17],
                (static_cast<u16>(addr_buf[18]) << 8) | addr_buf[19],
                (static_cast<u16>(addr_buf[20]) << 8) | addr_buf[21],
                (static_cast<u16>(addr_buf[22]) << 8) | addr_buf[23]);
        }
        serv_str = fmt::format("{}", port);
    } else {
        return GetAddrInfoError::FAMILY;
    }

    if (ctx.CanWriteBuffer(0)) {
        const std::size_t max_host = ctx.GetWriteBufferSize(0);
        if (max_host > 0) {
            if (host_str.size() + 1 > max_host) {
                return GetAddrInfoError::OVERFLOW_;
            }
            std::vector<u8> out(host_str.begin(), host_str.end());
            out.push_back(0);
            ctx.WriteBuffer(out, 0);
        }
    }
    if (ctx.CanWriteBuffer(1)) {
        const std::size_t max_serv = ctx.GetWriteBufferSize(1);
        if (max_serv > 0) {
            if (serv_str.size() + 1 > max_serv) {
                return GetAddrInfoError::OVERFLOW_;
            }
            std::vector<u8> out(serv_str.begin(), serv_str.end());
            out.push_back(0);
            ctx.WriteBuffer(out, 1);
        }
    }
    return GetAddrInfoError::SUCCESS;
}

void SFDNSRES::GetNameInfoRequest(HLERequestContext& ctx) {
    const auto emu_gai_err = GetNameInfoRequestImpl(ctx);

    struct OutputParameters {
        Errno bsd_errno;
        GetAddrInfoError gai_error;
    };
    static_assert(sizeof(OutputParameters) == 0x8);

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.PushRaw(OutputParameters{
        .bsd_errno = GetAddrInfoErrorToErrno(emu_gai_err),
        .gai_error = emu_gai_err,
    });
}

void SFDNSRES::GetNameInfoRequestWithOptions(HLERequestContext& ctx) {
    const auto emu_gai_err = GetNameInfoRequestImpl(ctx);

    struct OutputParameters {
        GetAddrInfoError gai_error;
        NetDbError netdb_error;
        Errno bsd_errno;
    };
    static_assert(sizeof(OutputParameters) == 0xc);

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.PushRaw(OutputParameters{
        .gai_error = emu_gai_err,
        .netdb_error = GetAddrInfoErrorToNetDbError(emu_gai_err),
        .bsd_errno = GetAddrInfoErrorToErrno(emu_gai_err),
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
