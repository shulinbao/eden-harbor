// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2018 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <array>
#include <mutex>
#include <fmt/format.h>
#include <cstddef>
#include <cstring>
#include <optional>
#include <queue>
#include <string>
#include <type_traits>
#include <vector>
#include "common/logging.h"
#include "common/nextendo_nat.h"
#include "common/uuid.h"
#include "core/core.h"
#include "core/file_sys/control_metadata.h"
#include "core/file_sys/patch_manager.h"
#include "core/hle/kernel/k_event.h"
#include "core/hle/service/acc/errors.h"
#include "core/hle/service/friend/friend.h"
#include "core/hle/service/friend/friend_interface.h"
#include "core/hle/service/ipc_helpers.h"
#include "core/hle/service/kernel_helpers.h"
#include "core/hle/service/server_manager.h"
#include "core/hle/service/friend/friend_pictures.h"
#include "core/hle/service/psc/ovln/ovln_agent.h"
#include "core/hle/service/psc/ovln/ovln_types.h"
#include "core/openpak/async_worker.h"
#include "core/openpak/baas.h"
#include "core/openpak/platform.h"
#include "core/openpak/presence_state.h"
#include "core/openpak/push.h"
#include "core/openpak/session.h"

namespace Service::Friend {

namespace {

// The guest hands us nn::account::Uid as 16 raw bytes; OpenPak's friends structs carry the same
// 16 bytes as OpenPak::Friends::Uid{high, low}. A verbatim copy round-trips the caller's own Uid
// identically, which is what the OpenPak builders expect to stamp into each record's +0.
OpenPak::Friends::Uid ToOpenPakUid(const Common::UUID& uuid) {
    OpenPak::Friends::Uid uid{};
    std::memcpy(&uid, uuid.uuid.data(), sizeof(uid));
    return uid;
}

// [OpenPak] Splatoon 2's InGame never leaves "0" for a hosted private battle even once NAT
// resolution is confirmed (ssl/nextendo_nat_rewrite fixes the station data itself). Same-length
// in-place fix on the title's own key\0value presence blob.
bool FixupInGameFlag(std::string& app_field) {
    if (!Common::NextendoNat::GetObservedExternalIp()) {
        return false;
    }

    struct Token {
        size_t offset;
        std::string text;
    };
    std::vector<Token> tokens;
    size_t pos = 0;
    while (pos < app_field.size()) {
        const size_t end = app_field.find('\0', pos);
        const size_t token_end = end == std::string::npos ? app_field.size() : end;
        if (token_end == pos) {
            break; // an empty token marks the start of the zero-padded tail
        }
        tokens.push_back({pos, app_field.substr(pos, token_end - pos)});
        pos = token_end + 1;
    }

    std::optional<std::string> mode;
    std::optional<size_t> in_game_value_offset;
    std::optional<std::string> in_game_value;
    for (size_t i = 0; i + 1 < tokens.size(); i += 2) {
        if (tokens[i].text == "Mode") {
            mode = tokens[i + 1].text;
        } else if (tokens[i].text == "InGame") {
            in_game_value_offset = tokens[i + 1].offset;
            in_game_value = tokens[i + 1].text;
        }
    }

    if (mode != "cPrivate" || !in_game_value_offset || in_game_value != "0") {
        return false;
    }

    app_field[*in_game_value_offset] = '1';
    return true;
}

// [OpenPak] ARMS reports raw presence status 1 (Online) even while actively hosting/queued for a
// match, so friends never see it as OnlinePlay. JoinMode is 0 only when there is no active
// session; any of 1-4 means a real session exists.
bool IsArmsSessionActive(const std::string& app_field) {
    size_t pos = 0;
    while (pos < app_field.size()) {
        const size_t end = app_field.find('\0', pos);
        const size_t token_end = end == std::string::npos ? app_field.size() : end;
        if (token_end == pos) {
            break;
        }
        const std::string key = app_field.substr(pos, token_end - pos);
        pos = token_end + 1;
        if (pos >= app_field.size()) {
            break;
        }
        const size_t value_end = app_field.find('\0', pos);
        const size_t value_token_end = value_end == std::string::npos ? app_field.size() : value_end;
        const std::string value = app_field.substr(pos, value_token_end - pos);
        pos = value_token_end + 1;

        if (key == "JoinMode") {
            return value == "1" || value == "2" || value == "3" || value == "4";
        }
    }
    return false;
}

} // namespace

class IFriendService final : public ServiceFramework<IFriendService> {
public:
    explicit IFriendService(Core::System& system_)
        : ServiceFramework{system_, "IFriendService"}, service_context{system, "IFriendService"} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, &IFriendService::GetCompletionEvent, "GetCompletionEvent"},
            {1, &IFriendService::Cancel, "Cancel"},
            {10100, &IFriendService::GetFriendListIds, "GetFriendListIds"},
            {10101, &IFriendService::GetFriendList, "GetFriendList"},
            {10102, &IFriendService::UpdateFriendInfo, "UpdateFriendInfo"},
            {10110, &IFriendService::GetFriendProfileImage, "GetFriendProfileImage"},
            {10111, &IFriendService::GetFriendProfileImageWithImageSize, "GetFriendProfileImageWithImageSize"}, // 18.0.0+
            {10120, &IFriendService::CheckFriendListAvailability, "CheckFriendListAvailability"},
            {10121, nullptr, "EnsureFriendListAvailable"},
            {10200, nullptr, "SendFriendRequestForApplication"},
            {10211, nullptr, "AddFacedFriendRequestForApplication"},
            {10400, &IFriendService::GetBlockedUserListIds, "GetBlockedUserListIds"},
            {10420, &IFriendService::CheckBlockedUserListAvailability, "CheckBlockedUserListAvailability"},
            {10421, nullptr, "EnsureBlockedUserListAvailable"},
            {10500, nullptr, "GetProfileList"},
            {10501, nullptr, "GetProfileListV2"}, // 18.0.0+
            {10600, &IFriendService::DeclareOpenOnlinePlaySession, "DeclareOpenOnlinePlaySession"},
            {10601, &IFriendService::DeclareCloseOnlinePlaySession, "DeclareCloseOnlinePlaySession"},
            {10610, &IFriendService::UpdateUserPresence, "UpdateUserPresence"},
            {10700, &IFriendService::GetPlayHistoryRegistrationKey, "GetPlayHistoryRegistrationKey"},
            {10701, nullptr, "GetPlayHistoryRegistrationKeyWithNetworkServiceAccountId"},
            {10702, &IFriendService::AddPlayHistory, "AddPlayHistory"},
            {11000, &IFriendService::GetProfileImageUrl, "GetProfileImageUrl"},
            {11001, nullptr, "GetProfileImageUrlV2"}, // 18.0.0+
            {20100, &IFriendService::GetFriendCount, "GetFriendCount"},
            {20101, &IFriendService::GetNewlyFriendCount, "GetNewlyFriendCount"},
            {20102, &IFriendService::GetFriendDetailedInfo, "GetFriendDetailedInfo"},
            {20103, nullptr, "SyncFriendList"},
            {20104, &IFriendService::RequestSyncFriendList, "RequestSyncFriendList"},
            {20105, &IFriendService::GetFriendListForViewer, "GetFriendListForViewerV1"},
            {20106, &IFriendService::UpdateFriendInfoForViewer, "UpdateFriendInfoForViewerV1"},
            {20107, &IFriendService::GetFriendDetailedInfo, "GetFriendDetailedInfoV2"}, // 20.0.0+
            {20108, &IFriendService::GetFriendListForViewerV2, "GetFriendListForViewerV2"}, // 22.0.0+
            {20109, &IFriendService::UpdateFriendInfoForViewerV2, "UpdateFriendInfoForViewerV2"}, // 22.0.0+
            {20110, nullptr, "LoadFriendSettingV1"},
            {20111, nullptr, "LoadFriendSettingV2"}, // 22.0.0+
            {20200, &IFriendService::GetReceivedFriendRequestCount, "GetReceivedFriendRequestCount"},
            {20201, nullptr, "GetFriendRequestListV1"},
            {20202, nullptr, "GetFriendRequestListV2"}, // 20.0.0+
            {20203, nullptr, "GetFriendRequestReceivedNotificationCount"}, // 22.0.0+
            {20300, nullptr, "GetFriendCandidateList"},
            {20301, nullptr, "GetNintendoNetworkIdInfo"},
            {20302, nullptr, "GetSnsAccountLinkage"}, // 5.0.0-19.0.1
            {20303, nullptr, "GetSnsAccountProfile"}, // 5.0.0-19.0.1
            {20304, nullptr, "GetSnsAccountFriendList"}, // 5.0.0-19.0.1
            {20400, nullptr, "GetBlockedUserListV1"},
            {20401, nullptr, "SyncBlockedUserList"},
            {20402, nullptr, "GetBlockedUserListV2"}, // 20.0.0+
            {20500, nullptr, "GetProfileExtraListV1"},
            {20501, nullptr, "GetRelationship"},
            {20502, nullptr, "GetProfileExtraListV2"}, // 19.0.0+
            {20600, &IFriendService::GetUserPresenceView, "GetUserPresenceViewV1"},
            {20601, &IFriendService::GetUserPresenceView, "GetUserPresenceViewV2"}, // 19.0.0+
            {20700, nullptr, "GetPlayHistoryListV1"},
            {20701, &IFriendService::GetPlayHistoryStatistics, "GetPlayHistoryStatistics"},
            {20702, nullptr, "GetPlayHistoryListV2"}, // 19.0.0+
            {20800, &IFriendService::LoadUserSetting, "LoadUserSettingV1"},
            {20801, nullptr, "SyncUserSetting"},
            {20802, &IFriendService::LoadUserSetting, "LoadUserSettingV2"}, // 19.0.0+
            {20900, &IFriendService::RequestListSummaryOverlayNotification, "RequestListSummaryOverlayNotification"},
            {21000, nullptr, "GetExternalApplicationCatalog"},
            {22000, &IFriendService::GetReceivedFriendInvitationList, "GetReceivedFriendInvitationListV1"},
            {22001, &IFriendService::GetReceivedFriendInvitationDetailedInfo, "GetReceivedFriendInvitationDetailedInfoV1"},
            {22002, &IFriendService::GetReceivedFriendInvitationListV2, "GetReceivedFriendInvitationListV2"}, // 19.0.0+
            {22003, &IFriendService::GetReceivedFriendInvitationDetailedInfoV2, "GetReceivedFriendInvitationDetailedInfoV2"}, // 19.0.0+
            {22010, &IFriendService::GetReceivedFriendInvitationCountCache, "GetReceivedFriendInvitationCountCache"},
            {30100, nullptr, "DropFriendNewlyFlags"},
            {30101, nullptr, "DeleteFriend"},
            {30110, nullptr, "DropFriendNewlyFlag"},
            {30120, nullptr, "ChangeFriendFavoriteFlag"},
            {30121, nullptr, "ChangeFriendOnlineNotificationFlag"},
            {30130, nullptr, "SetFriendNote"}, // 22.0.0+
            {30131, nullptr, "RequestUploadPendingNote"}, // 22.0.0+
            {30190, nullptr, "RequestSyncLocalUpdates"}, // 22.0.0+
            {30200, nullptr, "SendFriendRequest"},
            {30201, nullptr, "SendFriendRequestWithApplicationInfoV1"},
            {30202, nullptr, "CancelFriendRequest"},
            {30203, nullptr, "AcceptFriendRequest"},
            {30204, nullptr, "RejectFriendRequest"},
            {30205, nullptr, "ReadFriendRequest"},
            {30210, nullptr, "GetFacedFriendRequestRegistrationKey"},
            {30211, nullptr, "AddFacedFriendRequest"},
            {30212, nullptr, "CancelFacedFriendRequest"},
            {30213, nullptr, "GetFacedFriendRequestProfileImage"},
            {30214, nullptr, "GetFacedFriendRequestProfileImageFromPath"},
            {30215, nullptr, "SendFriendRequestWithExternalApplicationCatalogId"},
            {30216, nullptr, "ResendFacedFriendRequest"},
            {30217, nullptr, "SendFriendRequestWithNintendoNetworkIdInfo"},
            {30218, nullptr, "SendFriendRequestWithApplicationInfoV2"}, // 20.0.0+
            {30300, nullptr, "GetSnsAccountLinkPageUrl"}, // 5.0.0-19.0.1
            {30301, nullptr, "UnlinkSnsAccount"}, // 5.0.0-19.0.1
            {30400, nullptr, "BlockUser"},
            {30401, nullptr, "BlockUserWithApplicationInfoV1"},
            {30402, nullptr, "UnblockUser"},
            {30403, nullptr, "BlockUserWithApplicationInfoV2"}, // 20.0.0+
            {30500, nullptr, "GetProfileExtraFromFriendCodeV1"},
            {30501, nullptr, "GetProfileExtraFromFriendCodeV2"}, // 19.0.0+
            {30700, nullptr, "DeletePlayHistory"},
            {30701, nullptr, "AddPlayHistoryWithApplication"}, // 19.0.0+
            {30810, nullptr, "ChangePresencePermission"},
            {30811, nullptr, "ChangeFriendRequestReception"},
            {30812, nullptr, "ChangePlayLogPermission"},
            {30820, nullptr, "IssueFriendCode"},
            {30830, nullptr, "ClearPlayLog"},
            {30900, &IFriendService::SendFriendInvitation, "SendFriendInvitationV1"},
            {30901, &IFriendService::SendFriendInvitationV2, "SendFriendInvitationV2"}, // 19.0.0+
            {30910, &IFriendService::ReadFriendInvitation, "ReadFriendInvitation"},
            {30911, &IFriendService::ReadAllFriendInvitations, "ReadAllFriendInvitations"},
            {31000, nullptr, "OpenUser"}, // 19.0.0+
            {40100, nullptr, "DeleteFriendListCache"},
            {40400, nullptr, "DeleteBlockedUserListCache"},
            {49900, nullptr, "DeleteNetworkServiceAccountCache"},
        };
        // clang-format on

        RegisterHandlers(functions);

        completion_event = service_context.CreateEvent("IFriendService:CompletionEvent");

        // [Eden Harbor] Harbor parity (FriendService::FriendService, friend_service.cpp): the
        // friends module creates this event NOT signalled. The guest's nn::friends AsyncContext
        // asks "has my call finished" by polling this event and nothing else, while the call runs
        // on a worker thread it has only just started. An event that is already signalled answers
        // yes before that thread has run, and the applet reads AsyncContextInternal::m_Result's
        // initial value 0xe79 = 2121-0007 (invite "send" showed exactly that 9 ms after the call,
        // 1.7 s before the POST finished). Work that ends on a worker thread raises it through the
        // session's signalling thread. (Was: GetCompletionEvent signalled the event on every call.)
        worker = std::make_shared<OpenPak::AsyncWorker>(system, "friend:OpenPak");
        completion = worker->MakeHostEvent(completion_event);
    }

    ~IFriendService() override {
        // Harbor: the module signals the event as the session goes, which is what completes a
        // call that needed no work; a sync still running finds the event detached.
        completion->Detach();
        completion_event->Signal(system.Kernel());
        service_context.CloseEvent(completion_event);
    }

private:
    enum class PresenceFilter : u32 {
        None = 0,
        Online = 1,
        OnlinePlay = 2,
        OnlineOrOnlinePlay = 3,
    };

    struct SizedFriendFilter {
        PresenceFilter presence;
        u8 is_favorite;
        u8 same_app;
        u8 same_app_played;
        u8 arbitrary_app_played;
        u64 group_id;
    };
    static_assert(sizeof(SizedFriendFilter) == 0x10, "SizedFriendFilter is an invalid size");

    struct FriendsUserSetting {
        Common::UUID uuid;
        u32 presence_permission;
        u32 play_log_permission;
        u64 friend_request_reception;
        char friend_code[0x20];
        u64 friend_code_next_issuable_time;
        u8 unk_x48[0x7B8];
    };
    static_assert(sizeof(FriendsUserSetting) == 0x800, "FriendsUserSetting is an invalid size");

    void GetCompletionEvent(HLERequestContext& ctx) {
        LOG_DEBUG(Service_Friend, "called");

        auto& readable_event = completion_event->GetReadableEvent();

        // [Eden Harbor] Do NOT signal here: the event starts unsignalled (see ctor) and is
        // signalled by the work that finishes (SendFriendInvitation raises it from the OpenPak
        // worker; Cancel/Done and ~IFriendService signal it too).
        IPC::ResponseBuilder rb{ctx, 2, 1};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, readable_event);
    }

    void Cancel(HLERequestContext& ctx) {
        LOG_DEBUG(Service_Friend, "called");

        // [Eden Harbor] Harbor upstream: a sync already in flight cannot be stopped, but a guest
        // that cancels must not be left waiting on the completion event for work it gave up on.
        // (Was an empty stub that left the event alone.)
        completion_event->GetReadableEvent().Signal(system.Kernel());

        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void GetFriendList(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto friend_offset = rp.Pop<u32>();
        // CMIF aligns the Uid argument to 8 bytes: 4 bytes of padding follow the u32 offset.
        rp.Skip(1, false);
        const auto uuid = rp.PopRaw<Common::UUID>();
        const auto filter = rp.PopRaw<OpenPak::Friends::SizedFriendFilter>();
        [[maybe_unused]] const auto pid = rp.Pop<u64>();

        // The friend list the guest reads is the server's, kept by the session's own heartbeat
        // (Baas::BackgroundSync) and the Penne push; the service just reads it, never fetches.
        u32 count = 0;
        if (OpenPak::Session::Enabled() && ctx.CanWriteBuffer()) {
            const auto friends = OpenPak::Baas::Friends();
            const u64 own_group =
                OpenPak::Friends::PresenceState::Instance().OwnPresenceGroupId();
            const auto matched = OpenPak::Friends::Filtered(
                *friends, filter, static_cast<int>(friend_offset), own_group);

            // [Eden Harbor] diagnostic: what the friend cache holds for this caller (presence
            // state/app/group/appField) and the caller's own group, to see why a friend's room
            // is/isn't listed by "search for a friend".
            LOG_DEBUG(Service_Friend, "[OpenPak] GetFriendList own_group={:016X} cached={} matched={}",
                     own_group, friends->size(), matched.size());
            for (const auto& f_ : matched) {
                LOG_INFO(Service_Friend,
                         "[OpenPak] friend id={} nickname='{}' state={} app={:016X} group={:016X} "
                         "acd={} appField='{}'",
                         f_.id, f_.nickname, f_.state, f_.application_id, f_.presence_group_id,
                         f_.acd_index, f_.app_field);
            }

            const OpenPak::Friends::Uid user_id = ToOpenPakUid(uuid);
            const std::size_t capacity =
                ctx.GetWriteBufferNumElements<OpenPak::Friends::FriendImpl>();
            std::vector<OpenPak::Friends::FriendImpl> list;
            list.reserve((std::min)(matched.size(), capacity));
            for (const auto& friend_ : matched) {
                if (list.size() >= capacity) {
                    break;
                }
                list.push_back(
                    OpenPak::Friends::ToFriendImpl(friend_, user_id, own_group, false));
            }
            if (!list.empty()) {
                ctx.WriteBuffer(list);
            }
            count = static_cast<u32>(list.size());
        }

        LOG_DEBUG(Service_Friend, "called, offset={}, uuid=0x{}, friends={}", friend_offset,
                  uuid.RawString(), count);

        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push<u32>(count);
    }

    void GetFriendListIds(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto offset = rp.Pop<s32>();
        // CMIF aligns the Uid argument to 8 bytes: 4 bytes of padding follow the s32 offset.
        rp.Skip(1, false);
        const auto uuid = rp.PopRaw<Common::UUID>();
        const auto filter = rp.PopRaw<OpenPak::Friends::SizedFriendFilter>();

        // [OpenPak] NEX titles poll this from their own online thread to learn who is online and
        // which of their friends is joinable, then resolve each id through GetFriendList /
        // UpdateFriendInfo. Answer it from the server's friend-list cache (never a network call
        // from this handler), the same data source GetFriendList reads and filters.
        u32 count = 0;
        if (OpenPak::Session::Enabled() && ctx.CanWriteBuffer()) {
            const auto friends = OpenPak::Baas::Friends();
            const u64 own_group =
                OpenPak::Friends::PresenceState::Instance().OwnPresenceGroupId();
            const auto matched = OpenPak::Friends::Filtered(
                *friends, filter, static_cast<int>(offset), own_group);

            const std::size_t capacity = ctx.GetWriteBufferNumElements<u64>();
            std::vector<u64> ids;
            ids.reserve((std::min)(matched.size(), capacity));
            for (const auto& friend_ : matched) {
                if (ids.size() >= capacity) {
                    break;
                }
                ids.push_back(friend_.id);
            }
            if (!ids.empty()) {
                ctx.WriteBuffer(ids);
            }
            count = static_cast<u32>(ids.size());
        }

        LOG_INFO(Service_Friend, "[OpenPak] GetFriendListIds offset={} uuid=0x{} -> {} ids",
                 offset, uuid.RawString(), count);
        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push<u32>(count);
    }

    void UpdateFriendInfo(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto uuid = rp.PopRaw<Common::UUID>();

        // [OpenPak] The ids asked for here are the ones the GAME holds (the network-service ids
        // GetFriendListIds handed it back); the resolved FriendImpl records are the output, one
        // per requested id, in the same order, zeroed (is_valid=0) for an id the cache cannot
        // resolve -- skipping would mis-pair the remaining ids with the wrong friends. Answered
        // from the server's friend-list cache, never a network call. A real friend list can never
        // exceed a few hundred entries, so the id count is hard-capped defensively.
        constexpr std::size_t MaxRequestedIds = 300;
        std::vector<u64> requested_ids;
        if (ctx.CanReadBuffer(0)) {
            const auto requested_ids_raw = ctx.ReadBuffer(0);
            const auto id_count =
                std::min(requested_ids_raw.size() / sizeof(u64), MaxRequestedIds);
            requested_ids.resize(id_count);
            if (id_count > 0) {
                std::memcpy(requested_ids.data(), requested_ids_raw.data(),
                            id_count * sizeof(u64));
            }
        }

        std::vector<OpenPak::Friends::FriendImpl> info;
        std::size_t resolved = 0;
        if (OpenPak::Session::Enabled() && ctx.CanWriteBuffer()) {
            const auto friends = OpenPak::Baas::Friends();
            const OpenPak::Friends::Uid user_id = ToOpenPakUid(uuid);
            const u64 own_group =
                OpenPak::Friends::PresenceState::Instance().OwnPresenceGroupId();

            const auto capacity =
                std::min(ctx.GetWriteBufferNumElements<OpenPak::Friends::FriendImpl>(),
                         MaxRequestedIds);
            const auto out_count = std::min(requested_ids.size(), capacity);
            info.resize(out_count);
            for (std::size_t i = 0; i < out_count; ++i) {
                const auto wanted = requested_ids[i];
                const auto it = std::find_if(friends->begin(), friends->end(),
                                             [wanted](const OpenPak::Baas::Friend& friend_) {
                                                 return friend_.id == wanted;
                                             });
                if (it != friends->end()) {
                    info[i] = OpenPak::Friends::ToFriendImpl(*it, user_id, own_group, false);
                    ++resolved;
                } else {
                    info[i] = OpenPak::Friends::FriendImpl{};
                }
            }
            if (!info.empty()) {
                ctx.WriteBuffer(info);
            }
        }

        LOG_INFO(Service_Friend, "[OpenPak] UpdateFriendInfo uuid=0x{} requested={} -> {} resolved",
                 uuid.RawString(), requested_ids.size(), resolved);
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    // [Eden Harbor] 30900 / 30901 SendFriendInvitation / V2 — the MyPage invite page's "send".
    // Both were nullptr, so the invite failed with 2121-0007. Ported from Harbor upstream: the
    // in-buffers are one pointer (X) and two map-alias (A) descriptors, so the raw argument block
    // is parsed directly (sorted by alignment: bool at +0, Uid at +8, ApplicationInfo(V2) at +0x18).
    void SendFriendInvitation(HLERequestContext& ctx) {
        SendFriendInvitationImpl(ctx, false);
    }

    void SendFriendInvitationV2(HLERequestContext& ctx) {
        SendFriendInvitationImpl(ctx, true);
    }

    void SendFriendInvitationImpl(HLERequestContext& ctx, bool v2) {
        const u8* raw =
            reinterpret_cast<const u8*>(ctx.CommandBuffer() + ctx.GetDataPayloadOffset() + 2);
        Common::UUID uuid{};
        std::memcpy(&uuid, raw + 0x08, sizeof(uuid));
        u64 application_id = 0;
        u64 presence_group_id = 0;
        u8 acd_index = 0;
        if (v2) {
            OpenPak::Friends::ApplicationInfoV2 info{};
            std::memcpy(&info, raw + 0x18, sizeof(info));
            application_id = info.application_id;
            presence_group_id = info.presence_group_id;
            acd_index = info.acd_index;
        } else {
            OpenPak::Friends::ApplicationInfo info{};
            std::memcpy(&info, raw + 0x18, sizeof(info));
            application_id = info.application_id;
            presence_group_id = info.presence_group_id;
        }
        const bool application_id_match = raw[0] != 0;

        std::vector<u64> friend_ids;
        if (!ctx.BufferDescriptorX().empty()) {
            const auto ids = ctx.ReadBufferX(0);
            friend_ids.resize(ids.size() / sizeof(u64));
            std::memcpy(friend_ids.data(), ids.data(), friend_ids.size() * sizeof(u64));
        }
        OpenPak::Friends::FriendInvitationGameModeDescription description{};
        std::span<const u8> description_bytes;
        std::span<const u8> application_data;
        if (ctx.BufferDescriptorA().size() >= 2) {
            description_bytes = ctx.ReadBufferA(0);
            application_data = ctx.ReadBufferA(1);
        }
        std::memcpy(&description, description_bytes.data(),
                    (std::min)(description_bytes.size(), sizeof(description)));

        LOG_INFO(Service_Friend,
                 "[OpenPak] SendFriendInvitation{} user=0x{} receivers={} app={:016X} acd={} "
                 "group={:016X} match={}",
                 v2 ? "V2" : "V1", uuid.RawString(), friend_ids.size(), application_id,
                 acd_index, presence_group_id, application_id_match);
        // [Eden Harbor] diagnostic: what the guest really passed (receiver ids, buffer sizes, raw
        // inline data payload up to 0x40 bytes; more if ApplicationInfo sits elsewhere).
        {
            std::string ids;
            for (const u64 id : friend_ids) {
                ids += fmt::format("{:016x} ", id);
            }
            std::string raw_hex;
            for (size_t i = 0; i < 0x40; ++i) {
                raw_hex += fmt::format("{:02x}", raw[i]);
                if (i % 8 == 7) {
                    raw_hex += ' ';
                }
            }
            LOG_INFO(Service_Friend,
                     "[OpenPak] SendFriendInvitation{} raw: ids=[{}] desc_bytes={} data_bytes={} "
                     "raw0x40={}",
                     v2 ? "V2" : "V1", ids, description_bytes.size(), application_data.size(),
                     raw_hex);
        }

        if (friend_ids.empty() || friend_ids.size() > OpenPak::Friends::kMaxReceivers ||
            application_data.size() > OpenPak::Friends::kApplicationDataSize) {
            LOG_WARNING(Service_Friend,
                        "[OpenPak] SendFriendInvitation refused locally: invalid receivers/data");
        } else if (OpenPak::Session::Enabled()) {
            std::vector<std::string> receivers;
            receivers.reserve(friend_ids.size());
            for (const u64 id : friend_ids) {
                receivers.push_back(fmt::format("{:016x}", id));
            }
            // [Eden Harbor] Harbor's Await(): clear the completion event while the work runs and
            // raise it when it ends. The guest's nn::friends AsyncContext polls this event to
            // learn that the call is done (and only then reads the result).
            completion_event->Clear(system.Kernel());
            // Fire and forget: the POST is a network call and this is the game's thread.
            OpenPak::Baas::RunInBackground(
                [receivers = std::move(receivers), application_id, acd_index,
                 presence_group_id,
                 data = std::vector<u8>(application_data.begin(), application_data.end()),
                 messages = OpenPak::Friends::InvitationMessages(description),
                 application_id_match, done = completion] {
                    const int status = OpenPak::Baas::SendInvitation(
                        receivers, application_id, acd_index, presence_group_id, data, messages,
                        application_id_match);
                    LOG_INFO(Service_Friend, "[OpenPak] SendFriendInvitation POST -> {}", status);
                    done->Raise();
                });
        }

        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    // [Eden Harbor] 30910 / 30911 ReadFriendInvitation / ReadAllFriendInvitations: mark the
    // given Five inbox invitations (or all, for an empty list) read. Fire and forget: the PATCH
    // is a network call on the guest's thread; the inbox is re-read afterwards so 22010 counts
    // the remaining unread ones.
    void ReadFriendInvitation(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto uuid = rp.PopRaw<Common::UUID>();

        std::vector<u64> ids;
        if (ctx.CanReadBuffer(0)) {
            const auto raw = ctx.ReadBuffer(0);
            const std::size_t count = std::min(raw.size() / sizeof(u64), std::size_t{100});
            ids.resize(count);
            if (count > 0) {
                std::memcpy(ids.data(), raw.data(), count * sizeof(u64));
            }
        }
        LOG_DEBUG(Service_Friend, "called, uuid=0x{}, ids={}", uuid.RawString(), ids.size());

        if (OpenPak::Session::Enabled()) {
            OpenPak::Baas::RunInBackground([ids] {
                const int status = OpenPak::Baas::ReadInvitations(ids);
                LOG_INFO(Service_Friend, "[OpenPak] ReadFriendInvitation -> {}", status);
                OpenPak::Baas::SyncInvitations();
            });
        }

        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void ReadAllFriendInvitations(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto uuid = rp.PopRaw<Common::UUID>();
        LOG_DEBUG(Service_Friend, "called, uuid=0x{}", uuid.RawString());

        if (OpenPak::Session::Enabled()) {
            OpenPak::Baas::RunInBackground([] {
                const int status = OpenPak::Baas::ReadInvitations({});
                LOG_INFO(Service_Friend, "[OpenPak] ReadAllFriendInvitations -> {}", status);
                OpenPak::Baas::SyncInvitations();
            });
        }

        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    // [Eden Harbor] 20102 / 20107 GetFriendDetailedInfo — the invite page reads a friend's
    // detailed info (play log, thumbnail URL, ...). Was nullptr. Built from the same cached
    // friend record (Harbor upstream's ToDetailedInfoImpl).
    void GetFriendDetailedInfo(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto uuid = rp.PopRaw<Common::UUID>();
        const auto friend_id = rp.Pop<u64>();
        OpenPak::Friends::FriendDetailedInfoImpl info{};
        bool found = false;
        if (OpenPak::Session::Enabled()) {
            const auto friends = OpenPak::Baas::Friends();
            const auto it = std::find_if(friends->begin(), friends->end(),
                                         [friend_id](const OpenPak::Baas::Friend& friend_) {
                                             return friend_.id == friend_id;
                                         });
            if (it != friends->end()) {
                info = OpenPak::Friends::ToDetailedInfoImpl(*it, ToOpenPakUid(uuid));
                found = true;
            }
        }
        ctx.WriteBuffer(info);
        LOG_INFO(Service_Friend, "[OpenPak] GetFriendDetailedInfo uuid=0x{} friend={} -> {}",
                 uuid.RawString(), friend_id, found ? "found" : "missing");
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    // [Eden Harbor] 11000 GetProfileImageUrl — MyPage asks for the sized URL of a friend's
    // thumbnail (it also asks for 128 in the friend-code search dialog; a 256 URL on /1/ or /2/
    // is the URL as it is, anything else gets ?width=N&height=N). Was nullptr, which asserted on
    // every friend page open; ported from Harbor upstream (ProfileImageUrl helper).
    void GetProfileImageUrl(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto url = rp.PopRaw<OpenPak::Friends::Url>();
        const auto size = rp.Pop<s32>();

        OpenPak::Friends::Url out{};
        const std::string in(url.path, ::strnlen(url.path, sizeof(url.path)));
        const std::string sized = OpenPak::Friends::ProfileImageUrl(in, size);
        if (sized.size() < sizeof(out.path)) {
            std::memcpy(out.path, sized.data(), sized.size());
        } else {
            out = url;
        }
        LOG_DEBUG(Service_Friend, "[OpenPak] GetProfileImageUrl size={} in='{}' -> '{}'", size,
                  in, std::string(out.path, ::strnlen(out.path, sizeof(out.path))));
        IPC::ResponseBuilder rb{ctx, 42};
        rb.Push(ResultSuccess);
        rb.PushRaw<OpenPak::Friends::Url>(out);
    }

    // [Eden Harbor] 10110 GetFriendProfileImage: the friend's JPEG, from Harbor's picture cache
    // (friend_pictures). The overlayDisp pop-ups need it: an invitation notification (ovln 7004)
    // is dropped when this answers nothing ("no picture, no pop-up"). Answered from the cache
    // only; a miss starts the fetch for the next call (the push consumer prefetches it first).
    void GetFriendProfileImage(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        [[maybe_unused]] const auto uuid = rp.PopRaw<Common::UUID>();
        const auto friend_id = rp.Pop<u64>();

        u32 size = 0;
        if (OpenPak::Session::Enabled() && ctx.CanWriteBuffer()) {
            const std::string url = Service::Friend::Pictures::UrlOf(friend_id);
            if (url.empty()) {
                LOG_DEBUG(Service_Friend, "no picture for that friend");
            } else {
                const auto image = Service::Friend::Pictures::Cached(url);
                if (!image) {
                    Service::Friend::Pictures::FetchInBackground(url);
                    LOG_DEBUG(Service_Friend, "picture not fetched yet");
                } else if (image->size() > ctx.GetWriteBufferSize()) {
                    LOG_WARNING(Service_Friend, "a picture of 0x{:x} bytes does not fit 0x{:x}",
                                image->size(), ctx.GetWriteBufferSize());
                } else {
                    ctx.WriteBuffer(image->data(), image->size());
                    size = static_cast<u32>(image->size());
                }
            }
        }

        LOG_DEBUG(Service_Friend, "called -> {} bytes", size);
        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push<u32>(size);
    }

    void GetFriendProfileImageWithImageSize(HLERequestContext& ctx) {
        // Same as GetFriendProfileImage; the requested/max size is advisory and there are no bytes
        // to hand back anyway.
        IPC::RequestParser rp{ctx};
        [[maybe_unused]] const auto uuid = rp.PopRaw<Common::UUID>();
        [[maybe_unused]] const auto friend_id = rp.Pop<u64>();

        LOG_DEBUG(Service_Friend, "called -> 0 bytes (no friend image cache)");

        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push<u32>(0);
    }

    void CheckFriendListAvailability(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto uuid{rp.PopRaw<Common::UUID>()};

        LOG_WARNING(Service_Friend, "(STUBBED) called, uuid=0x{}", uuid.RawString());

        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push(true);
    }

    void GetBlockedUserListIds(HLERequestContext& ctx) {
        // This is safe to stub, as there should be no adverse consequences from reporting no
        // blocked users.
        LOG_WARNING(Service_Friend, "(STUBBED) called");
        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push<u32>(0); // Indicates there are no blocked users
    }

    void CheckBlockedUserListAvailability(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto uuid{rp.PopRaw<Common::UUID>()};

        LOG_WARNING(Service_Friend, "(STUBBED) called, uuid=0x{}", uuid.RawString());

        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push(true);
    }

    void DeclareOpenOnlinePlaySession(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto uuid = rp.PopRaw<Common::UUID>();

        if (OpenPak::Session::Enabled()) {
            OpenPak::Friends::PresenceState::Instance().DeclareOpenOnlinePlaySession(
                uuid.RawString());
        }

        LOG_DEBUG(Service_Friend, "called, uuid=0x{}", uuid.RawString());
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void DeclareCloseOnlinePlaySession(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto uuid = rp.PopRaw<Common::UUID>();

        if (OpenPak::Session::Enabled()) {
            OpenPak::Friends::PresenceState::Instance().DeclareCloseOnlinePlaySession(
                uuid.RawString());
        }

        LOG_DEBUG(Service_Friend, "called, uuid=0x{}", uuid.RawString());
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void UpdateUserPresence(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto uuid = rp.PopRaw<Common::UUID>();

        if (OpenPak::Session::Enabled() && ctx.CanReadBuffer() &&
            ctx.GetReadBufferSize() >= sizeof(OpenPak::Friends::UserPresenceImpl)) {
            OpenPak::Friends::UserPresenceImpl presence{};
            std::memcpy(&presence, ctx.ReadBuffer().data(), sizeof(presence));

            // [OpenPak] Game-specific presence fixups on the title's own key\0value blob, before
            // the presence backend publishes it: a resolved private battle (Splatoon 2) or an
            // active ARMS session is declared as an online-play session so friends see PLAYING.
            std::string app_field{
                reinterpret_cast<const char*>(presence.app_key_value_storage),
                sizeof(presence.app_key_value_storage)};
            if (FixupInGameFlag(app_field)) {
                presence.online_play_declaration = OpenPak::Friends::DeclarationOpen;
                std::memcpy(presence.app_key_value_storage, app_field.data(), app_field.size());
                LOG_INFO(Service_Friend, "[OpenPak] Corrected InGame=0->1 for a resolved private "
                                         "battle (natf/natm confirmed via NAT-check)");
            } else if (IsArmsSessionActive(app_field)) {
                presence.online_play_declaration = OpenPak::Friends::DeclarationOpen;
                LOG_INFO(Service_Friend, "[OpenPak] ARMS JoinMode indicates an active session; "
                                         "declared online-play");
            }

            OpenPak::Friends::PresenceState::Instance().UpdateUserPresence(uuid.RawString(),
                                                                           presence);
        }

        LOG_DEBUG(Service_Friend, "called, uuid=0x{}", uuid.RawString());
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void GetPlayHistoryRegistrationKey(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto local_play = rp.Pop<bool>();
        // CMIF aligns the Uid argument to 8 bytes: padding follows the bool.
        rp.Skip(1, false);
        const auto uuid = rp.PopRaw<Common::UUID>();

        // [Eden Harbor] Harbor parity (FriendService::GetPlayHistoryRegistrationKey): the console
        // keeps a per-user Uuid in its save data and signs the key with one of eight HMAC keys.
        // Play history is not served, so a random Uuid and a blank hash do.
        struct PlayHistoryRegistrationKey {
            u16 type;
            u8 key_index;
            u8 user_id_bool;
            u8 unknown_bool;
            u8 reserved[11];
            std::array<u8, 16> uuid;
            u8 hmac_hash[32];
        };
        static_assert(sizeof(PlayHistoryRegistrationKey) == 0x40);
        static_assert(offsetof(PlayHistoryRegistrationKey, uuid) == 0x10);
        static_assert(offsetof(PlayHistoryRegistrationKey, hmac_hash) == 0x20);

        const Common::UUID random = Common::UUID::MakeRandom();
        PlayHistoryRegistrationKey key{};
        key.type = 0x101;
        key.key_index = static_cast<u8>(random.uuid[0] & 7);
        key.user_id_bool = 0;
        key.unknown_bool = local_play ? 1 : 0;
        std::memcpy(key.uuid.data(), random.uuid.data(), key.uuid.size());

        // The key is an output (write) buffer; answer success even if the caller passed none.
        if (ctx.CanWriteBuffer()) {
            ctx.WriteBuffer(key);
        }

        LOG_DEBUG(Service_Friend, "called, local_play={}, uuid=0x{}", local_play,
                  uuid.RawString());

        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void AddPlayHistory(HLERequestContext& ctx) {
        // [Eden Harbor] Harbor implements this as a success stub (FriendService::AddPlayHistory).
        // The nullptr entry made every call log "Unknown / unimplemented function '10702'"
        // (Mario Kart 8 Deluxe calls it around online sessions). Answer success, as Harbor does.
        LOG_DEBUG(Service_Friend, "(STUBBED) called");

        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void GetFriendCount(HLERequestContext& ctx) {
        const u32 count =
            OpenPak::Session::Enabled() ? static_cast<u32>(OpenPak::Baas::Friends()->size()) : 0;
        LOG_DEBUG(Service_Friend, "called, friends={}", count);

        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push(count);
    }

    void GetNewlyFriendCount(HLERequestContext& ctx) {
        LOG_DEBUG(Service_Friend, "(STUBBED) called");

        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push(0);
    }

    void RequestSyncFriendList(HLERequestContext& ctx) {
        LOG_DEBUG(Service_Friend, "(STUBBED) called.");

        // TODO (jarrodnorwell)

        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    // [Eden Harbor] The MyPage invite / friend-list applet reads the friend list through cmd 20105
    // (V1, FriendForViewerImpl) and 20108 (V2, FriendForViewerImplV2). Both used to be a stub that
    // answered 0 entries, so the invite page opened (after the IDisplayController fix) but showed
    // nobody. Build the viewer records from the same server friend cache GetFriendList reads.
    template <typename Record>
    void GetFriendListForViewerImpl(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto offset = rp.Pop<s32>();
        rp.Skip(1, false);
        const auto uuid = rp.PopRaw<Common::UUID>();
        const auto filter = rp.PopRaw<OpenPak::Friends::SizedFriendFilter>();

        u32 count = 0;
        if (OpenPak::Session::Enabled() && ctx.CanWriteBuffer()) {
            const auto friends = OpenPak::Baas::Friends();
            const u64 own_group =
                OpenPak::Friends::PresenceState::Instance().OwnPresenceGroupId();
            const auto matched = OpenPak::Friends::Filtered(
                *friends, filter, static_cast<int>(offset), own_group);
            const OpenPak::Friends::Uid user_id = ToOpenPakUid(uuid);
            const std::size_t capacity = ctx.GetWriteBufferNumElements<Record>();
            std::vector<Record> list;
            list.reserve((std::min)(matched.size(), capacity));
            for (const auto& friend_ : matched) {
                if (list.size() >= capacity) {
                    break;
                }
                if constexpr (std::is_same_v<Record, OpenPak::Friends::FriendForViewerImplV2>) {
                    list.push_back(
                        OpenPak::Friends::ToFriendForViewerImplV2(friend_, user_id, own_group));
                } else {
                    list.push_back(
                        OpenPak::Friends::ToFriendForViewerImpl(friend_, user_id, own_group));
                }
            }
            if (!list.empty()) {
                ctx.WriteBuffer(list);
            }
            count = static_cast<u32>(list.size());
        }

        LOG_INFO(Service_Friend,
                 "[OpenPak] GetFriendListForViewer offset={} uuid=0x{} -> {} entries", offset,
                 uuid.RawString(), count);
        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push<u32>(count);
    }

    // [Eden Harbor] UpdateFriendInfoForViewer V1 (20106) / V2 (20109): resolve the friend ids the
    // viewer page asks about into FriendForViewerImpl(V2) records from the same cache. Mirrors
    // UpdateFriendInfo, but leaves a missing id as a zero (is_valid=0) record.
    template <typename Record>
    void UpdateFriendInfoForViewerImpl(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto uuid = rp.PopRaw<Common::UUID>();
        constexpr std::size_t MaxRequestedIds = 300;
        std::vector<u64> requested_ids;
        if (ctx.CanReadBuffer(0)) {
            const auto raw = ctx.ReadBuffer(0);
            const auto id_count = std::min(raw.size() / sizeof(u64), MaxRequestedIds);
            requested_ids.resize(id_count);
            if (id_count > 0) {
                std::memcpy(requested_ids.data(), raw.data(), id_count * sizeof(u64));
            }
        }

        std::size_t resolved = 0;
        if (OpenPak::Session::Enabled() && ctx.CanWriteBuffer()) {
            const auto friends = OpenPak::Baas::Friends();
            const OpenPak::Friends::Uid user_id = ToOpenPakUid(uuid);
            const u64 own_group =
                OpenPak::Friends::PresenceState::Instance().OwnPresenceGroupId();
            const auto capacity = std::min(ctx.GetWriteBufferNumElements<Record>(), MaxRequestedIds);
            const auto out_count = std::min(requested_ids.size(), capacity);
            std::vector<Record> info(out_count);
            for (std::size_t i = 0; i < out_count; ++i) {
                const auto wanted = requested_ids[i];
                const auto it = std::find_if(friends->begin(), friends->end(),
                                             [wanted](const OpenPak::Baas::Friend& friend_) {
                                                 return friend_.id == wanted;
                                             });
                if (it != friends->end()) {
                    if constexpr (std::is_same_v<Record, OpenPak::Friends::FriendForViewerImplV2>) {
                        info[i] = OpenPak::Friends::ToFriendForViewerImplV2(*it, user_id, own_group);
                    } else {
                        info[i] = OpenPak::Friends::ToFriendForViewerImpl(*it, user_id, own_group);
                    }
                    ++resolved;
                } else {
                    info[i] = Record{};
                }
            }
            if (!info.empty()) {
                ctx.WriteBuffer(info);
            }
        }

        LOG_INFO(Service_Friend,
                 "[OpenPak] UpdateFriendInfoForViewer uuid=0x{} requested={} -> {} resolved",
                 uuid.RawString(), requested_ids.size(), resolved);
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void UpdateFriendInfoForViewer(HLERequestContext& ctx) {
        UpdateFriendInfoForViewerImpl<OpenPak::Friends::FriendForViewerImpl>(ctx);
    }

    void UpdateFriendInfoForViewerV2(HLERequestContext& ctx) {
        UpdateFriendInfoForViewerImpl<OpenPak::Friends::FriendForViewerImplV2>(ctx);
    }

    void GetFriendListForViewer(HLERequestContext& ctx) {
        GetFriendListForViewerImpl<OpenPak::Friends::FriendForViewerImpl>(ctx);
    }

    void GetFriendListForViewerV2(HLERequestContext& ctx) {
        GetFriendListForViewerImpl<OpenPak::Friends::FriendForViewerImplV2>(ctx);
    }

    void GetReceivedFriendRequestCount(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        [[maybe_unused]] const auto uuid = rp.PopRaw<Common::UUID>();

        LOG_DEBUG(Service_Friend, "(STUBBED) called");

        IPC::ResponseBuilder rb{ctx, 4};
        rb.Push(ResultSuccess);
        rb.Push(0);
        rb.Push(0);
    }

    void GetUserPresenceView(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto uuid = rp.PopRaw<Common::UUID>();

        // The caller's own presence slot (20600): what the running title has declared, built by
        // OpenPak's PresenceState (0xE0 UserPresenceViewImpl). Offline OpenPak keeps Eden's old
        // all-zero answer.
        OpenPak::Friends::UserPresenceViewImpl view{};
        if (OpenPak::Session::Enabled()) {
            view = OpenPak::Friends::PresenceState::Instance().OwnPresenceView(uuid.RawString());
        }
        ctx.WriteBuffer(view);

        LOG_DEBUG(Service_Friend, "called, uuid=0x{}, state={}.", uuid.RawString(), view.state);

        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
    }

    void GetPlayHistoryStatistics(HLERequestContext& ctx) {
        LOG_ERROR(Service_Friend, "(STUBBED) called, check in out");

        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void LoadUserSetting(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto uuid = rp.PopRaw<Common::UUID>();

        LOG_WARNING(Service_Friend, "(STUBBED) called");

        FriendsUserSetting setting{};
        setting.uuid = uuid;
        setting.presence_permission = 2;
        setting.play_log_permission = 5;
        setting.friend_request_reception = 1;
        setting.friend_code_next_issuable_time = 99999999999;
        strcpy(setting.friend_code, "0000-0000-0000");
        ctx.WriteBuffer(setting);

        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void RequestListSummaryOverlayNotification(HLERequestContext& ctx) {
        LOG_INFO(Service_Friend, "(STUBBED) called");

        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    // [Eden Harbor] 22000 / 22002 GetReceivedFriendInvitationList(V2) + 22001 / 22003
    // GetReceivedFriendInvitationDetailedInfo(V2) + 22010 GetReceivedFriendInvitationCountCache.
    // All four were nullptr / a stub returning 0, so a console that had been invited saw an
    // empty invitation inbox (the sender's POST was fine: the receiver never exposed it).
    // Ported from Harbor upstream: the waiting invitations are the Five inbox cache
    // (OpenPak::Baas::Invitations(), read and unread both), the per-invitation group data is
    // Baas::CachedInvitationGroup(). Read (30910/30911) marks them read on the server and
    // re-reads the inbox so the badge count drops.
    template <typename Record>
    void GetReceivedFriendInvitationListImpl(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto uuid = rp.PopRaw<Common::UUID>();

        u32 count = 0;
        if (OpenPak::Session::Enabled() && ctx.CanWriteBuffer()) {
            const auto invitations = OpenPak::Baas::Invitations();
            const std::size_t capacity = ctx.GetWriteBufferNumElements<Record>();
            std::vector<Record> list;
            list.reserve((std::min)(invitations->size(), capacity));
            for (const auto& invitation : *invitations) {
                if (list.size() >= capacity) {
                    break;
                }
                if constexpr (std::is_same_v<Record,
                                             OpenPak::Friends::FriendInvitationForViewerImplV2>) {
                    list.push_back(OpenPak::Friends::ToInvitationImplV2(invitation));
                } else {
                    list.push_back(OpenPak::Friends::ToInvitationImpl(invitation));
                }
            }
            if (!list.empty()) {
                ctx.WriteBuffer(list);
            }
            count = static_cast<u32>(list.size());
        }

        LOG_INFO(Service_Friend,
                 "[OpenPak] GetReceivedFriendInvitationList uuid=0x{} -> {} entries",
                 uuid.RawString(), count);
        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push<u32>(count);
    }

    void GetReceivedFriendInvitationList(HLERequestContext& ctx) {
        GetReceivedFriendInvitationListImpl<OpenPak::Friends::FriendInvitationForViewerImpl>(ctx);
    }

    void GetReceivedFriendInvitationListV2(HLERequestContext& ctx) {
        GetReceivedFriendInvitationListImpl<OpenPak::Friends::FriendInvitationForViewerImplV2>(ctx);
    }

    template <typename Group>
    void GetReceivedFriendInvitationDetailedInfoImpl(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto uuid = rp.PopRaw<Common::UUID>();
        const auto group_id = rp.Pop<u64>();

        Group group{};
        bool found = false;
        if (OpenPak::Session::Enabled()) {
            const auto cached = OpenPak::Baas::CachedInvitationGroup(group_id);
            if (cached.has_value()) {
                if constexpr (std::is_same_v<Group,
                                             OpenPak::Friends::FriendInvitationGroupImplV2>) {
                    group = OpenPak::Friends::ToInvitationGroupImplV2(*cached);
                } else {
                    group = OpenPak::Friends::ToInvitationGroupImpl(*cached);
                }
                found = true;
            }
        }
        ctx.WriteBuffer(group);

        LOG_INFO(Service_Friend,
                 "[OpenPak] GetReceivedFriendInvitationDetailedInfo uuid=0x{} group={} -> {}",
                 uuid.RawString(), group_id, found ? "found" : "not in cache");
        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(found ? ResultSuccess : Result{ErrorModule::Friends, 2});
    }

    void GetReceivedFriendInvitationDetailedInfo(HLERequestContext& ctx) {
        GetReceivedFriendInvitationDetailedInfoImpl<OpenPak::Friends::FriendInvitationGroupImpl>(
            ctx);
    }

    void GetReceivedFriendInvitationDetailedInfoV2(HLERequestContext& ctx) {
        GetReceivedFriendInvitationDetailedInfoImpl<OpenPak::Friends::FriendInvitationGroupImplV2>(
            ctx);
    }

    void GetReceivedFriendInvitationCountCache(HLERequestContext& ctx) {
        IPC::RequestParser rp{ctx};
        const auto uuid = rp.PopRaw<Common::UUID>();

        u32 count = 0;
        if (OpenPak::Session::Enabled()) {
            const auto invitations = OpenPak::Baas::Invitations();
            count = static_cast<u32>(std::count_if(
                invitations->begin(), invitations->end(),
                [](const OpenPak::Baas::Invitation& one) { return !one.read; }));
        }
        LOG_DEBUG(Service_Friend,
                  "[OpenPak] GetReceivedFriendInvitationCountCache uuid=0x{} -> {}",
                  uuid.RawString(), count);
        IPC::ResponseBuilder rb{ctx, 3};
        rb.Push(ResultSuccess);
        rb.Push<u32>(count);
    }

    KernelHelpers::ServiceContext service_context;

    Kernel::KEvent* completion_event;
    std::shared_ptr<OpenPak::AsyncWorker> worker;
    std::shared_ptr<OpenPak::HostEvent> completion;
};

class INotificationService final : public ServiceFramework<INotificationService> {
public:
    explicit INotificationService(Core::System& system_, Common::UUID uuid_)
        : ServiceFramework{system_, "INotificationService"}, uuid{uuid_},
          service_context{system_, "INotificationService"} {
        // clang-format off
        static const FunctionInfo functions[] = {
            {0, &INotificationService::GetEvent, "GetEvent"},
            {1, &INotificationService::Clear, "Clear"},
            {2, &INotificationService::Pop, "Pop"}
        };
        // clang-format on

        RegisterHandlers(functions);

        notification_event = service_context.CreateEvent("INotificationService:NotifyEvent");
    }

    ~INotificationService() override {
        service_context.CloseEvent(notification_event);
    }

private:
    void GetEvent(HLERequestContext& ctx) {
        LOG_DEBUG(Service_Friend, "called");

        IPC::ResponseBuilder rb{ctx, 2, 1};
        rb.Push(ResultSuccess);
        rb.PushCopyObjects(ctx, notification_event->GetReadableEvent());
    }

    void Clear(HLERequestContext& ctx) {
        LOG_DEBUG(Service_Friend, "called");
        while (!notifications.empty()) {
            notifications.pop();
        }
        std::memset(&states, 0, sizeof(States));

        IPC::ResponseBuilder rb{ctx, 2};
        rb.Push(ResultSuccess);
    }

    void Pop(HLERequestContext& ctx) {
        LOG_DEBUG(Service_Friend, "called");

        if (notifications.empty()) {
            LOG_ERROR(Service_Friend, "No notifications in queue!");
            IPC::ResponseBuilder rb{ctx, 2};
            rb.Push(Account::ResultNoNotifications);
            return;
        }

        const auto notification = notifications.front();
        notifications.pop();

        switch (notification.notification_type) {
        case NotificationTypes::HasUpdatedFriendsList:
            states.has_updated_friends = false;
            break;
        case NotificationTypes::HasReceivedFriendRequest:
            states.has_received_friend_request = false;
            break;
        default:
            // HOS seems not have an error case for an unknown notification
            LOG_WARNING(Service_Friend, "Unknown notification {:08X}",
                        notification.notification_type);
            break;
        }

        IPC::ResponseBuilder rb{ctx, 6};
        rb.Push(ResultSuccess);
        rb.PushRaw<SizedNotificationInfo>(notification);
    }

    enum class NotificationTypes : u32 {
        HasUpdatedFriendsList = 0x65,
        HasReceivedFriendRequest = 0x1
    };

    struct SizedNotificationInfo {
        NotificationTypes notification_type;
        INSERT_PADDING_WORDS(
            1); // TODO(ogniK): This doesn't seem to be used within any IPC returns as of now
        u64_le account_id;
    };
    static_assert(sizeof(SizedNotificationInfo) == 0x10,
                  "SizedNotificationInfo is an incorrect size");

    struct States {
        bool has_updated_friends;
        bool has_received_friend_request;
    };

    Common::UUID uuid;
    KernelHelpers::ServiceContext service_context;

    Kernel::KEvent* notification_event;
    std::queue<SizedNotificationInfo> notifications;
    States states{};
};

void Module::Interface::CreateFriendService(HLERequestContext& ctx) {
    IPC::ResponseBuilder rb{ctx, 2, 0, 1};
    rb.Push(ResultSuccess);
    rb.PushIpcInterface<IFriendService>(ctx, system);
    LOG_DEBUG(Service_Friend, "called");
}

void Module::Interface::CreateNotificationService(HLERequestContext& ctx) {
    IPC::RequestParser rp{ctx};
    auto uuid = rp.PopRaw<Common::UUID>();

    LOG_DEBUG(Service_Friend, "called, uuid=0x{}", uuid.RawString());

    IPC::ResponseBuilder rb{ctx, 2, 0, 1};
    rb.Push(ResultSuccess);
    rb.PushIpcInterface<INotificationService>(ctx, system, uuid);
}

Module::Interface::Interface(std::shared_ptr<Module> module_, Core::System& system_, const char* name)
    : ServiceFramework{system_, name}, module{std::move(module_)}
{}

Module::Interface::~Interface() = default;

class IServiceForApplication final : public ServiceFramework<IServiceForApplication> {
public:
    explicit IServiceForApplication(Core::System& system_)
        : ServiceFramework{system_, "nd:app"}
    {
        static const FunctionInfo functions[] = {
            {0, nullptr, "GetReceivableNeighborInfoCountMax"},
            {10, nullptr, "IsNeighborDetectionEnabled"},
        };
        RegisterHandlers(functions);
    }
};

class IServiceForSystem final : public ServiceFramework<IServiceForSystem> {
public:
    explicit IServiceForSystem(Core::System& system_)
        : ServiceFramework{system_, "nd:sys"}
    {
        static const FunctionInfo functions[] = {
            {0, nullptr, "GetReceivableNeighborInfoCountMax"},
            {10, nullptr, "IsNeighborDetectionEnabled"},
            {200, nullptr, "SetSystemData"},
            {201, nullptr, "ClearSystemData"},
            {203, nullptr, "GetReceivableNeighborInfoCountForSystem"},
            {204, nullptr, "ReceiveNeighborInfoForSystem"},
            {205, nullptr, "SetSender"},
            {206, nullptr, "GetSender"},
            {207, nullptr, "CreateScannerForSystem"},
            {208, nullptr, "CreateReceiveEventHolderForSystem"},
            {223, nullptr, "EnableNeighborDetection"},
            {224, nullptr, "DisableNeighborDetection"},
            {226, nullptr, "EnablePowerSave"},
            {227, nullptr, "DisablePowerSave"},
            {228, nullptr, "IsPowerSaveEnabled"},
            {232, nullptr, "ClearBlockedUsers"},
            {233, nullptr, "GetBlockedUserCount"},
            {234, nullptr, "BlockUserByLocalUserId"},
            {235, nullptr, "BlockUserByNetworkUserId"},
            {236, nullptr, "UnblockUserByLocalUserId"},
            {237, nullptr, "UnblockUserByNetworkUserId"},
            {240, nullptr, "DeleteApplication"},
            {250, nullptr, "InitializeApplicationInfo"},
            {260, nullptr, "CreateAccountSystemSaveDataAccessSuppressor"},
            {300, nullptr, "AddReceivedNeighborInfoForSystemForDebug"},
            {301, nullptr, "GetSendDataForDebug"},
            {302, nullptr, "ClearReceiveCounterForDebug"},
            {303, nullptr, "GetNextReceiveCounterForDebug"},
            {304, nullptr, "ListBlockedUsersForDebug"},
            {305, nullptr, "RefreshSendDataIdForDebug"},
            {306, nullptr, "ReloadFwdbgSettingsForDebug"},
            {307, nullptr, "EnableApplicationForDebug"},
            {308, nullptr, "GetNextReceiveCountersForDebug"},
            {309, nullptr, "ListApplicationInfoForDebug"},
            {310, nullptr, "SetApplicationDataForDebug"},
            {400, nullptr, "GetNetworkUserId"},
            {401, nullptr, "DeleteNetworkUserId"},
        };
        RegisterHandlers(functions);
    }
};

// ------------------------------------------------------------------------------------------------
// [Eden Harbor] Friends push consumer -> ovln overlay notifications (Harbor's FriendsPush +
// FriendsSession::SendOverlay). Without this a `friend_invitation_received` push only refreshed
// caches and the receiver saw nothing: Harbor's overlayDisp shows the 7004 pop-up.
// ------------------------------------------------------------------------------------------------
namespace {

constexpr u32 kOverlayTagFriendInvitation = 7004;
// Harbor's friends sender: queue 16, option 1 (append).
constexpr u32 kOverlayQueueLength = 16;
constexpr u64 kOverlaySendOption = 1;

bool JsonHex(const OpenPak::Baas::Json& object, const char* key, u64& out) {
    const auto it = object.find(key);
    return it != object.end() && OpenPak::Baas::TryHex(*it, out);
}

/// Blocking, on the OpenPak worker: the picture 10110 will be asked for, looked up first when
/// nobody has the user cached. overlayDisp drops the pop-up when friend:v 10110 has none.
void PrefetchFriendPicture(u64 id) {
    std::string url = Service::Friend::Pictures::UrlOf(id);
    if (url.empty()) {
        OpenPak::Baas::WarmUsers({id});
        url = Service::Friend::Pictures::UrlOf(id);
    }
    if (url.empty() || !Service::Friend::Pictures::Fetch(url)) {
        LOG_DEBUG(Service_Friend, "friends: no picture for an overlay notification");
    }
}

/// 7004: Uid, u64 invitation id, u64 group id, u64 sender id, u64 application id, s64 created_at.
void SendInvitationOverlay(const Common::UUID& user, u64 invitation_id, u64 group_id,
                           u64 sender_id, u64 application_id, s64 created_at) {
    std::array<u8, 0x38> payload{};
    std::memcpy(payload.data(), user.uuid.data(), user.uuid.size());
    std::memcpy(payload.data() + 0x10, &invitation_id, sizeof(invitation_id));
    std::memcpy(payload.data() + 0x18, &group_id, sizeof(group_id));
    std::memcpy(payload.data() + 0x20, &sender_id, sizeof(sender_id));
    std::memcpy(payload.data() + 0x28, &application_id, sizeof(application_id));
    std::memcpy(payload.data() + 0x30, &created_at, sizeof(created_at));

    const auto message = Service::PSC::MakeNotification(kOverlayTagFriendInvitation, payload);
    auto& agent = Service::PSC::GetOvlnAgent();
    Service::PSC::SourceName name{};
    constexpr std::string_view source = "overlay";
    std::copy(source.begin(), source.end(), name.name.begin());

    // Diagnostics for the receiver side: is overlayDisp still attached to the source?
    const bool attached_before = agent.HasReceiver("overlay");
    std::shared_ptr<Service::PSC::OvlnAgent::SenderState> sender;
    Service::PSC::OvlnStatus status = agent.OpenSender(name, kOverlayQueueLength, sender);
    if (status == Service::PSC::OvlnStatus::Success) {
        status = agent.Send(*sender, kOverlaySendOption, message, 0);
    }
    LOG_INFO(Service_Friend,
             "friends: overlay notification 7004 sent (invitation) -> {} (receiver attached: {} -> {})",
             status == Service::PSC::OvlnStatus::Success ? "ok" : "failed", attached_before,
             agent.HasReceiver("overlay"));
}

std::mutex invitation_notifier_mutex;
InvitationNotifier invitation_notifier;

/// Android notification for a received invitation: sender nickname (cache, warm on miss) + the
/// game the invitation is for. title_hint is the title id to open (0 when unknown).
void NotifyInvitation(u64 sender_id, u64 title_hint, u64 invitation_id) {
    InvitationNotifier notifier;
    {
        std::scoped_lock lock{invitation_notifier_mutex};
        notifier = invitation_notifier;
    }
    if (!notifier) {
        return;
    }
    std::string sender;
    auto lookup_sender = [&] {
        if (sender.empty()) {
            if (const auto user = OpenPak::Baas::CachedUser(sender_id)) {
                sender = user->nickname;
            }
        }
        if (sender.empty()) {
            if (const auto friend_ = OpenPak::Baas::FindFriend(sender_id)) {
                sender = friend_->nickname;
            }
        }
    };
    lookup_sender();
    if (sender.empty()) {
        OpenPak::Baas::WarmUsers({sender_id});
        lookup_sender();
    }
    if (sender.empty()) {
        sender = fmt::format("{:016x}", sender_id);
    }
    const std::string title_id =
        title_hint != 0 ? fmt::format("{:016x}", title_hint) : std::string{};
    LOG_INFO(Service_Friend,
             "friends: invitation notification: sender='{}' title={} invitation={}", sender,
             title_id.empty() ? "(unknown)" : title_id, invitation_id);
    notifier(sender, title_id, invitation_id);
}

void OnFriendsPush(const std::string& kind, const std::string& body) {
    if (kind != "friend_invitation_received") {
        return;
    }
    const auto root = OpenPak::Baas::Json::parse(body, nullptr, false);
    if (!root.is_object()) {
        LOG_DEBUG(Service_Friend, "friends: invitation push dropped (not JSON)");
        return;
    }
    const auto invitation = root.find("invitation");
    if (invitation == root.end() || !invitation->is_object()) {
        LOG_DEBUG(Service_Friend, "friends: invitation push dropped (no invitation)");
        return;
    }
    const auto id = invitation->find("id");
    const auto group = invitation->find("invitation_group_id");
    const auto created = root.find("created_at");
    u64 sender_id = 0;
    u64 application_id = 0;
    if (id == invitation->end() || !id->is_number_unsigned() || group == invitation->end() ||
        !group->is_number_unsigned() || created == root.end() || !created->is_number_integer() ||
        !JsonHex(*invitation, "sender_id", sender_id) ||
        !JsonHex(*invitation, "application_id", application_id)) {
        LOG_WARNING(Service_Friend, "friends: invitation push dropped (a field is missing)");
        return;
    }
    const u64 invitation_id = id->get<u64>();
    const u64 group_id = group->get<u64>();
    const s64 created_at = created->get<s64>();

    // The game the invitation is for. MyPage passes qlaunch as `application_id` when it invites
    // for a running title (the sender side's SendFriendInvitationV2 showed 0100000000001000), so
    // prefer `application_group_id` (the game's presence group, which is the title id for the
    // titles seen); then a real application_id; then the sender's own current game presence.
    u64 application_group_id = 0;
    JsonHex(*invitation, "application_group_id", application_group_id);
    constexpr u64 QLaunchId = 0x0100000000001000ull;
    u64 title_hint = 0;
    if (application_group_id != 0 && application_group_id != QLaunchId) {
        title_hint = application_group_id;
    } else if (application_id != 0 && application_id != QLaunchId) {
        title_hint = application_id;
    } else if (const auto sender = OpenPak::Baas::FindFriend(sender_id)) {
        title_hint = sender->application_id;
    }

    const std::string profile = OpenPak::Platform::ProfileId();
    if (profile.empty()) {
        return;
    }
    const Common::UUID user{profile};
    if (user.IsInvalid()) {
        return;
    }

    LOG_INFO(Service_Friend,
             "friends: invitation push id={} group={} sender={:016x} app={:016x} created={}",
             invitation_id, group_id, sender_id, application_id, created_at);
    OpenPak::Baas::RunInBackground(
        [user, invitation_id, group_id, sender_id, application_id, created_at, title_hint] {
            PrefetchFriendPicture(sender_id);
            SendInvitationOverlay(user, invitation_id, group_id, sender_id, application_id,
                                  created_at);
            NotifyInvitation(sender_id, title_hint, invitation_id);
        });
}

} // namespace

void SetInvitationNotifier(InvitationNotifier notifier) {
    std::scoped_lock lock{invitation_notifier_mutex};
    invitation_notifier = std::move(notifier);
}

void LoopProcess(Core::System& system) {
    auto server_manager = std::make_unique<ServerManager>(system);
    auto module = std::make_shared<Module>();

    server_manager->RegisterNamedService("nd:app", std::make_shared<IServiceForApplication>(system));
    server_manager->RegisterNamedService("nd:sys", std::make_shared<IServiceForSystem>(system));

    server_manager->RegisterNamedService("friend:a", std::make_shared<Friend>(module, system, "friend:a"));
    server_manager->RegisterNamedService("friend:m", std::make_shared<Friend>(module, system, "friend:m"));
    server_manager->RegisterNamedService("friend:s", std::make_shared<Friend>(module, system, "friend:s"));
    server_manager->RegisterNamedService("friend:u", std::make_shared<Friend>(module, system, "friend:u"));
    server_manager->RegisterNamedService("friend:v", std::make_shared<Friend>(module, system, "friend:v"));

    OpenPak::Push::SetHook("friends", OnFriendsPush);
    ServerManager::RunServer(std::move(server_manager));
}

// [Eden Harbor] Harbor parity (am/window_system.cpp calls these): tell OpenPak presence which
// application (and NACP presence group) is running. Without it PresenceState::Application() is
// (0, 0), Current() publishes INACTIVE and friends never see this console playing the title or
// in the same presence group.
void OnApplicationStarted(Core::System& system, u64 program_id) {
    u64 presence_group_id = 0;
    const FileSys::PatchManager patches{program_id, system.GetFileSystemController(),
                                        system.GetContentProvider()};
    if (const auto [nacp, icon] = patches.GetControlMetadata(); nacp) {
        const std::vector<u8> raw = nacp->GetRawBytes();
        constexpr std::size_t offset = offsetof(FileSys::RawNACP, presence_group_id);
        if (raw.size() >= offset + sizeof(presence_group_id)) {
            std::memcpy(&presence_group_id, raw.data() + offset, sizeof(presence_group_id));
        }
    }
    LOG_INFO(Service_Friend, "friends: application {:016X} started (presence group {:016X})",
             program_id, presence_group_id);
    OpenPak::Session::SetRunningApplication(program_id, presence_group_id);
}

void OnApplicationExited() {
    LOG_INFO(Service_Friend, "friends: the application exited");
    OpenPak::Session::SetRunningApplication(0, 0);
}

} // namespace Service::Friend
