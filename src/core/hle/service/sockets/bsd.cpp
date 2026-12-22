// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

#include <format>

#include "common/logging.h"
#include "common/nextendo_nat.h"
#include "common/socket_types.h"
#include "core/core.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/sockets/bsd.h"
#include "core/hle/service/sockets/bsd_ip_redirect.h"
#include "core/hle/service/sockets/sfdnsres.h"
#include "core/hle/service/sockets/sockets_translate.h"
#include "core/internal_network/network.h"
#include "core/internal_network/socket_proxy.h"
#include "core/internal_network/sockets.h"
#include "network/network.h"
#include <common/settings.h>

namespace Service::Sockets {

namespace {

// [OpenPak] Port keeper: a UDP socket a game closes is held a few seconds so a rebind of the same
// port gets the same socket back (keeps the NAT mapping stable across a title's close/reopen).
struct ParkedUdp {
    std::shared_ptr<Network::SocketBase> socket;
    std::chrono::steady_clock::time_point expires;
};
std::mutex g_udp_keeper_lock;
std::map<u16, ParkedUdp> g_udp_parked;
std::map<const Network::SocketBase*, u16> g_udp_bound;
constexpr std::size_t kMaxParkedUdp = 8;

void PurgeParkedUdpLocked() {
    const auto now = std::chrono::steady_clock::now();
    for (auto it = g_udp_parked.begin(); it != g_udp_parked.end();) {
        if (it->second.expires <= now) {
            it->second.socket->Close();
            it = g_udp_parked.erase(it);
        } else {
            ++it;
        }
    }
}

bool IsConnectionBased(Type type) {
    switch (type) {
    case Type::STREAM:
        return true;
    case Type::DGRAM:
        return false;
    default:
        UNIMPLEMENTED_MSG("Unimplemented type={}", type);
        return false;
    }
}

// Size of a real BSD sockaddr_in. The guest SockAddrIn struct is padded to 0x100 so that longer
// input addresses can be read, but an address handed back to the game is always this long.
// Reporting 0x100 lets a game that trusts the length copy 240 bytes past its 16-byte sockaddr
// (suspected cause of Crysis Remastered crashing ~30 s after its getsockname() call).
constexpr size_t GuestSockAddrInSize = 16;

template <typename T>
T GetValue(std::span<const u8> buffer) {
    T t{};
    std::memcpy(&t, buffer.data(), (std::min)(sizeof(T), buffer.size()));
    return t;
}

template <typename T>
void PutValue(std::span<u8> buffer, const T& t) {
    std::memcpy(buffer.data(), &t, (std::min)(sizeof(T), buffer.size()));
}

// fd_set is a byte array; bit i (LSB first) == fd i.
void ExtractFdsFromMask(std::span<const u8> mask, std::vector<s32>& out) {
    for (size_t byte_idx = 0; byte_idx < mask.size(); ++byte_idx) {
        const u8 current = mask[byte_idx];
        for (int bit = 0; bit < 8; ++bit) {
            if ((current & (1u << bit)) != 0) {
                out.push_back(static_cast<s32>(byte_idx * 8 + bit));
            }
        }
    }
}

void SetFdInMask(std::vector<u8>& mask, s32 fd) {
    const size_t byte_idx = static_cast<size_t>(fd) / 8;
    if (byte_idx < mask.size()) {
        mask[byte_idx] = static_cast<u8>(mask[byte_idx] | (1u << (fd % 8)));
    }
}

} // Anonymous namespace

void BSD_USA::PollWork::Execute(BSD_USA* bsd) {
    std::tie(ret, bsd_errno) = bsd->PollImpl(write_buffer, read_buffer, nfds, timeout);
}

void BSD_USA::PollWork::Response(HLERequestContext& ctx) {
    if (write_buffer.size() > 0) {
        ctx.WriteBuffer(write_buffer);
    }

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<s32>(ret);
    rb.PushEnum(bsd_errno);
}

void BSD_USA::SelectWork::Execute(BSD_USA* bsd) {
    std::tie(ret, bsd_errno) =
        bsd->SelectImpl(nfds, timeout, read_in, write_in, error_in, read_out, write_out, error_out);
}

void BSD_USA::SelectWork::Response(HLERequestContext& ctx) {
    if (read_out.size() > 0) {
        ctx.WriteBuffer(read_out, 0);
    }
    if (write_out.size() > 0) {
        ctx.WriteBuffer(write_out, 1);
    }
    if (error_out.size() > 0) {
        ctx.WriteBuffer(error_out, 2);
    }

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<s32>(ret);
    rb.PushEnum(bsd_errno);
}

void BSD_USA::AcceptWork::Execute(BSD_USA* bsd) {
    std::tie(ret, bsd_errno) = bsd->AcceptImpl(fd, write_buffer);
}

void BSD_USA::AcceptWork::Response(HLERequestContext& ctx) {
    if (write_buffer.size() > 0) {
        ctx.WriteBuffer(write_buffer);
    }

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.Push<s32>(ret);
    rb.PushEnum(bsd_errno);
    rb.Push<u32>(static_cast<u32>(write_buffer.size()));
}

void BSD_USA::ConnectWork::Execute(BSD_USA* bsd) {
    bsd_errno = bsd->ConnectImpl(fd, addr);
}

void BSD_USA::ConnectWork::Response(HLERequestContext& ctx) {
    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<s32>(bsd_errno == Errno::SUCCESS ? 0 : -1);
    rb.PushEnum(bsd_errno);
}

void BSD_USA::RecvWork::Execute(BSD_USA* bsd) {
    std::tie(ret, bsd_errno) = bsd->RecvImpl(fd, flags, message);
}

void BSD_USA::RecvWork::Response(HLERequestContext& ctx) {
    ctx.WriteBuffer(message);

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<s32>(ret);
    rb.PushEnum(bsd_errno);
}

void BSD_USA::RecvFromWork::Execute(BSD_USA* bsd) {
    std::tie(ret, bsd_errno) = bsd->RecvFromImpl(fd, flags, message, addr);
}

void BSD_USA::RecvFromWork::Response(HLERequestContext& ctx) {
    ctx.WriteBuffer(message, 0);
    if (!addr.empty()) {
        ctx.WriteBuffer(addr, 1);
    }

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.Push<s32>(ret);
    rb.PushEnum(bsd_errno);
    rb.Push<u32>(static_cast<u32>(addr.size()));
}

void BSD_USA::SendWork::Execute(BSD_USA* bsd) {
    std::tie(ret, bsd_errno) = bsd->SendImpl(fd, flags, message);
}

void BSD_USA::SendWork::Response(HLERequestContext& ctx) {
    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<s32>(ret);
    rb.PushEnum(bsd_errno);
}

void BSD_USA::SendToWork::Execute(BSD_USA* bsd) {
    std::tie(ret, bsd_errno) = bsd->SendToImpl(fd, flags, message, addr);
}

void BSD_USA::SendToWork::Response(HLERequestContext& ctx) {
    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<s32>(ret);
    rb.PushEnum(bsd_errno);
}

void BSD_USA::RegisterClient(HLERequestContext& ctx) {
    LOG_WARNING(Service, "(STUBBED) called");

    IPC::ResponseBuilder rb{ctx, 3};

    rb.Push(ResultSuccess);
    rb.Push<s32>(0); // bsd errno
}

void BSD_USA::StartMonitoring(HLERequestContext& ctx) {
    LOG_WARNING(Service, "(STUBBED) called");

    IPC::ResponseBuilder rb{ctx, 2};

    rb.Push(ResultSuccess);
}

void BSD_USA::Socket(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const u32 domain = rp.Pop<u32>();
    const u32 type = rp.Pop<u32>();
    const u32 protocol = rp.Pop<u32>();

    LOG_DEBUG(Service, "called. domain={} type={} protocol={}", domain, type, protocol);

    const auto [fd, bsd_errno] = SocketImpl(Domain(domain), Type(type), Protocol(protocol));

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<s32>(fd);
    rb.PushEnum(bsd_errno);
}

void BSD_USA::SocketExempt(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const u32 domain = rp.Pop<u32>();
    const u32 type = rp.Pop<u32>();
    const u32 protocol = rp.Pop<u32>();

    LOG_DEBUG(Service, "called. domain={} type={} protocol={}", domain, type, protocol);

    auto [fd, bsd_errno] = SocketImpl(Domain(domain), Type(type), Protocol(protocol));
    if (bsd_errno == Errno::SUCCESS) {
        bsd_errno = ShutdownImpl(fd, 0);
    }

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<s32>(fd);
    rb.PushEnum(bsd_errno);
}

void BSD_USA::Select(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const u32 nfds = rp.Pop<u32>();
    [[maybe_unused]] const u32 padding = rp.Pop<u32>();
    const s64 tv_sec = rp.Pop<s64>();
    const s64 tv_usec = rp.Pop<s64>();

    LOG_DEBUG(Service, "called. nfds={} tv_sec={} tv_usec={}", nfds, tv_sec, tv_usec);

    if (tv_sec < 0 || tv_usec < 0) {
        BuildErrnoResponse(ctx, Errno::INVAL);
        return;
    }
    // A NULL timeval (very large tv_sec) means "wait forever"; Eden has no parking, so it becomes
    // a blocking host poll (timeout -1).
    s32 timeout = -1;
    if (tv_sec < 100'000'000) {
        const s64 ms = tv_sec * 1000 + tv_usec / 1000;
        timeout = ms >= std::numeric_limits<s32>::max() ? -1 : static_cast<s32>(ms);
    }

    ExecuteWork(ctx, SelectWork{
                         .nfds = static_cast<s32>(nfds),
                         .timeout = timeout,
                         .read_in = ctx.CanReadBuffer(0) ? ctx.ReadBuffer(0) : std::span<const u8>{},
                         .write_in = ctx.CanReadBuffer(1) ? ctx.ReadBuffer(1) : std::span<const u8>{},
                         .error_in = ctx.CanReadBuffer(2) ? ctx.ReadBuffer(2) : std::span<const u8>{},
                         .read_out = std::vector<u8>(ctx.GetWriteBufferSize(0)),
                         .write_out = std::vector<u8>(ctx.GetWriteBufferSize(1)),
                         .error_out = std::vector<u8>(ctx.GetWriteBufferSize(2)),
                     });
}

void BSD_USA::Poll(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const s32 nfds = rp.Pop<s32>();
    const s32 timeout = rp.Pop<s32>();

    LOG_DEBUG(Service, "called. nfds={} timeout={}", nfds, timeout);

    ExecuteWork(ctx, PollWork{
                         .nfds = nfds,
                         .timeout = timeout,
                         .read_buffer = ctx.ReadBuffer(),
                         .write_buffer = std::vector<u8>(ctx.GetWriteBufferSize()),
                     });
}

void BSD_USA::Accept(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const s32 fd = rp.Pop<s32>();

    LOG_DEBUG(Service, "called. fd={}", fd);

    ExecuteWork(ctx, AcceptWork{
                         .fd = fd,
                         .write_buffer = std::vector<u8>(ctx.GetWriteBufferSize()),
                     });
}

void BSD_USA::Bind(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const s32 fd = rp.Pop<s32>();

    LOG_DEBUG(Service, "called. fd={} addrlen={}", fd, ctx.GetReadBufferSize());
    BuildErrnoResponse(ctx, BindImpl(fd, ctx.ReadBuffer()));
}

void BSD_USA::Connect(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const s32 fd = rp.Pop<s32>();

    LOG_DEBUG(Service, "called. fd={} addrlen={}", fd, ctx.GetReadBufferSize());

    ExecuteWork(ctx, ConnectWork{
                         .fd = fd,
                         .addr = ctx.ReadBuffer(),
                     });
}

void BSD_USA::GetPeerName(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const s32 fd = rp.Pop<s32>();

    LOG_DEBUG(Service, "called. fd={}", fd);

    std::vector<u8> write_buffer(ctx.GetWriteBufferSize());
    const Errno bsd_errno = GetPeerNameImpl(fd, write_buffer);

    ctx.WriteBuffer(write_buffer);

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.Push<s32>(bsd_errno != Errno::SUCCESS ? -1 : 0);
    rb.PushEnum(bsd_errno);
    rb.Push<u32>(static_cast<u32>(write_buffer.size()));
}

void BSD_USA::GetSockName(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const s32 fd = rp.Pop<s32>();

    LOG_DEBUG(Service, "called. fd={}", fd);

    std::vector<u8> write_buffer(ctx.GetWriteBufferSize());
    const Errno bsd_errno = GetSockNameImpl(fd, write_buffer);

    ctx.WriteBuffer(write_buffer);

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.Push<s32>(bsd_errno != Errno::SUCCESS ? -1 : 0);
    rb.PushEnum(bsd_errno);
    rb.Push<u32>(static_cast<u32>(write_buffer.size()));
}

void BSD_USA::GetSockOpt(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const s32 fd = rp.Pop<s32>();
    const u32 level = rp.Pop<u32>();
    const auto optname = static_cast<OptName>(rp.Pop<u32>());

    std::vector<u8> optval(ctx.GetWriteBufferSize());

    LOG_DEBUG(Service, "called. fd={} level={} optname={:#x} len={:#x}", fd, level, optname,
              optval.size());

    const Errno err = GetSockOptImpl(fd, level, optname, optval);

    ctx.WriteBuffer(optval);

    IPC::ResponseBuilder rb{ctx, 5};
    rb.Push(ResultSuccess);
    rb.Push<s32>(err == Errno::SUCCESS ? 0 : -1);
    rb.PushEnum(err);
    rb.Push<u32>(static_cast<u32>(optval.size()));
}

void BSD_USA::Listen(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const s32 fd = rp.Pop<s32>();
    const s32 backlog = rp.Pop<s32>();

    LOG_DEBUG(Service, "called. fd={} backlog={}", fd, backlog);

    BuildErrnoResponse(ctx, ListenImpl(fd, backlog));
}

void BSD_USA::Fcntl(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const s32 fd = rp.Pop<s32>();
    const s32 cmd = rp.Pop<s32>();
    const s32 arg = rp.Pop<s32>();

    LOG_DEBUG(Service, "called. fd={} cmd={} arg={}", fd, cmd, arg);

    const auto [ret, bsd_errno] = FcntlImpl(fd, static_cast<FcntlCmd>(cmd), arg);

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<s32>(ret);
    rb.PushEnum(bsd_errno);
}

void BSD_USA::SetSockOpt(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};

    const s32 fd = rp.Pop<s32>();
    const u32 level = rp.Pop<u32>();
    const OptName optname = static_cast<OptName>(rp.Pop<u32>());
    const auto optval = ctx.ReadBuffer();

    LOG_DEBUG(Service, "called. fd={} level={} optname={:#x} optlen={}", fd, level,
              static_cast<u32>(optname), optval.size());

    BuildErrnoResponse(ctx, SetSockOptImpl(fd, level, optname, optval));
}

void BSD_USA::Shutdown(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};

    const s32 fd = rp.Pop<s32>();
    const s32 how = rp.Pop<s32>();

    LOG_DEBUG(Service, "called. fd={} how={}", fd, how);

    BuildErrnoResponse(ctx, ShutdownImpl(fd, how));
}

void BSD_USA::Recv(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};

    const s32 fd = rp.Pop<s32>();
    const u32 flags = rp.Pop<u32>();

    LOG_DEBUG(Service, "called. fd={} flags={:#x} len={}", fd, flags, ctx.GetWriteBufferSize());

    ExecuteWork(ctx, RecvWork{
                         .fd = fd,
                         .flags = flags,
                         .message = std::vector<u8>(ctx.GetWriteBufferSize()),
                     });
}

void BSD_USA::RecvFrom(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};

    const s32 fd = rp.Pop<s32>();
    const u32 flags = rp.Pop<u32>();

    LOG_DEBUG(Service, "called. fd={} flags={:#x} len={} addrlen={}", fd, flags,
              ctx.GetWriteBufferSize(0), ctx.GetWriteBufferSize(1));

    ExecuteWork(ctx, RecvFromWork{
                         .fd = fd,
                         .flags = flags,
                         .message = std::vector<u8>(ctx.GetWriteBufferSize(0)),
                         .addr = std::vector<u8>(ctx.GetWriteBufferSize(1)),
                     });
}

void BSD_USA::Send(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};

    const s32 fd = rp.Pop<s32>();
    const u32 flags = rp.Pop<u32>();

    LOG_DEBUG(Service, "called. fd={} flags={:#x} len={}", fd, flags, ctx.GetReadBufferSize());

    ExecuteWork(ctx, SendWork{
                         .fd = fd,
                         .flags = flags,
                         .message = ctx.ReadBuffer(),
                     });
}

void BSD_USA::SendTo(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const s32 fd = rp.Pop<s32>();
    const u32 flags = rp.Pop<u32>();

    LOG_DEBUG(Service, "called. fd={} flags=0x{} len={} addrlen={}", fd, flags,
              ctx.GetReadBufferSize(0), ctx.GetReadBufferSize(1));

    ExecuteWork(ctx, SendToWork{
                         .fd = fd,
                         .flags = flags,
                         .message = ctx.ReadBuffer(0),
                         .addr = ctx.ReadBuffer(1),
                     });
}

void BSD_USA::Write(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const s32 fd = rp.Pop<s32>();

    LOG_DEBUG(Service, "called. fd={} len={}", fd, ctx.GetReadBufferSize());

    ExecuteWork(ctx, SendWork{
                         .fd = fd,
                         .flags = 0,
                         .message = ctx.ReadBuffer(),
                     });
}

void BSD_USA::Read(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const s32 fd = rp.Pop<s32>();

    LOG_DEBUG(Service, "called. fd={} len={}", fd, ctx.GetWriteBufferSize());

    // A real eventfd_read() drains an accumulated counter. Our backing socket puts each Write()
    // into a separate datagram: drain them all and sum them here.
    if (IsFileDescriptorValid(fd) && file_descriptors[fd]->is_eventfd) {
        u64 total = 0;
        s32 drained = 0;
        Errno last_errno = Errno::SUCCESS;
        for (int i = 0; i < 1024; ++i) {
            // Only the first read may block; the rest just check whether anything remains,
            // otherwise a blocking recv() would freeze this thread.
            if (i > 0) {
                std::vector<Network::PollFD> peek_fds{Network::PollFD{
                    .socket = file_descriptors[fd]->socket.get(),
                    .events = Network::PollEvents::In,
                    .revents = Network::PollEvents{},
                }};
                const auto [peek_ret, peek_errno] = Network::Poll(peek_fds, 0);
                if (peek_ret <= 0 || peek_errno != Network::Errno::SUCCESS ||
                    False(peek_fds[0].revents & Network::PollEvents::In)) {
                    break;
                }
            }
            std::vector<u8> chunk(sizeof(u64));
            const auto [chunk_ret, chunk_errno] = RecvImpl(fd, 0, chunk);
            if (chunk_ret != static_cast<s32>(sizeof(u64))) {
                last_errno = chunk_errno;
                break;
            }
            u64 value;
            std::memcpy(&value, chunk.data(), sizeof(value));
            total += value;
            ++drained;
        }

        IPC::ResponseBuilder rb{ctx, 4};
        if (drained > 0) {
            std::vector<u8> message(sizeof(u64));
            std::memcpy(message.data(), &total, sizeof(total));
            ctx.WriteBuffer(message);
            rb.Push(ResultSuccess);
            rb.Push<s32>(static_cast<s32>(sizeof(u64)));
            rb.PushEnum(Errno::SUCCESS);
        } else {
            rb.Push(ResultSuccess);
            rb.Push<s32>(-1);
            rb.PushEnum(last_errno);
        }
        return;
    }

    if (!IsFileDescriptorValid(fd)) {
        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push<s32>(-1);
        rb.PushEnum(Errno::BADF);
        return;
    }

    std::vector<u8> message(ctx.GetWriteBufferSize());
    const auto [ret, bsd_errno] = RecvImpl(fd, 0, message);
    ctx.WriteBuffer(message);

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<s32>(ret);
    rb.PushEnum(bsd_errno);
}

void BSD_USA::Close(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const s32 fd = rp.Pop<s32>();

    LOG_DEBUG(Service, "called. fd={}", fd);

    BuildErrnoResponse(ctx, CloseImpl(fd));
}

/// @brief Only bsd:s is able to dup()
void BSD_USA::DuplicateSocket(HLERequestContext& ctx) {
    struct InputParameters {
        s32 fd;
        u64 reserved;
    };
    static_assert(sizeof(InputParameters) == 0x10);

    struct OutputParameters {
        s32 ret;
        Errno bsd_errno;
    };
    static_assert(sizeof(OutputParameters) == 0x8);

    IPC::RequestParser rp{ctx};
    auto input = rp.PopRaw<InputParameters>();

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    if (is_user) {
        rb.PushRaw(OutputParameters{
            .ret = 0,
            .bsd_errno = Errno::INVAL,
        });
        return;
    }

    auto const res_v = DuplicateSocketImpl(input.fd);
    if (auto* res = std::get_if<s32>(&res_v)) {
        rb.PushRaw(OutputParameters{
            .ret = *res,
            .bsd_errno = Errno::SUCCESS,
        });
    } else {
        auto* err = std::get_if<Errno>(&res_v);
        rb.PushRaw(OutputParameters{
            .ret = 0,
            .bsd_errno = *err,
        });
    }
}

void BSD_USA::EventFd(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const u64 initval = rp.Pop<u64>();
    const u32 flags = rp.Pop<u32>();

    LOG_DEBUG(Service, "called. initval={} flags={}", initval, flags);

    // A real eventfd, built from a UDP socket connected to itself over loopback: Write() appends
    // a datagram (readable/poll-able), Read() drains it. Games use it to wake a blocked Poll from
    // another thread (Splatoon 3's gRPC notably). Previously this was a stub that returned no fd.
    const s32 fd = FindFreeFileDescriptorHandle();
    if (fd < 0) {
        LOG_ERROR(Service, "No more file descriptors available");
        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push<s32>(-1);
        rb.PushEnum(Errno::MFILE);
        return;
    }

    auto socket = std::make_shared<Network::Socket>();
    Network::Errno net_err = socket->Initialize(Network::Domain::INET, Network::Type::DGRAM,
                                                Network::Protocol::UDP);
    const Network::SockAddrIn loopback{
        .family = Network::Domain::INET,
        .ip = {127, 0, 0, 1},
        .portno = 0,
    };
    if (net_err == Network::Errno::SUCCESS) {
        net_err = socket->Bind(loopback);
    }
    Network::SockAddrIn bound{};
    if (net_err == Network::Errno::SUCCESS) {
        std::tie(bound, net_err) = socket->GetSockName();
    }
    if (net_err == Network::Errno::SUCCESS) {
        bound.ip = loopback.ip;
        net_err = socket->Connect(bound);
    }
    if (net_err != Network::Errno::SUCCESS) {
        LOG_ERROR(Service, "Failed to create eventfd backing socket, errno={}",
                  static_cast<int>(net_err));
        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push<s32>(-1);
        rb.PushEnum(Translate(net_err));
        return;
    }

    file_descriptors[fd] = FileDescriptor{};
    FileDescriptor& descriptor = *file_descriptors[fd];
    descriptor.socket = std::move(socket);
    descriptor.is_connection_based = true; // lets Write()/Send() run without a destination address
    descriptor.is_eventfd = true;

    if (initval > 0) {
        const u64 seed = initval;
        descriptor.socket->Send(
            std::span<const u8>{reinterpret_cast<const u8*>(&seed), sizeof(seed)}, 0);
    }

    LOG_INFO(Service, "[Nextendo] New eventfd fd={} initval={}", fd, initval);

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<s32>(fd);
    rb.PushEnum(Errno::SUCCESS);
}

// Wire format for a single nn::socket msghdr inside a SendMMsg/RecvMMsg buffer. Mirrors
// Ryujinx-Nextendo's BsdMsgHdr::Deserialize/Serialize byte-for-byte (itself matching the real NX
// ABI): msg_namelen, [name], iov_count, iov_count * (u64 len, [data]), control_len, [control],
// flags, then a trailing "length" field the real syscall uses to report bytes transferred for that
// specific message.
namespace {
struct MMsgEntry {
    std::vector<u8> name;
    std::vector<std::vector<u8>> iov;
    std::vector<u8> control;
    u32 flags = 0;
    u32 length = 0;
};

bool MMsgReadU32(std::span<const u8>& data, u32& out) {
    if (data.size() < sizeof(u32)) {
        return false;
    }
    std::memcpy(&out, data.data(), sizeof(u32));
    data = data.subspan(sizeof(u32));
    return true;
}

bool MMsgReadU64(std::span<const u8>& data, u64& out) {
    if (data.size() < sizeof(u64)) {
        return false;
    }
    std::memcpy(&out, data.data(), sizeof(u64));
    data = data.subspan(sizeof(u64));
    return true;
}

bool MMsgReadBytes(std::span<const u8>& data, size_t count, std::vector<u8>& out) {
    if (data.size() < count) {
        return false;
    }
    out.assign(data.begin(), data.begin() + count);
    data = data.subspan(count);
    return true;
}

// Mirrors BsdMMsgHdr::Deserialize -- false on a malformed/short buffer (EFAULT in the reference).
bool MMsgDeserialize(std::span<const u8> data, s32 vlen, std::vector<MMsgEntry>& out) {
    if (data.empty() || vlen < 0) {
        return false;
    }
    data = data.subspan(1); // leading header byte -- ignored (real hardware ignores it too)

    out.resize(static_cast<size_t>(vlen));
    for (auto& msg : out) {
        u32 name_len;
        if (!MMsgReadU32(data, name_len)) {
            return false;
        }
        if (name_len > 0 && !MMsgReadBytes(data, name_len, msg.name)) {
            return false;
        }

        u32 iov_count;
        if (!MMsgReadU32(data, iov_count)) {
            return false;
        }
        msg.iov.resize(iov_count);
        for (auto& segment : msg.iov) {
            u64 iov_len;
            if (!MMsgReadU64(data, iov_len)) {
                return false;
            }
            if (iov_len > 0 && !MMsgReadBytes(data, static_cast<size_t>(iov_len), segment)) {
                return false;
            }
        }

        u32 control_len;
        if (!MMsgReadU32(data, control_len)) {
            return false;
        }
        if (control_len > 0 && !MMsgReadBytes(data, control_len, msg.control)) {
            return false;
        }

        if (!MMsgReadU32(data, msg.flags)) {
            return false;
        }
        u32 unused_input_length;
        if (!MMsgReadU32(data, unused_input_length)) {
            return false;
        }
    }
    return true;
}

// Mirrors BsdMMsgHdr::Serialize -- writes the same shape back with each entry's (now updated)
// length field, so the guest can see how many bytes actually went out per message.
void MMsgSerialize(std::vector<u8>& out, const std::vector<MMsgEntry>& messages) {
    out.push_back(0x8);
    for (const auto& msg : messages) {
        const auto append_u32 = [&](u32 value) {
            const auto* bytes = reinterpret_cast<const u8*>(&value);
            out.insert(out.end(), bytes, bytes + sizeof(value));
        };
        const auto append_u64 = [&](u64 value) {
            const auto* bytes = reinterpret_cast<const u8*>(&value);
            out.insert(out.end(), bytes, bytes + sizeof(value));
        };

        append_u32(static_cast<u32>(msg.name.size()));
        out.insert(out.end(), msg.name.begin(), msg.name.end());

        append_u32(static_cast<u32>(msg.iov.size()));
        for (const auto& segment : msg.iov) {
            append_u64(segment.size());
            out.insert(out.end(), segment.begin(), segment.end());
        }

        append_u32(static_cast<u32>(msg.control.size()));
        out.insert(out.end(), msg.control.begin(), msg.control.end());

        append_u32(msg.flags);
        append_u32(msg.length);
    }
}

// SendMMsg/RecvMMsg's message buffer is a "receive" (B) descriptor: the game pre-populates it and
// expects the service to both read that AND write the per-message length fields back into the SAME
// buffer afterward (a real in-out MapAlias, not the usual one-way A-in/B-out split).
// ctx.ReadBuffer() only ever looks at A/X descriptors and silently returned empty for this call;
// read B's raw guest memory directly instead.
std::vector<u8> ReadMMsgBuffer(HLERequestContext& ctx) {
    std::vector<u8> raw_buffer;
    if (!ctx.BufferDescriptorB().empty() && ctx.BufferDescriptorB()[0].Size() > 0) {
        raw_buffer.resize(ctx.BufferDescriptorB()[0].Size());
        ctx.GetMemory().ReadBlock(ctx.BufferDescriptorB()[0].Address(), raw_buffer.data(),
                                  raw_buffer.size());
    } else {
        auto fallback = ctx.ReadBuffer(0);
        raw_buffer.assign(fallback.begin(), fallback.end());
    }
    return raw_buffer;
}
} // Anonymous namespace

void BSD_USA::SendMMsg(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const s32 fd = rp.Pop<s32>();
    const s32 vlen = rp.Pop<s32>();
    const u32 flags = rp.Pop<u32>();

    LOG_DEBUG(Service, "called. fd={} vlen={} flags={:#x}", fd, vlen, flags);

    // Sends each message individually via the same SendImpl every other BSD send call uses rather
    // than a single batched scatter-gather send -- functionally equivalent for both a stream socket
    // (message boundaries don't matter) and a datagram one (each message is its own datagram).
    if (!IsFileDescriptorValid(fd)) {
        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push<s32>(-1);
        rb.PushEnum(Errno::BADF);
        return;
    }

    std::vector<u8> raw_buffer = ReadMMsgBuffer(ctx);

    std::vector<MMsgEntry> messages;
    if (!MMsgDeserialize(raw_buffer, vlen, messages)) {
        LOG_ERROR(Service, "SendMMsg fd={} vlen={}: malformed message buffer", fd, vlen);
        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push<s32>(-1);
        rb.PushEnum(Errno::INVAL);
        return;
    }

    s32 processed = 0;
    Errno last_errno = Errno::SUCCESS;
    for (auto& msg : messages) {
        std::vector<u8> concatenated;
        for (const auto& segment : msg.iov) {
            concatenated.insert(concatenated.end(), segment.begin(), segment.end());
        }
        auto [sent, send_errno] = SendImpl(fd, flags | msg.flags, concatenated);
        if (send_errno != Errno::SUCCESS) {
            last_errno = send_errno;
            // A message already sent stays sent -- only stop processing further ones, same as the
            // real syscall returning a short count on a mid-batch failure.
            break;
        }
        msg.length = sent < 0 ? 0 : static_cast<u32>(sent);
        ++processed;
    }

    std::vector<u8> write_buffer;
    MMsgSerialize(write_buffer, messages);
    ctx.WriteBuffer(write_buffer);

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    // On error, return -1 rather than the processed-message count -- grpc-core treats a zero-length
    // read/write as end of stream and tears the connection down, which broke every NPLN title with
    // error 2321-4992.
    rb.Push<s32>(last_errno == Errno::SUCCESS ? processed : -1);
    rb.PushEnum(last_errno);
}

void BSD_USA::RecvMMsg(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    const s32 fd = rp.Pop<s32>();
    const s32 vlen = rp.Pop<s32>();
    const u32 flags = rp.Pop<u32>();
    rp.Pop<u32>(); // reserved, unused -- matches Ryujinx-Nextendo's own RecvMMsg signature
    struct TimeVal {
        u64 tv_sec;
        u64 tv_usec;
    };
    static_assert(sizeof(TimeVal) == 16);
    [[maybe_unused]] const auto timeout = rp.PopRaw<TimeVal>();

    LOG_DEBUG(Service, "called. fd={} vlen={} flags={:#x}", fd, vlen, flags);

    // A title that batches its sends via sendmmsg() needs the matching recvmmsg() to read the
    // response, or the handshake goes out fine and the reply can never come back. `timeout` is
    // deliberately unused, matching Ryujinx-Nextendo's reference implementation -- non-blocking
    // behavior still comes the normal way, through FLAG_MSG_DONTWAIT/O_NONBLOCK.
    if (!IsFileDescriptorValid(fd)) {
        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push<s32>(-1);
        rb.PushEnum(Errno::BADF);
        return;
    }

    std::vector<u8> raw_buffer = ReadMMsgBuffer(ctx);

    std::vector<MMsgEntry> messages;
    if (!MMsgDeserialize(raw_buffer, vlen, messages)) {
        LOG_ERROR(Service, "RecvMMsg fd={} vlen={}: malformed message buffer", fd, vlen);
        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push<s32>(-1);
        rb.PushEnum(Errno::INVAL);
        return;
    }

    s32 processed = 0;
    Errno last_errno = Errno::SUCCESS;
    for (auto& msg : messages) {
        size_t capacity = 0;
        for (const auto& segment : msg.iov) {
            capacity += segment.size();
        }

        std::vector<u8> received(capacity);
        auto [ret, recv_errno] = RecvImpl(fd, flags | msg.flags, received);
        if (recv_errno != Errno::SUCCESS) {
            LOG_INFO(Service, "RecvMMsg fd={} capacity={}: recv_errno={}", fd, capacity,
                     static_cast<int>(recv_errno));
            last_errno = recv_errno;
            break;
        }

        const size_t actual = ret < 0 ? 0 : static_cast<size_t>(ret);
        // Distribute the received bytes back across this message's iovs in the same order they
        // were laid out on the way in.
        size_t offset = 0;
        for (auto& segment : msg.iov) {
            if (offset < actual) {
                const size_t take = std::min(segment.size(), actual - offset);
                std::copy(received.begin() + offset, received.begin() + offset + take,
                          segment.begin());
            }
            offset += segment.size();
        }
        msg.length = static_cast<u32>(actual);
        ++processed;
    }

    std::vector<u8> write_buffer;
    MMsgSerialize(write_buffer, messages);
    ctx.WriteBuffer(write_buffer);

    IPC::ResponseBuilder rb{ctx, 4};
    rb.Push(ResultSuccess);
    rb.Push<s32>(last_errno == Errno::SUCCESS ? processed : -1);
    rb.PushEnum(last_errno);
}

template <typename Work>
void BSD_USA::ExecuteWork(HLERequestContext& ctx, Work work) {
    work.Execute(this);
    work.Response(ctx);
}

std::pair<s32, Errno> BSD_USA::SocketImpl(Domain domain, Type type, Protocol protocol) {
    // user bsd:u has restrictions on SOCK_SEQPACKET and SOCK_RAW
    if (is_user && (type == Type::SEQPACKET || type == Type::RAW)) {
        if (type == Type::RAW && domain == Domain::INET && protocol == Protocol::ICMP) {
            // fine, can use on bsd:s and bsd:u
        } else {
            return {-1, Errno::INVAL};
        }
    }

    // Splatoon 3 (gRPC/NPLN) first tries an IPv6 socket (domain=28) and then falls back to IPv4
    // if it fails. Eden only handles IPv4: it needs a clean failure (EAFNOSUPPORT) rather than a
    // half-created socket, or the game crashes afterward.
    if (domain != Domain::INET && domain != Domain::Unspecified) {
        LOG_WARNING(Service, "Socket domain={} unsupported (IPv6?), EAFNOSUPPORT",
                    static_cast<u32>(domain));
        return {-1, Errno::AFNOSUPPORT};
    }

    const bool non_blocking = (static_cast<u32>(type) & 0x20000000) != 0;
    type = static_cast<Type>(static_cast<u32>(type) & ~0x20000000);

    const s32 fd = FindFreeFileDescriptorHandle();
    if (fd < 0) {
        LOG_ERROR(Service, "No more file descriptors available");
        return {-1, Errno::MFILE};
    }

    file_descriptors[fd] = FileDescriptor{};
    FileDescriptor& descriptor = *file_descriptors[fd];
    // ENONMEM might be thrown here

    LOG_INFO(Service, "New socket fd={}", fd);

    auto room_member = Network::GetRoomMember().lock();
    if (room_member && room_member->IsConnected()) {
        descriptor.socket = std::make_shared<Network::ProxySocket>();
    } else {
        descriptor.socket = std::make_shared<Network::Socket>();
    }

    descriptor.socket->Initialize(Translate(domain), Translate(type), Translate(protocol));
    descriptor.is_connection_based = IsConnectionBased(type);

    if (Settings::values.airplane_mode.GetValue() && descriptor.is_connection_based) {
        LOG_ERROR(Service, "Airplane mode is enabled, cannot create socket");
        return {-1, Errno::NOTCONN};
    }

    descriptor.non_blocking = non_blocking;
    if (non_blocking) {
        descriptor.socket->SetNonBlock(true);
    }

    return {fd, Errno::SUCCESS};
}

std::pair<s32, Errno> BSD_USA::PollImpl(std::vector<u8>& write_buffer, std::span<const u8> read_buffer,
                                    s32 nfds, s32 timeout) {
    if (nfds <= 0) {
        // When no entries are provided, -1 is returned with errno zero
        return {-1, Errno::SUCCESS};
    }
    if (read_buffer.size() < nfds * sizeof(PollFD)) {
        return {-1, Errno::INVAL};
    }
    if (write_buffer.size() < nfds * sizeof(PollFD)) {
        return {-1, Errno::INVAL};
    }

    std::vector<PollFD> fds(nfds);
    std::memcpy(fds.data(), read_buffer.data(), nfds * sizeof(PollFD));

    if (timeout >= 0) {
        const s64 seconds = timeout / 1000;
        const u64 nanoseconds = 1'000'000 * (static_cast<u64>(timeout) % 1000);

        if (seconds < 0) {
            return {-1, Errno::INVAL};
        }
        if (nanoseconds > 999'999'999) {
            return {-1, Errno::INVAL};
        }
    } else if (timeout != -1) {
        return {-1, Errno::INVAL};
    }

    for (PollFD& pollfd : fds) {
        ASSERT(False(pollfd.revents));

        if (pollfd.fd > static_cast<s32>(MAX_FD) || pollfd.fd < 0) {
            LOG_ERROR(Service, "File descriptor handle={} is invalid", pollfd.fd);
            pollfd.revents = PollEvents{};
            return {0, Errno::SUCCESS};
        }

        const std::optional<FileDescriptor>& descriptor = file_descriptors[pollfd.fd];
        if (!descriptor) {
            LOG_TRACE(Service, "File descriptor handle={} is not allocated", pollfd.fd);
            pollfd.revents = PollEvents::Nval;
            return {0, Errno::SUCCESS};
        }
    }

    std::vector<Network::PollFD> host_pollfds(fds.size());
    std::transform(fds.begin(), fds.end(), host_pollfds.begin(), [](PollFD pollfd) {
        Network::PollFD result;
        result.socket = file_descriptors[pollfd.fd]->socket.get();
        result.events = Translate(pollfd.events);
        result.revents = Network::PollEvents{};
        return result;
    });

    const auto result = Network::Poll(host_pollfds, timeout);

    const size_t num = host_pollfds.size();
    for (size_t i = 0; i < num; ++i) {
        fds[i].revents = Translate(host_pollfds[i].revents);
    }
    std::memcpy(write_buffer.data(), fds.data(), nfds * sizeof(PollFD));

    return Translate(result);
}

std::pair<s32, Errno> BSD_USA::SelectImpl(s32 nfds, s32 timeout, std::span<const u8> read_in,
                                          std::span<const u8> write_in,
                                          std::span<const u8> error_in,
                                          std::vector<u8>& read_out, std::vector<u8>& write_out,
                                          std::vector<u8>& error_out) {
    std::fill(read_out.begin(), read_out.end(), u8{0});
    std::fill(write_out.begin(), write_out.end(), u8{0});
    std::fill(error_out.begin(), error_out.end(), u8{0});

    std::vector<s32> read_fds;
    std::vector<s32> write_fds;
    std::vector<s32> error_fds;
    ExtractFdsFromMask(read_in, read_fds);
    ExtractFdsFromMask(write_in, write_fds);
    ExtractFdsFromMask(error_in, error_fds);

    if (nfds <= 0 || (read_fds.empty() && write_fds.empty() && error_fds.empty())) {
        return {0, Errno::SUCCESS};
    }

    struct Entry {
        s32 fd;
        Network::PollEvents requested{};
        bool want_read = false;
        bool want_write = false;
        bool want_error = false;
    };
    std::vector<Entry> entries;
    const auto find_or_add = [&](s32 fd) -> Entry& {
        for (Entry& e : entries) {
            if (e.fd == fd) {
                return e;
            }
        }
        entries.push_back(Entry{fd, Network::PollEvents{}, false, false, false});
        return entries.back();
    };
    for (const s32 fd : read_fds) {
        Entry& e = find_or_add(fd);
        e.requested |= Network::PollEvents::In;
        e.want_read = true;
    }
    for (const s32 fd : write_fds) {
        Entry& e = find_or_add(fd);
        e.requested |= Network::PollEvents::Out;
        e.want_write = true;
    }
    for (const s32 fd : error_fds) {
        Entry& e = find_or_add(fd);
        e.requested |= Network::PollEvents::Pri;
        e.want_error = true;
    }

    std::vector<Network::PollFD> host_pollfds;
    std::vector<size_t> entry_index;
    host_pollfds.reserve(entries.size());
    entry_index.reserve(entries.size());
    for (size_t i = 0; i < entries.size(); ++i) {
        const Entry& e = entries[i];
        if (e.fd < 0 || e.fd >= static_cast<s32>(MAX_FD) || !file_descriptors[e.fd] ||
            !file_descriptors[e.fd]->socket) {
            continue;
        }
        host_pollfds.push_back(Network::PollFD{
            .socket = file_descriptors[e.fd]->socket.get(),
            .events = e.requested,
            .revents = Network::PollEvents{},
        });
        entry_index.push_back(i);
    }

    if (!host_pollfds.empty()) {
        const auto [poll_ret, poll_errno] = Translate(Network::Poll(host_pollfds, timeout));
        if (poll_errno != Errno::SUCCESS) {
            return {poll_ret, poll_errno};
        }
    }

    constexpr auto err_like = Network::PollEvents::Err | Network::PollEvents::Hup;
    s32 ready = 0;
    for (size_t k = 0; k < host_pollfds.size(); ++k) {
        const Entry& e = entries[entry_index[k]];
        const Network::PollEvents revents = host_pollfds[k].revents;
        const bool failed = True(revents & err_like);
        if (e.want_read && (True(revents & Network::PollEvents::In) || failed)) {
            SetFdInMask(read_out, e.fd);
            ++ready;
        }
        if (e.want_write && (True(revents & Network::PollEvents::Out) || failed)) {
            SetFdInMask(write_out, e.fd);
            ++ready;
        }
        if (e.want_error && (True(revents & Network::PollEvents::Pri) || failed)) {
            SetFdInMask(error_out, e.fd);
            ++ready;
        }
    }

    return {ready, Errno::SUCCESS};
}

std::pair<s32, Errno> BSD_USA::AcceptImpl(s32 fd, std::vector<u8>& write_buffer) {
    if (!IsFileDescriptorValid(fd)) {
        return {-1, Errno::BADF};
    }

    const s32 new_fd = FindFreeFileDescriptorHandle();
    if (new_fd < 0) {
        LOG_ERROR(Service, "No more file descriptors available");
        return {-1, Errno::MFILE};
    }

    FileDescriptor& descriptor = *file_descriptors[fd];
    auto [result, bsd_errno] = descriptor.socket->Accept();
    if (bsd_errno != Network::Errno::SUCCESS) {
        return {-1, Translate(bsd_errno)};
    }

    file_descriptors[new_fd] = FileDescriptor{};
    FileDescriptor& new_descriptor = *file_descriptors[new_fd];
    new_descriptor.socket = std::move(result.socket);
    new_descriptor.is_connection_based = descriptor.is_connection_based;

    const SockAddrIn guest_addr_in = Translate(result.sockaddr_in);
    if (write_buffer.size() > GuestSockAddrInSize) {
        write_buffer.resize(GuestSockAddrInSize);
    }
    PutValue(write_buffer, guest_addr_in);

    return {new_fd, Errno::SUCCESS};
}

Errno BSD_USA::BindImpl(s32 fd, std::span<const u8> addr) {
    if (!IsFileDescriptorValid(fd)) {
        return Errno::BADF;
    }
    // sockaddr_in6 (28 bytes): IPv6 unsupported, fail cleanly so the game falls back on IPv4.
    // sockaddr_in is 16 bytes on the guest (sockaddr_in6 is 28).
    if (addr.size() > 16) {
        LOG_WARNING(Service, "Bind fd={} address size {} (IPv6?), EAFNOSUPPORT", fd, addr.size());
        return Errno::AFNOSUPPORT;
    }
    if (!file_descriptors[fd]->socket) {
        LOG_WARNING(Service, "Uninitialized socket");
        return Errno::BADF;
    }

    auto addr_in = GetValue<SockAddrIn>(addr);
    const auto host_bind = Translate(addr_in);

    // A game reopening a UDP port it just closed gets the parked socket back, so the NAT mapping
    // survives the close/reopen.
    if (!file_descriptors[fd]->is_connection_based && !file_descriptors[fd]->is_eventfd &&
        host_bind.portno != 0) {
        std::shared_ptr<Network::SocketBase> reused;
        {
            std::scoped_lock keeper_guard{g_udp_keeper_lock};
            PurgeParkedUdpLocked();
            const auto it = g_udp_parked.find(static_cast<u16>(host_bind.portno));
            if (it != g_udp_parked.end()) {
                reused = std::move(it->second.socket);
                g_udp_parked.erase(it);
            }
        }
        if (reused) {
            auto fresh = std::move(file_descriptors[fd]->socket);
            file_descriptors[fd]->socket = reused;
            if (fresh) {
                fresh->Close();
            }
            {
                std::scoped_lock keeper_guard{g_udp_keeper_lock};
                g_udp_bound[reused.get()] = static_cast<u16>(host_bind.portno);
            }
            LOG_INFO(Service, "Bind fd={} port={}: parked UDP socket returned (NAT kept)", fd,
                     host_bind.portno);
            return Errno::SUCCESS;
        }
    }

    const auto bind_result = Translate(file_descriptors[fd]->socket->Bind(host_bind));
    LOG_INFO(Service, "[OpenPak][UDP] Bind fd={} port={} -> errno={}", fd, host_bind.portno,
             static_cast<int>(bind_result));
    if (bind_result == Errno::SUCCESS && !file_descriptors[fd]->is_connection_based &&
        !file_descriptors[fd]->is_eventfd && host_bind.portno != 0) {
        std::scoped_lock keeper_guard{g_udp_keeper_lock};
        g_udp_bound[file_descriptors[fd]->socket.get()] = static_cast<u16>(host_bind.portno);
    }
    return bind_result;
}

Errno BSD_USA::ConnectImpl(s32 fd, std::span<const u8> addr) {
    if (!IsFileDescriptorValid(fd)) {
        return Errno::BADF;
    }

    // sockaddr_in6 (28 bytes): IPv6 unsupported, fail cleanly so the game falls back on IPv4.
    // sockaddr_in is 16 bytes on the guest (sockaddr_in6 is 28).
    if (addr.size() > 16) {
        LOG_WARNING(Service, "Connect fd={} address size {} (IPv6?), EAFNOSUPPORT", fd,
                    addr.size());
        return Errno::AFNOSUPPORT;
    }
    if (!file_descriptors[fd]->socket) {
        LOG_WARNING(Service, "Uninitialized socket");
        return Errno::BADF;
    }

    FileDescriptor& descriptor = *file_descriptors[fd];
    auto addr_in = GetValue<SockAddrIn>(addr);
    Network::SockAddrIn net_addr = Translate(addr_in);

    // [OpenPak] Ported from DEN's [Nextendo] hook: some titles (Splatoon 3's gRPC stack, not NEX)
    // lose the resolved address in their own connection plumbing and call connect() with a zeroed
    // IP, keeping only the port. Recover it from what GetAddrInfo recorded for that exact port --
    // only ever populated for a redirected hostname, so ordinary sockets are untouched.
    static constexpr std::array<u8, 4> zero_addr{0, 0, 0, 0};
    if (addr_in.ip == zero_addr && net_addr.portno != 0) {
        if (const auto recovered = GetLastIpForPort(net_addr.portno)) {
            LOG_INFO(Service,
                     "[OpenPak] Connect fd={} address was lost (zeroed), recovered {} for port {} "
                     "from an earlier redirected resolution",
                     fd, Network::IPv4AddressToString(*recovered), net_addr.portno);
            net_addr.ip = *recovered;
        }
    }

    // A signed ip redirect (bsd_ip_redirect.h) changes where the host connects; the guest keeps
    // the address it dialled as its peer (getpeername/recvfrom).
    const auto redirected = IpRedirect::For(net_addr, descriptor.is_connection_based);
    if (redirected) {
        LOG_INFO(Service, "bsd: {} {}:{} -> {}:{} (ip redirect)",
                 descriptor.is_connection_based ? "connect" : "connect (datagram)",
                 Network::IPv4AddressToString(net_addr.ip), net_addr.portno,
                 Network::IPv4AddressToString(redirected->ip), redirected->portno);
        descriptor.guest_peer = net_addr;
        if (!descriptor.is_connection_based) {
            descriptor.redirected_datagrams.emplace_back(*redirected, net_addr);
        }
    } else {
        descriptor.guest_peer.reset();
    }
    const Network::SockAddrIn target = redirected ? *redirected : net_addr;

    Errno result;
    if (!descriptor.non_blocking) {
        // Eden has no parking: a blocking guest connect blocks on the host connect(2) and surfaces
        // the handshake's real outcome. Never return EINPROGRESS to a blocking guest, or it hangs.
        result = Translate(descriptor.socket->Connect(target));
        descriptor.pending_peer.reset();
    } else {
        result = Translate(descriptor.socket->Connect(target));
        if (result == Errno::INPROGRESS) {
            descriptor.pending_peer = net_addr;
        } else {
            descriptor.pending_peer.reset();
        }
    }

    LOG_INFO(Service, "Connect fd={} -> {}:{} result={}", fd,
             Network::IPv4AddressToString(target.ip), target.portno, result);

    if (result == Errno::ISCONN) {
        LOG_DEBUG(Service, "returned ISCONN - socket already connected");
        return Errno::SUCCESS;
    }

    return result;
}

Errno BSD_USA::GetPeerNameImpl(s32 fd, std::vector<u8>& write_buffer) {
    if (!IsFileDescriptorValid(fd)) {
        return Errno::BADF;
    }

    if (!file_descriptors[fd]->socket) {
        LOG_WARNING(Service, "Uninitialized socket");
        return Errno::BADF;
    }

    FileDescriptor& descriptor = *file_descriptors[fd];
    auto [addr_in, bsd_errno] = descriptor.socket->GetPeerName();
    if (bsd_errno == Network::Errno::SUCCESS) {
        descriptor.pending_peer.reset();
    } else if (bsd_errno == Network::Errno::NOTCONN && descriptor.pending_peer) {
        addr_in = *descriptor.pending_peer;
        bsd_errno = Network::Errno::SUCCESS;
    }
    if (bsd_errno == Network::Errno::SUCCESS && descriptor.guest_peer) {
        addr_in = *descriptor.guest_peer; // the address the guest dialled, not the ip redirect's
    }
    if (bsd_errno != Network::Errno::SUCCESS) {
        return Translate(bsd_errno);
    }
    const SockAddrIn guest_addrin = Translate(addr_in);

    // The reported length must be that of a real sockaddr_in, not of the padded guest struct.
    write_buffer.resize(GuestSockAddrInSize);
    PutValue(write_buffer, guest_addrin);
    return Translate(bsd_errno);
}

Errno BSD_USA::GetSockNameImpl(s32 fd, std::vector<u8>& write_buffer) {
    if (!IsFileDescriptorValid(fd)) {
        return Errno::BADF;
    }

    if (!file_descriptors[fd]->socket) {
        LOG_WARNING(Service, "Uninitialized socket");
        return Errno::BADF;
    }

    const auto [addr_in, bsd_errno] = file_descriptors[fd]->socket->GetSockName();
    if (bsd_errno != Network::Errno::SUCCESS) {
        return Translate(bsd_errno);
    }
    const SockAddrIn guest_addrin = Translate(addr_in);

    // The reported length must be that of a real sockaddr_in, not of the padded guest struct.
    write_buffer.resize(GuestSockAddrInSize);
    PutValue(write_buffer, guest_addrin);
    return Translate(bsd_errno);
}

Errno BSD_USA::ListenImpl(s32 fd, s32 backlog) {
    if (!IsFileDescriptorValid(fd)) {
        return Errno::BADF;
    }
    if (!file_descriptors[fd]->socket) {
        LOG_WARNING(Service, "Uninitialized socket");
        return Errno::BADF;
    }
    return Translate(file_descriptors[fd]->socket->Listen(backlog));
}

std::pair<s32, Errno> BSD_USA::FcntlImpl(s32 fd, FcntlCmd cmd, s32 arg) {
    if (!IsFileDescriptorValid(fd)) {
        return {-1, Errno::BADF};
    }
    if (!file_descriptors[fd]->socket) {
        LOG_WARNING(Service, "Uninitialized socket");
        return {-1, Errno::BADF};
    }

    FileDescriptor& descriptor = *file_descriptors[fd];

    switch (cmd) {
    case FcntlCmd::GETFL:
        ASSERT(arg == 0);
        return {descriptor.flags, Errno::SUCCESS};
    case FcntlCmd::SETFL: {
        const bool enable = (arg & Network::FLAG_O_NONBLOCK) != 0;
        const Errno bsd_errno = Translate(descriptor.socket->SetNonBlock(enable));
        if (bsd_errno != Errno::SUCCESS) {
            return {-1, bsd_errno};
        }
        descriptor.flags = arg;
        descriptor.non_blocking = enable;
        return {0, Errno::SUCCESS};
    }
    default:
        UNIMPLEMENTED_MSG("Unimplemented cmd={}", cmd);
        return {-1, Errno::SUCCESS};
    }
}

Errno BSD_USA::GetSockOptImpl(s32 fd, u32 level, OptName optname, std::vector<u8>& optval) {
    if (!IsFileDescriptorValid(fd)) {
        return Errno::BADF;
    }
    if (!file_descriptors[fd]->socket) {
        LOG_WARNING(Service, "Uninitialized socket");
        return Errno::BADF;
    }

    FileDescriptor& descriptor = *file_descriptors[fd];
    Network::SocketBase* const socket = descriptor.socket.get();

    // Only real host-side read: the pending error.
    if (level == static_cast<u32>(SocketLevel::SOCKET) && optname == OptName::ERROR_) {
        auto [pending_err, getsockopt_err] = socket->GetPendingError();
        if (getsockopt_err == Network::Errno::SUCCESS) {
            Errno translated_pending_err = Translate(pending_err);
            if (translated_pending_err != Errno::SUCCESS) {
                file_descriptors[fd]->pending_peer.reset();
            }
            ASSERT_OR_EXECUTE_MSG(
                optval.size() == sizeof(Errno), { return Errno::INVAL; },
                "Incorrect getsockopt option size");
            optval.resize(sizeof(Errno));
            PutValue(optval, translated_pending_err);
        }
        return Translate(getsockopt_err);
    }

    // Everything else: return the value the game just set (it re-reads it to verify -- TCP_NODELAY,
    // REUSEADDR, Splatoon 3's private 0x80000001...), or zeros if nothing was set.
    const auto key = std::make_pair(level, static_cast<u32>(optname));
    if (const auto it = descriptor.feigned_opts.find(key); it != descriptor.feigned_opts.end()) {
        const size_t n = (std::min)(optval.size(), it->second.size());
        std::fill(optval.begin(), optval.end(), u8{0});
        std::copy_n(it->second.begin(), n, optval.begin());
        return Errno::SUCCESS;
    }
    LOG_WARNING(Service, "(STUBBED) getsockopt level={} optname=0x{:x}, zeroed value", level,
                static_cast<u32>(optname));
    std::fill(optval.begin(), optval.end(), u8{0});
    return Errno::SUCCESS;
}

Errno BSD_USA::SetSockOptImpl(s32 fd, u32 level, OptName optname, std::span<const u8> optval) {
    if (!IsFileDescriptorValid(fd)) {
        return Errno::BADF;
    }
    if (!file_descriptors[fd]->socket) {
        LOG_WARNING(Service, "Uninitialized socket");
        return Errno::BADF;
    }

    FileDescriptor& descriptor = *file_descriptors[fd];
    Network::SocketBase* const socket = descriptor.socket.get();

    // Remember every option a game sets so getsockopt can hand it back verbatim.
    const auto key = std::make_pair(level, static_cast<u32>(optname));
    const auto remember = [&] {
        descriptor.feigned_opts[key] = std::vector<u8>(optval.begin(), optval.end());
    };

    // Levels other than SOL_SOCKET (TCP_NODELAY, IPv6...) and Splatoon 3's private 0x80000001
    // (8 bytes): accepted without touching the real socket.
    if (level != static_cast<u32>(SocketLevel::SOCKET) ||
        static_cast<u32>(optname) == 0x80000001) {
        LOG_DEBUG(Service, "setsockopt feigned level={} optname=0x{:x} len={}", level,
                  static_cast<u32>(optname), optval.size());
        remember();
        return Errno::SUCCESS;
    }

    if (optname == OptName::LINGER) {
        ASSERT(optval.size() == sizeof(Linger));
        auto linger = GetValue<Linger>(optval);
        ASSERT(linger.onoff == 0 || linger.onoff == 1);

        remember();
        return Translate(socket->SetLinger(linger.onoff != 0, linger.linger));
    }

    if (optval.size() != sizeof(u32)) {
        // An option of an unexpected shape: accept it by feigning rather than failing/asserting.
        LOG_WARNING(Service, "(STUBBED) setsockopt optname=0x{:x} optlen={}, feigned",
                    static_cast<u32>(optname), optval.size());
        remember();
        return Errno::SUCCESS;
    }
    auto value = GetValue<u32>(optval);

    switch (optname) {
    case OptName::REUSEADDR:
        ASSERT(value == 0 || value == 1);
        remember();
        return Translate(socket->SetReuseAddr(value != 0));
    case OptName::KEEPALIVE:
        ASSERT(value == 0 || value == 1);
        remember();
        return Translate(socket->SetKeepAlive(value != 0));
    case OptName::BROADCAST:
        ASSERT(value == 0 || value == 1);
        remember();
        return Translate(socket->SetBroadcast(value != 0));
    case OptName::SNDBUF:
        remember();
        return Translate(socket->SetSndBuf(value));
    case OptName::RCVBUF:
        remember();
        return Translate(socket->SetRcvBuf(value));
    case OptName::SNDTIMEO:
        remember();
        return Translate(socket->SetSndTimeo(value));
    case OptName::RCVTIMEO:
        remember();
        return Translate(socket->SetRcvTimeo(value));
    case OptName::NOSIGPIPE:
        LOG_WARNING(Service, "(STUBBED) setting NOSIGPIPE to {}", value);
        remember();
        return Errno::SUCCESS;
    default:
        LOG_WARNING(Service, "(STUBBED) setsockopt optname=0x{:x}, feigned",
                    static_cast<u32>(optname));
        remember();
        return Errno::SUCCESS;
    }
}

Errno BSD_USA::ShutdownImpl(s32 fd, s32 how) {
    if (!IsFileDescriptorValid(fd)) {
        return Errno::BADF;
    }
    if (!file_descriptors[fd]->socket) {
        LOG_WARNING(Service, "Uninitialized socket");
        return Errno::BADF;
    }
    const Network::ShutdownHow host_how = Translate(static_cast<ShutdownHow>(how));
    return Translate(file_descriptors[fd]->socket->Shutdown(host_how));
}

std::pair<s32, Errno> BSD_USA::RecvImpl(s32 fd, u32 flags, std::vector<u8>& message) {
    if (!IsFileDescriptorValid(fd)) {
        return {-1, Errno::BADF};
    }

    FileDescriptor& descriptor = *file_descriptors[fd];

    // Apply flags
    using Network::FLAG_MSG_DONTWAIT;
    using Network::FLAG_O_NONBLOCK;
    if ((flags & FLAG_MSG_DONTWAIT) != 0) {
        flags &= ~FLAG_MSG_DONTWAIT;
        if ((descriptor.flags & FLAG_O_NONBLOCK) == 0) {
            descriptor.socket->SetNonBlock(true);
        }
    }

    const auto [ret, bsd_errno] = Translate(descriptor.socket->Recv(flags, message));

    // Restore original state
    if ((descriptor.flags & FLAG_O_NONBLOCK) == 0) {
        descriptor.socket->SetNonBlock(false);
    }

    if (ret > 0) {
        static std::atomic<u32> r_count{0};
        const u32 n = ++r_count;
        if (n <= 200 || n % 100 == 0) {
            LOG_INFO(Service, "[OpenPak][UDP] Recv #{} fd={} len={}", n, fd, ret);
        }
    }

    return {ret, bsd_errno};
}

std::pair<s32, Errno> BSD_USA::RecvFromImpl(s32 fd, u32 flags, std::vector<u8>& message,
                                        std::vector<u8>& addr) {
    if (!IsFileDescriptorValid(fd)) {
        return {-1, Errno::BADF};
    }

    FileDescriptor& descriptor = *file_descriptors[fd];

    Network::SockAddrIn addr_in{};
    Network::SockAddrIn* p_addr_in = nullptr;
    if (descriptor.is_connection_based) {
        // Connection based file descriptors (e.g. TCP) zero addr
        addr.clear();
    } else {
        p_addr_in = &addr_in;
    }

    // Apply flags
    using Network::FLAG_MSG_DONTWAIT;
    using Network::FLAG_O_NONBLOCK;
    if ((flags & FLAG_MSG_DONTWAIT) != 0) {
        flags &= ~FLAG_MSG_DONTWAIT;
        if ((descriptor.flags & FLAG_O_NONBLOCK) == 0) {
            descriptor.socket->SetNonBlock(true);
        }
    }

    const auto [ret, bsd_errno] = Translate(descriptor.socket->RecvFrom(flags, message, p_addr_in));

    // Restore original state
    if ((descriptor.flags & FLAG_O_NONBLOCK) == 0) {
        descriptor.socket->SetNonBlock(false);
    }

    if (p_addr_in) {
        if (ret < 0) {
            addr.clear();
        } else {
            // A reply from an ip redirect's target is reported as the address the guest sent to.
            for (const auto& [target, guest] : descriptor.redirected_datagrams) {
                if (IpRedirect::SameEndpoint(target, addr_in)) {
                    addr_in = guest;
                    break;
                }
            }
            ASSERT(addr.size() >= GuestSockAddrInSize);
            const SockAddrIn result = Translate(addr_in);
            addr.resize(GuestSockAddrInSize);
            PutValue(addr, result);

            // [OpenPak] NEX NAT-check reply (nncs): 4 x u32 big-endian [type][ext port][ext ip]
            // [server ip]. Record this console's external IPv4 (bytes 8-11) so
            // ssl/nextendo_nat_rewrite.cpp can fix up outgoing station URLs.
            if (ret > 0) {
                static std::atomic<u32> rx_count{0};
                const u32 n = ++rx_count;
                if (n <= 400 || n % 200 == 0) {
                    LOG_INFO(Service, "[OpenPak][UDP] RecvFrom #{} fd={} len={} from {}:{}", n, fd,
                             ret, Network::IPv4AddressToString(addr_in.ip), addr_in.portno);
                }
                if (ret == 16) {
                    auto be32 = [&](size_t i) {
                        return (static_cast<u32>(message[i]) << 24) |
                               (static_cast<u32>(message[i + 1]) << 16) |
                               (static_cast<u32>(message[i + 2]) << 8) |
                               static_cast<u32>(message[i + 3]);
                    };
                    LOG_INFO(Service,
                             "[OpenPak][UDP] NAT fields type={} ext_port={} ext_ip={}.{}.{}.{} "
                             "server_ip={}.{}.{}.{}",
                             be32(0), be32(4), message[8], message[9], message[10], message[11],
                             message[12], message[13], message[14], message[15]);
                    const bool plausible_ip =
                        message[8] != 0 && message[8] != 127 && message[8] != 10 &&
                        !(message[8] == 192 && message[9] == 168) &&
                        !(message[8] == 172 && message[9] >= 16 && message[9] <= 31) &&
                        !(message[8] == 100 && message[9] >= 64 && message[9] <= 127);
                    if (plausible_ip) {
                        Common::NextendoNat::SetObservedExternalIp(
                            {message[8], message[9], message[10], message[11]});
                        LOG_INFO(Service,
                                 "[OpenPak] NAT check reply recorded external IP {}.{}.{}.{}",
                                 message[8], message[9], message[10], message[11]);
                    }
                }
            }
        }
    }

    return {ret, bsd_errno};
}

std::pair<s32, Errno> BSD_USA::SendImpl(s32 fd, u32 flags, std::span<const u8> message) {
    if (!IsFileDescriptorValid(fd)) {
        return {-1, Errno::BADF};
    }
    if (!file_descriptors[fd]->socket) {
        LOG_WARNING(Service, "Uninitialized socket");
        return {-1, Errno::BADF};
    }
    return Translate(file_descriptors[fd]->socket->Send(message, flags));
}

std::pair<s32, Errno> BSD_USA::SendToImpl(s32 fd, u32 flags, std::span<const u8> message,
                                      std::span<const u8> addr) {
    if (!IsFileDescriptorValid(fd)) {
        return {-1, Errno::BADF};
    }
    if (!file_descriptors[fd]->socket) {
        LOG_WARNING(Service, "Uninitialized socket");
        return {-1, Errno::BADF};
    }

    FileDescriptor& descriptor = *file_descriptors[fd];
    Network::SockAddrIn addr_in;
    Network::SockAddrIn* p_addr_in = nullptr;
    if (!addr.empty()) {
        ASSERT(addr.size() >= 16);
        auto guest_addr_in = GetValue<SockAddrIn>(addr);
        addr_in = Translate(guest_addr_in);
        p_addr_in = &addr_in;

        // A signed ip redirect on an unconnected UDP socket rewrites the destination; a reply is
        // reported as coming from the address the guest sent to (see RecvFromImpl).
        if (!descriptor.is_connection_based) {
            if (const auto redirected = IpRedirect::For(addr_in, false)) {
                const bool known = std::any_of(
                    descriptor.redirected_datagrams.begin(), descriptor.redirected_datagrams.end(),
                    [&](const auto& p) {
                        return IpRedirect::SameEndpoint(p.first, *redirected) &&
                               IpRedirect::SameEndpoint(p.second, addr_in);
                    });
                if (!known) {
                    LOG_INFO(Service, "bsd: sendto {}:{} -> {}:{} (ip redirect)",
                             Network::IPv4AddressToString(addr_in.ip), addr_in.portno,
                             Network::IPv4AddressToString(redirected->ip), redirected->portno);
                    descriptor.redirected_datagrams.emplace_back(*redirected, addr_in);
                }
                addr_in = *redirected;
            }
        }
    }

    const auto [ret, bsd_errno] = Translate(descriptor.socket->SendTo(flags, message, p_addr_in));
    if (ret > 0) {
        static std::atomic<u32> s_count{0};
        const u32 n = ++s_count;
        if (n <= 200 || n % 100 == 0) {
            LOG_INFO(Service, "[OpenPak][UDP] SendTo #{} fd={} len={} to {}:{}", n, fd, ret,
                     p_addr_in ? Network::IPv4AddressToString(p_addr_in->ip) : std::string("-"),
                     p_addr_in ? p_addr_in->portno : 0);
        }
    }
    return {ret, bsd_errno};
}

Errno BSD_USA::CloseImpl(s32 fd) {
    if (!IsFileDescriptorValid(fd)) {
        return Errno::BADF;
    }
    if (!file_descriptors[fd]->socket) {
        LOG_WARNING(Service, "Uninitialized socket");
        return Errno::BADF;
    }

    // [OpenPak] Hold a bound UDP socket ~5s instead of closing it, so a title that rebinds the
    // same port keeps its NAT mapping.
    bool parked = false;
    if (!file_descriptors[fd]->is_connection_based && !file_descriptors[fd]->is_eventfd) {
        std::scoped_lock keeper_guard{g_udp_keeper_lock};
        PurgeParkedUdpLocked();
        const auto bound = g_udp_bound.find(file_descriptors[fd]->socket.get());
        if (bound != g_udp_bound.end()) {
            const u16 port = bound->second;
            g_udp_bound.erase(bound);
            if (file_descriptors[fd]->socket.use_count() == 1 &&
                g_udp_parked.size() < kMaxParkedUdp && !g_udp_parked.contains(port)) {
                g_udp_parked[port] = ParkedUdp{
                    file_descriptors[fd]->socket,
                    std::chrono::steady_clock::now() + std::chrono::seconds(5)};
                parked = true;
                LOG_INFO(Service, "Close fd={} port={}: UDP socket parked 5 s", fd, port);
            }
        }
    }
    const Errno bsd_errno =
        parked ? Errno::SUCCESS : Translate(file_descriptors[fd]->socket->Close());
    if (bsd_errno != Errno::SUCCESS) {
        return bsd_errno;
    }

    LOG_INFO(Service, "Close socket fd={}", fd);

    file_descriptors[fd].reset();
    return bsd_errno;
}

std::variant<s32, Errno> BSD_USA::DuplicateSocketImpl(s32 fd) {
    if (!IsFileDescriptorValid(fd)) {
        return Errno::BADF;
    }

    const s32 new_fd = FindFreeFileDescriptorHandle();
    if (new_fd < 0) {
        LOG_ERROR(Service, "No more file descriptors available");
        return Errno::MFILE;
    }

    file_descriptors[new_fd] = FileDescriptor{
        .socket = file_descriptors[fd]->socket,
        .flags = file_descriptors[fd]->flags,
        .is_connection_based = file_descriptors[fd]->is_connection_based,
        .non_blocking = file_descriptors[fd]->non_blocking,
    };
    return new_fd;
}

std::optional<std::shared_ptr<Network::SocketBase>> BSD_USA::GetSocket(s32 fd) {
    if (!IsFileDescriptorValid(fd)) {
        return std::nullopt;
    }
    if (!file_descriptors[fd]->socket) {
        LOG_WARNING(Service, "Uninitialized socket");
        return std::nullopt;
    }
    return file_descriptors[fd]->socket;
}

s32 BSD_USA::FindFreeFileDescriptorHandle() noexcept {
    for (s32 fd = 0; fd < static_cast<s32>(file_descriptors.size()); ++fd) {
        if (!file_descriptors[fd]) {
            return fd;
        }
    }
    return -1;
}

bool BSD_USA::IsFileDescriptorValid(s32 fd) const noexcept {
    if (fd > static_cast<s32>(MAX_FD) || fd < 0) {
        LOG_ERROR(Service, "Invalid file descriptor handle={}", fd);
        return false;
    }
    if (!file_descriptors[fd]) {
        LOG_ERROR(Service, "File descriptor handle={} is not allocated", fd);
        return false;
    }
    return true;
}

void BSD_USA::BuildErrnoResponse(HLERequestContext& ctx, Errno bsd_errno) const noexcept {
    IPC::ResponseBuilder rb{ctx, 4};

    rb.Push(ResultSuccess);
    rb.Push<s32>(bsd_errno == Errno::SUCCESS ? 0 : -1);
    rb.PushEnum(bsd_errno);
}

void BSD_USA::OnProxyPacketReceived(const Network::ProxyPacket& packet) {
    for (auto& optional_descriptor : file_descriptors) {
        if (!optional_descriptor.has_value()) {
            continue;
        }
        FileDescriptor& descriptor = *optional_descriptor;
        descriptor.socket.get()->HandleProxyPacket(packet);
    }
}

BSD_USA::BSD_USA(Core::System& system_, const char* name, bool is_user_)
    : ServiceFramework{system_, name}
    , is_user{is_user_} {
    // clang-format off
    static const FunctionInfo functions[] = {
        {0, &BSD_USA::RegisterClient, "RegisterClient"},
        {1, &BSD_USA::StartMonitoring, "StartMonitoring"},
        {2, &BSD_USA::Socket, "Socket"},
        {3, &BSD_USA::SocketExempt, "SocketExempt"},
        {4, nullptr, "Open"},
        {5, &BSD_USA::Select, "Select"},
        {6, &BSD_USA::Poll, "Poll"},
        {7, nullptr, "Sysctl"},
        {8, &BSD_USA::Recv, "Recv"},
        {9, &BSD_USA::RecvFrom, "RecvFrom"},
        {10, &BSD_USA::Send, "Send"},
        {11, &BSD_USA::SendTo, "SendTo"},
        {12, &BSD_USA::Accept, "Accept"},
        {13, &BSD_USA::Bind, "Bind"},
        {14, &BSD_USA::Connect, "Connect"},
        {15, &BSD_USA::GetPeerName, "GetPeerName"},
        {16, &BSD_USA::GetSockName, "GetSockName"},
        {17, &BSD_USA::GetSockOpt, "GetSockOpt"},
        {18, &BSD_USA::Listen, "Listen"},
        {19, nullptr, "Ioctl"},
        {20, &BSD_USA::Fcntl, "Fcntl"},
        {21, &BSD_USA::SetSockOpt, "SetSockOpt"},
        {22, &BSD_USA::Shutdown, "Shutdown"},
        {23, nullptr, "ShutdownAllSockets"},
        {24, &BSD_USA::Write, "Write"},
        {25, &BSD_USA::Read, "Read"},
        {26, &BSD_USA::Close, "Close"},
        {27, &BSD_USA::DuplicateSocket, "DuplicateSocket"},
        {28, nullptr, "GetResourceStatistics"},
        {29, &BSD_USA::RecvMMsg, "RecvMMsg"}, //3.0.0+
        {30, &BSD_USA::SendMMsg, "SendMMsg"}, //3.0.0+
        {31, &BSD_USA::EventFd, "EventFd"}, //7.0.0+
        {32, nullptr, "RegisterResourceStatisticsName"}, //7.0.0+
        {33, nullptr, "RegisterClientShared"}, //10.0.0+
        {34, nullptr, "GetSocketStatistics"}, //15.0.0+
        {35, nullptr, "NifIoctl"}, //17.0.0+
        {36, nullptr, "Unknown36"}, //18.0.0+
        {37, nullptr, "Unknown37"}, //18.0.0+
        {38, nullptr, "Unknown38"}, //18.0.0+
        {39, nullptr, "Unknown39"}, //20.0.0+
        {40, nullptr, "Unknown40"}, //20.0.0+
        {41, nullptr, "Unknown41"}, //21.0.0+
        {42, nullptr, "Unknown42"}, //21.0.0+
        {43, nullptr, "Unknown43"}, //21.0.0+
        {200, nullptr, "SetThreadCoreMask"}, //15.0.0+
        {201, nullptr, "GetThreadCoreMask"}, //15.0.0+
    };
    // clang-format on

    RegisterHandlers(functions);

    if (auto room_member = Network::GetRoomMember().lock()) {
        proxy_packet_received = room_member->BindOnProxyPacketReceived(
            [this](const Network::ProxyPacket& packet) { OnProxyPacketReceived(packet); });
    } else {
        LOG_ERROR(Service, "Network isn't initialized");
    }
}

BSD_USA::~BSD_USA() {
    if (auto room_member = Network::GetRoomMember().lock()) {
        room_member->Unbind(proxy_packet_received);
    }
}

std::unique_lock<std::mutex> BSD_USA::LockService() noexcept {
    return {};
}

BSDCFG::BSDCFG(Core::System& system_, const char *name)
    : ServiceFramework{system_, name} {
    // clang-format off
    static const FunctionInfo functions[] = {
        {0, nullptr, "SetIfUp"},
        {1, nullptr, "SetIfUpWithEvent"},
        {2, nullptr, "CancelIf"},
        {3, nullptr, "SetIfDown"},
        {4, nullptr, "GetIfState"},
        {5, nullptr, "DhcpRenew"},
        {6, nullptr, "AddStaticArpEntry"},
        {7, nullptr, "RemoveArpEntry"},
        {8, nullptr, "LookupArpEntry"},
        {9, nullptr, "LookupArpEntry2"},
        {10, nullptr, "ClearArpEntries"},
        {11, nullptr, "ClearArpEntries2"},
        {12, nullptr, "PrintArpEntries"},
        {13, nullptr, "Unknown13"},
        {14, nullptr, "Unknown14"},
        {15, nullptr, "Unknown15"},
    };
    // clang-format on

    RegisterHandlers(functions);
}

BSDCFG::~BSDCFG() = default;

BSD_NU::BSD_NU(Core::System& system_)
    : ServiceFramework{system_, "bsd:nu"} {
    // clang-format off
    static const FunctionInfo functions[] = {
        {0, nullptr, "CreateUserService"},
    };
    // clang-format on
    RegisterHandlers(functions);
}

BSD_NU::~BSD_NU() = default;

} // namespace Service::Sockets
